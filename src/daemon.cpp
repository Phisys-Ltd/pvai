// pvai daemon: the host's live sessions and the app's side of
// docs/PROTOCOL.md. What a session is and how it runs is its backend's
// business (session.h); the daemon routes messages to them by id.
//
// Three kinds of peers, all line-framed JSON:
// - wrappers (`pvai run`) on the Unix socket, first line `register`; they type
//   what their session tells them into their Claude Code;
// - hooks (`pvai hook`) on the Unix socket, one `hook` line each, then gone;
// - apps on 127.0.0.1:7470 after a `hello` with the token, or over direct
//   access (TLS). Local tools (`pvai sessions`, `pvai watch`) use the Unix
//   socket and skip the token: the runtime directory is the user's own.
#include "claude.h"
#include "codex_backend.h"
#include "kimi_backend.h"
#include "mdns.h"
#include "common.h"
#include "files.h"
#include "skill.h"
#include "inbox.h"
#include "confirm.h"
#include "pairing.h"
#include "report.h"
#include "restore.h"
#include "setup.h"
#include "session.h"
#include "share.h"
#include "tls.h"

#include "sys.h"
#ifdef _WIN32
#include <shlobj.h>
#include <knownfolders.h>
#endif
#ifndef _WIN32
#include <ifaddrs.h>
#include <net/if.h>
#endif

#include <dirent.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#ifndef _WIN32
#include <sys/file.h>
#include <syslog.h>
#endif

#include <algorithm>
#include <array>
#include <deque>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <thread>

namespace pvai {

namespace fs = std::filesystem;

namespace {

// An upload connection after its `upload` line (PROTOCOL.md, "Files"): what
// follows on it is the file's bytes, not lines.
struct UploadState {
    json ref;
    std::string session;
    unsigned long long size = 0;
    std::unique_ptr<InboxUpload> file; // null once refused: the rest is only read and dropped
    unsigned long long drain = 0;      // bytes still to read and drop after a refusal
};

// A download connection after its `download` line (PROTOCOL.md, "Files"): the
// daemon writes one file of a proposal to it in chunks and closes it. The file
// is read from a descriptor opened at the request, so a dismissal in between
// does not cut the transfer.
struct DownloadState {
    int fd = -1;
    unsigned long long remaining = 0;
    // A `fetch` first hashes the file, a slice per loop turn, because the
    // header carries the SHA-256; `hash` is set until then and nothing is sent.
    std::unique_ptr<Sha256> hash;
    unsigned long long toHash = 0;
    json header;                     // the `fetch` header, without sha256 until the hash is done
    struct stat before {};           // the file as it was when the hashing began
    std::chrono::steady_clock::time_point progress = std::chrono::steady_clock::now(); // the last time bytes left
    std::chrono::steady_clock::time_point nextWait {};  // a `fetch` still hashing: when the next `wait` line is due
    DownloadState() = default;
    DownloadState(const DownloadState &) = delete;
    DownloadState &operator=(const DownloadState &) = delete;
    ~DownloadState()
    {
        if (fd >= 0)
            sys::close(fd);
    }
};

// ---- fetch (PROTOCOL.md, "Files"): a read-only copy of a file a session named ----

bool underDir(const std::string &real, const std::string &dir)
{
    if (dir.empty() || dir == "/")
        return false;
    return real == dir || real.compare(0, dir.size() + 1, dir + "/") == 0;
}

std::string realOr(const std::string &path)
{
    char buf[PATH_MAX];
    return ::realpath(path.c_str(), buf) ? std::string(buf) : path;
}

// Whether `real` or a directory above it is one of `paths` by file identity:
// another spelling of a path (a UNC path to this machine, a macOS firmlink
// under /System/Volumes/Data) is not another file.
bool sameFileAsOne(const std::string &real, const std::vector<std::string> &paths)
{
    std::set<std::pair<std::uint64_t, std::uint64_t>> protectedFiles;
    std::uint64_t device = 0, file = 0;
    // 0 and all ones: a file system that gives no identity.
    for (const std::string &path : paths)
        if (sys::fileIdentity(path, device, file) && file != 0 && file != ~std::uint64_t{0})
            protectedFiles.emplace(device, file);
    for (std::string at = real; !at.empty();) {
#ifdef _WIN32
        if (at.back() == ':') // a drive
            break;
#endif
        if (sys::fileIdentity(at, device, file) && protectedFiles.count({device, file}))
            return true;
        const std::size_t slash = at.find_last_of('/');
#ifdef _WIN32
        if (slash == std::string::npos || slash < 2) // "//" of a UNC path is no directory
            break;
#else
        if (slash == std::string::npos || slash == 0) // "/" itself is never listed
            break;
#endif
        at.resize(slash);
    }
    return false;
}

#ifdef _WIN32
// A known folder of the profile, forward slashes; empty when there is none.
std::string profileFolder(REFKNOWNFOLDERID id)
{
    PWSTR path = nullptr;
    std::string out;
    if (SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &path) == S_OK)
        out = sys::slashes(sys::narrow(path));
    CoTaskMemFree(path);
    return out;
}

// What Windows adds to the protected paths, and the dot entries of `home` once
// more under the profile folder: HOME, which homeDir() prefers, may point elsewhere.
void addWindowsProtected(std::vector<std::string> &paths, const std::string &home)
{
    paths.push_back(home + "/.gcm");
    std::string profile = home;
    if (const char *env = std::getenv("USERPROFILE"); env && *env)
        profile = sys::slashes(env);
    if (profile != home) {
        const std::size_t count = paths.size();
        for (std::size_t i = 0; i < count; ++i)
            if (paths[i].rfind(home + "/", 0) == 0)
                paths.push_back(profile + paths[i].substr(home.size()));
    }
    std::string roaming = profileFolder(FOLDERID_RoamingAppData), local = profileFolder(FOLDERID_LocalAppData);
    if (roaming.empty())
        roaming = profile + "/AppData/Roaming";
    if (local.empty())
        local = profile + "/AppData/Local";
    // pvai's own are here whatever XDG_* says: the installed daemon's keys and sockets.
    for (const char *name : {"pvai", "gnupg", "gcloud", "GitHub CLI", "rclone", "terraform.d", "NuGet/NuGet.Config", "WinSCP.ini", "FileZilla",
                             "Mozilla", "librewolf", "Waterfox", "Thunderbird", "Opera Software", "Claude", "discord", "Slack",
                             "Microsoft/Credentials", "Microsoft/Protect", "Microsoft/Vault", "Microsoft/Crypto", "Microsoft/Outlook",
                             "Microsoft/Teams", "Microsoft/Windows/PowerShell/PSReadLine"})
        paths.push_back(roaming + "/" + name);
    for (const char *name : {"pvai", ".IdentityService", "Google/Chrome/User Data", "Google/Chrome Beta/User Data",
                             "Google/Chrome Dev/User Data", "Google/Chrome SxS/User Data", "Chromium/User Data",
                             "Microsoft/Edge/User Data", "Microsoft/Edge Beta/User Data", "Microsoft/Edge Dev/User Data",
                             "Microsoft/Edge SxS/User Data", "BraveSoftware", "Vivaldi/User Data", "librewolf", "Waterfox",
                             "Microsoft/Credentials", "Microsoft/Vault", "Microsoft/TokenBroker", "Microsoft/Outlook", "Microsoft/Olk",
                             "Packages/MSTeams_8wekyb3d8bbwe"})
        paths.push_back(local + "/" + name);
}

// The same dot entries in the homes of a WSL distribution
// (//wsl.localhost/<distro>/home/<user> and /root).
bool inWslHome(const std::string &real, const std::string &home, const std::vector<std::string> &paths)
{
    std::string start = real.substr(0, 16);
    for (char &c : start)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (start != "//wsl.localhost/" && start.rfind("//wsl$/", 0) != 0)
        return false;
    std::size_t at = real.find('/', real.find('/', 2) + 1); // after the distribution
    if (at == std::string::npos)
        return false;
    if (real.compare(at, 6, "/home/") == 0)
        at = real.find('/', at + 6);
    else if (real.compare(at, 6, "/root/") == 0)
        at += 5;
    else
        return false;
    if (at == std::string::npos)
        return false;
    const std::string rest = real.substr(at);
    return std::any_of(paths.begin(), paths.end(), [&](const std::string &path) {
        return path.rfind(home + "/.", 0) == 0 && underDir(rest, path.substr(home.size()));
    });
}
#endif

// Files and directories fetch never serves, wherever they lie (also inside a
// working directory, also when a session printed them), and `propose` never
// takes as an attachment. The list guards against an agent being talked into
// sending a known file, not against an agent that wants to (which can copy
// it). Paths are compared as text and by file identity: a hard link to a listed
// file is refused too, a hard link to a file inside a listed directory is not.
bool protectedPath(const std::string &real)
{
    const std::string home = homeDir();
    const std::string config = configDir(); // pvai's devices, TLS key, tokens
    // Directories and files alike: a path is protected when it is one of these or lies under one.
    std::vector<std::string> paths = {
        home + "/.ssh", home + "/.gnupg", home + "/.aws", home + "/.azure", home + "/.kube", home + "/.docker",
        home + "/.netrc", home + "/.git-credentials", home + "/.npmrc", home + "/.pypirc", home + "/.vault-token",
        home + "/.cargo/credentials", home + "/.cargo/credentials.toml", home + "/.gem/credentials",
        home + "/.password-store", home + "/.local/share/keyrings", home + "/.local/share/kwalletd",
        home + "/.terraform.d", home + "/.gradle/gradle.properties", home + "/.m2/settings.xml",
        home + "/.pgpass", home + "/.my.cnf",
        home + "/.bash_history", home + "/.zsh_history", home + "/.local/share/fish",
        home + "/.claude", home + "/.claude.json", home + "/.codex", home + "/.kimi", home + "/.kimi-code",
        home + "/.cache/pvai/outbox", // copies of files other sessions proposed
        config, runtimeDir(), claudeTokenPath(),
        // Browser and mail profiles: cookies and saved passwords.
        home + "/.mozilla", home + "/.thunderbird", home + "/snap/firefox", home + "/snap/chromium",
        home + "/.var/app/org.mozilla.firefox", home + "/.var/app/org.chromium.Chromium",
        home + "/.var/app/com.google.Chrome", home + "/.var/app/com.brave.Browser",
#ifdef __APPLE__
        home + "/Library/Keychains", home + "/Library/Cookies", home + "/Library/Safari",
        home + "/Library/Application Support/Google", home + "/Library/Application Support/Chromium",
        home + "/Library/Application Support/Firefox", home + "/Library/Application Support/BraveSoftware",
        home + "/Library/Application Support/Microsoft Edge", home + "/Library/Application Support/Vivaldi",
        home + "/Library/Application Support/com.operasoftware.Opera",
        home + "/Library/Application Support/com.operasoftware.OperaGX",
        home + "/Library/Application Support/Microsoft Edge Beta", home + "/Library/Application Support/Microsoft Edge Dev",
        home + "/Library/Application Support/Microsoft Edge Canary", home + "/Library/Application Support/Arc",
        home + "/Library/Application Support/zen", home + "/Library/Application Support/LibreWolf",
        home + "/Library/Application Support/Waterfox", home + "/Library/Application Support/Orion",
        home + "/Library/Application Support/Claude",
        // Mail, messages, accounts and what apps keep in their containers.
        home + "/Library/Containers", home + "/Library/Group Containers", home + "/Library/Mail",
        home + "/Library/Messages", home + "/Library/Accounts", home + "/Library/HTTPStorages",
        home + "/Library/WebKit", home + "/Library/Thunderbird",
        // Signing keys and shell session histories.
        home + "/.appstoreconnect", home + "/.private_keys", home + "/private_keys", home + "/.fastlane",
        home + "/.zsh_sessions", home + "/.bash_sessions",
#endif
    };
    // What lives in the configuration home, also where XDG_CONFIG_HOME puts it.
    std::vector<std::string> bases = {home + "/.config"};
    if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg)
        bases.push_back(xdg);
    for (const std::string &base : bases)
        for (const char *name : {"gcloud", "gh", "hub", "git/credentials", "rclone", "phi-secrets", "pvai", "google-chrome", "chromium",
                                 "BraveSoftware", "microsoft-edge", "vivaldi", "opera", "op", "sops"})
            paths.push_back(base + "/" + name);
#ifdef _WIN32
    addWindowsProtected(paths, home);
    if (inWslHome(real, home, paths))
        return true;
#endif
    if (sameFileAsOne(real, paths))
        return true;
    for (const std::string &path : paths)
        if (underDir(real, realOr(path)) || underDir(real, path))
            return true;
    return false;
}

// A prompt is typed inside a bracketed paste: an ESC (or any control byte) in
// it could end the paste and type the rest as keys. So every prompt is
// cleaned first: CRLF and a lone CR become a newline; other C0 controls
// (except \n and \t), DEL and C1 controls (UTF-8 C2 80..9F) are dropped.
std::string sanitizePrompt(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '\r') {
            out += '\n';
            if (i + 1 < text.size() && text[i + 1] == '\n')
                ++i;
        } else if ((c < 0x20 && c != '\n' && c != '\t') || c == 0x7f) {
            continue;
        } else if (c == 0xC2 && i + 1 < text.size() && static_cast<unsigned char>(text[i + 1]) >= 0x80
                   && static_cast<unsigned char>(text[i + 1]) <= 0x9F) {
            ++i;
        } else {
            out += static_cast<char>(c);
        }
    }
    return out;
}

// The body of an agent message or a guest's prompt must not pass for what it is not: a line
// that reads as the header of another one, or as spoken by the owner (🎙),
// is quoted.
std::string quoteHeaderLines(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t at = 0; at <= text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos)
            end = text.size();
        const std::string_view line = std::string_view(text).substr(at, end - at);
        const std::size_t first = line.find_first_not_of(" \t");
        if (first != std::string_view::npos
            && (line.substr(first).starts_with("[Message ") || line.substr(first).starts_with("\xF0\x9F\x8E\x99")))
            out += "> ";
        out += line;
        if (end < text.size())
            out += '\n';
        at = end + 1;
    }
    return out;
}

bool nameChar(char c)
{
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || (static_cast<unsigned char>(c) >= 0x80);
}

// `text` holds `path` as a whole path: not the middle of a longer one.
bool textHasPath(const std::string &text, const std::string &path)
{
    for (std::size_t at = text.find(path); at != std::string::npos; at = text.find(path, at + 1)) {
        if (at > 0 && (nameChar(text[at - 1]) || text[at - 1] == '/' || text[at - 1] == '.'))
            continue;
        const std::size_t end = at + path.size();
        if (end < text.size()) {
            const char c = text[end];
            if (nameChar(c) || c == '/')
                continue;
            if (c == '.' && end + 1 < text.size() && nameChar(text[end + 1]))
                continue;
        }
        return true;
    }
    return false;
}

bool jsonHasPath(const json &value, const std::string &path, const std::string &other)
{
    if (value.is_string()) {
        const std::string &text = value.get_ref<const std::string &>();
        return textHasPath(text, path) || (other != path && textHasPath(text, other));
    }
    if (value.is_array() || value.is_object())
        for (const auto &item : value)
            if (jsonHasPath(item, path, other))
                return true;
    return false;
}

// Process: an assistant's own process that pvai started in a terminal
// (`pvai codex`); its connection lasts as long as the process.
enum class Kind { Unknown, Wrapper, App, Process };

struct Peer {
    std::unique_ptr<Conn> conn;
    unsigned long long serial = 0; // to find it again after an asynchronous call
    Kind kind = Kind::Unknown;
    bool tcp = false; // loopback TCP or direct access: no wrapper or hook messages
    // Direct access (TLS): the peer's address; a paired device's fingerprint
    // and name, or the fingerprint of a client in a pairing window.
    std::string address;
    std::string device;
    std::string deviceName;
    std::string pairing;
    bool tls12 = false; // direct access: over TLS 1.2
    bool guest = false; // a device that has a share: see "Sharing a session" (its entry holds the rest)
    SSL *ssl = nullptr; // owned by conn's stream
    std::optional<std::chrono::steady_clock::time_point> deadline; // before login
    std::chrono::steady_clock::time_point lastReceived = std::chrono::steady_clock::now();
    std::string client;                 // apps: `hello.client`
    int protocol = 1;                   // apps: `hello.protocol`
    std::string sessionId;              // wrappers
    std::string assistant;              // processes: whose
    std::set<std::string> subscriptions; // apps: sessions whose transcript they follow
    std::string sentSessions;            // apps: the last `sessions` line broadcast to it
    std::unique_ptr<UploadState> upload; // set once the connection sent `upload`: not an app any more
    std::unique_ptr<DownloadState> download; // the same for `download`
    int badMessages = 0; // bad-message answers in a row

    // A connection that left the app protocol: no broadcasts, no keepalive.
    bool detached() const { return upload || download; }
};

// The file transfers (downloads and fetches) one device may have at once.
constexpr int kMaxTransfersPerDevice = 4;
// Bytes of a fetched file hashed per loop turn and transfer.
constexpr std::size_t kHashSlice = 1024 * 1024;
// Consecutive lines without a type after which the connection is closed.
constexpr int kMaxBadMessages = 32;
constexpr int kPairWindowSeconds = 600;
constexpr auto kPreAuthDefault = std::chrono::milliseconds(10000);
// How long a connection may stay unknown (no hello, no login); PVAI_PREAUTH_MS
// overrides it, for tests.
std::chrono::milliseconds preAuth()
{
    static const std::chrono::milliseconds every = [] {
        const char *text = std::getenv("PVAI_PREAUTH_MS");
        const long ms = text ? std::atol(text) : 0;
        return ms > 0 ? std::chrono::milliseconds(ms) : kPreAuthDefault;
    }();
    return every;
}
// How long a comparison request waits for both confirmations;
// PVAI_PAIR_COMPARE_MS overrides it, for tests.
std::chrono::milliseconds compareTime()
{
    static const std::chrono::milliseconds every = [] {
        const char *text = std::getenv("PVAI_PAIR_COMPARE_MS");
        const long ms = text ? std::atol(text) : 0;
        return ms > 0 ? std::chrono::milliseconds(ms) : std::chrono::milliseconds(60000);
    }();
    return every;
}
// Neither a wrong proof nor a refused comparison request ends the window at
// once: anyone on the network could shut the owner's device out with one.
constexpr int kMaxWrongProofs = 8;
constexpr int kMaxHelloNotes = 3;
constexpr int kMaxRequestsPerAddress = 5;
constexpr int kMaxRequests = 20; // however many addresses one stranger has
constexpr std::size_t kCompareLineMax = 256;
// Dialogs on this computer's screen: any local program can ask for one.
constexpr int kMaxScreenRequests = 3;
constexpr auto kScreenRequestSpan = std::chrono::minutes(10);

// The peer address of a program on this computer, exactly: not all of 127/8,
// and not what isLocalAddress() counts.
bool isThisComputer(const std::string &address)
{
    return address == "127.0.0.1" || address == "::1" || address == "::ffff:127.0.0.1";
}

// The 4 bytes of an IPv4 (or IPv4-mapped IPv6) address, or none.
std::optional<std::array<unsigned char, 4>> ipv4Of(const std::string &text)
{
    std::array<unsigned char, 4> out{};
    in_addr v4;
    in6_addr v6;
    if (::inet_pton(AF_INET, text.c_str(), &v4) == 1)
        std::memcpy(out.data(), &v4, 4);
    else if (::inet_pton(AF_INET6, text.c_str(), &v6) == 1 && IN6_IS_ADDR_V4MAPPED(&v6))
        std::memcpy(out.data(), v6.s6_addr + 12, 4);
    else
        return std::nullopt;
    return out;
}

// An address to listen on that only this computer reaches: not announced.
bool isLoopbackBind(const std::string &address)
{
    if (const auto v4 = ipv4Of(address))
        return (*v4)[0] == 127;
    in6_addr v6;
    return ::inet_pton(AF_INET6, address.c_str(), &v6) == 1 && IN6_IS_ADDR_LOOPBACK(&v6);
}

// Whether 127.0.0.1 is listened on beside `address`: not for a wildcard (it
// covers it), 127.0.0.1 itself or ::1.
bool needsLoopbackBeside(const std::string &address)
{
    if (const auto v4 = ipv4Of(address))
        return *v4 != std::array<unsigned char, 4>{0, 0, 0, 0} && *v4 != std::array<unsigned char, 4>{127, 0, 0, 1};
    in6_addr v6;
#ifdef _WIN32
    // "::" on Windows is IPv6 only (IPV6_V6ONLY is on by default there), so
    // it does not take 127.0.0.1 either.
    return ::inet_pton(AF_INET6, address.c_str(), &v6) == 1 && !IN6_IS_ADDR_LOOPBACK(&v6);
#else
    return ::inet_pton(AF_INET6, address.c_str(), &v6) == 1 && !IN6_IS_ADDR_UNSPECIFIED(&v6) && !IN6_IS_ADDR_LOOPBACK(&v6);
#endif
}

// Private or link-local: where a comparison request may come from. Loopback
// is not local (SSH reverse tunnels arrive from there); PVAI_TEST_LOOPBACK_LOCAL=1
// counts it, for tests only.
bool isLocalAddress(const std::string &text)
{
    static const bool testLoopback = [] {
        const char *value = std::getenv("PVAI_TEST_LOOPBACK_LOCAL");
        return value && *value == '1';
    }();
    in_addr v4;
    in6_addr v6;
    unsigned char b[4];
    if (::inet_pton(AF_INET6, text.c_str(), &v6) == 1) {
        const unsigned char *a = v6.s6_addr;
        if (IN6_IS_ADDR_V4MAPPED(&v6)) {
            std::memcpy(b, a + 12, 4);
        } else {
            return (a[0] & 0xfe) == 0xfc || (a[0] == 0xfe && (a[1] & 0xc0) == 0x80) || (testLoopback && IN6_IS_ADDR_LOOPBACK(&v6));
        }
    } else if (::inet_pton(AF_INET, text.c_str(), &v4) == 1) {
        std::memcpy(b, &v4, 4);
    } else {
        return false;
    }
    return b[0] == 10 || (b[0] == 172 && (b[1] & 0xf0) == 16) || (b[0] == 192 && b[1] == 168) || (b[0] == 169 && b[1] == 254)
        || (testLoopback && b[0] == 127);
}

// The string at `key`, or empty for a missing key or another JSON type.
std::string stringAt(const json &message, const char *key)
{
    if (!message.is_object())
        return {};
    const auto it = message.find(key);
    return it != message.end() && it->is_string() ? it->get<std::string>() : std::string();
}

// An app on TCP pings every 15 s; one silent for this long is gone.
constexpr auto kAppSilence = std::chrono::seconds(60);
constexpr std::size_t kMaxOut = 4 * 1024 * 1024; // unsent bytes of one peer
constexpr std::size_t kMaxHandshakes = 32;
constexpr std::size_t kMaxHandshakesPerAddress = 4;
// A refused handshake's socket stays this long, its input read and dropped:
// closed over unread bytes it would be reset, and the reset can take the alert
// with it (seen on Windows).
constexpr auto kRefusedDrain = std::chrono::milliseconds(300);
constexpr std::size_t kMaxRefusedDrain = 64 * 1024; // bytes dropped of one
constexpr std::size_t kMaxRefused = 64;             // further ones are closed at once
// After a refused upload at most this much of the rest is read and dropped, so
// that the answer is not lost in a reset; then the connection closes.
constexpr unsigned long long kMaxDrain = 16ull * 1024 * 1024;
// Bytes of an upload read per loop turn and connection, as for a job's output.
constexpr std::size_t kUploadPerPass = 1024 * 1024;
constexpr auto kInboxSweep = std::chrono::hours(1);

// The files a `pvai run` that died left in the runtime directory: removed once
// they are `age` old, by a pass `first` after the daemon's start and then
// `every` so often (PVAI_STALE_SWEEP seconds replaces all three, for tests).
// Not right at the start: a terminal session has only its `.claude` file, and
// its wrapper needs a few seconds to register with a new daemon.
struct StaleSweep {
    std::chrono::seconds first, every, age;
};

StaleSweep staleSweep()
{
    static const StaleSweep sweep = [] {
        const char *text = std::getenv("PVAI_STALE_SWEEP");
        if (const long seconds = text ? std::atol(text) : 0; seconds > 0)
            return StaleSweep{std::chrono::seconds(seconds), std::chrono::seconds(seconds), std::chrono::seconds(seconds)};
        return StaleSweep{std::chrono::minutes(1), std::chrono::minutes(10), std::chrono::minutes(5)};
    }();
    return sweep;
}

// An upload connection that sends nothing for this long is short (60 s;
// PVAI_UPLOAD_IDLE seconds overrides it, for tests).
std::chrono::seconds uploadIdle()
{
    static const std::chrono::seconds idle = [] {
        const char *text = std::getenv("PVAI_UPLOAD_IDLE");
        const long seconds = text ? std::atol(text) : 0;
        return std::chrono::seconds(seconds > 0 ? seconds : 60);
    }();
    return idle;
}

// A download connection whose peer takes no byte for this long is dead (the
// same 60 s, and the same override, as an upload's idle time).
std::chrono::seconds downloadIdle() { return uploadIdle(); }

// The proposal limits (PROTOCOL.md, "Agent messages"); PVAI_PROPOSAL_LIMITS
// "FILE,PROPOSAL,OUTBOX" in bytes overrides them, for tests.
struct ProposalLimits {
    unsigned long long file = kMaxUploadFile, proposal = kMaxProposalBytes, outbox = kMaxOutboxBytes;
};

// The inbox limits (PROTOCOL.md, "Files"); PVAI_INBOX_LIMITS "FILE,SESSION" in
// bytes overrides them, for tests.
struct InboxLimits {
    unsigned long long file = kMaxUploadFile, session = kMaxUploadSession;
};

const InboxLimits &inboxLimits()
{
    static const InboxLimits limits = [] {
        InboxLimits l;
        if (const char *text = std::getenv("PVAI_INBOX_LIMITS")) {
            unsigned long long a = 0, b = 0;
            if (std::sscanf(text, "%llu,%llu", &a, &b) == 2) {
                l.file = a;
                l.session = b;
            }
        }
        return l;
    }();
    return limits;
}

// A `fetch` that is still hashing says so this often (PVAI_TEST_FETCH_WAIT_MS
// overrides it, for tests).
std::chrono::milliseconds fetchWaitEvery()
{
    static const std::chrono::milliseconds every = [] {
        const char *text = std::getenv("PVAI_TEST_FETCH_WAIT_MS");
        const long ms = text ? std::atol(text) : 0;
        return ms > 0 ? std::chrono::milliseconds(ms) : std::chrono::milliseconds(10000);
    }();
    return every;
}

// PVAI_TEST_HASH_DELAY_MS (tests): a pause before each slice of a fetch's hash.
std::chrono::milliseconds hashDelay()
{
    static const std::chrono::milliseconds delay = [] {
        const char *text = std::getenv("PVAI_TEST_HASH_DELAY_MS");
        return std::chrono::milliseconds(text ? std::atol(text) : 0);
    }();
    return delay;
}

const ProposalLimits &proposalLimits()
{
    static const ProposalLimits limits = [] {
        ProposalLimits l;
        if (const char *text = std::getenv("PVAI_PROPOSAL_LIMITS")) {
            unsigned long long a = 0, b = 0, c = 0;
            if (std::sscanf(text, "%llu,%llu,%llu", &a, &b, &c) == 3) {
                l.file = a;
                l.proposal = b;
                l.outbox = c;
            }
        }
        return l;
    }();
    return limits;
}

std::chrono::seconds inboxSweepEvery()
{
    static const std::chrono::seconds every = [] {
        const char *text = std::getenv("PVAI_INBOX_SWEEP");
        const long seconds = text ? std::atol(text) : 0;
        return seconds > 0 ? std::chrono::seconds(seconds) : std::chrono::duration_cast<std::chrono::seconds>(kInboxSweep);
    }();
    return every;
}

struct Handshake {
    std::unique_ptr<TlsAccept> accept;
    std::string address;
    std::chrono::steady_clock::time_point deadline;
    bool done = false;
};

// A socket whose handshake failed, shut down for writing (kRefusedDrain).
struct Refused {
    int fd;
    std::chrono::steady_clock::time_point deadline;
    std::size_t dropped = 0;
};

struct PairWindow {
    std::string code;
    std::chrono::steady_clock::time_point until;
    unsigned long long waiter = 0; // the `pvai pair` that waits for the result
    int wrong = 0;                 // wrong proofs so far
    int requests = 0;              // comparison requests shown to the owner
    std::map<std::string, int> requestsFrom{}; // the same, by source address
    std::string to{};            // `pair --to`: the computer whose app is asked
};

// A device that asked to pair by comparison code (PROTOCOL.md, "Pairing by
// comparison code"): one at a time, until both sides confirmed or one refused.
struct PairAttempt {
    unsigned long long app = 0; // the device's connection
    std::string name, code, address;
    std::chrono::steady_clock::time_point deadline;
    bool appOk = false;
    bool termOk = false;
    bool screen = false; // asked on this computer's screen: no window, no `pvai pair`
    pid_t confirmer = 0; // the dialog's process while it runs
};

// An open invitation to one session (PROTOCOL.md, "Sharing a session"): a
// pairing window of its own that lasts as long as the share would, is used
// up by one device, and is kept in memory only.
struct Invite {
    std::string id, code;
    std::string session, assistant, conversation;
    bool dialogs = false;
    long long expires = 0; // Unix time, 0: never
    std::optional<Clock::time_point> until; // none: never
};
constexpr std::size_t kMaxInvites = 16;
// A file as `stat` shows it, to see that it changed.
struct FileSig {
    long long mtime = -1, mtimeNs = -1, size = -1, inode = -1;
    bool operator==(const FileSig &) const = default;
};
// A share's session may be missing this long (a restart, a daemon that just
// started, a Codex app server coming back) before the share has `ended`.
// PVAI_SHARE_GRACE seconds overrides it, for tests.
std::chrono::seconds shareGrace()
{
    static const std::chrono::seconds grace = [] {
        const char *text = std::getenv("PVAI_SHARE_GRACE");
        const long seconds = text ? std::atol(text) : 0;
        return std::chrono::seconds(seconds > 0 ? seconds : 120);
    }();
    return grace;
}

// An agent message waiting for the owner (PROTOCOL.md, "Agent messages").
// A prompt of an ended Claude session, kept for its conversation.
struct KeptPrompt {
    std::string conversation, cwd, session; // session: the ended one, as `dropped` named it
    Prompt prompt;
    Clock::time_point expires;
    unsigned long long seq;
};
constexpr auto kKeptLife = std::chrono::hours(24);
constexpr std::size_t kMaxKeptPerConversation = 16, kMaxKept = 64;

// A file offered with a proposal: a copy in the outbox.
struct ProposalFile {
    std::string id; // f1, f2, ...
    std::string name;
    unsigned long long size = 0;
    std::string sha256;
    std::string source; // where it was, as the agent gave it
    std::string path;   // the copy in the outbox
};

struct Proposal {
    std::string id;
    std::string from; // the sender's session id, empty from a Codex thread
    std::string fromLabel;
    std::string to;   // host or host/session
    std::string text;
    std::string replyTo; // the proposal this one answers, or empty
    long long at = 0; // Unix time
    Clock::time_point expires;
    std::vector<ProposalFile> files;
};

constexpr std::size_t kMaxProposals = 16;
constexpr std::size_t kProposalsPerMinute = 10;
constexpr auto kProposalLife = std::chrono::hours(24);
// Connections held at once, each kind by its own count, so that one kind cannot
// keep the other out. Unix-socket peers are not capped.
constexpr std::size_t kMaxDirectPeers = 192; // direct access (TLS)
constexpr std::size_t kMaxAppPeers = 192;    // apps on the app port and socket
constexpr std::size_t kMaxOtherSessions = 256; // entries of an app's `peers` list

struct DirectListener {
    int fd = -1;
    int loopback = -1; // 127.0.0.1 too, beside a single other address
    std::string address;
    int port = 0;
};


// A child process the daemon waits for (`Host::runProcess`).
constexpr std::size_t kMaxJobOutput = 64 * 1024;

struct Job {
    pid_t pid = -1;
    int fd = -1;
    std::string output;
    Clock::time_point deadline;
    std::function<void(int status, const std::string &output)> done;
    std::size_t cap = kMaxJobOutput; // what is kept of its output
    // Its output has ended (or it timed out): the process is reaped by the
    // loop without waiting, SIGKILL for one that stays; never a blocking wait.
    bool ended = false;
    bool timedOut = false;
    bool killed = false;
};

// An ended job's process that is still there is killed after this.
constexpr auto kJobKillAfter = std::chrono::seconds(2);
// `installed` is read again on a `hello` when it is older than this.
constexpr auto kVersionAge = std::chrono::minutes(10);

// A proposal's id as the daemon makes them: "p" and hex digits.
bool goodProposalId(const std::string &id)
{
    return id.size() >= 2 && id.size() <= 33 && id[0] == 'p' && isLowerHex(std::string_view(id).substr(1));
}

// `host` or `host/session`: a short hostname, then a session id or label.
bool goodTarget(const std::string &to)
{
    const auto slash = to.find('/');
    const std::string host = to.substr(0, slash);
    if (host.empty() || host.size() > 64)
        return false;
    for (const char c : host)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '.' && c != '_')
            return false;
    if (slash == std::string::npos)
        return true;
    const std::string session = to.substr(slash + 1);
    // (A label may hold marks of direction: not refused here.)
    return !session.empty() && session.size() <= 128 && trim(session) == session
        && std::none_of(session.begin(), session.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

// Who wrote an agent message: a target whose session part is a session id, never
// a label. It ends up in a command the receiving agent runs.
bool goodSender(const std::string &from)
{
    if (!goodTarget(from))
        return false;
    const auto slash = from.find('/');
    return slash == std::string::npos || goodSessionId(std::string_view(from).substr(slash + 1));
}


class Daemon : public Host {
public:
    // What welcome.skill says: the results of the install at start.
    void setSkills(const std::vector<SkillResult> &results)
    {
        json targets = json::array();
        for (const SkillResult &r : results) {
            json t = {{"path", r.path}, {"status", r.status}};
            if (r.status == "error")
                t["error"] = r.detail;
            targets.push_back(t);
        }
        skill_ = {{"name", "pvai"}, {"summary", kSkillSummary}, {"targets", targets}};
    }

    Daemon(int unixFd, int appFd, int tcpFd, int port, bool demo)
        : unixFd_(unixFd)
        , appFd_(appFd)
        , tcpFd_(tcpFd)
        , port_(port)
        , demo_(demo)
    {
        loadLabels();
        devicesFile_ = devicesPath();
        bool readable = true;
        Devices(devicesPath()).load(&readable);
        if (!readable) // left where it is: moving it aside would unpair every device
            logLine(devicesPath() + " cannot be read: no paired device gets in, and it is not written over");
        prompts_ = std::make_unique<GuestPrompts>(configDir() + "/guest-prompts.json");
        refreshGuests(true);
        if (demo_) {
            // The demo host (since 0.13.0) has the one assistant `demo`, and nothing of
            // the owner's: no Claude Code, Codex or Kimi, no restore after a reboot.
            backends_.push_back(std::make_unique<KimiBackend>(*this, KimiBackend::demoAgent()));
            std::error_code ec;
            std::filesystem::remove_all(demoDir(), ec); // the folders of sessions of an earlier run
        } else {
            // The assistants this daemon knows, in the order the app lists them.
            auto claude = std::make_unique<ClaudeBackend>(*this);
            claude_ = claude.get();
            backends_.push_back(std::move(claude));
            backends_.push_back(std::make_unique<CodexBackend>(*this));
            backends_.push_back(std::make_unique<KimiBackend>(*this));
            loadRestore(); // needs the assistants
        }
        setup_ = std::make_unique<Setup>([this](const json &event) { broadcast(event); },
                                         [this](const std::string &name, const std::string &kind, bool ok, const std::string &reason) {
                                             setupFinished(name, kind, ok, reason);
                                         });
        loadListen();
        startFolder_ = startFolder();
        refreshVersions();
        // What an earlier run left: old files and empty directories. Sessions
        // of other runs may not have come back yet, so no directory is judged by its session.
        cleanInbox(kInboxLife);
        clearOutbox(); // proposals live in memory only: no copy outlives the daemon
        nextSweep_ = Clock::now() + inboxSweepEvery();
        nextStaleSweep_ = Clock::now() + staleSweep().first;
    }

    // One step of the loop that reads what other programs wrote (a transcript,
    // an assistant's output): an exception in it is logged, never fatal, and
    // the loop goes on. Only the kind of failure is logged, no content.
    template <class F> void guarded(const std::string &what, F &&step)
    {
        try {
            step();
        } catch (const json::exception &e) {
            logLine(what + " failed: JSON error " + std::to_string(e.id));
        } catch (const std::exception &e) {
            logLine(what + " failed: " + oneLine(e.what(), 120));
        }
    }

    // guarded(), with the tests' hook under the step's label.
    template <class F> void step(const std::string &what, F &&body)
    {
        guarded(what, [&] {
            testThrow(what);
            body();
        });
    }

    // Tests only: PVAI_TEST_THROW=<request type, "job", "handshake" or a step's
    // label> makes that handler throw, as a fault in it would.
    static void testThrow(const std::string &where)
    {
        static const char *wanted = std::getenv("PVAI_TEST_THROW");
        if (wanted && where == wanted)
            throw std::runtime_error("PVAI_TEST_THROW");
    }

    int run()
    {
        for (;;) {
            std::vector<pollfd> fds;
            fds.push_back({listening(unixFd_), POLLIN, 0});
            fds.push_back({listening(tcpFd_), POLLIN, 0});
            fds.push_back({listening(direct_.fd), POLLIN, 0});
            fds.push_back({listening(appFd_), POLLIN, 0});
            fds.push_back({listening(direct_.loopback), POLLIN, 0});
            const std::size_t firstBackend = fds.size();
            for (const auto &backend : backends_)
                fds.push_back({backend->fd(), backend->events(), 0});
            const std::size_t firstJob = fds.size();
            for (const auto &job : jobs_)
                fds.push_back({job.ended ? -1 : job.fd, POLLIN, 0}); // an ended job's EOF is known
            const std::size_t firstSetup = fds.size();
            const std::vector<int> setupFds = setup_->fds();
            for (const int fd : setupFds)
                fds.push_back({fd, POLLIN, 0});
            const std::size_t firstHandshake = fds.size();
            for (const auto &h : handshakes_)
                fds.push_back({h.accept->fd(), h.accept->events(), 0});
            const std::size_t firstPeer = fds.size();
            for (const auto &peer : peers_) {
                // A download stays writable until pumpDownload() has closed it:
                // another flush may send its last bytes, and only that closes it.
                const bool pumping = peer->download && !peer->download->hash && !peer->conn->closing();
                fds.push_back({peer->conn->fd(), static_cast<short>(POLLIN | (peer->conn->wantsWrite() || pumping ? POLLOUT : 0)), 0});
            }
            const std::size_t firstMdns = fds.size();
            for (const int fd : mdns_.fds())
                fds.push_back({fd, POLLIN, 0});
            const std::size_t firstRefused = fds.size();
            for (const Refused &r : refused_)
                fds.push_back({r.fd, POLLIN, 0});
            if (::poll(fds.data(), fds.size(), nextTimeout()) < 0 && errno != EINTR)
                return 1;
            step("guest list", [&] { refreshGuests(); });
            const auto now = Clock::now();
            for (Session *session : sessions())
                guarded("session " + session->id() + " tick", [&] { session->tick(now); });
            for (std::size_t i = 0; i < backends_.size(); ++i)
                if (fds[firstBackend + i].fd >= 0 && fds[firstBackend + i].revents)
                    guarded(backends_[i]->name() + " service", [&] { backends_[i]->service(); });
            if (fds[0].revents & POLLIN)
                step("accept", [&] { accept(unixFd_, false); });
            if (fds[1].revents & POLLIN)
                step("accept", [&] { accept(tcpFd_, true, true); });
            if (direct_.fd >= 0 && fds[2].fd == direct_.fd && (fds[2].revents & POLLIN))
                step("direct accept", [&] { acceptDirect(direct_.fd); });
            if (direct_.loopback >= 0 && fds[4].fd == direct_.loopback && (fds[4].revents & POLLIN))
                step("direct accept", [&] { acceptDirect(direct_.loopback); });
            if (appFd_ >= 0 && fds[3].fd == appFd_ && (fds[3].revents & POLLIN))
                step("accept", [&] { accept(appFd_, true, false); });
            for (std::size_t i = firstMdns; i < firstRefused; ++i)
                if (fds[i].revents) {
                    step("mdns", [&] { mdns_.service(); });
                    break;
                }
            // Peers, jobs and handshakes may be added or dropped while
            // handling; walk snapshots.
            std::vector<Peer *> ready;
            for (std::size_t i = firstPeer; i < firstMdns; ++i)
                if (fds[i].revents)
                    ready.push_back(peers_[i - firstPeer].get());
            std::vector<pid_t> readable;
            for (std::size_t i = firstJob; i < firstSetup; ++i)
                if (fds[i].revents)
                    readable.push_back(jobs_[i - firstJob].pid);
            std::vector<int> setupReady;
            for (std::size_t i = firstSetup; i < firstHandshake; ++i)
                if (fds[i].revents)
                    setupReady.push_back(fds[i].fd);
            std::vector<Handshake *> shaking;
            for (std::size_t i = firstHandshake; i < firstPeer; ++i)
                if (fds[i].revents)
                    shaking.push_back(&handshakes_[i - firstHandshake]);
            // Before the handshakes: they add to the refused ones.
            std::vector<int> refusedReady;
            for (std::size_t i = firstRefused; i < fds.size(); ++i)
                if (fds[i].revents)
                    refusedReady.push_back(fds[i].fd);
            step("refused connections", [&] { drainRefused(refusedReady); });
            for (Handshake *h : shaking)
                shakeHands(*h);
            for (Peer *peer : ready)
                servicePeer(peer);
            serviceJobs(readable);
            for (const int fd : setupReady)
                guarded("setup service", [&] { setup_->service(fd); });
            guarded("setup tick", [&] { setup_->tick(Clock::now()); });
            for (const auto &backend : backends_)
                guarded(backend->name() + " tick", [&] { backend->tick(Clock::now()); });
            step("connection tick", [&] { directTick(); });
            step("force stop tick", [&] { forceStopTick(); });
            if (Clock::now() - exeChecked_ >= std::chrono::seconds(30))
                step("installed version check", [&] { checkInstalled(); });
            step("mdns tick", [&] { mdns_.tick(Clock::now()); });
            step("download hashing", [&] { hashTick(); });
            step("proposal expiry", [&] { expireProposals(); });
            step("kept prompt expiry", [&] { expireKept(); });
            step("session sweep", [&] { sweepSessions(); });
            step("inbox sweep", [&] { sweepInbox(); });
            step("stale file sweep", [&] { sweepStaleSessionFiles(); });
            step("share tick", [&] { shareTick(); });
            step("peer cleanup", [&] { reap(); });
            step("guest prompts save", [&] {
                if (prompts_->dirty() && !prompts_->save())
                    logLine("guest prompts: cannot write " + configDir() + "/guest-prompts.json");
            });
            if (sessionsDirty_) {
                sessionsDirty_ = false;
                step("restore sync", [&] { restoreSync(); });
                step("session list", [&] { broadcast(sessionsMessage()); });
            }
            step("restore tick", [&] { restoreTick(); });
            if (stopping_) {
                if (attempt_ && attempt_->confirmer > 0)
                    killConfirmer(attempt_->confirmer);
                // What was said goes out before the sockets close.
                const auto until = Clock::now() + std::chrono::seconds(2);
                for (bool pending = true; pending && Clock::now() < until;) {
                    pending = false;
                    for (auto &peer : peers_)
                        if (peer->conn->wantsWrite() && peer->conn->flush() && peer->conn->wantsWrite())
                            pending = true;
                    if (pending)
                        ::poll(nullptr, 0, 20);
                }
                mdns_.stop();
                logLine("stopped");
                return 0;
            }
        }
    }

    // ---- Host ----

    // `message` to every peer `wanted` selects: the serialised line once for
    // the owners' peers, a guest's own view for a guest.
    template <class Wanted>
    void deliver(const json &message, Wanted wanted)
    {
        std::string wire;
        // A `sessions` list that is the one this peer got last is not sent again.
        const bool list = str(message, "type") == "sessions";
        const auto send = [&](Peer &peer, const std::string &line) {
            if (list) {
                if (peer.sentSessions == line)
                    return;
                peer.sentSessions = line;
            }
            peer.conn->sendRaw(line);
        };
        for (auto &peer : peers_) {
            if (!wanted(*peer))
                continue;
            if (peer->guest) {
                if (const auto view = guestView(*peer, message))
                    send(*peer, Conn::line(*view));
                continue;
            }
            if (wire.empty())
                wire = Conn::line(message);
            send(*peer, wire);
        }
    }

    void broadcast(const json &message) override
    {
        deliver(message, [](const Peer &peer) { return peer.kind == Kind::App && !peer.detached(); });
    }

    void sessionsChanged() override { sessionsDirty_ = true; }
    void assistantsChanged() override { broadcast(assistantsMessage()); }

    void toSubscribers(const std::string &id, const json &message) override
    {
        deliver(message, [&](const Peer &peer) { return peer.subscriptions.count(id) > 0; });
    }

    Session *session(const std::string &id) override
    {
        const auto it = sessions_.find(id);
        return it == sessions_.end() || it->second->ended() ? nullptr : it->second.get();
    }

    std::vector<Session *> sessions() override
    {
        std::vector<Session *> out;
        for (auto &[id, session] : sessions_)
            if (!session->ended())
                out.push_back(session.get());
        return out;
    }

    void addSession(std::unique_ptr<Session> session) override
    {
        const std::string id = session->id();
        // A rename kept over a restart wins over what the assistant says.
        if (session->assistant() != "claude")
            if (const auto saved = savedLabels_.find(labelKey(*session)); saved != savedLabels_.end() && saved->is_string())
                session->applyLabel(saved->get<std::string>());
        sessions_[id] = std::move(session);
        sessionsDirty_ = true;
    }

    void runProcess(const std::vector<std::string> &argv, std::chrono::seconds timeout,
                    std::function<void(int status, const std::string &output)> done,
                    const std::vector<std::pair<std::string, std::string>> &env) override
    {
        if (startJob(argv, timeout, done, env) < 0)
            done(127, "cannot start");
    }

    // runProcess()'s child: its pid, or -1 (`done` is not called then).
    pid_t startJob(const std::vector<std::string> &argv, std::chrono::milliseconds timeout,
                   const std::function<void(int status, const std::string &output)> &done,
                   const std::vector<std::pair<std::string, std::string>> &env, bool endWithDaemon = false)
    {
        int out[2];
        if (argv.empty() || sys::pipe(out) != 0)
            return -1;
        ChildOptions options;
        options.argv = argv;
        options.search = true;
        options.ownGroup = true;
        options.endWithParent = endWithDaemon;
        options.env = env;
        options.in = Stdio::null();
        options.out = Stdio::descriptor(out[1]);
        options.err = Stdio::sameAsOut();
        const pid_t pid = spawnChild(options);
        sys::close(out[1]);
        if (pid < 0) {
            sys::close(out[0]);
            return -1;
        }
        setNonBlocking(out[0]);
        setCloseOnExec(out[0]);
        jobs_.push_back({pid, out[0], {}, Clock::now() + timeout, done});
        return pid;
    }

    // The dialog's process (confirm.h). The one place that starts it; it is
    // reaped like every job.
    pid_t startConfirmer(const std::string &program, const std::vector<std::string> &args, std::chrono::milliseconds timeout,
                         const std::function<void(int status, const std::string &output)> &done)
    {
        std::vector<std::string> argv = {program};
        argv.insert(argv.end(), args.begin(), args.end());
        return startJob(argv, timeout, done, {}, true);
    }

    // Its process group, and the process itself in case that is not set yet.
    static void killConfirmer(pid_t pid)
    {
        sys::kill(-pid, SIGKILL);
        sys::kill(pid, SIGKILL);
    }

    // `work` in a forked copy of the daemon: for what takes long and only touches
    // files (copying and hashing big files, removing directories), so the loop
    // does not stand still. The child runs `work`, writes its result to a pipe
    // and exits; the job machinery of runProcess() delivers `done(status, result)`.
    // The child shares no descriptor with the daemon's peers and dies with it.
    void forkJob(std::function<std::string()> work, std::chrono::seconds timeout,
                 std::function<void(int status, const std::string &output)> done, std::size_t cap = kMaxJobOutput)
    {
        int out[2];
        if (sys::pipe(out) != 0) {
            done(127, "cannot start");
            return;
        }
#ifdef _WIN32
        // No fork: a thread of the daemon (sys::startThread). It shares the
        // daemon's descriptors, but closes only its own write end; a timeout
        // abandons it (the result is dropped) instead of killing it.
        const int writeEnd = out[1];
        const pid_t pid = sys::startThread([work = std::move(work), writeEnd, cap]() {
            std::string result;
            int code = 0;
            try {
                result = work();
            } catch (...) {
                code = 1;
            }
            if (code == 0) {
                if (result.size() > cap)
                    result.resize(cap);
                writeAll(writeEnd, result);
            }
            sys::close(writeEnd);
            return code;
        });
        if (pid < 0) {
            sys::close(out[0]);
            sys::close(out[1]);
            done(127, "cannot start");
            return;
        }
        setNonBlocking(out[0]);
        jobs_.push_back({pid, out[0], {}, Clock::now() + timeout, std::move(done), cap});
#else
        std::fflush(nullptr);
        const pid_t pid = ::fork();
        if (pid < 0) {
            sys::close(out[0]);
            sys::close(out[1]);
            done(127, "cannot start");
            return;
        }
        if (pid == 0) {
            ::setpgid(0, 0);
#ifdef __linux__
            ::prctl(PR_SET_PDEATHSIG, SIGKILL);
#endif
            // Only the pipe stays open: a peer's socket held here would not see EOF when the daemon closes it.
            std::vector<int> open;
            if (DIR *dir = ::opendir("/dev/fd")) {
                while (const dirent *entry = ::readdir(dir))
                    if (entry->d_name[0] != '.')
                        open.push_back(std::atoi(entry->d_name));
                ::closedir(dir);
            }
            for (const int fd : open)
                if (fd > 2 && fd != out[1])
                    sys::close(fd);
            std::string result;
            try {
                result = work();
            } catch (...) {
                ::_exit(1);
            }
            if (result.size() > cap)
                result.resize(cap);
            writeAll(out[1], result);
            ::_exit(0);
        }
        ::setpgid(pid, pid);
        sys::close(out[1]);
        setNonBlocking(out[0]);
        setCloseOnExec(out[0]);
        jobs_.push_back({pid, out[0], {}, Clock::now() + timeout, std::move(done), cap});
#endif
    }

    void log(const std::string &text) override { logLine(text); }

    // A prompt entry a guest sent says who (PROTOCOL.md, "Sharing a session").
    void decorateEntries(Session &session, std::vector<json> &entries) override
    {
        const std::string conversation = conversationOf(session);
        if (conversation.empty())
            return;
        for (json &entry : entries)
            prompts_->annotate(conversation, entry);
    }

    // The history as an app sees it: `from` on guests' prompts, and the
    // daemon's own entries (who answered a dialog) where their time puts them.
    json historyView(Session &session, int limit) override
    {
        json entries = session.history(limit);
        const std::string conversation = conversationOf(session);
        if (!conversation.empty())
            for (json &entry : entries)
                prompts_->annotate(conversation, entry);
        const auto own = daemonEntries_.find(session.id());
        if (own == daemonEntries_.end() || own->second.empty()) {
            capHistoryResults(entries, kMaxHistoryResults);
            return entries;
        }
        std::vector<json> merged(entries.begin(), entries.end());
        for (const json &entry : own->second) {
            const std::string time = str(entry, "time");
            auto at = merged.end();
            while (at != merged.begin()) {
                const std::string before = str(*(at - 1), "time");
                // By the moment, not the text: an assistant's stamps need not look like ours.
                if (before.empty() || unixMillis(before) <= unixMillis(time))
                    break;
                --at;
            }
            merged.insert(at, entry);
        }
        const std::size_t keep = static_cast<std::size_t>(std::max(0, limit));
        if (merged.size() > keep)
            merged.erase(merged.begin(), merged.end() - static_cast<long>(keep));
        json out(merged);
        capHistoryResults(out, kMaxHistoryResults);
        return out;
    }

    void setAppSocket(const std::string &path) { appSocket_ = path; }

private:
    // accept() ran out of descriptors: the listener's readiness would end the
    // poll at once, again and again; it sleeps for a second instead.
    void pauseOnFdLimit(int listenFd)
    {
        if ((errno == EMFILE || errno == ENFILE) && listenFd >= 0) {
            if (fdPaused_.empty())
                logLine("accept: out of file descriptors, pausing the listeners for 1 s");
            fdPaused_[listenFd] = Clock::now() + std::chrono::seconds(1);
        }
    }

    // The fd to poll for a listener: -1 while it is paused.
    int listening(int fd)
    {
        const auto it = fdPaused_.find(fd);
        if (it == fdPaused_.end())
            return fd;
        if (Clock::now() >= it->second) {
            fdPaused_.erase(it);
            return fd;
        }
        return -1;
    }

    // `tcp`: an app (token in hello, no wrapper or hook messages); `inet`:
    // over TCP, not the app socket.
    void accept(int listenFd, bool tcp, bool inet = false)
    {
        const int fd = sys::accept(listenFd, nullptr, nullptr);
        if (fd < 0) {
            pauseOnFdLimit(listenFd);
            return;
        }
        // Local (unix socket) peers are the owner's own programs; the network and the app are capped.
        if (tcp && static_cast<std::size_t>(std::count_if(peers_.begin(), peers_.end(), [](const auto &p) { return p->tcp && !p->ssl; })) >= kMaxAppPeers) {
            sys::close(fd);
            return;
        }
        auto peer = std::make_unique<Peer>();
        peer->conn = std::make_unique<Conn>(fd);
        peer->serial = ++serial_;
        peer->tcp = tcp;
        if (!tcp)
            peer->conn->setMaxLine(kMaxLocalLine);
        peer->deadline = Clock::now() + preAuth(); // cleared by hello (or the wrapper's register)
        if (inet)
            keepAlive(fd);
        peers_.push_back(std::move(peer));
    }

    // An exception from a peer's request ends that connection, not the daemon.
    void servicePeer(Peer *peer)
    {
        bool failed = true;
        guarded("request of " + (peer->address.empty() ? std::string("a local peer") : peer->address), [&] {
            service(peer);
            failed = false;
        });
        if (failed)
            dead_.push_back(peer);
    }

    void service(Peer *peer)
    {
        bool open = peer->conn->fill();
        bool tooLong = false;
        bool any = false;
        json message;
        // One line at a time: an `upload` line ends line framing, and the
        // bytes after it (already buffered or still to come) are the file.
        while (!peer->conn->closing() && !peer->detached() && peer->conn->next(message, tooLong)) {
            any = true;
            // `ref` goes back in the answers: only a plain value does.
            if (message.is_object() && message.contains("ref") && message["ref"].is_structured())
                message["ref"] = nullptr;
            try {
                testThrow(str(message, "type"));
                handle(peer, message);
            } catch (const json::exception &e) {
                // A field of the wrong JSON type: this peer's problem only.
                logLine("bad message from " + (peer->address.empty() ? std::string("a local peer") : peer->address) + ": " + e.what());
                peer->conn->send({{"type", "error"}, {"code", "bad-message"}, {"text", "a field has the wrong type"}});
                peer->conn->closeAfterFlush();
                if (!peer->pairing.empty() && window_) {
                    directFailure(peer->address, "bad proof");
                    wrongProof();
                }
                break;
            }
        }
        if (any)
            peer->lastReceived = Clock::now();
        if (peer->upload) {
            serviceUpload(peer, open);
        } else if (peer->download) {
            // Whatever the peer sends after its request is dropped.
            peer->conn->takeBuffered();
            if (!open)
                dead_.push_back(peer);
            else if (!peer->conn->closing())
                pumpDownload(peer);
        } else if (!open || tooLong || peer->conn->overlong()) {
            dead_.push_back(peer);
        }
        if (peer->pairing.empty() && peer->kind != Kind::Unknown)
            peer->deadline.reset();
        if (!peer->conn->flush())
            dead_.push_back(peer);
        else if (peer->conn->closing() && !peer->conn->wantsWrite())
            dead_.push_back(peer);
    }

    // ---- Uploads (PROTOCOL.md, "Files") ----

    void uploadFail(Peer *peer, const std::string &reason, unsigned long long drain)
    {
        UploadState &up = *peer->upload;
        logLine("upload to " + (up.session.empty() ? std::string("?") : up.session) + " rejected: " + reason);
        up.file.reset(); // the .part goes
        rejectWith(peer, up.ref, reason, {{"session", up.session}});
        up.drain = std::min(drain, kMaxDrain);
        if (up.drain == 0)
            peer->conn->closeAfterFlush();
    }

    void uploadDone(Peer *peer)
    {
        UploadState &up = *peer->upload;
        const std::string reason = up.file->finish();
        if (up.file->removedFiles() > 0)
            logLine("inbox of " + up.session + ": made room, removed " + std::to_string(up.file->removedFiles()) + " file(s), "
                    + std::to_string(up.file->removedBytes()) + " bytes");
        if (!reason.empty())
            return uploadFail(peer, reason, 0);
        const json done = {{"type", "uploaded"}, {"ref", up.ref}, {"session", up.session}, {"path", up.file->path()},
                           {"name", up.file->name()}, {"size", up.size}};
        logLine("upload to " + up.session + ": " + std::to_string(up.size) + " bytes stored");
        peer->conn->send(done);
        peer->conn->closeAfterFlush();
        broadcast(done); // the upload connection itself is no app
        up.file.reset();
    }

    // Bytes of the file, or of what is dropped after a refusal.
    void uploadBytes(Peer *peer, const char *data, std::size_t size)
    {
        UploadState &up = *peer->upload;
        if (peer->conn->closing())
            return;
        if (!up.file) {
            up.drain -= std::min<unsigned long long>(up.drain, size);
            if (up.drain == 0)
                peer->conn->closeAfterFlush();
            return;
        }
        const unsigned long long take = std::min<unsigned long long>(size, up.size - up.file->received());
        if (take > 0 && !up.file->write(data, take))
            return uploadFail(peer, "write-failed", up.size - up.file->received());
        if (up.file->received() == up.size)
            uploadDone(peer);
    }

    // Reads what is there; `open` is false when the peer's end is closed.
    void serviceUpload(Peer *peer, bool open)
    {
        UploadState &up = *peer->upload;
        const std::string buffered = peer->conn->takeBuffered();
        if (!buffered.empty()) {
            peer->lastReceived = Clock::now();
            uploadBytes(peer, buffered.data(), buffered.size());
        }
        char chunk[65536];
        readPass(kUploadPerPass, [&]() -> long {
            if (!open || peer->conn->closing())
                return 0;
            const unsigned long long wanted = up.file ? up.size - up.file->received() : up.drain;
            const long n = peer->conn->readRaw(chunk, static_cast<std::size_t>(std::min<unsigned long long>(sizeof chunk, wanted)));
            if (n == Stream::kWouldBlock)
                return 0;
            if (n <= 0) {
                open = false;
                return 0;
            }
            peer->lastReceived = Clock::now();
            uploadBytes(peer, chunk, static_cast<std::size_t>(n));
            return n;
        });
        if (!open && !peer->conn->closing())
            uploadEnded(peer, "short"); // the connection ended before the last byte
    }

    // An upload that cannot go on: the answer is tried once, the connection goes.
    void uploadEnded(Peer *peer, const std::string &reason)
    {
        if (peer->upload->file)
            uploadFail(peer, reason, 0);
        peer->conn->flush();
        dead_.push_back(peer);
    }

    // ---- Downloads (PROTOCOL.md, "Files"): one file of a proposal ----

    // Moves the file to the socket as far as the socket takes it, never more
    // than one chunk ahead of it: nothing but a chunk is in memory.
    void pumpDownload(Peer *peer)
    {
        DownloadState &down = *peer->download;
        if (down.hash)
            return; // a fetch still hashing: hashTick() starts it
        constexpr std::size_t kChunk = 65536;
        for (;;) {
            while (down.remaining > 0 && peer->conn->pending() < kChunk) {
                char buffer[kChunk];
                const ssize_t n = sys::read(down.fd, buffer, static_cast<std::size_t>(std::min<unsigned long long>(sizeof buffer, down.remaining)));
                if (n < 0 && errno == EINTR)
                    continue;
                if (n <= 0) {
                    // The copy got shorter than said: the header is out, so only the end of the connection tells.
                    logLine("download: the file ended early");
                    dead_.push_back(peer);
                    return;
                }
                peer->conn->sendRaw(std::string(buffer, static_cast<std::size_t>(n)));
                down.remaining -= static_cast<unsigned long long>(n);
            }
            const std::size_t before = peer->conn->pending();
            if (!peer->conn->flush()) {
                dead_.push_back(peer);
                return;
            }
            if (peer->conn->pending() < before)
                down.progress = Clock::now();
            if (peer->conn->pending() > 0)
                return; // the socket is full: POLLOUT brings us back
            if (down.remaining == 0) {
                peer->conn->closeAfterFlush();
                return;
            }
        }
    }

    void onDownload(Peer *peer, const json &message)
    {
        peer->download = std::make_unique<DownloadState>();
        DownloadState &down = *peer->download;
        const json ref = member(message, "ref");
        const bool goodRequest = message.contains("proposal") && message["proposal"].is_string() && message.contains("file")
            && message["file"].is_string();
        const json proposalId = goodRequest ? message["proposal"] : json();
        const json fileId = goodRequest ? message["file"] : json();
        auto fail = [&](const char *reason) {
            logLine(std::string("download rejected: ") + reason);
            rejectWith(peer, ref, reason, {{"proposal", proposalId}, {"file", fileId}});
            peer->conn->closeAfterFlush();
        };
        if (tooManyTransfers(peer))
            return fail("busy");
        if (!goodRequest)
            return fail("bad-request");
        const auto proposal = std::find_if(proposals_.begin(), proposals_.end(),
                                           [&](const Proposal &p) { return p.id == proposalId.get<std::string>(); });
        if (proposal == proposals_.end())
            return fail("unknown-proposal");
        const auto file = std::find_if(proposal->files.begin(), proposal->files.end(),
                                       [&](const ProposalFile &f) { return f.id == fileId.get<std::string>(); });
        if (file == proposal->files.end())
            return fail("unknown-file");
        struct stat st;
        down.fd = sys::openRead(file->path, true);
        if (down.fd < 0 || ::fstat(down.fd, &st) != 0 || !S_ISREG(st.st_mode) || static_cast<unsigned long long>(st.st_size) != file->size)
            return fail("read-failed");
        down.remaining = file->size;
        down.progress = Clock::now();
        logLine("download of " + proposal->id + "/" + file->id + ": " + std::to_string(file->size) + " bytes");
        peer->conn->send({{"type", "download"}, {"ref", ref}, {"proposal", proposal->id}, {"file", file->id},
                          {"name", file->name}, {"size", file->size}, {"sha256", file->sha256}});
        // The first chunk goes in service(), when the socket is known to take it.
    }

    // The entries a path may be taken from for a fetch. A guest's own prompts are left out: a
    // guest must not make a file fetchable by naming it (entries marked with `from` are guests').
    json fetchHistory(const Peer *peer, Session &target)
    {
        if (!peer->guest)
            return target.history(1000000);
        json kept = json::array();
        for (const json &entry : historyView(target, 1000000))
            if (!(str(entry, "kind") == "prompt" && !str(entry, "from").empty()))
                kept.push_back(entry);
        return kept;
    }

    // A read-only copy of one file a session worked with (PROTOCOL.md, "Files"):
    // the whole file is read first, then header and bytes go out like a download.
    void onFetch(Peer *peer, const json &message)
    {
        peer->download = std::make_unique<DownloadState>();
        DownloadState &down = *peer->download;
        const json ref = member(message, "ref");
        const bool good = message.contains("session") && message["session"].is_string() && message.contains("path")
            && message["path"].is_string();
        const json sessionField = message.contains("session") ? message["session"] : json();
        const std::string path = good ? message["path"].get<std::string>() : "";
        std::string shown = good ? path : "?";
        auto fail = [&](const char *reason) {
            logLine("fetch of " + (sessionField.is_string() ? sessionField.get<std::string>() : std::string("?")) + " " + shown
                    + " rejected: " + reason);
            rejectWith(peer, ref, reason, {{"session", sessionField}});
            peer->conn->closeAfterFlush();
        };
        if (tooManyTransfers(peer))
            return fail("busy");
        Session *target = sessionField.is_string() ? session(sessionField.get<std::string>()) : nullptr;
        if (sessionField.is_string() && !target)
            return fail("unknown-session");
        if (!good || !isAbsolutePath(path) || path.find('\0') != std::string::npos)
            return fail("bad-request");
        char buf[PATH_MAX];
        if (!::realpath(path.c_str(), buf))
            return fail("not-found");
        const std::string real = buf;
        struct stat st;
        if (::stat(real.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
            return fail("not-a-file");
        if (protectedPath(real))
            return fail("not-allowed");
        const std::string home = realOr(homeDir());
        const std::string cwd = realOr(target->cwd());
        const bool inCwd = !target->cwd().empty() && cwd != home && underDir(real, cwd);
        const std::string inbox = inboxDir(target->id());
        bool allowed = inCwd || (!inbox.empty() && underDir(real, realOr(inbox)));
        if (!allowed)
            allowed = jsonHasPath(fetchHistory(peer, *target), path, real);
        if (!allowed)
            return fail("not-allowed");
        if (static_cast<unsigned long long>(st.st_size) > inboxLimits().file)
            return fail("too-large");
        // The file is opened now and hashed in slices by hashTick(); the header
        // follows with the digest, then the bytes stream from the same descriptor.
        down.fd = sys::openRead(real);
        if (down.fd < 0 || ::fstat(down.fd, &down.before) != 0 || !S_ISREG(down.before.st_mode)
            || static_cast<unsigned long long>(down.before.st_size) > inboxLimits().file)
            return fail("read-failed");
        down.toHash = static_cast<unsigned long long>(down.before.st_size);
        down.hash = std::make_unique<Sha256>();
        down.progress = Clock::now();
        down.nextWait = down.progress + fetchWaitEvery();
        down.header = {{"type", "fetch"}, {"ref", ref}, {"session", target->id()}, {"path", real},
                       {"name", fs::path(real).filename().string()}, {"size", down.toHash},
                       {"mtime", static_cast<long long>(down.before.st_mtime)}};
        logLine("fetch of " + target->id() + " " + real + ": " + std::to_string(down.toHash) + " bytes");
    }

    // One slice of every fetch that is still hashing. At the end the header goes
    // out and the file streams from the start; a file that changed meanwhile is read-failed.
    void hashTick()
    {
        for (auto &peer : peers_) {
            if (!peer->download || !peer->download->hash || peer->conn->closing())
                continue;
            // A download that throws loses its connection: it must not stay
            // "hashing", which keeps the loop from waiting.
            bool failed = true;
            guarded("download hashing", [&] {
                hashSlice(*peer);
                failed = false;
            });
            if (failed) {
                peer->conn->closeAfterFlush();
                dead_.push_back(peer.get());
            }
        }
    }

    void hashSlice(Peer &peer)
    {
        DownloadState &down = *peer.download;
        bool failed = false;
        char chunk[65536];
        if (hashDelay().count() > 0)
            std::this_thread::sleep_for(hashDelay());
        for (std::size_t slice = 0; down.toHash > 0 && slice < kHashSlice && !failed;) {
            const ssize_t n = sys::read(down.fd, chunk, static_cast<std::size_t>(std::min<unsigned long long>(sizeof chunk, down.toHash)));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                failed = true; // shorter than it was
                break;
            }
            down.hash->update(chunk, static_cast<std::size_t>(n));
            down.toHash -= static_cast<unsigned long long>(n);
            slice += static_cast<std::size_t>(n);
        }
        down.progress = Clock::now();
        if (!failed && down.toHash == 0) {
            struct stat after;
            failed = ::fstat(down.fd, &after) != 0 || after.st_size != down.before.st_size
                || after.st_mtime != down.before.st_mtime || ::lseek(down.fd, 0, SEEK_SET) != 0;
        }
        if (failed) {
            logLine("fetch of " + str(down.header, "session") + " " + str(down.header, "path") + " rejected: read-failed");
            rejectWith(&peer, down.header["ref"], "read-failed", {{"session", down.header["session"]}});
            peer.conn->closeAfterFlush();
            down.hash.reset();
        } else if (down.toHash == 0) {
            down.header["sha256"] = down.hash->finish();
            down.hash.reset();
            down.remaining = down.header["size"].get<unsigned long long>();
            peer.conn->send(down.header);
            pumpDownload(&peer);
        } else if (Clock::now() >= down.nextWait) {
            // No `ref`: an app takes a line with its request's `ref` and another type for a refusal.
            const unsigned long long size = down.header["size"].get<unsigned long long>();
            peer.conn->send({{"type", "wait"}, {"hashed", size - down.toHash}, {"size", size}});
            down.nextWait += fetchWaitEvery();
        }
        if (!peer.conn->flush() || (peer.conn->closing() && !peer.conn->wantsWrite()))
            dead_.push_back(&peer);
    }

    bool hashing() const
    {
        return std::any_of(peers_.begin(), peers_.end(), [](const auto &p) { return p->download && p->download->hash; });
    }

    // Whether this device (or the local side) already runs the most transfers it may.
    bool tooManyTransfers(const Peer *peer) const
    {
        const auto others = std::count_if(peers_.begin(), peers_.end(), [&](const auto &p) {
            return p.get() != peer && p->download && p->device == peer->device && p->address == peer->address;
        });
        return others >= kMaxTransfersPerDevice;
    }

    void onUpload(Peer *peer, const json &message)
    {
        peer->upload = std::make_unique<UploadState>();
        UploadState &up = *peer->upload;
        up.ref = member(message, "ref");
        up.session = str(message, "session");
        const std::string name = str(message, "name");
        std::string sha = str(message, "sha256");
        for (char &c : sha)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const bool sized = message.contains("size") && message["size"].is_number_integer() && message["size"].get<long long>() >= 0;
        if (sized)
            up.size = message["size"].get<unsigned long long>();
        if (!sized || !isLowerHex(sha, 64))
            return uploadFail(peer, "bad-request", 0);
        const unsigned long long drain = up.size;
        if (!session(up.session))
            return uploadFail(peer, "unknown-session", drain);
        if (up.size > inboxLimits().file)
            return uploadFail(peer, "too-large", drain);
        // A guest makes no room: nothing of the owner's inbox goes for it.
        up.file = std::make_unique<InboxUpload>(up.session, name, up.size, sha, inboxLimits().session,
                                                [this, id = up.session, guest = peer->guest](const std::string &file) {
                                                    return guest || awaited(id, file);
                                                });
        if (const std::string reason = up.file->open(); !reason.empty())
            return uploadFail(peer, reason, drain);
        if (up.size == 0)
            uploadDone(peer);
    }

    // Whether a prompt for the session that has not gone in yet names this file
    // of its inbox: in `files`, or in its text, where a prompt that was typed
    // once carries the paths (stored names start with a time).
    bool awaited(const std::string &id, const std::string &file)
    {
        std::string escaped; // as withFiles() quotes it
        for (const char c : file)
            escaped += c == '"' ? std::string("\\\"") : std::string(1, c);
        auto names = [&](const Prompt &prompt) {
            return prompt.text.find(file) != std::string::npos || prompt.text.find(escaped) != std::string::npos
                || std::any_of(prompt.files.begin(), prompt.files.end(),
                               [&](const std::string &path) { return path.find(file) != std::string::npos; });
        };
        if (Session *target = session(id))
            for (const Prompt &prompt : target->pending())
                if (names(prompt))
                    return true;
        return std::any_of(kept_.begin(), kept_.end(), [&](const KeptPrompt &k) { return k.session == id && names(k.prompt); });
    }

    // The hourly pass (and one at the start): old files and empty directories
    // (a directory of a session that is gone goes when its files are old).
    void sweepInbox()
    {
        if (Clock::now() < nextSweep_)
            return;
        nextSweep_ = Clock::now() + inboxSweepEvery();
        if (sweeping_)
            return; // the last pass is still running
        std::set<std::string> open = copying_;
        for (const auto &p : proposals_)
            open.insert(p.id);
        // In a helper process: the pass walks and removes directories. It leaves
        // directories of the last minute alone, which a proposal may have started since.
        sweeping_ = true;
        forkJob(
            [open] {
                cleanInbox(kInboxLife, std::chrono::seconds(2));
                cleanOutbox(open, std::chrono::seconds(60));
                return std::string();
            },
            std::chrono::minutes(10), [this](int, const std::string &) { sweeping_ = false; });
    }

    void sweepStaleSessionFiles()
    {
        if (Clock::now() < nextStaleSweep_)
            return;
        nextStaleSweep_ = Clock::now() + staleSweep().every;
        // The same low rate for the log: a daemon that runs for months rotates it too.
        rotateOwnLog(runtimeDir() + "/daemon.log");
        std::set<std::string> registered;
        for (const auto &entry : sessions_)
            registered.insert(entry.first);
        const std::vector<std::string> removed = removeStaleSessionFiles(runtimeDir(), registered, staleSweep().age);
        if (removed.empty())
            return;
        std::string ids;
        for (const auto &id : removed)
            ids += " " + id;
        logLine("removed the files of " + std::to_string(removed.size()) + " dead session(s):" + ids);
    }

    // A directory that goes: renamed away at once (it is no inbox or proposal
    // any more), removed by a helper process, one at a time.
    void discardDir(const std::string &dir)
    {
        if (dir.empty())
            return;
        const std::string trash = fs::path(dir).parent_path().generic_string() + "/.trash-" + randomHex(4);
        std::error_code ec;
        fs::rename(dir, trash, ec);
#ifdef _WIN32
        // Windows refuses to move a directory while a file in it is open (a
        // download streaming on). Deleting works: the file is opened with
        // FILE_SHARE_DELETE (sys::openRead) and leaves the directory at once.
        if (std::error_code missing; ec && fs::exists(dir, missing)) {
            fs::remove_all(dir, ec);
            return;
        }
#endif
        if (ec)
            return; // not there
        doomed_.push_back(trash);
        startJanitor();
    }

    void startJanitor()
    {
        if (janitor_ || doomed_.empty())
            return;
        janitor_ = true;
        std::vector<std::string> batch;
        batch.swap(doomed_);
        forkJob(
            [batch] {
                std::error_code ec;
                for (const auto &path : batch)
                    fs::remove_all(path, ec);
                return std::string();
            },
            std::chrono::minutes(10),
            [this](int, const std::string &) {
                janitor_ = false;
                startJanitor();
            });
    }

    void reap()
    {
        for (auto &peer : peers_)
            if (peer->conn->wantsWrite() && !peer->conn->flush())
                dead_.push_back(peer.get());
        if (dead_.empty())
            return;
        // A peer may have been marked twice: it is handled once.
        std::sort(dead_.begin(), dead_.end());
        dead_.erase(std::unique(dead_.begin(), dead_.end()), dead_.end());
        // One guard each: a peer whose end throws is removed all the same.
        for (Peer *peer : dead_)
            guarded("end of a connection", [&] {
                // A device that left in the middle of a comparison request.
                if (attempt_ && attempt_->app == peer->serial)
                    refuseAttempt("cancelled");
                // A `pvai pair` that gave up closes its window.
                if (window_ && window_->waiter && window_->waiter == peer->serial) {
                    closeWindow();
                    logLine("pairing window closed");
                }
                // The session holds the wrapper's connection: it goes first.
                if (peer->kind == Kind::Wrapper) {
                    if (const auto found = sessions_.find(peer->sessionId); found != sessions_.end()) {
                        const std::optional<StartRequest> again = found->second->replacement();
                        const std::string gone = found->first;
                        sessionGone(*found->second);
                        if (!again) { // a replacement takes the session's id and its files
                            restoreSessionEnded(*found->second);
                            releaseSession(gone);
                        }
                        sessions_.erase(found);
                        sessionsDirty_ = true;
                        if (again && claude_) { // a restart that replaces the wrapper
                            if (!again->resume.empty()) // no `start` of its conversation meanwhile
                                resuming_[again->id] = {again->resume, Clock::now()};
                            claude_->start(*again, [this, id = again->id](const std::string &, const std::string &reason) {
                                if (!reason.empty())
                                    resuming_.erase(id);
                                logLine(id + (reason.empty() ? ": a new pvai run takes over" : ": no new pvai run: " + reason));
                            });
                        }
                    }
                }
                if (peer->kind == Kind::Process)
                    if (Backend *owner = backend(peer->assistant))
                        owner->processEnded(peer->serial);
            });
        std::erase_if(peers_, [&](const auto &p) { return std::find(dead_.begin(), dead_.end(), p.get()) != dead_.end(); });
        dead_.clear();
    }

    // What a session that ends for good leaves behind: its inbox, its
    // daemon entries and the shares bound to it.
    void releaseSession(const std::string &id)
    {
        discardDir(inboxDir(id));
        daemonEntries_.erase(id);
        sessionEndedForShares(id);
        shareOwned_.erase(id);
        guestSessions_.erase(id);
        resuming_.erase(id); // its conversation is free again
        restoredNext_.erase(id);
        if (const auto dir = demoDirs_.find(id); dir != demoDirs_.end()) {
            std::error_code ec;
            fs::remove_all(dir->second, ec);
            demoDirs_.erase(dir);
            prompts_->forget(id); // a demo conversation is its session's id, nothing to keep for
        }
    }

    void sweepSessions()
    {
        if (std::erase_if(sessions_, [this](const auto &entry) {
                if (!entry.second->ended())
                    return false;
                sessionGone(*entry.second);
                restoreSessionEnded(*entry.second);
                releaseSession(entry.first);
                return true;
            }))
            sessionsDirty_ = true;
    }

    // A session is over: the prompts it did not take are lost, and every
    // app hears which (with their whole text). Those of a Claude session
    // whose conversation is known are kept for 24 h (`kept: true`) for a
    // session that goes on with it; what the caps push out goes with a
    // second, plain `dropped`.
    void sessionGone(Session &session)
    {
        const std::vector<Prompt> prompts = session.unsent();
        if (prompts.empty())
            return;
        const std::string conversation = session.conversationId();
        std::vector<unsigned long long> mine;
        const auto now = Clock::now();
        if (!conversation.empty())
            for (const auto &p : prompts) {
                // The files went with the session's inbox: only its text is kept, and nothing when there is none.
                if (p.text.empty()) {
                    mine.push_back(0);
                    continue;
                }
                Prompt text = p;
                text.files.clear();
                kept_.push_back({conversation, session.cwd(), session.id(), std::move(text), now + kKeptLife, ++keptSeq_});
                mine.push_back(keptSeq_);
            }
        // What the caps push out, oldest first; of a prompt of this very
        // session, the first message already says it is not kept.
        json later = json::array();
        auto evict = [&](std::deque<KeptPrompt>::iterator it) {
            if (std::find(mine.begin(), mine.end(), it->seq) == mine.end())
                later.push_back({{"session", it->session}, {"ref", it->prompt.ref}, {"text", it->prompt.text}});
            forgetReleased(it->prompt.released); // gone for good: the owner may release it again
            return kept_.erase(it);
        };
        if (!conversation.empty()) {
            auto count = std::count_if(kept_.begin(), kept_.end(), [&](const auto &k) { return k.conversation == conversation; });
            for (auto it = kept_.begin(); count > static_cast<long>(kMaxKeptPerConversation) && it != kept_.end();) {
                if (it->conversation == conversation) {
                    it = evict(it);
                    --count;
                } else {
                    ++it;
                }
            }
        }
        while (kept_.size() > kMaxKept)
            evict(kept_.begin());
        json dropped = json::array();
        std::size_t keptCount = 0;
        for (std::size_t i = 0; i < prompts.size(); ++i) {
            json entry = {{"session", session.id()}, {"ref", prompts[i].ref}, {"text", prompts[i].text}};
            if (i < mine.size() && std::any_of(kept_.begin(), kept_.end(), [&](const auto &k) { return k.seq == mine[i]; })) {
                entry["kept"] = true;
                ++keptCount;
            } else {
                forgetReleased(prompts[i].released); // never delivered: the owner may release it again
            }
            dropped.push_back(entry);
        }
        logLine(session.id() + ": ended with " + std::to_string(dropped.size()) + " prompt(s) not taken, " + std::to_string(keptCount)
                + " kept");
        broadcast({{"type", "dropped"}, {"prompts", dropped}});
        if (!later.empty())
            broadcast({{"type", "dropped"}, {"prompts", later}});
    }

    std::vector<Prompt> takeKept(const std::string &conversation, const std::string &cwd) override
    {
        std::vector<Prompt> out;
        for (auto it = kept_.begin(); it != kept_.end();) {
            if (it->conversation == conversation && it->cwd == cwd) {
                out.push_back(it->prompt);
                it = kept_.erase(it);
            } else {
                ++it;
            }
        }
        return out;
    }

    // Kept prompts that go for good: a plain `dropped`. `all` for the daemon
    // stopping, else the expired ones, or those of one forgotten conversation.
    void dropKept(const std::function<bool(const KeptPrompt &)> &which)
    {
        json dropped = json::array();
        for (auto it = kept_.begin(); it != kept_.end();) {
            if (which(*it)) {
                dropped.push_back({{"session", it->session}, {"ref", it->prompt.ref}, {"text", it->prompt.text}});
                forgetReleased(it->prompt.released);
                it = kept_.erase(it);
            } else {
                ++it;
            }
        }
        if (!dropped.empty()) {
            logLine(std::to_string(dropped.size()) + " kept prompt(s) dropped for good");
            broadcast({{"type", "dropped"}, {"prompts", dropped}});
        }
    }

    void expireKept()
    {
        const auto now = Clock::now();
        if (!kept_.empty() && kept_.front().expires <= now)
            dropKept([&](const KeptPrompt &k) { return k.expires <= now; });
    }

    void serviceJobs(const std::vector<pid_t> &readable)
    {
        const auto now = Clock::now();
        std::vector<std::pair<std::function<void(int, const std::string &)>, std::pair<int, std::string>>> finished;
        for (auto &job : jobs_) {
            if (!job.ended) {
                bool eof = false;
                if (std::find(readable.begin(), readable.end(), job.pid) != readable.end())
                    eof = readAvailable(job.fd, job.output, job.cap);
                if (eof) {
                    job.ended = true;
                    job.deadline = now + kJobKillAfter;
                } else if (now >= job.deadline) {
                    sys::kill(-job.pid, SIGKILL);
                    job.ended = job.timedOut = job.killed = true;
                    job.deadline = now + kJobKillAfter;
                } else {
                    continue;
                }
            }
            int status = 0;
            const pid_t got = sys::waitpid(job.pid, &status, WNOHANG);
            if (got == 0) {
                if (now >= job.deadline && !job.killed) {
                    sys::kill(-job.pid, SIGKILL);
                    job.killed = true;
                }
                continue; // looked at again in 20 ms
            }
            status = job.timedOut || got < 0 || !WIFEXITED(status) ? -1 : WEXITSTATUS(status);
            sys::close(job.fd);
            job.fd = -1;
            finished.push_back({std::move(job.done), {status, std::move(job.output)}});
        }
        std::erase_if(jobs_, [](const Job &job) { return job.fd < 0; });
        // Last: a callback may start the next job.
        for (auto &[done, result] : finished)
            guarded("job callback", [&] {
                testThrow("job");
                done(result.first, result.second);
            });
    }

    ClaudeSession *claudeSession(const std::string &id) { return dynamic_cast<ClaudeSession *>(session(id)); }

    Backend *backend(const std::string &name)
    {
        for (auto &backend : backends_)
            if (backend->name() == name)
                return backend.get();
        return nullptr;
    }

    void refreshVersions()
    {
        versionsRead_ = Clock::now();
        for (auto &backend : backends_)
            if (backend->installedHere()) {
                // A version that comes after a `welcome` went out is sent when it is news.
                backend->refreshVersion([this, probed = backend.get(), version = backend->installed(), here = backend->installedHere()] {
                    if (probed->installed() != version || probed->installedHere() != here)
                        broadcast(assistantsMessage());
                });
                backend->refreshLogin([this](bool changed) {
                    if (changed)
                        broadcast(assistantsMessage());
                });
            }
    }

    // ---- Install and login from the app (setup.h) ----

    void onInstall(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        Backend *chosen = backend(message.value("assistant", ""));
        std::string reason = !chosen ? "unknown-assistant" : chosen->installedHere() ? "already-installed" : "";
        if (reason.empty())
            reason = setup_->install(chosen->name(), ref);
        if (!reason.empty())
            rejectWith(peer, ref, reason);
        else
            logLine("install of " + chosen->name() + " started");
    }

    void onLogin(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        const std::string type = message.value("type", "");
        Backend *chosen = backend(message.value("assistant", ""));
        std::string reason = !chosen ? "unknown-assistant" : "";
        if (reason.empty() && type == "login")
            reason = !chosen->installedHere() ? "not-installed"
                     : chosen->ownAuth()      ? (setup_->busy(chosen->name()) ? "busy" : chosen->login(ref, message.value("method", "")))
                                              : setup_->login(chosen->name(), chosen->program(), ref, message.value("method", ""));
        else if (reason.empty() && type == "login-code")
            reason = setup_->loginCode(chosen->name(), message.value("code", ""));
        else if (reason.empty())
            reason = chosen->ownAuth() ? chosen->loginCancel() : setup_->loginCancel(chosen->name());
        if (!reason.empty())
            rejectWith(peer, ref, reason);
        else if (type == "login")
            logLine("login of " + chosen->name() + (message.value("method", "") == "token" ? " (token)" : "") + " started");
    }

    // `set-token`: the token goes to its file and nowhere else. Claude Code
    // is not started to check it (on macOS that alone can prompt for the
    // Keychain); the only check is local. No log line, reply or event holds it.
    void onSetToken(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        Backend *chosen = backend(message.value("assistant", ""));
        const json &value = message.contains("token") ? message["token"] : json();
        std::string reason = !chosen ? "unknown-assistant" : chosen->name() != "claude" ? "not-supported" : "";
        if (reason.empty() && setup_->busy(chosen->name()))
            reason = "busy";
        if (reason.empty() && (!value.is_string() || !claudeTokenProblem(value.get<std::string>()).empty()))
            reason = "bad-token";
        if (reason.empty() && !storeClaudeToken(value.get<std::string>()))
            reason = "cannot-store-token";
        if (!reason.empty()) {
            rejectWith(peer, ref, reason);
            return;
        }
        logLine("token of " + chosen->name() + " stored");
        rearmLogin(chosen->name());
        peer->conn->send({{"type", "token-set"}, {"ref", ref}, {"assistant", chosen->name()}});
        // On standby nothing runs; with the account login missing the token
        // becomes the fallback and the login is read with it.
        claude_->tokenStored([this] { broadcast(assistantsMessage()); });
    }

    void onLogout(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        Backend *chosen = backend(message.value("assistant", ""));
        std::string reason = !chosen ? "unknown-assistant" : !chosen->installedHere() ? "not-installed" : "";
        if (reason.empty() && chosen->name() == "kimi")
            reason = "not-supported";
        else if (reason.empty() && !setup_->busy(chosen->name()) && !chosen->authBusy() && chosen->loggedIn() == json(false)
                 && !(chosen->name() == "claude" && !readClaudeToken().empty()))
            reason = "not-logged-in";
        // A Claude logout drops the stored token, the marker and the decision
        // too, whatever the logout command says.
        if (reason.empty() && chosen->name() == "claude" && !setup_->busy("claude"))
            claude_->dropToken();
        if (reason.empty())
            reason = chosen->ownAuth() ? (setup_->busy(chosen->name()) ? "busy" : chosen->logout(ref))
                                       : setup_->logout(chosen->name(), chosen->program(), ref);
        if (!reason.empty())
            rejectWith(peer, ref, reason);
        else
            logLine("logout of " + chosen->name() + " started");
    }

    // An install, login or logout ended: the program, its version and its login
    // are read again, and every app hears the new state.
    void setupFinished(const std::string &name, const std::string &kind, bool ok, const std::string &reason)
    {
        const bool install = kind == "install";
        const std::string why = oneLine(reason, 300);
        logLine(kind + " of " + name
                + (ok                                        ? " done"
                   : kind == "login" && reason == "cancelled" ? " cancelled"
                   : why.empty()                             ? " failed"
                                                             : " failed: " + why));
        Backend *chosen = backend(name);
        if (!chosen)
            return;
        if (install)
            chosen->findProgram();
        if (kind == "login" && ok)
            if (auto *kimi = dynamic_cast<KimiBackend *>(chosen))
                kimi->setLoggedIn(true);
        // A login went through: the next login problem is news again.
        if (kind == "login" && ok)
            rearmLogin(name);
        broadcast(assistantsMessage());
        chosen->refreshVersion([this] { broadcast(assistantsMessage()); });
        chosen->refreshLogin([this](bool changed) {
            if (changed)
                broadcast(assistantsMessage());
        });
    }

    void rearmLogin(const std::string &assistant)
    {
        for (Session *s : sessions())
            if (s->assistant() == assistant) {
                s->rearmLogin();
                s->loginDone();
            }
    }

    json assistantsMessage() const
    {
        json message = welcomeMessage();
        return {{"type", "assistants"}, {"assistants", message["assistants"]}, {"installed", message["installed"]}};
    }

    json welcomeMessage() const
    {
        json assistants = json::array(), installed = json::object();
        for (const auto &backend : backends_) {
            assistants.push_back(backend->describe());
            if (!backend->installed().empty())
                installed[backend->name()] = backend->installed();
        }
        return {{"type", "welcome"}, {"host", hostName()}, {"user", userName()}, {"version", kVersion}, {"protocol", kProtocol},
                {"assistants", assistants}, {"installed", installed}, {"conversations", true},
                {"peers", true}, {"forget", true}, {"model", true}, {"effort", true}, {"usageReset", true}, {"logout", true}, {"rename", true}, {"tokenLogin", true}, {"restore", true}, {"unqueue", true},
                {"upload", {{"maxFile", inboxLimits().file}, {"maxSession", inboxLimits().session},
                            {"maxProposal", proposalLimits().proposal}, {"maxOutbox", proposalLimits().outbox}}},
                {"proposalFiles", true}, {"fetch", {{"maxFile", inboxLimits().file}}}, {"skill", skill_}};
    }

    // welcomeMessage() on the demo host: the daemon says so, and has no skill of the owner's to offer.
    json welcomeBase() const
    {
        json welcome = welcomeMessage();
        if (demo_) {
            welcome["demo"] = true;
            if (welcome["skill"].is_null())
                welcome.erase("skill");
        }
        return welcome;
    }

    // What this peer is told as `welcome`: an owner's feature flag for sharing,
    // or a guest's rights (and none of the owner's accounts or other features).
    json welcomeFor(const Peer &peer)
    {
        json welcome = welcomeBase();
        // Over the authenticated direct connection both of this daemon's
        // fingerprints, so an app pinned on one can move to the other.
        if (peer.ssl && tls_) {
            welcome["fp"] = tls_->fingerprint();
            if (!tls_->fingerprint2().empty())
                welcome["fp2"] = tls_->fingerprint2();
        }
        if (!peer.guest) {
            welcome["share"] = true;
            welcome["report"] = true;
            if (!installedVersion_.empty())
                welcome["installedVersion"] = installedVersion_;
            if (!startFolder_.empty())
                welcome["home"] = startFolder_;
            if (!demo_ && !installedBy_.empty())
                welcome["installedBy"] = installedBy_;
            return welcome;
        }
        for (json &assistant : welcome["assistants"])
            assistant["account"] = nullptr;
        for (const char *key : {"conversations", "peers", "forget", "model", "effort", "usageReset", "logout", "rename", "tokenLogin", "proposalFiles", "restore"})
            welcome[key] = false;
        welcome.erase("skill"); // the owner's home paths
        welcome.erase("user");      // the owner's login name
        welcome.erase("installed"); // the owner's installed assistant versions
        if (demo_) { // a demo guest has no files to send or fetch
            welcome.erase("upload");
            welcome.erase("fetch");
        }
        if (const Device *device = guestDevice(peer)) {
            const Guest &g = *device->guest;
            welcome["guest"] = {{"session", g.session}, {"assistant", g.assistant}, {"rights", guestRights(g.dialogs, demo_)},
                                {"dialogs", g.dialogs}, {"expires", g.expires > 0 ? json(g.expires) : json()}, {"state", g.state}};
        }
        return welcome;
    }

    void handle(Peer *peer, const json &message)
    {
        // In a pairing window every line that is no well-formed `pair` is a
        // bad proof, also one without a type.
        if (!peer->pairing.empty()) {
            onPair(peer, message);
            return;
        }
        const std::string type = message.is_object() ? message.value("type", "") : "";
        if (type.empty()) {
            peer->conn->send({{"type", "error"}, {"code", "bad-message"}, {"text", "not a JSON object with a type"}});
            // A peer that only sends garbage costs an answer per line: it is cut off.
            if (++peer->badMessages >= kMaxBadMessages) {
                logLine((peer->address.empty() ? std::string("a local peer") : peer->address) + ": dropped, " + std::to_string(peer->badMessages)
                        + " bad messages in a row");
                peer->conn->closeAfterFlush();
            }
            return;
        }
        peer->badMessages = 0;
        if (peer->kind == Kind::Unknown) {
            if (!peer->tcp && type == "endpoint") {
                // Where apps can reach this daemon; null: not at all.
                json answer = {{"type", "endpoint"},
                               {"socket", appSocket_.empty() ? json(nullptr) : json(appSocket_)},
                               {"port", tcpFd_ >= 0 ? json(port_) : json(nullptr)}};
                if (journal_) // where `pvai log` finds the log
                    answer["journal"] = {{"unit", journal_->unit}, {"user", journal_->user}};
                peer->conn->send(answer);
                peer->conn->closeAfterFlush();
                return;
            }
            if (!peer->tcp && (type == "pair-accept" || type == "pair-deny")) {
                onTerminalAnswer(peer, type == "pair-accept", stringAt(message, "code"));
                return;
            }
            if (!peer->tcp && (type == "pair-open" || type == "revoke" || type == "listen")) {
                if (type == "pair-open")
                    onPairOpen(peer, message);
                else if (type == "revoke")
                    onRevoke(peer, message);
                else {
                    loadListen();
                    // A default port that is taken is no error: direct access is just off.
                    const bool busy = defaultBusy_ && direct_.fd < 0;
                    const std::string spec = busy ? std::string() : listenSpec_;
                    json answer = {{"type", "listening"}, {"spec", spec}, {"ok", direct_.fd >= 0 || spec.empty()},
                                   {"error", spec.empty() || direct_.fd >= 0 ? "" : listenError_},
                                   {"fingerprint", tls_ ? tls_->fingerprint() : ""}, {"fingerprint2", tls_ ? tls_->fingerprint2() : ""}, {"announce", announce_}};
                    if (listenDefault_)
                        answer["default"] = true;
                    if (busy)
                        answer["defaultBusy"] = listenSpec_;
                    if (direct_.loopback >= 0)
                        answer["loopback"] = true;
                    peer->conn->send(answer);
                    peer->conn->closeAfterFlush();
                }
                return;
            }
            if (!peer->tcp && (type == "share" || type == "shares" || type == "share-revoke" || type == "share-confirm" || type == "share-move")) {
                onShareRequest(peer, type, message);
                return;
            }
            if (!peer->tcp && (type == "restore-here" || type == "restore-take")) {
                if (type == "restore-here")
                    onRestoreHere(peer, message);
                else
                    onRestoreTake(peer, message);
                return;
            }
            if (!peer->tcp && type == "starting") {
                // A launched `pvai run` before its program: whether it was stopped or given up on.
                const bool gone = abandoned_.erase(str(message, "id")) > 0;
                peer->conn->send({{"type", gone ? "terminate" : "go"}});
                peer->conn->closeAfterFlush();
                return;
            }
            if (!peer->tcp && type == "register") {
                registerWrapper(peer, message);
                return;
            }
            if (!peer->tcp && type == "attach") {
                if (Backend *owner = backend(message.value("assistant", ""))) {
                    peer->kind = Kind::Process;
                    peer->assistant = owner->name();
                    owner->processStarted(peer->serial, message);
                    restoreTuiAttached(message);
                } else {
                    peer->conn->closeAfterFlush();
                }
                return;
            }
            if (!peer->tcp && (type == "hook" || type == "status")) {
                const char *key = type == "hook" ? "event" : "status";
                if (auto *session = claudeSession(message.value("id", "")); session && message.contains(key) && message[key].is_object()) {
                    if (type == "hook")
                        session->onHook(message[key], message.value("claudePid", 0LL));
                    else
                        session->onStatus(message[key], message.value("claudePid", 0LL));
                }
                peer->conn->closeAfterFlush();
                return;
            }
            if (type == "hello") {
                // Over direct access the client certificate is the login.
                if (peer->tcp && peer->device.empty() && !sameSecret(message.value("token", ""), token_)) {
                    peer->conn->send({{"type", "error"}, {"code", "auth"}, {"text", "bad token"}});
                    peer->conn->closeAfterFlush();
                    return;
                }
                // No integer: an app from before the version, which is 1.
                const json protocol = message.value("protocol", json());
                peer->protocol = protocol.is_number_integer() ? static_cast<int>(std::clamp(protocol.get<double>(), 0.0, 1e9)) : 1;
                if (peer->protocol < kProtocolMin) {
                    peer->conn->send({{"type", "error"}, {"code", "protocol"},
                                      {"text", std::string("This app is too old for pvai ") + kVersion + " on this host and must be updated."},
                                      {"protocol", kProtocol}, {"min", kProtocolMin}});
                    peer->conn->closeAfterFlush();
                    return;
                }
                peer->kind = Kind::App;
                peer->client = message.value("client", "");
                peer->sentSessions.clear(); // what follows is sent past the comparison
                checkInstalled(); // the answer of a changed file comes with a later welcome
                peer->conn->send(welcomeFor(*peer));
                if (peer->guest) {
                    const Device *device = guestDevice(*peer);
                    const auto sessionsView = guestView(*peer, sessionsMessage());
                    peer->conn->send(sessionsView ? *sessionsView : json({{"type", "sessions"}, {"sessions", json::array()}}));
                    peer->conn->send({{"type", "proposals"}, {"proposals", json::array()}});
                    if (device && expiredShare(*device->guest)) {
                        peer->conn->send({{"type", "share-state"}, {"state", "expired"}, {"session", device->guest->session}});
                        peer->conn->closeAfterFlush();
                    } else if (device && device->guest->state != "active") {
                        peer->conn->send({{"type", "share-state"}, {"state", device->guest->state}, {"session", device->guest->session}});
                    }
                    return;
                }
                peer->conn->send(sessionsMessage());
                peer->conn->send(proposalsMessage());
                sendRestorable(peer);
                if (Clock::now() - versionsRead_ > kVersionAge)
                    refreshVersions();
                return;
            }
            if (peer->tcp && !peer->device.empty() && (type == "pair" || type == "pair-request")) {
                // A device that is paired (a guest too) pairs no second time.
                rejectUnnumbered(peer, "already-paired");
                peer->conn->closeAfterFlush();
                return;
            }
            peer->conn->send({{"type", "error"}, {"code", "auth"}, {"text", "hello first"}});
            peer->conn->closeAfterFlush();
            return;
        }
        if (peer->kind == Kind::Process)
            return; // it only has to stay connected
        if (peer->kind == Kind::Wrapper) {
            ClaudeSession *session = claudeSession(peer->sessionId);
            if (!session)
                return;
            if (type == "input")
                session->onInput(message.value("escape", false), message.value("key", ""));
            else if (type == "draft")
                session->onDraft(message.value("dirty", false));
            else if (type == "dialog")
                session->onDialog(message.value("kind", ""));
            else if (type == "claude-pid")
                session->onClaudePid(message.value("pid", 0LL));
            else if (type == "exited")
                session->onExited(message.value("status", 0), str(message, "screen"), message.value("signal", 0));
            else if (type == "screen")
                session->onScreen(str(message, "dialog"),
                                  message.value("prompt", false),
                                  str(message, "mode"), message.value("login", false),
                                  message.contains("working") && message["working"].is_boolean() ? std::optional<bool>(message["working"].get<bool>())
                                                                                              : std::nullopt);
            else if (type == "typed")
                session->onTyped(message.value("ok", false), str(message, "screen"), str(message, "how"), str(message, "reason"), str(message, "box"), str(message, "expected"), message.value("wakes", 0));
            else if (type == "submitted")
                session->onSubmitted(message.value("ok", false), str(message, "why"), str(message, "screen"));
            else if (type == "snapshot")
                session->onSnapshot(str(message, "screen"));
            return;
        }
        if (peer->guest && !guestAllows(peer, type, message))
            return;
        if (type == "ping")
            peer->conn->send({{"type", "pong"}});
        else if (type == "share" || type == "shares" || type == "share-revoke" || type == "share-confirm" || type == "share-move")
            onShareRequest(peer, type, message);
        else if (type == "subscribe")
            onSubscribe(peer, message);
        else if (type == "testUndelivered")
            onTestUndelivered(peer, message);
        else if (type == "testSkewStart")
            onTestSkewStart(peer, message);
        else if (type == "stop" && message.contains("force") && message["force"] == true)
            onForceStop(peer, message);
        else if (type == "start")
            onStart(peer, message);
        else if (type == "restore")
            onRestore(peer, message);
        else if (type == "restoreDismiss")
            onRestoreDismiss(peer, message);
        else if (type == "conversations")
            onConversations(peer, message);
        else if (type == "forget")
            onForget(peer, message);
        else if (type == "install")
            onInstall(peer, message);
        else if (const SessionCommand *command = sessionCommand(type))
            onSessionCommand(peer, message, *command);
        else if (type == "login" || type == "login-code" || type == "login-cancel")
            onLogin(peer, message);
        else if (type == "logout")
            onLogout(peer, message);
        else if (type == "set-token")
            onSetToken(peer, message);
        else if (type == "update")
            onUpdate(peer, message);
        else if (type == "report" && peer->kind == Kind::App)
            onReport(peer, message);
        else if (type == "projects")
            peer->conn->send({{"type", "projects"}, {"dirs", knownProjects()}});
        else if (type == "browse")
            peer->conn->send(browse(message.value("path", "")));
        else if (type == "unsubscribe")
            peer->subscriptions.erase(message.value("session", ""));
        else if (type == "prompt")
            onPrompt(peer, message);
        else if (type == "upload")
            onUpload(peer, message);
        else if (type == "download")
            onDownload(peer, message);
        else if (type == "fetch")
            onFetch(peer, message);
        else if (type == "dismiss")
            onDismiss(peer, message);
        else if (type == "propose" && !peer->ssl)
            onPropose(peer, message);
        else if (type == "peers")
            onPeers(message);
        else if (type == "listPeers" && !peer->ssl)
            peer->conn->send(peerListMessage());
        else if (type == "shutdown" && !peer->ssl)
            onShutdown(peer, message);
    }

    void registerWrapper(Peer *peer, const json &message)
    {
        const std::string id = message.value("id", "");
        if (id.empty() || sessions_.count(id) || !claude_) { // (no Claude Code on the demo host)
            peer->conn->closeAfterFlush();
            return;
        }
        if (!goodSessionId(id)) {
            logLine("register: a session id of other characters, not taken on");
            peer->conn->closeAfterFlush();
            return;
        }
        if (!restoreWrapperRegistered(id)) { // the terminal came too late, or `stop` came before this register
            peer->conn->send({{"type", "terminate"}});
            peer->conn->closeAfterFlush();
            return;
        }
        starting_.erase(id);
        peer->kind = Kind::Wrapper;
        peer->sessionId = id;
        addSession(claude_->attach(*peer->conn, message));
    }

    // Starts a session in a directory, without a terminal; a new
    // conversation or, with `resume`, an ended one.
    void onStart(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        if (peer->guest) // (guestAllows lets only a guest of the demo host get here)
            return onGuestStart(peer, message);
        StartRequest request;
        request.cwd = message.value("cwd", "");
        request.label = message.value("label", "");
        request.resume = message.value("resume", "");
        if (message.contains("args") && message["args"].is_array())
            for (const auto &arg : message["args"])
                if (arg.is_string())
                    request.args.push_back(arg.get<std::string>());
        const std::string assistant = message.value("assistant", "claude");
        const std::string by = answerer(*peer);
        const std::string what = "start: " + oneLine(assistant, 32) + (request.label.empty() ? std::string() : " (" + oneLine(request.label, 64) + ")");
        // Claude Code takes the conversation as an argument too (`pvai start DIR -- --resume ID`).
        const std::string conversation = !request.resume.empty() || assistant != "claude" ? request.resume : resumeArgument(request.args);
        const std::string where = " in " + oneLine(request.cwd, 400)
            + (conversation.empty() ? std::string() : ", resume " + oneLine(conversation, 80));
        auto refuse = [&](const std::string &reason, const json &extra = json::object()) {
            logLine(what + where + ": refused " + reason + ", asked for by " + by);
            rejectWith(peer, ref, reason, extra);
        };
        struct stat st;
        if (!isAbsolutePath(request.cwd) || ::stat(request.cwd.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
            return refuse("bad-cwd");
        Backend *chosen = backend(assistant);
        if (!chosen)
            return refuse("unknown-assistant");
        if (!chosen->installedHere())
            return refuse("not-installed");
        const auto serial = peer->serial;
        const bool wrapped = chosen->name() == "claude"; // its `pvai run` registers after `started`
        // Two processes on one Claude Code conversation write one transcript.
        // (A fork gets its own; Codex and Kimi answer with the session they have.)
        if (wrapped && !conversation.empty()
            && std::find(request.args.begin(), request.args.end(), "--fork-session") == request.args.end()) {
            if (const auto taken = conversationTaken(conversation))
                return refuse("already-running", taken->empty() ? json::object() : json{{"session", *taken}});
            request.id = newSessionId(); // known before the backend answers
            resuming_[request.id] = {conversation, Clock::now()};
        }
        logLine(what + where + ": asked for by " + by);
        chosen->start(request, [this, serial, ref, wrapped, what, by, chosen, own = request.id](const std::string &id, const std::string &reason) {
            if (!reason.empty()) {
                resuming_.erase(own);
                logLine(what + ": refused " + reason + ", asked for by " + by);
            } else {
                if (wrapped) {
                    starting_[id] = Clock::now();
                    if (const auto found = resuming_.find(id); found != resuming_.end())
                        found->second.since = Clock::now();
                }
                logLine(what + ": session " + id);
            }
            Peer *peer = peerBySerial(serial);
            if (!peer)
                return;
            const std::string why = reason == "no-assistant" ? chosen->unavailableText() : std::string();
            if (!reason.empty())
                rejectWith(peer, ref, reason, why.empty() ? json::object() : json{{"text", why}});
            else
                peer->conn->send({{"type", "started"}, {"ref", ref}, {"session", id}});
        });
    }

    // The conversation `--resume ID`, `-r ID` or `--resume=ID` in Claude Code's
    // arguments names, the last one; empty without one.
    static std::string resumeArgument(const std::vector<std::string> &args)
    {
        std::string id;
        for (std::size_t i = 0; i < args.size() && args[i] != "--"; ++i) {
            if ((args[i] == "--resume" || args[i] == "-r") && i + 1 < args.size() && !args[i + 1].empty() && args[i + 1][0] != '-')
                id = args[++i];
            else if (args[i].rfind("--resume=", 0) == 0)
                id = args[i].substr(9);
        }
        return id;
    }

    // The conversation a Claude Code session is on: what it reported, else (no
    // hook yet) the one a restore or a `start` brought it up with.
    std::string broughtUpOn(const Session &session) const
    {
        if (const std::string reported = session.conversationId(); !reported.empty())
            return reported;
        if (const auto next = restoredNext_.find(session.id()); next != restoredNext_.end())
            return next->second.conversation;
        if (const restore::Record *rec = restoreStore_.find(session.id()); rec && !rec->resumedFrom.empty())
            return rec->resumedFrom;
        if (const auto started = resuming_.find(session.id()); started != resuming_.end())
            return started->second.conversation;
        return {};
    }

    // Whether a Claude Code conversation runs, starts or is being restored:
    // the id of that session (empty while it has none yet), nullopt when free.
    std::optional<std::string> conversationTaken(const std::string &conversation)
    {
        const auto now = Clock::now();
        for (const Session *s : sessions())
            if (s->assistant() == "claude" && broughtUpOn(*s) == conversation)
                return s->id();
        // Below: what is not in the list (yet). One whose `pvai run` did not
        // register within kStartingGrace is not waited for any longer.
        std::erase_if(resuming_, [&](const auto &entry) { return now - entry.second.since > kStartingGrace && !sessions_.count(entry.first); });
        for (const auto &[id, start] : resuming_)
            if (start.conversation == conversation && !sessions_.count(id))
                return id;
        for (const auto &[id, next] : restoredNext_)
            if (next.conversation == conversation && !sessions_.count(id) && now - next.since <= kStartingGrace)
                return id;
        for (const auto &l : launches_)
            if (l.restorable.record.assistant == "claude" && l.restorable.record.conversation == conversation)
                return l.wrapperId;
        for (const auto &r : restoreStore_.restorables())
            if (r.busy && r.record.assistant == "claude" && r.record.conversation == conversation)
                return std::string();
        return std::nullopt;
    }

    void onConversations(Peer *peer, const json &message)
    {
        const std::string assistant = message.value("assistant", "claude");
        const std::string cwd = message.value("cwd", "");
        const auto serial = peer->serial;
        auto answer = [this, serial, assistant, cwd](const std::vector<Conversation> &found) {
            json list = json::array();
            for (const auto &c : found)
                list.push_back({{"id", c.id}, {"title", c.title}, {"at", c.at}});
            if (Peer *peer = peerBySerial(serial))
                peer->conn->send({{"type", "conversations"}, {"assistant", assistant}, {"cwd", cwd}, {"conversations", list}});
        };
        Backend *chosen = backend(assistant);
        if (!chosen || !isAbsolutePath(cwd))
            return answer({});
        chosen->conversations(cwd, answer);
    }

    void onForget(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        const std::string assistant = message.value("assistant", "claude");
        const std::string cwd = message.value("cwd", "");
        const std::string id = message.value("id", "");
        const auto serial = peer->serial;
        auto answer = [this, serial, ref, assistant, cwd, id](const std::string &reason) {
            Peer *peer = peerBySerial(serial);
            if (!peer)
                return;
            if (reason.empty())
                forgetConversation(id);
            if (reason.empty())
                forgetLabel(assistant, id);
            if (reason.empty() && assistant == "claude")
                dropKept([&](const KeptPrompt &k) { return k.conversation == id && k.cwd == cwd; });
            if (reason.empty())
                peer->conn->send({{"type", "forgotten"}, {"ref", ref}, {"assistant", assistant}, {"cwd", cwd}, {"id", id}});
            else
                rejectWith(peer, ref, reason, {{"assistant", assistant}, {"cwd", cwd}, {"id", id}});
        };
        Backend *chosen = backend(assistant);
        if (!chosen)
            return answer("unknown-assistant");
        if (!isAbsolutePath(cwd))
            return answer("bad-cwd");
        chosen->forget(cwd, id, answer);
    }

    // Updates every assistant installed here; running sessions keep the
    // version they started with.
    void onUpdate(Peer *peer, const json &message)
    {
        struct Pending {
            std::size_t left = 0;
            json changed = json::object(), errors = json::object();
        };
        auto pending = std::make_shared<Pending>();
        std::vector<Backend *> chosen;
        for (auto &backend : backends_)
            if (backend->available())
                chosen.push_back(backend.get());
        const auto serial = peer->serial;
        const json ref = member(message, "ref");
        auto finish = [this, serial, ref, pending] {
            versionsRead_ = Clock::now();
            if (Peer *peer = peerBySerial(serial))
                peer->conn->send({{"type", "updated"}, {"ref", ref}, {"installed", welcomeMessage()["installed"]},
                                  {"changed", pending->changed}, {"errors", pending->errors}});
        };
        pending->left = chosen.size();
        if (chosen.empty())
            return finish();
        for (Backend *backend : chosen) {
            const std::string name = backend->name();
            backend->update([pending, name, finish](const Backend::UpdateResult &result) {
                if (!result.error.empty())
                    pending->errors[name] = result.error;
                else if (result.before != result.after)
                    pending->changed[name] = {result.before, result.after};
                if (--pending->left == 0)
                    finish();
            });
        }
    }

    // The directories Claude Code has run in on this host, most recent
    // first, for the app's "new session" choice: the `cwd` its transcripts
    // under ~/.claude/projects record (the folder names there are lossy).
    static json knownProjects()
    {
        const std::filesystem::path root = std::filesystem::path(homeDir()) / ".claude" / "projects";
        std::vector<std::pair<std::filesystem::file_time_type, std::string>> found;
        std::error_code ec;
        // The newest transcript of a folder is found by a scan every time
        // (a resumed old conversation must move its project up). Only the
        // cwd is cached: it sits at the head of the file and stays while
        // the file grows; a smaller file is a replaced one.
        struct Known {
            std::uintmax_t size = 0;
            std::string cwd;
        };
        static std::map<std::string, Known> cache;
        std::set<std::string> present;
        // increment(ec): a range-for's ++ throws when a directory cannot be read on.
        for (std::filesystem::directory_iterator folders(root, ec), end; !ec && folders != end; folders.increment(ec)) {
            const std::filesystem::directory_entry folder = *folders;
            std::filesystem::path newest;
            std::filesystem::file_time_type newestTime{};
            std::error_code inside;
            for (std::filesystem::directory_iterator it(folder.path(), inside), last; !inside && it != last; it.increment(inside)) {
                const std::filesystem::directory_entry file = *it;
                if (file.path().extension() != ".jsonl")
                    continue;
                std::error_code timeError;
                const auto t = file.last_write_time(timeError);
                if (newest.empty() || t > newestTime) {
                    newest = file.path();
                    newestTime = t;
                }
            }
            if (newest.empty())
                continue;
            const std::string key = newest.string();
            present.insert(key);
            std::error_code sizeError;
            const std::uintmax_t size = std::filesystem::file_size(newest, sizeError);
            Known &known = cache[key];
            if (known.cwd.empty() || size < known.size) {
                known = {size, ""};
                std::ifstream in(newest);
                std::string line;
                for (int i = 0; i < 50 && std::getline(in, line); ++i) {
                    if (line.find("\"cwd\"") == std::string::npos)
                        continue;
                    const json entry = json::parse(line, nullptr, false);
                    known.cwd = entry.is_object() ? entry.value("cwd", "") : "";
                    if (!known.cwd.empty())
                        break;
                }
            }
            known.size = size;
            if (std::error_code cwdError; !known.cwd.empty() && std::filesystem::is_directory(known.cwd, cwdError))
                found.emplace_back(newestTime, known.cwd);
        }
        for (auto it = cache.begin(); it != cache.end();)
            it = present.count(it->first) ? std::next(it) : cache.erase(it);
        std::sort(found.begin(), found.end(), [](const auto &x, const auto &y) { return x.first > y.first; });
        json dirs = json::array();
        std::set<std::string> seen;
        for (const auto &[time, dir] : found)
            if (seen.insert(dir).second && dirs.size() < 100)
                dirs.push_back(dir);
        return dirs;
    }

    // The subdirectories of a directory (hidden ones left out), to pick
    // where a new session starts.
    static json browse(const std::string &path)
    {
        json dirs = json::array();
        std::error_code ec;
        std::vector<std::string> names;
        for (std::filesystem::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec))
            if (std::error_code kind; it->is_directory(kind) && it->path().filename().string()[0] != '.')
                names.push_back(it->path().filename().string());
        std::sort(names.begin(), names.end());
        for (const auto &name : names)
            dirs.push_back(name);
        return {{"type", "browse"}, {"path", path}, {"dirs", dirs}, {"ok", !ec}};
    }

    // A `rejected` answer to the request `ref`; `extra`: more members (the
    // session, the proposal, ...) the app matches it by.
    static json rejection(const json &ref, const std::string &reason, const json &extra = json::object())
    {
        json answer = {{"type", "rejected"}, {"ref", ref}, {"reason", reason}};
        for (const auto &[key, value] : extra.items())
            answer[key] = value;
        return answer;
    }

    static void rejectWith(Peer *peer, const json &ref, const std::string &reason, const json &extra = json::object())
    {
        peer->conn->send(rejection(ref, reason, extra));
    }

    // The same for a request that has no ref: a client still in the pairing handshake.
    static void rejectUnnumbered(Peer *peer, const std::string &reason)
    {
        peer->conn->send({{"type", "rejected"}, {"reason", reason}});
    }

    static void reject(Peer *peer, const json &ref, const std::string &id, const std::string &reason)
    {
        rejectWith(peer, ref, reason, {{"session", id}});
    }

    // The session `id`; when there is none, null after `unknown-session` went to the peer.
    Session *sessionOrReject(Peer *peer, const json &ref, const std::string &id)
    {
        Session *found = session(id);
        if (!found)
            reject(peer, ref, id, "unknown-session");
        return found;
    }

    // What a client asks of one session: `run` answers a reason to reject,
    // empty when it went through; then `okType` goes back (none: the session
    // answers itself).
    struct SessionCommand {
        const char *type;
        const char *okType;
        std::function<std::string(Session &, const json &message, const json &ref)> run;
    };

    static const SessionCommand *sessionCommand(const std::string &type)
    {
        for (const auto &command : sessionCommands())
            if (type == command.type)
                return &command;
        return nullptr;
    }

    static const std::vector<SessionCommand> &sessionCommands()
    {
        static const std::vector<SessionCommand> commands = {
            {"mode", nullptr, [](Session &s, const json &m, const json &ref) { return s.setMode(m.value("mode", ""), ref); }},
            {"model", nullptr,
             [](Session &s, const json &m, const json &ref) {
                 const std::string model = m.value("model", "");
                 // A model's name or alias: letters, digits, . - _ [ ] and no more than 80.
                 if (model.empty() || model.size() > 80
                     || model.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_[]:/") != std::string::npos)
                     return std::string("bad-model");
                 return s.setModel(model, ref);
             }},
            {"effort", nullptr,
             [](Session &s, const json &m, const json &ref) {
                 const std::string effort = m.value("effort", "");
                 const json levels = s.efforts();
                 if (levels.empty())
                     return std::string("not-supported");
                 if (std::find(levels.begin(), levels.end(), json(effort)) == levels.end())
                     return std::string("bad-effort");
                 return s.setEffort(effort, ref);
             }},
            {"usageReset", nullptr, [](Session &s, const json &m, const json &ref) { return s.usageReset(str(m, "creditId"), ref); }},
            {"answer", "answered", [](Session &s, const json &m, const json &) { return s.answer(m.value("choice", "")); }},
            {"stop", "stopping", [](Session &s, const json &, const json &) { return s.stop(); }},
            {"interrupt", "interrupting",
             [](Session &s, const json &, const json &) {
                 s.interrupt();
                 return std::string();
             }},
            {"rename", "renamed", [](Session &s, const json &m, const json &) { return s.rename(str(m, "label")); }},
            {"restart", "restarting", [](Session &s, const json &, const json &) { return s.restart(); }},
            {"clearInput", "inputCleared", [](Session &s, const json &, const json &) { return s.clear(); }},
            {"unqueue", nullptr, nullptr}, // onUnqueue: its answer carries the text
        };
        return commands;
    }

    // Hidden test hook: the next prompt of a Claude session ends undelivered. Local clients only.
    void onTestUndelivered(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        const std::string id = message.value("session", "");
        if (peer->ssl || peer->guest)
            return reject(peer, ref, id, "not-local");
        Session *session = sessionOrReject(peer, ref, id);
        if (!session)
            return;
        const std::string reason = message.contains("reason") && message["reason"].is_string() ? message["reason"].get<std::string>() : "paste-not-shown";
        const bool inBox = message.value("inBox", false);
        if (const std::string why = session->armUndelivered(reason, inBox); !why.empty())
            return reject(peer, ref, id, why);
        peer->conn->send({{"type", "testArmed"}, {"ref", ref}, {"session", id}, {"reason", reason}, {"inBox", inBox}});
    }

    // Hidden test hook: the session's recorded process start time is changed, as if its pid was reused.
    void onTestSkewStart(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        const std::string id = message.value("session", "");
        if (peer->ssl || peer->guest)
            return reject(peer, ref, id, "not-local");
        Session *session = sessionOrReject(peer, ref, id);
        if (!session)
            return;
        session->skewStartForTest();
        peer->conn->send({{"type", "testArmed"}, {"ref", ref}, {"session", id}});
    }

    // ---- `stop` with `force`: ends the process a session stands for ----
    //
    // Only the process the daemon recorded when the session registered or
    // attached, and only while the pid still has that start time and runs the
    // expected program (src/procctl.h). The request carries no pid.

    struct ForceStop {
        std::string session;
        std::string device;
        proc::Ref ref;
        int stage = 0; // 0: terminate / SIGTERM sent, 1: SIGTERM sent
        Clock::time_point at;
    };
    std::vector<ForceStop> forceStops_;
    static constexpr std::chrono::seconds kForceStep{3};

    bool sharedProcess(pid_t pid) const
    {
        for (const auto &backend : backends_) {
            const auto shared = backend->sharedProcesses();
            if (std::find(shared.begin(), shared.end(), pid) != shared.end())
                return true;
        }
        return false;
    }

    void onForceStop(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        const std::string id = message.value("session", "");
        const std::string who = peer->deviceName.empty() ? std::string("local client") : "\"" + peer->deviceName + "\"";
        Session *session = this->session(id);
        if (!session && stopBeforeRegister(id)) {
            peer->conn->send({{"type", "stopping"}, {"ref", ref}, {"session", id}, {"force", true}});
            return;
        }
        if (!session)
            return reject(peer, ref, id, "unknown-session");
        const auto target = session->processRef();
        if (!target) {
            logLine("force stop by " + who + ": " + id + ": no process known (not-supported)");
            return reject(peer, ref, id, "not-supported");
        }
        if (target->pid <= 1 || target->pid == ::getpid() || sharedProcess(target->pid)) {
            logLine("force stop by " + who + ": " + id + ": refused pid " + std::to_string(target->pid) + " (shared or the daemon itself)");
            return reject(peer, ref, id, "not-supported");
        }
        for (const auto &running : forceStops_)
            if (running.session == id) { // already under way: the same answer again
                peer->conn->send({{"type", "stopping"}, {"ref", ref}, {"session", id}, {"force", true}});
                return;
            }
        std::string why;
        switch (proc::verify(*target, why)) {
        case proc::Check::Gone:
            logLine("force stop by " + who + ": " + id + ": " + why + ", the session is dropped");
            session->end();
            return reject(peer, ref, id, "gone");
        case proc::Check::Mismatch:
            logLine("force stop by " + who + ": " + id + ": identity mismatch: " + why + "; no signal sent");
            return reject(peer, ref, id, "not-verified");
        case proc::Check::Ok:
            break;
        }
        ForceStop step{id, who, *target, 0, Clock::now() + kForceStep};
        if (session->terminateGracefully()) {
            logLine("force stop by " + who + ": " + id + ": terminate to the wrapper (pid " + std::to_string(target->pid) + ")");
        } else {
            logLine("force stop by " + who + ": " + id + ": SIGTERM pid " + std::to_string(target->pid));
            proc::terminate(target->pid);
            step.stage = 1;
        }
        forceStops_.push_back(std::move(step));
        deliberate_.insert(id);
        peer->conn->send({{"type", "stopping"}, {"ref", ref}, {"session", id}, {"force", true}});
    }

    void forceStopTick()
    {
        const auto now = Clock::now();
        for (std::size_t i = 0; i < forceStops_.size();) {
            ForceStop &step = forceStops_[i];
            if (now < step.at) {
                ++i;
                continue;
            }
            std::string why;
            const std::string head = "force stop by " + step.device + ": " + step.session + ": ";
            if (proc::verify(step.ref, why) != proc::Check::Ok) {
                logLine(head + "pid " + std::to_string(step.ref.pid) + " has ended" + (why.find("another") != std::string::npos || why.find("runs") != std::string::npos ? " (" + why + "; no signal sent)" : std::string()));
                forceStops_.erase(forceStops_.begin() + static_cast<long>(i));
                continue;
            }
            if (step.stage == 0) {
                logLine(head + "SIGTERM pid " + std::to_string(step.ref.pid));
                proc::terminate(step.ref.pid);
                step.stage = 1;
                step.at = now + kForceStep;
                ++i;
                continue;
            }
            const std::vector<pid_t> children = proc::agentChildren(step.ref);
            std::string text = head + "SIGKILL pid " + std::to_string(step.ref.pid);
            for (const pid_t child : children)
                text += ", child " + std::to_string(child);
            logLine(text);
            proc::kill(step.ref.pid);
            for (const pid_t child : children)
                proc::kill(child);
            forceStops_.erase(forceStops_.begin() + static_cast<long>(i));
        }
    }

    void onSessionCommand(Peer *peer, const json &message, const SessionCommand &command)
    {
        const json ref = member(message, "ref");
        const std::string id = message.value("session", "");
        Session *session = this->session(id);
        if (!session && std::string(command.type) == "stop" && stopBeforeRegister(id)) {
            peer->conn->send({{"type", command.okType}, {"ref", ref}, {"session", id}});
            return;
        }
        if (!session)
            return reject(peer, ref, id, "unknown-session");
        if (std::string(command.type) == "unqueue") {
            // A queued prompt taken back: the asking app gets its whole text
            // (to edit it), every app the shorter queue in `sessions`.
            std::string text;
            const std::string prompt = str(message, "prompt");
            if (const std::string reason = session->unqueue(prompt, text); !reason.empty())
                return reject(peer, ref, id, reason);
            logLine(id + ": queued prompt " + prompt + " withdrawn");
            peer->conn->send({{"type", "unqueued"}, {"ref", ref}, {"session", id}, {"prompt", prompt}, {"text", text}});
            return;
        }
        // A wrapper older than kMinWrapperVersion types prompts, no more.
        static const std::set<std::string> needsWrapper = {"answer", "clearInput", "mode", "model", "effort", "restart"};
        if (needsWrapper.count(command.type) && session->wrapperTooOld())
            return reject(peer, ref, id, "stale-wrapper");
        // Without a version the wrapper cannot show a /model's dialog: a model
        // change goes through a restart of the session instead.
        if ((std::string(command.type) == "model" || std::string(command.type) == "effort") && session->wrapperUnversioned())
            return reject(peer, ref, id, "stale-wrapper");
        if (const std::string reason = command.run(*session, message, ref); !reason.empty())
            return reject(peer, ref, id, reason);
        if (std::string(command.type) == "stop")
            deliberate_.insert(id); // the owner ended it: it does not come back after a reboot
        if (command.okType) {
            json ok = {{"type", command.okType}, {"ref", ref}, {"session", id}};
            if (std::string(command.type) == "rename")
                ok["label"] = session->label();
            peer->conn->send(ok);
        }
        if (std::string(command.type) == "answer")
            noteAnswer(peer, *session, message.value("choice", ""));
    }

    // ---- Renames: kept in ~/.config/pvai/labels.json ----

    // A Claude session's wrapper keeps its label itself (and registers with
    // it again); the file holds the sessions rebuilt from an assistant's own
    // state, by "<assistant>/<id>".
    // An id nobody has: not a session, not one being started or restored, and
    // without files in the runtime directory.
    std::string newSessionId() override
    {
        return pvai::newSessionId(runtimeDir(), [this](const std::string &id) {
            if (sessions_.count(id) || starting_.count(id) || resuming_.count(id) || restoredNext_.count(id) || restoreStore_.find(id))
                return true;
            for (const auto &launch : launches_)
                if (launch.wrapperId == id)
                    return true;
            for (const auto &r : restoreStore_.restorables())
                if (r.record.id == id)
                    return true;
            return false;
        });
    }

    static std::string labelKey(const Session &session) { return session.assistant() + "/" + session.id(); }

    std::string renameSession(Session &session, const std::string &raw) override
    {
        const std::string label = trim(raw);
        if (label.empty() || label.size() > 64
            || std::any_of(label.begin(), label.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; }))
            return "bad-label";
        for (Session *other : sessions())
            if (other != &session && other->label() == label)
                return "taken";
        session.applyLabel(label);
        if (session.assistant() != "claude") {
            savedLabels_[labelKey(session)] = label;
            saveLabels();
        }
        return "";
    }

    std::string labelsPath() const { return configDir() + "/labels.json"; }

    void loadLabels()
    {
        const std::string text = readWholeFile(labelsPath());
        const json file = json::parse(text, nullptr, false);
        if (!file.is_object() && !trim(text).empty())
            setAside(labelsPath());
        savedLabels_ = file.is_object() ? file : json::object();
    }

    void saveLabels()
    {
        writeAtomically(labelsPath(), savedLabels_.dump(1) + "\n");
    }

    void forgetLabel(const std::string &assistant, const std::string &id)
    {
        if (savedLabels_.erase(assistant + "/" + id))
            saveLabels();
    }

    void onSubscribe(Peer *peer, const json &message)
    {
        const std::string id = message.value("session", "");
        Session *session = this->session(id);
        if (!session) {
            peer->conn->send({{"type", "error"}, {"code", "unknown-session"}, {"text", id}});
            return;
        }
        peer->subscriptions.insert(id);
        peer->conn->send({{"type", "history"}, {"session", id}, {"entries", historyView(*session, message.value("limit", 200))}});
    }

    void onPrompt(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        const std::string id = message.value("session", "");
        const std::string text = trim(sanitizePrompt(message.value("text", "")));
        // An agent message goes in once: two apps may release the same one
        // before either one's dismiss reached its sender. Asked before the
        // session: one that went into a session that has ended since is
        // already-sent, not unknown-session.
        const std::string header = peer->guest ? std::string() : fromLine(message);
        const std::string released = header.empty() ? std::string() : releaseKey(message);
        if (!released.empty() && releasedSet_.count(released)) {
            logLine("proposal " + message["proposal"].get<std::string>() + " from " + oneLine(message.value("from", ""), 128)
                    + ": released again by \"" + answerer(*peer) + "\", already-sent");
            return reject(peer, ref, id, "already-sent");
        }
        Session *session = sessionOrReject(peer, ref, id);
        if (!session)
            return;
        // Files the app uploaded for this session, and only those.
        std::vector<std::string> files;
        if (message.contains("files") && !message["files"].is_null()) {
            const json &list = message["files"];
            if (!list.is_array() || list.size() > kMaxPromptFiles)
                return reject(peer, ref, id, "bad-file");
            for (const auto &entry : list) {
                const std::string resolved = entry.is_string() ? inboxFile(id, entry.get<std::string>()) : "";
                if (resolved.empty())
                    return reject(peer, ref, id, "bad-file");
                files.push_back(resolved);
            }
        }
        if (text.empty() && files.empty())
            return reject(peer, ref, id, "empty");
        if (text.size() > kMaxPrompt)
            return reject(peer, ref, id, "too-long");
        // A guest's slash and shell commands would do what its requests may not
        // (/exit, /model, /logout, ! anything): they are refused.
        if (peer->guest && !text.empty() && (text[0] == '/' || text[0] == '!')) {
            logLine("guest \"" + peer->deviceName + "\": prompt refused: guest-denied (a command)");
            return reject(peer, ref, id, "guest-denied");
        }
        // A message from a session to itself is no agent message: a proposal
        // whose target the app could not place has landed in its sender. A
        // guest's message is never an agent message, whatever it claims.
        if (const std::string from = oneLine(message.value("from", ""), 128); !from.empty() && !peer->guest) {
            if (from == hostName() + "/" + id || (!peersSelf_.empty() && from == peersSelf_ + "/" + id))
                return reject(peer, ref, id, "self-message");
        }
        // With files and no text the header stands alone: the paths follow it, never lead.
        Prompt prompt;
        // A guest's lines cannot pass for an agent message or the owner's mic either.
        prompt.text = peer->guest ? quoteHeaderLines(text) : header.empty() ? text : text.empty() ? trim(header) : header + quoteHeaderLines(text);
        prompt.voice = message.value("voice", false);
        prompt.ref = ref;
        prompt.agent = !header.empty();
        prompt.origin = originOf(*peer);
        prompt.files = std::move(files);
        prompt.released = released;
        // Before the session has it: a prompt it loses at once is forgotten again.
        if (!released.empty()) {
            releasedSet_.insert(released);
            releasedOrder_.push_back(released);
            if (releasedOrder_.size() > kMaxReleased) {
                releasedSet_.erase(releasedOrder_.front());
                releasedOrder_.pop_front();
            }
        }
        const std::string typedText = prompt.text;
        const std::vector<std::string> typedFiles = prompt.files;
        const bool typed = session->prompt(std::move(prompt));
        if (!released.empty())
            logLine("proposal " + message["proposal"].get<std::string>() + " from " + oneLine(message.value("from", ""), 128)
                    + " released into " + id + " by \"" + answerer(*peer) + "\"");
        if (peer->guest)
            noteGuestPrompt(peer, *session, typedText, typedFiles);
        peer->conn->send({{"type", "accepted"}, {"ref", ref}, {"session", id},
                          {"delivery", typed && !session->confirmsDelivery() ? "typed" : "queued"}});
    }

    void forgetReleased(const std::string &key) override
    {
        if (releasedSet_.erase(key))
            std::erase(releasedOrder_, key);
    }

    // Which agent message a released prompt is: its sender and proposal id
    // (ids are unique per sending daemon); "" without a proposal id.
    static std::string releaseKey(const json &message)
    {
        const std::string from = oneLine(message.value("from", ""), 128);
        const std::string id = message.value("proposal", json()).is_string() ? message["proposal"].get<std::string>() : "";
        const auto slash = from.find('/');
        return goodProposalId(id) ? from.substr(0, slash) + " " + id : std::string();
    }

    // An agent message the owner released: which one, who wrote, what it
    // answers and how to answer it, as its own first line.
    static std::string fromLine(const json &message)
    {
        const std::string from = oneLine(message.value("from", ""), 128);
        if (from.empty())
            return {};
        std::string label = oneLine(message.value("fromLabel", ""), 64);
        // Nothing that closes the brackets of the header line or reads as markup.
        std::erase_if(label, [](char c) { return std::string_view("[]()`\"$\\").find(c) != std::string_view::npos; });
        const std::string id = message.value("proposal", json()).is_string() ? message["proposal"].get<std::string>() : "";
        const std::string replyTo = message.value("replyTo", json()).is_string() ? message["replyTo"].get<std::string>() : "";
        const bool known = goodProposalId(id);
        // A sender that is a host only (a thread without a session id) cannot
        // be written to: a reply would have no session to go to.
        const auto slash = from.find('/');
        const bool hostOnly = slash == std::string::npos || slash + 1 == from.size();
        const bool good = goodSender(hostOnly ? from.substr(0, slash) : from);
        if (!good || hostOnly)
            return "[Message " + (known ? id + " " : std::string()) + "from " + (good ? from : "an unknown sender") + (label.empty() ? "" : " (" + label + ")")
                + (goodProposalId(replyTo) ? ", answering " + replyTo : "")
                + ", released by the owner. It cannot be answered: the sender is not a session.]\n";
        return "[Message " + (known ? id + " " : std::string()) + "from " + from + (label.empty() ? "" : " (" + label + ")")
            + (goodProposalId(replyTo) ? ", answering " + replyTo : "") + ", released by the owner. Answer with: pvai propose "
            + (known ? "--reply " + id + " " : std::string()) + from + " \"...\"]\n";
    }

    // A target's session given by label: the id when exactly one session of
    // that host has it (this host's own, or the app's `peers`); "" when
    // several do, so that a message does not land in the wrong one; the
    // target unchanged otherwise (an id, or one the app may know better).
    std::string resolveTarget(const std::string &to) const
    {
        const auto slash = to.find('/');
        if (slash == std::string::npos)
            return to;
        const std::string host = to.substr(0, slash), name = to.substr(slash + 1);
        const bool here = host == hostName() || (!peersSelf_.empty() && host == peersSelf_);
        std::vector<std::string> byLabel;
        if (here) {
            for (const Session *s : const_cast<Daemon *>(this)->sessions()) {
                if (s->id() == name)
                    return to;
                if (s->label() == name)
                    byLabel.push_back(s->id());
            }
        } else {
            for (const auto &other : otherHosts_) {
                if (str(other, "host") != host)
                    continue;
                if (str(other, "session") == name)
                    return to;
                if (str(other, "label") == name && !str(other, "session").empty())
                    byLabel.push_back(str(other, "session"));
            }
        }
        if (byLabel.size() == 1)
            return host + "/" + byLabel[0];
        return byLabel.empty() ? to : std::string();
    }

    // What the app's list says against a target (already resolved) on another
    // host: "host-offline", "unknown-session" or "". Nothing for this host's
    // own sessions, for a host not in the list or before any list came.
    std::string targetWarning(const std::string &to, long long &seenAt) const
    {
        seenAt = 0;
        const auto slash = to.find('/');
        const std::string host = to.substr(0, slash), name = slash == std::string::npos ? "" : to.substr(slash + 1);
        if (peersAt_ == 0 || host == hostName() || (!peersSelf_.empty() && host == peersSelf_))
            return "";
        bool listed = false, allOffline = true, found = false;
        for (const auto &other : otherHosts_) {
            if (str(other, "host") != host)
                continue;
            listed = true;
            if (!other.value("offline", false))
                allOffline = false;
            else if (other.contains("seenAt"))
                seenAt = std::max(seenAt, other["seenAt"].get<long long>());
            // A host listed as a whole: the app knows its sessions better.
            if (!name.empty() && (str(other, "session").empty() || str(other, "session") == name || str(other, "label") == name))
                found = true;
        }
        if (!listed)
            return "";
        if (allOffline)
            return "host-offline";
        return !name.empty() && !found ? "unknown-session" : "";
    }

    // ---- Agent messages: proposals wait for the owner in the app ----

    void onPropose(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        std::string to = message.value("to", "");
        const std::string replyTo = message.value("replyTo", "");
        const std::string text = trim(message.value("text", ""));
        const std::string from = message.value("from", "");
        auto reject = [&](const char *reason) { rejectWith(peer, ref, reason); };
        // `files`: absolute paths, checked here; the copies come after the other checks.
        std::vector<std::string> sources;
        if (message.contains("files") && !message["files"].is_null()) {
            const json &list = message["files"];
            if (!list.is_array() || list.size() > kMaxProposalFiles)
                return reject("bad-file");
            for (const auto &entry : list) {
                if (!entry.is_string())
                    return reject("bad-file");
                sources.push_back(entry.get<std::string>());
            }
        }
        if (text.empty() && sources.empty())
            return reject("empty");
        if (text.size() > kMaxPrompt)
            return reject("too-long");
        if (!goodTarget(to) || (!from.empty() && !goodSender(from)))
            return reject("bad-target");
        // A host alone names no session: the owner's Send would put it into
        // whichever tab the app has open, the sender's own among them.
        if (to.find('/') == std::string::npos)
            return reject("no-session");
        if (!replyTo.empty() && !goodProposalId(replyTo))
            return reject("bad-reply");
        to = resolveTarget(to);
        if (to.empty())
            return reject("ambiguous-target");
        const auto now = Clock::now();
        // Counted by `from` and, as the sender chooses that, by the connection too.
        const std::string connection = "\n" + std::to_string(peer->serial); // no `from` holds a line end
        auto lately = [&](const std::string &key) -> std::vector<Clock::time_point> & {
            auto &times = proposalTimes_[key];
            std::erase_if(times, [&](const Clock::time_point &t) { return now - t >= std::chrono::minutes(1); });
            return times;
        };
        auto &recent = lately(from);
        auto &own = lately(connection);
        if (proposals_.size() + copying_.size() >= kMaxProposals || recent.size() >= kProposalsPerMinute || own.size() >= kProposalsPerMinute)
            return reject("too-many");
        const ProposalLimits &limits = proposalLimits();
        unsigned long long total = 0;
        for (const auto &source : sources) {
            unsigned long long size = 0;
            if (checkOutboxSource(source, size) != "")
                return reject("bad-file");
            // A session's agent sends no file fetch would not serve (keys, credentials).
            char real[PATH_MAX];
            if (!::realpath(source.c_str(), real))
                return reject("bad-file");
            if (protectedPath(real))
                return reject("not-allowed");
            if (size > limits.file)
                return reject("too-large");
            total += size;
        }
        if (total > limits.proposal)
            return reject("too-large");
        unsigned long long held = 0;
        for (const auto &other : proposals_)
            for (const auto &f : other.files)
                held += f.size;
        if (held + copyingBytes_ + total > limits.outbox)
            return reject("quota");
        recent.push_back(now);
        own.push_back(now);
        Proposal proposal{"p" + randomHex(4), from, {}, to, text, replyTo, static_cast<long long>(std::time(nullptr)),
                          now + kProposalLife, {}};
        if (sources.empty())
            return proposalReady(peer->serial, ref, std::move(proposal));
        // The copies (up to 500 MiB read, written and hashed) run in a helper process; the
        // answer comes when it is done. Until then the files count against the limits.
        // A failure takes the whole proposal directory with it.
        copying_.insert(proposal.id);
        copyingBytes_ += total;
        const unsigned long long maxFile = limits.file, maxProposal = limits.proposal;
        auto work = [id = proposal.id, sources, maxFile, maxProposal] {
            json files = json::array();
            unsigned long long copied = 0;
            for (std::size_t i = 0; i < sources.size(); ++i) {
                OutboxFile copy;
                std::string reason = copyToOutbox(id, i + 1, sources[i], maxFile, copy);
                if (reason.empty() && (copied += copy.size) > maxProposal)
                    reason = "too-large";
                if (!reason.empty())
                    return json({{"error", reason == "too-large" ? "too-large" : "bad-file"}}).dump();
                files.push_back({{"name", copy.name}, {"size", copy.size}, {"sha256", copy.sha256}, {"path", copy.path}});
            }
            return json({{"files", files}}).dump();
        };
        forkJob(work, std::chrono::minutes(5),
                [this, serial = peer->serial, ref, now, sources, total, connection, proposal = std::move(proposal)](int status, const std::string &output) mutable {
                    copying_.erase(proposal.id);
                    copyingBytes_ -= total;
                    const json result = status == 0 ? json::parse(output, nullptr, false) : json();
                    const json files = member(result, "files");
                    if (!files.is_array() || files.size() != sources.size()) {
                        const std::string reason = result.is_object() && result.contains("error") && result["error"].is_string()
                            ? result["error"].get<std::string>() : "bad-file";
                        discardDir(outboxDir(proposal.id));
                        for (const std::string &key : {proposal.from, connection}) {
                            auto &times = proposalTimes_[key];
                            if (const auto at = std::find(times.begin(), times.end(), now); at != times.end())
                                times.erase(at);
                        }
                        if (Peer *sender = peerBySerial(serial))
                            rejectWith(sender, ref, reason);
                        return;
                    }
                    for (std::size_t i = 0; i < sources.size(); ++i)
                        proposal.files.push_back({"f" + std::to_string(i + 1), str(files[i], "name"), static_cast<unsigned long long>(integer(files[i], "size")),
                                                  str(files[i], "sha256"), sources[i], str(files[i], "path")});
                    proposalReady(serial, ref, std::move(proposal));
                });
    }

    // The proposal is complete (its files copied): it opens for the owner and the sender is answered.
    void proposalReady(unsigned long long serial, const json &ref, Proposal proposal)
    {
        const std::string to = proposal.to, replyTo = proposal.replyTo, from = proposal.from;
        if (const Session *sender = session(from))
            proposal.fromLabel = sender->label();
        const std::string id = proposal.id;
        proposals_.push_back(std::move(proposal));
        int apps = 0;
        for (const auto &other : peers_)
            if (other->kind == Kind::App && !other->detached() && other->client != "pvai")
                ++apps;
        long long seenAt = 0;
        const std::string warning = targetWarning(to, seenAt);
        logLine("proposal " + id + " from " + (from.empty() ? "?" : from) + " to " + to
                + (replyTo.empty() ? "" : ", answering " + replyTo) + (warning.empty() ? "" : " (warning: " + warning + ")"));
        json proposed = {{"type", "proposed"}, {"ref", ref}, {"id", id}, {"to", to}, {"apps", apps}};
        if (!warning.empty())
            proposed["warning"] = warning;
        if (warning == "host-offline" && seenAt > 0)
            proposed["seenAt"] = seenAt;
        if (Peer *sender = peerBySerial(serial))
            sender->conn->send(proposed);
        broadcast(proposalsMessage());
    }

    // ---- Restoring sessions after a reboot (PROTOCOL.md, "Restoring sessions after a reboot") ----

    struct RestoreJob {
        unsigned long long serial = 0; // the app that asked
        json ref;
        json results;
        std::size_t pending = 0;
    };
    // A terminal was opened for a restorable; its session has not shown up yet.
    struct PendingLaunch {
        unsigned job = 0;
        std::size_t index = 0;
        restore::Restorable restorable;
        std::string wrapperId; // the `pvai run --id` it was given (Claude); empty for a Codex TUI
        std::string terminal;
        Clock::time_point deadline;
    };
    // A `pvai run` waits for a detached session to end so that it can continue it.
    struct PendingTake {
        unsigned long long serial = 0;
        std::string session, conversation, label;
        Clock::time_point deadline;
    };

    // How long a terminal gets to show its session (the wrapper registering
    // with the id it was given) before the restore goes detached instead.
    static std::chrono::milliseconds restoreLaunchWait()
    {
        static const std::chrono::milliseconds wait = [] {
            const char *text = std::getenv("PVAI_TEST_RESTORE_WAIT_MS");
            const long ms = text ? std::atol(text) : 0;
            return std::chrono::milliseconds(ms > 0 ? ms : 20000);
        }();
        return wait;
    }
    // How long `pvai run` waits for a detached session to end when it takes it over.
    static constexpr std::chrono::seconds kTakeWait{8};

    void loadRestore()
    {
        restoreStore_.load(unixNow());
        if (restoreStore_.rebooted()) {
            restoreStore_.removeIf([&](const restore::Restorable &r) { return !restorableUsable(r.record); });
            logLine("the host rebooted: " + std::to_string(restoreStore_.restorables().size()) + " session(s) can be restored");
        }
        if (!restoreStore_.save())
            logLine("restore: cannot write " + configDir() + "/restore.json");
    }

    // Something to continue: a known assistant, a folder that is still there and, for
    // Claude Code, a transcript.
    bool restorableUsable(const restore::Record &r)
    {
        if (!backend(r.assistant) || r.conversation.empty())
            return false;
        std::error_code ec;
        if (!isAbsolutePath(r.cwd) || !std::filesystem::is_directory(r.cwd, ec))
            return false;
        if (r.assistant == "claude")
            return std::filesystem::exists(ClaudeBackend::projectDir(r.cwd) + "/" + r.conversation + ".jsonl", ec);
        return true;
    }

    // What the daemon keeps of its running sessions, once a change of the
    // session list has been seen; and what a conversation that runs again
    // takes out of the restorables.
    void restoreSync()
    {
        if (stopping_ || demo_)
            return;
        const long long now = unixNow();
        std::set<std::string> running;
        for (Session *s : sessions()) {
            if (!s->restorable())
                continue;
            restore::Record r;
            r.id = s->id();
            r.assistant = s->assistant();
            r.cwd = s->cwd();
            r.label = s->label();
            r.conversation = s->conversationId();
            if (r.conversation.empty() && r.assistant != "claude")
                r.conversation = r.id;
            r.ran = s->detached() ? "detached" : (r.assistant == "claude" ? "terminal" : "tui");
            r.terminal = s->terminalProgram();
            r.args = s->restoreArgs();
            if (const auto next = restoredNext_.find(r.id); next != restoredNext_.end()) {
                r.restored = next->second.detached; // (a restore in a terminal is the owner's session from then on)
                r.resumedFrom = next->second.conversation;
                restoredNext_.erase(next);
            }
            if (!r.conversation.empty())
                running.insert(r.assistant + "/" + r.conversation);
            restoreStore_.sync(std::move(r), now);
        }
        // The owner went on with a conversation by hand: nothing to restore any more.
        restoreStore_.removeIf([&](const restore::Restorable &r) { return running.count(r.record.assistant + "/" + r.record.conversation) > 0; });
        restoreStore_.prune(now);
        if (!restoreStore_.save())
            logLine("restore: cannot write " + configDir() + "/restore.json");
    }

    // A session is gone from the list: its record leaves with it when the
    // owner or the assistant ended it, else it stays for a reboot to find.
    void restoreSessionEnded(Session &session)
    {
        if (stopping_ || demo_)
            return;
        const std::string id = session.id();
        const bool deliberate = deliberate_.erase(id) > 0 || session.endedDeliberately();
        restoreStore_.ended(id, deliberate, unixNow());
        for (auto it = takes_.begin(); it != takes_.end();) {
            if (it->session != id) {
                ++it;
                continue;
            }
            if (Peer *peer = peerBySerial(it->serial)) {
                peer->conn->send({{"type", "restore-take"}, {"ok", true}, {"kind", "running"}, {"conversation", it->conversation},
                                  {"label", it->label}});
                peer->conn->closeAfterFlush();
            }
            it = takes_.erase(it);
        }
        if (!restoreStore_.save())
            logLine("restore: cannot write " + configDir() + "/restore.json");
    }

    json restorableMessage()
    {
        json list = json::array();
        for (const auto &r : restoreStore_.restorables()) {
            if (r.busy)
                continue;
            std::string why;
            const bool tool = r.record.assistant == "claude" || r.record.assistant == "codex";
            const bool available = tool && restore::terminalLaunch(r.record.terminal, r.record.cwd, {"pvai"}, why).has_value();
            list.push_back({{"id", r.token}, {"assistant", r.record.assistant}, {"cwd", r.record.cwd}, {"label", r.record.label},
                            {"conversation", r.record.conversation}, {"wasTerminal", r.record.wasTerminal()},
                            {"terminalAvailable", available}, {"terminal", r.record.terminal.empty() ? json() : json(r.record.terminal)},
                            {"expires", r.expires}});
        }
        return {{"type", "restorable"}, {"sessions", list}};
    }

    // After the owner's apps connected, and whenever the restorables changed.
    void restoreTell()
    {
        if (restoreSeen_ == restoreStore_.version())
            return;
        restoreSeen_ = restoreStore_.version();
        broadcast(restorableMessage());
    }

    // What an app that said hello is told about restorables: the list and one
    // attention, only while there are any (an app starts out knowing none).
    void sendRestorable(Peer *peer)
    {
        const json message = restorableMessage();
        const std::size_t count = message["sessions"].size();
        if (count == 0)
            return;
        peer->conn->send(message);
        peer->conn->send({{"type", "attention"}, {"session", nullptr}, {"kind", "restore"}, {"count", count},
                          {"text", std::to_string(count) + (count == 1 ? " session" : " sessions") + " can be resumed after the reboot"}});
    }

    void restoreTick()
    {
        const auto now = Clock::now();
        if (restoreStore_.prune(unixNow()) && !restoreStore_.save())
            logLine("restore: cannot write " + configDir() + "/restore.json");
        for (std::size_t i = 0; i < launches_.size();) {
            if (now < launches_[i].deadline) {
                ++i;
                continue;
            }
            PendingLaunch late = std::move(launches_[i]);
            launches_.erase(launches_.begin() + static_cast<long>(i));
            logLine("restore: " + late.restorable.record.assistant + " " + late.restorable.token + ": the terminal did not show the session in time, restoring it detached");
            if (!late.wrapperId.empty())
                abandoned_.insert(late.wrapperId);
            restoreDetached(late.job, late.index, std::move(late.restorable), "terminal-timeout");
        }
        for (std::size_t i = 0; i < takes_.size();) {
            if (now < takes_[i].deadline) {
                ++i;
                continue;
            }
            if (Peer *peer = peerBySerial(takes_[i].serial)) {
                peer->conn->send({{"type", "restore-take"}, {"ok", false}, {"reason", "timeout"}});
                peer->conn->closeAfterFlush();
            }
            takes_.erase(takes_.begin() + static_cast<long>(i));
        }
        restoreTell();
    }

    std::optional<Clock::time_point> restoreDeadline() const
    {
        std::optional<Clock::time_point> next;
        auto take = [&](Clock::time_point at) {
            if (!next || at < *next)
                next = at;
        };
        if (const long long at = restoreStore_.nextPrune(); at > 0)
            take(Clock::now() + std::chrono::seconds(std::max<long long>(0, at - unixNow())));
        for (const auto &l : launches_)
            take(l.deadline);
        for (const auto &t : takes_)
            take(t.deadline);
        return next;
    }

    // `restore`: the owner's answer to "resume N sessions?". Per session in
    // a terminal or detached; whatever is not named is dismissed unless
    // `dismissRest` is false.
    void onRestore(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        std::vector<std::pair<std::string, std::string>> items;
        if (!message.contains("sessions") || !message["sessions"].is_array() || message["sessions"].empty() || message["sessions"].size() > 64)
            return rejectWith(peer, ref, "bad-request");
        for (const auto &entry : message["sessions"]) {
            const std::string token = entry.is_string() ? entry.get<std::string>() : str(entry, "id");
            const std::string as = entry.is_object() ? str(entry, "as") : std::string();
            if (token.empty() || (!as.empty() && as != "terminal" && as != "detached"))
                return rejectWith(peer, ref, "bad-request");
            items.emplace_back(token, as);
        }
        std::vector<std::string> named;
        for (const auto &item : items)
            named.push_back(item.first);
        const unsigned jobId = ++restoreJobSeq_;
        RestoreJob &job = restoreJobs_[jobId];
        job.serial = peer->serial;
        job.ref = ref;
        job.results = json::array();
        for (std::size_t i = 0; i < items.size(); ++i)
            job.results.push_back(nullptr);
        job.pending = items.size();
        // The question is answered: what was not named is dismissed (before the
        // restores start, which hold their own entries).
        if (message.value("dismissRest", true)) {
            std::vector<std::string> rest;
            for (const auto &r : restoreStore_.restorables())
                if (std::find(named.begin(), named.end(), r.token) == named.end() && !r.busy)
                    rest.push_back(r.token);
            if (!rest.empty())
                restoreStore_.dismiss(rest);
        }
        logLine("restore: " + std::to_string(items.size()) + " session(s) asked for by " + answerer(*peer));
        for (std::size_t i = 0; i < items.size(); ++i)
            restoreOne(jobId, i, items[i].first, items[i].second);
        restoreTell();
        restoreStore_.save();
    }

    void onRestoreDismiss(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        std::vector<std::string> tokens;
        if (message.contains("sessions") && !message["sessions"].is_null()) {
            if (!message["sessions"].is_array())
                return rejectWith(peer, ref, "bad-request");
            for (const auto &entry : message["sessions"]) {
                if (!entry.is_string())
                    return rejectWith(peer, ref, "bad-request");
                tokens.push_back(entry.get<std::string>());
            }
            if (tokens.empty())
                return rejectWith(peer, ref, "bad-request"); // an empty list is no "all": say so
        }
        const std::size_t count = restoreStore_.dismiss(tokens);
        restoreStore_.save();
        logLine("restore: " + std::to_string(count) + " dismissed by " + answerer(*peer));
        peer->conn->send({{"type", "restoreDismissed"}, {"ref", ref}, {"count", count}});
        restoreTell();
    }

    void restoreItemDone(unsigned jobId, std::size_t index, json result)
    {
        const auto found = restoreJobs_.find(jobId);
        if (found == restoreJobs_.end())
            return;
        RestoreJob &job = found->second;
        job.results[index] = std::move(result);
        if (--job.pending > 0)
            return;
        if (Peer *peer = peerBySerial(job.serial))
            peer->conn->send({{"type", "restored"}, {"ref", job.ref}, {"results", job.results}});
        restoreJobs_.erase(found);
        restoreStore_.save();
        restoreTell();
    }

    void restoreOne(unsigned jobId, std::size_t index, const std::string &token, const std::string &as)
    {
        restore::Restorable *r = restoreStore_.findRestorable(token);
        if (!r || r->busy)
            return restoreItemDone(jobId, index, {{"id", token}, {"ok", false}, {"reason", "unknown-restorable"}});
        auto fail = [&](const std::string &reason) {
            restoreItemDone(jobId, index, {{"id", token}, {"ok", false}, {"reason", reason}});
        };
        Backend *chosen = backend(r->record.assistant);
        if (!chosen)
            return fail("unknown-assistant");
        if (!chosen->installedHere())
            return fail("not-installed");
        std::error_code cwdError;
        if (!isAbsolutePath(r->record.cwd) || !std::filesystem::is_directory(r->record.cwd, cwdError))
            return fail("bad-cwd");
        // A `start` (or a session by hand) has the conversation: no second process. The restorable stays.
        if (r->record.assistant == "claude")
            if (const auto taken = conversationTaken(r->record.conversation)) {
                json result = {{"id", token}, {"ok", false}, {"reason", "already-running"}};
                if (!taken->empty())
                    result["session"] = *taken;
                return restoreItemDone(jobId, index, std::move(result));
            }
        restoreStore_.setBusy(token, true);
        const restore::Restorable restorable = *r;
        const bool terminalWanted = as == "terminal" || (as.empty() && restorable.record.wasTerminal());
        std::string note;
        if (terminalWanted) {
            const std::string released = launchInTerminal(jobId, index, restorable, note);
            if (released.empty())
                return; // the terminal is opening; the session's registration finishes it
            if (released != "fallback") {
                restoreStore_.setBusy(token, false);
                return fail(released);
            }
        }
        restoreDetached(jobId, index, restorable, note);
    }

    // Opens a terminal running `pvai run` or `pvai codex` that continues the
    // conversation. Empty: launched; "fallback": no terminal, `note` says why
    // (the caller restores detached); else a reason to reject.
    std::string launchInTerminal(unsigned jobId, std::size_t index, const restore::Restorable &r, std::string &note)
    {
        const restore::Record &rec = r.record;
        std::vector<std::string> command;
        std::string wrapperId;
        if (rec.assistant == "claude") {
            StartRequest request{rec.cwd, rec.label, restore::restorableArgs(rec.args), rec.conversation, {}};
            if (const std::string problem = claude_->startProblem(request); !problem.empty())
                return problem;
            wrapperId = newSessionId();
            command = {selfExe(), "run", "--id", wrapperId};
            if (!rec.label.empty())
                command.insert(command.end(), {"--name", rec.label});
            command.insert(command.end(), {"--", claude_->program(), "--resume", rec.conversation});
            for (const auto &arg : restore::restorableArgs(rec.args))
                command.push_back(arg);
        } else if (rec.assistant == "codex") {
            command = {selfExe(), "codex", "resume", rec.conversation, "-C", rec.cwd};
        } else {
            note = "no-terminal-for-assistant";
            return "fallback";
        }
        std::string why;
        const auto launch = restore::terminalLaunch(rec.terminal, rec.cwd, command, why);
        if (!launch) {
            note = why;
            return "fallback";
        }
        ChildOptions options;
        options.argv = launch->argv;
        options.search = true;
        options.cwd = launch->cwd;
        options.detach = true;
        options.in = Stdio::null();
        options.out = Stdio::null();
        options.err = Stdio::null();
        options.env = launch->env;
#ifdef _WIN32
        options.newConsole = launch->newConsole;
#endif
        if (spawnChild(options) < 0) {
            note = "launch-failed";
            return "fallback";
        }
        logLine("restore: " + rec.assistant + " " + r.token + " (" + rec.label + "): opening " + launch->terminal);
        launches_.push_back({jobId, index, r, wrapperId, launch->terminal, Clock::now() + restoreLaunchWait()});
        return {};
    }

    // The restored session is up in the terminal that was opened for it.
    void launchShown(PendingLaunch launch, const std::string &sessionId)
    {
        restoreStore_.take(launch.restorable.token);
        restoredNext_[sessionId] = {launch.restorable.record.conversation, false};
        logLine("restore: " + launch.restorable.record.assistant + " " + launch.restorable.token + " is session " + sessionId + " in " + launch.terminal);
        restoreItemDone(launch.job, launch.index,
                        {{"id", launch.restorable.token}, {"ok", true}, {"as", "terminal"}, {"session", sessionId}, {"terminal", launch.terminal}});
    }

    // `stop` for a session `start` answered and whose `pvai run` has not
    // registered yet: the stop wins, the wrapper is told to terminate when it
    // registers (see registerWrapper). false: no such pending start.
    bool stopBeforeRegister(const std::string &id)
    {
        const auto now = Clock::now();
        std::erase_if(starting_, [&](const auto &entry) { return now - entry.second > kStartingGrace; });
        if (!starting_.erase(id))
            return false;
        resuming_.erase(id);
        abandoned_.insert(id);
        logLine(id + ": stopped before its pvai run registered; it is told to end when it does");
        return true;
    }

    // A wrapper registered: whether it is one a terminal was opened for. false: it was given up on.
    bool restoreWrapperRegistered(const std::string &id)
    {
        if (abandoned_.erase(id))
            return false;
        const auto found = std::find_if(launches_.begin(), launches_.end(), [&](const PendingLaunch &l) { return l.wrapperId == id; });
        if (found == launches_.end())
            return true;
        PendingLaunch launch = std::move(*found);
        launches_.erase(found);
        launchShown(std::move(launch), id);
        return true;
    }

    // A `pvai codex` TUI attached: whether it is the one a terminal was opened for.
    void restoreTuiAttached(const json &hello)
    {
        const std::string thread = str(hello, "resume");
        if (thread.empty())
            return;
        const auto found = std::find_if(launches_.begin(), launches_.end(), [&](const PendingLaunch &l) {
            return l.wrapperId.empty() && l.restorable.record.assistant == "codex" && l.restorable.record.conversation == thread;
        });
        if (found == launches_.end())
            return;
        PendingLaunch launch = std::move(*found);
        launches_.erase(found);
        launchShown(std::move(launch), thread);
    }

    void restoreDetached(unsigned jobId, std::size_t index, restore::Restorable r, const std::string &note)
    {
        Backend *chosen = backend(r.record.assistant);
        if (!chosen) {
            restoreStore_.setBusy(r.token, false);
            return restoreItemDone(jobId, index, {{"id", r.token}, {"ok", false}, {"reason", "unknown-assistant"}});
        }
        StartRequest request{r.record.cwd, r.record.label, restore::restorableArgs(r.record.args), r.record.conversation, {}};
        logLine("restore: " + r.record.assistant + " " + r.token + " (" + r.record.label + "): starting detached");
        chosen->start(request, [this, jobId, index, r, note](const std::string &id, const std::string &reason) {
            if (reason.empty()) {
                restoreStore_.take(r.token);
                restoredNext_[id] = {r.record.conversation, true};
                json result = {{"id", r.token}, {"ok", true}, {"as", "detached"}, {"session", id}};
                if (!note.empty()) {
                    result["fellBack"] = true;
                    result["note"] = note;
                }
                return restoreItemDone(jobId, index, std::move(result));
            }
            // A conversation that is not there will not be later either.
            if (reason == "unknown-conversation")
                restoreStore_.take(r.token);
            else
                restoreStore_.setBusy(r.token, false);
            restoreItemDone(jobId, index, {{"id", r.token}, {"ok", false}, {"reason", reason}});
        });
    }

    // ---- `pvai run` and `pvai codex` continuing a restored session (variant B) ----

    // `restore-here`: which conversations of `assistant` in `cwd` an owner who
    // starts a session by hand there could continue: restorables, and sessions
    // a restore started detached that still run.
    void onRestoreHere(Peer *peer, const json &message)
    {
        const std::string assistant = str(message, "assistant");
        const std::string cwd = str(message, "cwd");
        json list = json::array();
        for (const auto &r : restoreStore_.restorables())
            if (!r.busy && r.record.assistant == assistant && r.record.cwd == cwd)
                list.push_back({{"kind", "restorable"}, {"id", r.token}, {"label", r.record.label}, {"conversation", r.record.conversation},
                                {"ran", r.record.ran}});
        for (Session *s : sessions()) {
            const restore::Record *rec = restoreStore_.find(s->id());
            if (rec && rec->restored && s->detached() && s->assistant() == "claude" && assistant == "claude" && s->cwd() == cwd) {
                const std::string conversation = broughtUpOn(*s);
                list.push_back({{"kind", "running"}, {"id", s->id()}, {"label", s->label()}, {"conversation", conversation}, {"ran", "detached"}});
            }
        }
        peer->conn->send({{"type", "restore-here"}, {"candidates", list}});
        peer->conn->closeAfterFlush();
    }

    // `restore-take`: the owner's `pvai run` continues candidate `id`. A
    // restorable leaves the list. A running detached session is ended first
    // (cleanly: the wrapper is told to terminate), and the answer comes when it is gone.
    void onRestoreTake(Peer *peer, const json &message)
    {
        const std::string kind = str(message, "kind");
        const std::string id = str(message, "id");
        auto fail = [&](const std::string &reason) {
            peer->conn->send({{"type", "restore-take"}, {"ok", false}, {"reason", reason}});
            peer->conn->closeAfterFlush();
        };
        if (kind == "restorable") {
            const restore::Restorable *r = restoreStore_.findRestorable(id);
            if (!r || r->busy || r->record.assistant != str(message, "assistant") || r->record.cwd != str(message, "cwd"))
                return fail("unknown");
            const restore::Record rec = r->record;
            restoreStore_.take(id);
            restoreStore_.save();
            logLine("restore: " + rec.assistant + " " + id + " (" + rec.label + ") taken over by a session in the owner's terminal");
            peer->conn->send({{"type", "restore-take"}, {"ok", true}, {"kind", "restorable"}, {"conversation", rec.conversation},
                              {"label", rec.label}});
            peer->conn->closeAfterFlush();
            restoreTell();
            return;
        }
        if (kind != "running")
            return fail("bad-request");
        Session *s = this->session(id);
        const restore::Record *rec = s ? restoreStore_.find(id) : nullptr;
        if (!s || !rec || !rec->restored || !s->detached() || s->assistant() != "claude" || s->cwd() != str(message, "cwd"))
            return fail("unknown");
        const std::string conversation = broughtUpOn(*s);
        if (!s->terminateGracefully())
            return fail("not-supported");
        deliberate_.insert(id);
        peer->deadline.reset(); // this connection waits for the session to end
        logLine("restore: " + id + " (" + s->label() + ") ends to be continued in the owner's terminal");
        takes_.push_back({peer->serial, id, conversation, s->label(), Clock::now() + kTakeWait});
    }

    // ---- Stopping: `pvai daemon stop|restart` ----

    // Queued prompts live in memory only: with any queued the daemon does
    // not stop unless forced, and then it tells every app which went.
    void onShutdown(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        json waiting = json::array(), dropped = json::array();
        for (const Session *session : sessions()) {
            if (session->queued().empty())
                continue;
            waiting.push_back({{"session", session->id()}, {"label", session->label()}, {"queued", session->queued().size()}});
            for (const auto &p : session->queued())
                dropped.push_back({{"session", session->id()}, {"ref", p.ref}, {"text", p.text}});
        }
        if (!dropped.empty() && !message.value("force", false)) {
            rejectWith(peer, ref, "queued", {{"waiting", waiting}});
            return;
        }
        if (!dropped.empty()) {
            logLine("stopping with " + std::to_string(dropped.size()) + " queued prompt(s) dropped");
            broadcast({{"type", "dropped"}, {"prompts", dropped}});
        } else {
            logLine("stopping");
        }
        // Kept prompts do not outlive the daemon.
        dropKept([](const KeptPrompt &) { return true; });
        json wrappers = json::array();
        for (Session *session : sessions())
            if (const auto *claude = dynamic_cast<ClaudeSession *>(session))
                wrappers.push_back(claude->wrapperVersion());
        peer->conn->send({{"type", "shutting-down"}, {"ref", ref}, {"dropped", dropped}, {"wrappers", wrappers}});
        stopping_ = true;
    }

    // ---- Peers: the sessions on other hosts, as the app knows them ----

    // The app's whole list, replacing the last one; kept in memory only.
    void onPeers(const json &message)
    {
        otherHosts_ = json::array();
        const std::string self = oneLine(message.value("self", ""), 64);
        peersSelf_ = goodTarget(self) && self.find('/') == std::string::npos ? self : "";
        if (message.contains("peers") && message["peers"].is_array())
            for (const auto &entry : message["peers"]) {
                if (!entry.is_object() || otherHosts_.size() >= kMaxOtherSessions)
                    continue;
                const std::string host = oneLine(entry.value("host", ""), 64);
                const std::string id = oneLine(entry.value("session", ""), 128);
                if (host.find('/') != std::string::npos || !goodSender(id.empty() ? host : host + "/" + id))
                    continue;
                json other = {{"host", host}, {"session", id}};
                for (const auto &[key, max] : {std::pair{"label", 64}, {"assistant", 16}, {"state", 16}, {"cwd", 512}})
                    if (entry.contains(key) && entry[key].is_string())
                        other[key] = oneLine(entry[key].get<std::string>(), max);
                // What the app knows of reachability; a field of the wrong type is dropped.
                if (entry.contains("offline") && entry["offline"].is_boolean())
                    other["offline"] = entry["offline"].get<bool>();
                if (entry.contains("seenAt") && entry["seenAt"].is_number() && entry["seenAt"].get<double>() > 0)
                    other["seenAt"] = static_cast<long long>(entry["seenAt"].get<double>());
                otherHosts_.push_back(other);
            }
        peersAt_ = static_cast<long long>(std::time(nullptr));
    }

    json peerListMessage()
    {
        json local = json::array();
        for (const Session *session : sessions())
            local.push_back({{"session", session->id()}, {"label", session->label()}, {"assistant", session->assistant()},
                             {"state", session->state()}, {"cwd", session->cwd()}});
        return {{"type", "peerList"}, {"self", peersSelf_.empty() ? hostName() : peersSelf_}, {"local", local},
                {"peers", otherHosts_}, {"at", peersAt_ ? json(peersAt_) : json()}};
    }

    void onDismiss(Peer *peer, const json &message)
    {
        const std::string id = message.value("proposal", "");
        const bool had = std::erase_if(proposals_, [&](const Proposal &p) { return p.id == id; }) > 0;
        if (had) {
            discardDir(outboxDir(id)); // a download already streaming goes on from its open descriptor
            broadcast(proposalsMessage());
        }
        const std::string by = "\"" + answerer(*peer) + "\"";
        if (!goodProposalId(id))
            logLine("dismiss of a proposal with a bad id");
        else if (had)
            logLine("proposal " + id + " dismissed by " + by);
        else
            logLine("proposal " + id + ": dismiss of one that is not here (by " + by + ")");
        peer->conn->send({{"type", "dismissed"}, {"ref", member(message, "ref")}, {"proposal", id}});
    }

    void expireProposals()
    {
        const auto now = Clock::now();
        if (std::any_of(proposals_.begin(), proposals_.end(), [&](const Proposal &p) { return now >= p.expires; })) {
            for (const auto &p : proposals_)
                if (now >= p.expires)
                    discardDir(outboxDir(p.id));
            std::erase_if(proposals_, [&](const Proposal &p) { return now >= p.expires; });
            broadcast(proposalsMessage());
        }
        std::erase_if(proposalTimes_, [&](const auto &entry) {
            return entry.second.empty() || now - entry.second.back() >= std::chrono::minutes(1);
        });
    }

    json proposalsMessage() const
    {
        json list = json::array();
        for (const auto &p : proposals_) {
            json files = json::array();
            for (const auto &f : p.files)
                files.push_back({{"id", f.id}, {"name", f.name}, {"size", f.size}, {"sha256", f.sha256}, {"source", f.source}});
            list.push_back({{"id", p.id}, {"from", p.from}, {"fromLabel", p.fromLabel}, {"to", p.to}, {"text", p.text},
                            {"replyTo", p.replyTo.empty() ? json() : json(p.replyTo)}, {"at", p.at}, {"files", files}});
        }
        return {{"type", "proposals"}, {"proposals", list}};
    }


    // Announces the host on the local network while direct access listens.
    mdns::Announcer mdns_{[](const std::string &text) { logLine(text); }};

    int nextTimeout() const
    {
        std::optional<Clock::time_point> next;
        auto take = [&](std::optional<Clock::time_point> at) {
            if (at && (!next || *at < *next))
                next = at;
        };
        for (const auto &[id, session] : sessions_)
            take(session->deadline());
        for (const auto &backend : backends_)
            take(backend->deadline());
        for (const auto &job : jobs_)
            take(job.ended ? Clock::now() + std::chrono::milliseconds(20) : job.deadline);
        take(setup_->deadline());
        for (const auto &step : forceStops_)
            take(step.at);
        if (hashing())
            take(Clock::now());
        take(directDeadline());
        take(mdns_.deadline());
        take(shareDeadline());
        for (const auto &paused : fdPaused_)
            take(paused.second);
        if (!kept_.empty())
            take(kept_.front().expires);
        take(restoreDeadline());
        take(nextSweep_);
        take(nextStaleSweep_);
        if (!next)
            return -1;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(*next - Clock::now()).count();
        return static_cast<int>(std::max<long long>(0, ms));
    }

    Peer *peerBySerial(unsigned long long serial)
    {
        for (auto &peer : peers_)
            if (peer->serial == serial)
                return peer.get();
        return nullptr;
    }

    json sessionsMessage()
    {
        json list = json::array();
        for (Session *session : sessions())
            list.push_back(session->describe());
        return {{"type", "sessions"}, {"sessions", list}};
    }

    // ---- The support report (PROTOCOL.md, "Support report") ----

    // What only the daemon knows is gathered here; the log, which is read from
    // a file or from journalctl, comes from a helper with a time limit.
    void onReport(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        if (reporting_)
            return rejectWith(peer, ref, "busy");
        reporting_ = true;
        json sections = json::array();
        const auto section = [&](const char *id, const char *title, const std::function<std::string()> &text) {
            std::string body;
            try {
                body = text();
            } catch (const std::exception &e) {
                body = std::string("this section could not be read: ") + e.what();
            }
            sections.push_back(reportSection(id, title, body));
        };
        section("system", "System", [&] { return systemText(exe_); });
        section("service", "Service", [&] { return serviceText(reportService()); });
        section("assistants", "Assistants", [&] {
            std::vector<ReportAssistant> list;
            for (const auto &backend : backends_)
                list.push_back({backend->title(), backend->installedHere(), backend->installed(), backend->program(), backend->loggedIn()});
            return assistantsText(list);
        });
        section("access", "Access", [&] {
            const auto now = Clock::now();
            invitesOpen(); // drops the ones that ran out
            ReportAccess access;
            access.blocked = lockout_.blockedCount(now);
            access.pairing = window_ && now < window_->until;
            access.invitation = !invites_.empty();
            return accessText(access);
        });
        const std::vector<std::string> homes = reportHomes();
        forkJob(
            [unit = journal_, homes] {
                // Tests: a helper that takes its time (`busy`, the time limit).
                if (const char *wait = std::getenv("PVAI_TEST_REPORT_DELAY_MS"))
                    std::this_thread::sleep_for(std::chrono::milliseconds(std::atol(wait)));
                return logText(unit, homes);
            },
            std::chrono::seconds(12),
            [this, serial = peer->serial, ref, sections, homes](int status, const std::string &output) {
                reporting_ = false;
                if (Peer *asker = peerBySerial(serial))
                    asker->conn->send(reportAnswer(ref, sections, status == 0 ? output : "the log could not be read in time", homes));
            },
            kReportLogBytes + 1024);
    }

    static bool stderrIsTerminal()
    {
#ifdef _WIN32
        // Not isatty(2): in pvaiw.exe, started without standard handles,
        // descriptor 2 is not stderr, and isatty() says yes to it.
        DWORD mode = 0;
        return GetConsoleMode(GetStdHandle(STD_ERROR_HANDLE), &mode) != 0;
#else
        return ::isatty(2) != 0;
#endif
    }

    ReportService reportService()
    {
        checkInstalled(); // the version of a changed file comes with a later report
        ReportService service;
        service.running = true;
        service.since = since_;
        if (journal_)
            service.startedBy = std::string(journal_->user ? "systemd user unit " : "systemd unit ") + journal_->unit;
        else if (const char *label = std::getenv("XPC_SERVICE_NAME"); label && std::string(label) == "com.phisys.pvai")
            service.startedBy = "LaunchAgent " + std::string(label);
        else if (startedByTask())
            service.startedBy = "Windows logon task";
        else if (stderrIsTerminal())
            service.startedBy = "by hand, in a terminal";
        else
            service.startedBy = "not by a service that can be told (by a pvai command, an app, or by hand)";
        service.protocol = kProtocol;
        service.appPort = tcpFd_ >= 0 ? "127.0.0.1:" + std::to_string(port_) : "not held (apps use the socket)";
        if (direct_.fd >= 0)
            service.direct = "direct access on " + listenSpec_ + (direct_.loopback >= 0 ? " and 127.0.0.1" : "")
                + (listenDefault_ ? " (default: this computer only)" : "");
        else if (listenSpec_.empty())
            service.direct = "direct access is off";
        else
            service.direct = "direct access is off: it cannot listen on " + listenSpec_
                + (listenError_.empty() ? std::string() : " (" + listenError_ + ")");
        service.installed = installedVersion_;
        for (const Session *s : sessions())
            service.sessions.push_back({s->id(), s->assistant(), s->state(), s->cwd()});
        return service;
    }

    // ---- Direct access: TLS listener, devices, pairing (PROTOCOL.md) ----

    static void logLine(const std::string &text)
    {
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
        ::localtime_r(&now, &tm);
        char stamp[32];
        std::strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tm);
        // The one place every line passes: what a peer sent cannot start a line or steer a terminal.
        std::fprintf(stderr, "%s pvai daemon: %s\n", stamp, printableLine(text).c_str());
        std::fflush(stderr);
    }

    static long long unixNow()
    {
        return static_cast<long long>(std::time(nullptr));
    }

    // ~/.config/pvai/listen: "ADDR:PORT" (IPv6 as [ADDR]:PORT) or off, and
    // no-announce (see ListenSetting); nothing chosen: this computer only (the
    // demo host: off). Read again on every `listen` request, so a change needs
    // no restart.
    void loadListen()
    {
        const ListenSetting setting = readListenSetting(configDir() + "/listen");
        const bool byDefault = setting.spec.empty() && !setting.off && !demo_;
        const std::string spec = byDefault ? defaultListenSpec(port_) : setting.spec;
        listenDefault_ = byDefault && !spec.empty();
        if (!listenDefault_)
            defaultBusy_ = false;
        announce_ = setting.announce && !demo_; // the demo host is never announced on the network
        if (spec == listenSpec_ && (spec.empty() || direct_.fd >= 0)) {
            announceNow(); // only the announce flag may have changed
            return;
        }
        listenError_.clear();
        if (direct_.fd >= 0) {
            sys::close(direct_.fd);
            direct_.fd = -1;
            if (direct_.loopback >= 0) {
                sys::close(direct_.loopback);
                direct_.loopback = -1;
            }
            mdns_.stop();
            logLine("direct access off" + (listenSpec_.empty() ? "" : " (was " + listenSpec_ + ")"));
        }
        listenSpec_ = spec;
        if (spec.empty())
            return;
        std::string address;
        int port = 0;
        if (!parseListen(spec, address, port)) {
            listenError_ = "cannot read the setting";
            logLine("direct access: cannot read listen setting \"" + spec + "\"");
            return;
        }
        if (!tls_) {
            tls_ = std::make_unique<TlsServer>([this](const std::string &print, bool tls12) { return admit(print, tls12); },
                                               [this] { return tls12Possible(); });
            if (!tls_->ready()) {
                listenError_ = "no TLS identity in " + configDir();
                logLine("direct access: no TLS identity in " + configDir());
                tls_.reset();
                return;
            }
        }
        direct_.fd = listenAny(address, port);
        if (direct_.fd < 0) {
            if (errno == EADDRINUSE && listenDefault_) {
                listenError_ = "port " + std::to_string(port) + " on " + address + " is in use";
                if (!defaultBusy_)
                    logLine("direct access (default, this computer only): " + listenError_ + "; not listening");
                defaultBusy_ = true;
            } else if (errno == EADDRINUSE) {
                const std::string shown = address.find(':') == std::string::npos ? address : "[" + address + "]";
                listenError_ = "port " + std::to_string(port) + " on " + address + " is in use (another user's daemon?); choose another port with pvai listen "
                               + shown + ":PORT";
                logLine("direct access: " + listenError_);
            } else {
                listenError_ = std::strerror(errno);
                logLine("direct access: cannot listen on " + spec + ": " + listenError_);
            }
            return;
        }
        setNonBlocking(direct_.fd);
        direct_.address = address;
        direct_.port = port;
        defaultBusy_ = false;
        logLine("direct access on " + spec + ", fingerprint " + tls_->fingerprint() + ", P-256 fingerprint " + (tls_->fingerprint2().empty() ? std::string("none") : tls_->fingerprint2()));
        // The app on this computer finds the host at 127.0.0.1 whatever single address was chosen.
        if (needsLoopbackBeside(address)) {
            direct_.loopback = listenAny("127.0.0.1", port);
            if (direct_.loopback < 0)
                logLine("direct access: cannot also listen on 127.0.0.1:" + std::to_string(port) + ": " + std::strerror(errno));
            else
                setNonBlocking(direct_.loopback);
        }
        announceNow();
    }

    // The announcement follows the setting: on while direct access listens and
    // announcing is on; off (with the goodbye) otherwise. Already running stays as it is.
    void announceNow()
    {
        if (direct_.fd < 0 || !announce_ || isLoopbackBind(direct_.address)) {
            if (mdns_.active())
                logLine("mdns: announcing off");
            mdns_.stop();
        } else if (!mdns_.active() || announcedPair_ != pairAnnounced() || announcedTo_ != pairAnnouncedTo()) {
            if (!mdns_.active())
                logLine("announcing on the local network");
            announcedPair_ = pairAnnounced();
            announcedTo_ = pairAnnouncedTo();
            mdns_.start(mdns::makeService(hostName(), direct_.port, tls_->fingerprint(), tls_->fingerprint2(), kVersion, announcedPair_, announcedTo_),
                        direct_.address);
        }
    }

    // `pair=1` in the TXT record: a window is open and a `pvai pair` waits in it.
    bool pairAnnounced() const { return window_ && window_->waiter && Clock::now() < window_->until; }
    // `to=`, while that is so.
    std::string pairAnnouncedTo() const { return pairAnnounced() ? window_->to : std::string(); }

    // The label a paired device is stored under: in a window of `pair --to` the
    // computer's name goes with what the app calls itself.
    std::string deviceLabel(const std::string &name) const
    {
        return window_ && !window_->to.empty() ? cleanName(name + " (" + window_->to + ")") : name;
    }

    // The window ends: a request in it is refused, the announcement follows.
    void closeWindow()
    {
        if (attempt_ && !attempt_->screen) {
            const PairAttempt gone = *attempt_;
            attempt_.reset();
            if (Peer *app = peerBySerial(gone.app)) {
                rejectUnnumbered(app, "no-window");
                app->conn->closeAfterFlush();
            }
        }
        window_.reset();
        announceNow();
    }

    static bool parseListen(const std::string &spec, std::string &address, int &port)
    {
        std::string portText;
        if (!spec.empty() && spec[0] == '[') {
            const auto close = spec.find(']');
            if (close == std::string::npos)
                return false;
            address = spec.substr(1, close - 1);
            if (close + 1 < spec.size()) {
                if (spec[close + 1] != ':')
                    return false;
                portText = spec.substr(close + 2);
            }
        } else {
            const auto colon = spec.rfind(':');
            address = colon == std::string::npos ? spec : spec.substr(0, colon);
            if (colon != std::string::npos)
                portText = spec.substr(colon + 1);
        }
        port = kDirectPort;
        if (!portText.empty()) {
            char *end = nullptr;
            const long value = std::strtol(portText.c_str(), &end, 10);
            if (*end || value < 1 || value > 65535)
                return false;
            port = static_cast<int>(value);
        }
        in6_addr probe6;
        in_addr probe4;
        return ::inet_pton(AF_INET, address.c_str(), &probe4) == 1 || ::inet_pton(AF_INET6, address.c_str(), &probe6) == 1;
    }

    static int listenAny(const std::string &address, int port)
    {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_NUMERICHOST | AI_PASSIVE;
        addrinfo *found = nullptr;
        if (::getaddrinfo(address.c_str(), std::to_string(port).c_str(), &hints, &found) != 0 || !found)
            return -1;
        const int fd = sys::socket(found->ai_family, SOCK_STREAM, 0);
        if (fd >= 0) {
            setCloseOnExec(fd);
            const int one = 1;
#ifdef _WIN32
            // SO_REUSEADDR on Windows lets another process bind the same port
            // and take the app's connections: exclusive use, as on POSIX.
            sys::setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof one);
#else
            sys::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
            // At boot the address may not be up yet; bind to it anyway.
#ifdef IP_FREEBIND
            if (found->ai_family == AF_INET)
                sys::setsockopt(fd, IPPROTO_IP, IP_FREEBIND, &one, sizeof one);
#endif
#ifdef IPV6_FREEBIND
            if (found->ai_family == AF_INET6)
                sys::setsockopt(fd, IPPROTO_IPV6, IPV6_FREEBIND, &one, sizeof one);
#endif
            if (sys::bind(fd, found->ai_addr, found->ai_addrlen) != 0 || sys::listen(fd, 16) != 0) {
                const int saved = errno;
                sys::close(fd);
                ::freeaddrinfo(found);
                errno = saved;
                return -1;
            }
        }
        ::freeaddrinfo(found);
        return fd;
    }

    struct Admitted {
        std::string print;
        Device device;
        Clock::time_point at;
    };
    std::optional<Admitted> admitted_;

    // Whether the address of the handshake being stepped is blocked: admit()
    // runs inside that step and gets only the certificate.
    bool admitBlocked_ = false;
    bool admitScreen_ = false; // the same: it may ask on the screen
    bool admitLocal_ = false;  // the same: it is this computer (not on a demo host)
    bool admitHere_ = false;   // the same: it is this computer, demo host or not

    // Whether a device at `address` may ask to pair without a window.
    bool mayAskOnScreen(const std::string &address) const
    {
        return !demo_ && isThisComputer(address) && confirmerAvailable();
    }

    // Whether the address of the handshake being stepped may pair now.
    bool pairingPossible()
    {
        return !admitBlocked_ && ((window_ && Clock::now() < window_->until) || invitesOpen() || admitScreen_);
    }

    // The same for this certificate, unknown here: one refused too often from
    // this computer may not pair, as if its address were blocked.
    bool mayPair(const std::string &print)
    {
        return pairingPossible() && !(admitHere_ && unknownHere_.blocked(print, Clock::now()));
    }

    // A ClientHello without TLS 1.3 gets further only when somebody could use
    // it: a device with the mark, one that may pair now, or an app on this
    // computer, which looks which ALPN name is chosen (in the ServerHello).
    bool tls12Possible()
    {
        if (admitLocal_ || pairingPossible())
            return true;
        const auto devices = Devices(devicesPath()).load();
        return std::any_of(devices.begin(), devices.end(), [](const Device &d) { return d.tls12; });
    }

    // In the handshake: a paired device (over TLS 1.2 only with the mark), or,
    // from an address that is not blocked, anyone while pairing is possible. A
    // paired device without the mark that comes over TLS 1.2 counts as anyone.
    bool admit(const std::string &print, bool tls12)
    {
        if (const auto device = Devices(devicesPath()).find(print)) {
            if (tls12 && !device->tls12) {
                admitted_.reset(); // no login
                if (mayPair(print))
                    return true; // to pair again, which sets the mark
                refusedPrint_ = print;
                refusedUnmarked_ = true;
                return false;
            }
            admitted_ = {print, *device, Clock::now()};
            return true;
        }
        const bool admitted = mayPair(print);
        if (!admitted)
            refusedPrint_ = print;
        return admitted;
    }

    static std::string peerAddress(const sockaddr_storage &address)
    {
        char text[INET6_ADDRSTRLEN] = "?";
        if (address.ss_family == AF_INET)
            ::inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in &>(address).sin_addr, text, sizeof text);
        else if (address.ss_family == AF_INET6)
            ::inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6 &>(address).sin6_addr, text, sizeof text);
        return text;
    }

    void acceptDirect(int listener)
    {
        sockaddr_storage from{};
        socklen_t length = sizeof from;
        const int fd = sys::accept(listener, reinterpret_cast<sockaddr *>(&from), &length);
        if (fd < 0) {
            pauseOnFdLimit(listener);
            return;
        }
        const std::string address = peerAddress(from);
        // Counted as the lockout counts: an IPv6 host has a whole /64 to come from.
        const std::string source = sourceKey(address);
        const auto fromThere = std::count_if(handshakes_.begin(), handshakes_.end(), [&](const Handshake &h) { return sourceKey(h.address) == source; });
        const auto direct = std::count_if(peers_.begin(), peers_.end(), [](const auto &p) { return p->ssl != nullptr; });
        if (!tls_ || handshakes_.size() >= kMaxHandshakes || static_cast<std::size_t>(fromThere) >= kMaxHandshakesPerAddress
            || static_cast<std::size_t>(direct) >= kMaxDirectPeers) {
            sys::close(fd);
            return;
        }
        keepAlive(fd);
        auto accept = std::make_unique<TlsAccept>(tls_->context(), fd);
        if (!demo_ && isThisComputer(address))
            accept->fromThisComputer();
        if (mayAskOnScreen(address))
            accept->offerScreen();
        else if (!demo_ && isThisComputer(address))
            accept->offerNoScreen();
        handshakes_.push_back({std::move(accept), address, Clock::now() + preAuth()});
    }

    // A refused direct access: the daemon's log, and one line for fail2ban
    // in the system log (ident pvai, facility auth):
    // "rejected <address>: <reason>", the reason one of a fixed few words,
    // never a fingerprint or anything the client sent. Nothing is said or
    // counted while the address is blocked. `unknown`: the certificate of an
    // unknown device. All programs on this computer come from one address, so
    // from there it is counted instead of the address: one that keeps knocking
    // shuts out only itself.
    void directFailure(const std::string &address, const std::string &reason, const std::string &detail = {},
                       const std::string &unknown = {})
    {
        if (lockout_.blocked(address, Clock::now()))
            return;
        const bool byCertificate = !unknown.empty() && isThisComputer(address);
        Lockout &lockout = byCertificate ? unknownHere_ : lockout_;
        const std::string &source = byCertificate ? unknown : address;
        if (lockout.blocked(source, Clock::now()))
            return;
        logLine(address + ": rejected: " + reason + (detail.empty() ? "" : " (" + detail + ")"));
#ifndef _WIN32 // no system log for fail2ban on Windows: the daemon's log has the line
        ::syslog(LOG_NOTICE, "rejected %s: %s", address.c_str(), reason.c_str());
#endif
        if (lockout.fail(source, Clock::now())) {
            logLine(address + (byCertificate ? ": an unknown certificate is blocked after repeated refusals" : ": blocked after repeated failures"));
#ifndef _WIN32
            ::syslog(LOG_NOTICE, byCertificate ? "blocked a certificate from %s: repeated failures" : "blocked %s: repeated failures",
                     address.c_str());
#endif
        }
    }

    // An unknown certificate refused: counted, unless its device was revoked
    // lately (it reconnects by itself and must be able to pair again).
    void refuseUnknown(const std::string &address, const std::string &fingerprint, const std::string &detail = {})
    {
        const auto now = Clock::now();
        if (!revoked_.contains(fingerprint, now))
            directFailure(address, "unknown device", detail, fingerprint);
        else if (!lockout_.blocked(address, now) && revoked_.note(fingerprint, now))
            logLine(address + ": revoked device, refused (pair it again)");
    }

    // A handshake that throws is closed, nothing else.
    void shakeHands(Handshake &h)
    {
        bool failed = true;
        guarded("handshake of " + h.address, [&] {
            testThrow("handshake");
            stepHandshake(h);
            failed = false;
        });
        if (failed)
            h.done = true;
    }

    // The alert is on its way; the socket is closed when the client has closed
    // its side, or a moment later.
    void closeRefused(Handshake &h)
    {
        if (refused_.size() >= kMaxRefused)
            return; // the handshake closes it, at once
        const int fd = h.accept->release();
        if (fd < 0)
            return;
        sys::shutdown(fd, SHUT_WR);
        refused_.push_back({fd, Clock::now() + kRefusedDrain});
    }

    // Drops what refused clients still send (`ready`: the sockets poll named),
    // and closes those that ended, sent too much or ran out of time.
    void drainRefused(const std::vector<int> &ready)
    {
        const auto now = Clock::now();
        std::erase_if(refused_, [&](Refused &r) {
            bool over = now >= r.deadline;
            if (!over && std::find(ready.begin(), ready.end(), r.fd) != ready.end()) {
                char buffer[4096];
                const ssize_t n = sys::read(r.fd, buffer, sizeof buffer); // one read a pass: it polls again
                if (n > 0)
                    over = (r.dropped += static_cast<std::size_t>(n)) >= kMaxRefusedDrain;
                else
                    over = n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
            }
            if (over)
                sys::close(r.fd);
            return over;
        });
    }

    void stepHandshake(Handshake &h)
    {
        admitBlocked_ = lockout_.blocked(h.address, Clock::now());
        admitScreen_ = mayAskOnScreen(h.address);
        admitLocal_ = !demo_ && isThisComputer(h.address);
        admitHere_ = isThisComputer(h.address);
        refusedPrint_.clear();
        refusedUnmarked_ = false;
        switch (h.accept->step()) {
        case TlsAccept::Step::Again:
            return;
        case TlsAccept::Step::Probe:
            // No certificate, so no device and nobody to pair: it is told
            // nothing, nothing it sends is read as protocol, and it counts not.
            h.accept->closeNotify();
            closeRefused(h);
            h.done = true;
            return;
        case TlsAccept::Step::Failed: {
            // Our verify callback refused the certificate: not a paired
            // device (and no window open); none at all; else TLS itself.
            const std::string error = h.accept->error();
            closeRefused(h);
            // TLS 1.2 where nobody here could use it: said, not counted, and at
            // most once a minute, as an app may come back again and again.
            if (h.accept->gated()) {
                if (const auto now = Clock::now(); !lockout_.blocked(h.address, now) && now >= nextGateNote_) {
                    nextGateNote_ = now + std::chrono::minutes(1);
                    logLine(h.address + ": TLS 1.2 refused: no paired device uses it and none may pair now");
                }
                h.done = true;
                return;
            }
            const char *reason = error.find("certificate verify failed") != std::string::npos ? "unknown device"
                               : error.find("did not return a certificate") != std::string::npos || error.find("certificate required") != std::string::npos
                                   ? "no client certificate"
                                   : "handshake failed";
            // From this computer nothing is counted before a certificate was
            // shown. A program that only looks whether pvai answers (it shows
            // none, or goes away) is not even a line in the log.
            if (isThisComputer(h.address) && !h.accept->sawCertificate()) {
                if (std::strcmp(reason, "no client certificate") != 0 && !h.accept->clientLeft() && !lockout_.blocked(h.address, Clock::now()))
                    logLine(h.address + ": rejected: " + reason + " (" + error + ")");
                h.done = true;
                return;
            }
            if (std::strcmp(reason, "unknown device") == 0)
                refuseUnknown(h.address, refusedPrint_,
                              refusedUnmarked_ ? "known device over TLS 1.2 without the mark" : error);
            else
                directFailure(h.address, reason, error);
            h.done = true;
            return;
        }
        case TlsAccept::Step::Done:
            break;
        }
        h.done = true;
        const std::string print = h.accept->peerFingerprint();
        auto peer = std::make_unique<Peer>();
        peer->serial = ++serial_;
        peer->tcp = true;
        peer->address = h.address;
        peer->tls12 = h.accept->tls12();
        auto stream = h.accept->take();
        peer->ssl = stream->ssl();
        peer->conn = std::make_unique<Conn>(std::move(stream));
        // The handshake just looked the device up: that answer counts, so
        // the file is parsed once per login.
        std::optional<Device> device;
        if (admitted_ && admitted_->print == print && Clock::now() - admitted_->at < std::chrono::seconds(10))
            device = admitted_->device;
        else
            device = Devices(devicesPath()).find(print);
        admitted_.reset();
        // Over TLS 1.2 without the mark it is no login: it may only pair again.
        const bool unmarked = device && peer->tls12 && !device->tls12;
        if (unmarked)
            device.reset();
        if (device) {
            peer->device = print;
            peer->deviceName = device->name;
            peer->guest = device->guest.has_value();
            peer->deadline = Clock::now() + preAuth(); // a login without a hello is no connection to keep
            // lastSeen is written at most once a minute per device.
            if (unixNow() - device->lastSeen >= 60)
                Devices(devicesPath()).seen(print, unixNow());
            logLine(h.address + ": login of \"" + device->name + "\""
                    + (device->guest ? " (guest of " + device->guest->session + ")" : std::string())
                    + (peer->tls12 ? " (TLS 1.2)" : ""));
            // It does TLS 1.3, so it needs 1.2 no longer (Schannel on Windows 10 cannot do 1.3).
            if (!peer->tls12 && device->tls12) {
                Devices(devicesPath()).dropTls12(print);
                logLine(h.address + ": \"" + device->name + "\" came with TLS 1.3, TLS 1.2 is off for it");
            }
        } else if ((window_ && Clock::now() < window_->until) || invitesOpen() || mayAskOnScreen(h.address)) {
            peer->pairing = print;
            peer->deadline = h.deadline;
            peer->conn->setMaxLine(kPairLineMax);
            logLine(h.address + ": pairing attempt");
        } else {
            refuseUnknown(h.address, print, unmarked ? "known device over TLS 1.2 without the mark" : "the pairing window closed");
            return;
        }
        peers_.push_back(std::move(peer));
    }

    // The one line a client in a pairing window sends.
    void onPair(Peer *peer, const json &message)
    {
        // Pairing by comparison code: the one request, then one answer.
        if (attempt_ && attempt_->app == peer->serial) {
            onCompareAnswer(peer, stringAt(message, "type"));
            return;
        }
        if (stringAt(message, "type") == "pair-request") {
            onPairRequest(peer, message);
            return;
        }
        peer->conn->closeAfterFlush();
        auto reject = [&](const char *reason) { rejectUnnumbered(peer, reason); };
        const bool windowOpen = window_ && Clock::now() < window_->until;
        // A `hello` is a device that does not know it is unknown here (revoked,
        // say) and reconnects by itself: no guess at a code.
        if (stringAt(message, "type") == "hello") {
            reject("unknown-device");
            if (!windowOpen && !invitesOpen())
                refuseUnknown(peer->address, peer->pairing); // let in only to ask on the screen
            else if (helloNotes_ < kMaxHelloNotes) {
                ++helloNotes_;
                logLine(peer->address + ": unknown device (says hello while pairing is open; pair it again)");
            }
            return;
        }
        if (!windowOpen && !invitesOpen()) {
            reject("no-window");
            directFailure(peer->address, "no pairing window");
            return;
        }
        const auto request = parsePair(message);
        const std::string exporter = peer->ssl ? pairExporter(peer->ssl) : std::string();
        // The proof is keyed with the 16 bytes the code encodes.
        auto proves = [&](const std::string &code) {
            const auto key = base32Decode(code);
            return request && key && !exporter.empty() && sameSecret(hmacHex(*key, exporter), request->proof);
        };
        // An invitation to a session (one device, one use).
        for (auto it = invites_.begin(); it != invites_.end(); ++it)
            if (proves(it->code)) {
                const Invite invite = *it;
                invites_.erase(it);
                pairGuest(peer, *request, invite);
                return;
            }
        if (!windowOpen) {
            // Only invitations are open: a wrong proof costs the sender its
            // address, and the invitations stay (a passer-by must not spend them).
            reject("bad-proof");
            directFailure(peer->address, "bad proof");
            return;
        }
        if (!proves(window_->code)) {
            reject("bad-proof");
            directFailure(peer->address, "bad proof");
            wrongProof();
            return;
        }
        const unsigned long long waiter = window_->waiter;
        const std::string label = deviceLabel(request->name);
        closeWindow();
        if (!Devices(devicesPath()).add({peer->pairing, label, unixNow(), 0, std::nullopt, peer->tls12})) {
            logLine(peer->address + ": pairing \"" + label + "\" failed: cannot write " + devicesPath());
            peer->conn->send({{"type", "error"}, {"code", "save-failed"}, {"text", "the device list could not be written"}});
            notifyWaiter(waiter, {{"type", "error"}, {"code", "save-failed"}, {"text", "the device list could not be written"}});
            return;
        }
        peer->conn->send({{"type", "paired"}, {"host", hostName()}, {"fingerprint", peer->pairing}});
        logLine(peer->address + ": paired \"" + label + "\" " + peer->pairing);
        notifyWaiter(waiter, {{"type", "pair-done"}, {"device", label}, {"fingerprint", peer->pairing}});
    }

    // The code has 128 bits: the limit only ends a flood.
    void wrongProof()
    {
        if (!window_ || ++window_->wrong < kMaxWrongProofs)
            return;
        const unsigned long long waiter = window_->waiter;
        closeWindow();
        logLine("pairing window closed: too many wrong proofs");
        notifyWaiter(waiter, {{"type", "pair-closed"}, {"reason", "bad-proof"}});
    }

    // `pair-request`: a device asks to pair; both sides get the comparison code.
    void onPairRequest(Peer *peer, const json &message)
    {
        auto refuse = [&](const char *reason) {
            rejectUnnumbered(peer, reason);
            peer->conn->closeAfterFlush();
        };
        // From this computer the dialog on the screen is the way, also while a
        // `pvai pair` waits: its window is for other devices.
        if (mayAskOnScreen(peer->address)) {
            askOnScreen(peer, message);
            return;
        }
        Peer *terminal = window_ && window_->waiter && Clock::now() < window_->until ? peerBySerial(window_->waiter) : nullptr;
        if (!terminal) {
            refuse("no-window");
            logLine(peer->address + ": comparison request without a waiting `pvai pair`");
            return;
        }
        if (!isLocalAddress(peer->address)) {
            refuse("not-local");
            logLine(peer->address + ": comparison request from a non-local address");
            return;
        }
        if (attempt_) {
            refuse("busy");
            return;
        }
        const std::string code = peer->ssl ? pairCompareCode(peer->ssl) : std::string();
        if (code.empty()) {
            refuse("no-window");
            return;
        }
        if (window_->requests >= kMaxRequests || window_->requestsFrom[peer->address] >= kMaxRequestsPerAddress) {
            refuse("no-window"); // a new `pvai pair` starts over
            logLine(peer->address + ": too many comparison requests in this window");
            return;
        }
        ++window_->requests;
        ++window_->requestsFrom[peer->address];
        const std::string name = cleanName(stringAt(message, "name"));
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(compareTime() + std::chrono::milliseconds(999));
        attempt_ = PairAttempt{peer->serial, name, code, peer->address, Clock::now() + compareTime(), false, false};
        peer->deadline = attempt_->deadline + std::chrono::seconds(5); // the attempt's own timeout comes first
        peer->conn->setMaxLine(kCompareLineMax);
        peer->conn->send({{"type", "pair-compare"}, {"code", code}, {"seconds", seconds.count()}});
        terminal->conn->send({{"type", "pair-request"}, {"name", name}, {"code", code}, {"address", peer->address}});
        logLine(peer->address + ": asks to pair as \"" + name + "\" by comparison code");
    }

    // A comparison request from this computer: a dialog on the screen stands in
    // for the terminal (confirm.h). No window.
    void askOnScreen(Peer *peer, const json &message)
    {
        auto refuse = [&](const char *reason) {
            rejectUnnumbered(peer, reason);
            peer->conn->closeAfterFlush();
        };
        if (attempt_) {
            refuse("busy");
            return;
        }
        const std::string code = peer->ssl ? pairCompareCode(peer->ssl) : std::string();
        if (code.empty()) {
            refuse("no-window");
            return;
        }
        const auto now = Clock::now();
        while (!screenRequests_.empty() && now - screenRequests_.front() >= kScreenRequestSpan)
            screenRequests_.pop_front();
        if (screenRequests_.size() >= static_cast<std::size_t>(kMaxScreenRequests)) {
            refuse("too-many");
            logLine(peer->address + ": too many comparison requests asked on the screen");
            return;
        }
        screenRequests_.push_back(now);
        const std::string name = cleanName(stringAt(message, "name"));
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(compareTime() + std::chrono::milliseconds(999));
        attempt_ = PairAttempt{peer->serial, name, code, peer->address, now + compareTime(), false, false, true};
        peer->deadline = attempt_->deadline + std::chrono::seconds(5);
        peer->conn->setMaxLine(kCompareLineMax);
        // `user`: another user's app on this computer reaches this daemon too.
        peer->conn->send({{"type", "pair-compare"}, {"code", code}, {"seconds", seconds.count()}, {"user", userName()}});
        logLine(peer->address + ": asks to pair as \"" + name + "\" by comparison code (asked on the screen)");
        const ConfirmerCommand command = confirmerCommand(exe_, name, code, seconds.count());
        const unsigned long long app = peer->serial;
        const pid_t pid = startConfirmer(command.program, command.args, compareTime() + std::chrono::seconds(5),
                                         [this, app](int status, const std::string &) { onScreenAnswer(app, status); });
        if (pid < 0)
            refuseAttempt("denied");
        else
            attempt_->confirmer = pid;
    }

    // The dialog's process ended: 0 allows.
    void onScreenAnswer(unsigned long long app, int status)
    {
        if (!attempt_ || !attempt_->screen || attempt_->app != app)
            return; // the attempt ended first
        attempt_->confirmer = 0;
        if (Clock::now() >= attempt_->deadline) {
            refuseAttempt("timeout");
        } else if (status != 0) {
            refuseAttempt("denied");
        } else {
            attempt_->termOk = true;
            completeAttempt();
        }
    }

    // The device's one answer: confirm, or anything else (cancel).
    void onCompareAnswer(Peer *peer, const std::string &type)
    {
        if (type != "pair-confirm" || attempt_->appOk) {
            refuseAttempt("cancelled");
            peer->conn->closeAfterFlush();
            return;
        }
        attempt_->appOk = true;
        completeAttempt();
    }

    // The waiting `pvai pair`'s answer.
    void onTerminalAnswer(Peer *peer, bool accept, const std::string &code)
    {
        if (!attempt_ || attempt_->screen || !window_ || window_->waiter != peer->serial || attempt_->termOk)
            return;
        // Typed for a request that has ended meanwhile: not for the next one.
        if (!code.empty() && !sameSecret(code, attempt_->code))
            return;
        if (!accept) {
            refuseAttempt("denied");
            return;
        }
        attempt_->termOk = true;
        completeAttempt();
    }

    // Both confirmed: the device is paired as by `pair`, the window is used up.
    void completeAttempt()
    {
        if (!attempt_ || !attempt_->appOk || !attempt_->termOk)
            return;
        const PairAttempt done = *attempt_;
        attempt_.reset();
        Peer *app = peerBySerial(done.app);
        // Asked on the screen: an open window and its `pvai pair` are not concerned.
        const unsigned long long waiter = !done.screen && window_ ? window_->waiter : 0;
        auto endWindow = [&] {
            if (!done.screen)
                closeWindow();
        };
        if (!app) {
            endWindow();
            return;
        }
        const std::string label = done.screen ? done.name : deviceLabel(done.name);
        if (!Devices(devicesPath()).add({app->pairing, label, unixNow(), 0, std::nullopt, app->tls12})) {
            logLine(done.address + ": pairing \"" + label + "\" failed: cannot write " + devicesPath());
            const json failure = {{"type", "error"}, {"code", "save-failed"}, {"text", "the device list could not be written"}};
            app->conn->send(failure);
            app->conn->closeAfterFlush();
            endWindow();
            notifyWaiter(waiter, failure);
            return;
        }
        app->conn->send({{"type", "paired"}, {"host", hostName()}, {"fingerprint", app->pairing}});
        app->conn->closeAfterFlush();
        logLine(done.address + ": paired \"" + label + "\" " + app->pairing + " by comparison code");
        endWindow();
        notifyWaiter(waiter, {{"type", "pair-done"}, {"device", label}, {"fingerprint", app->pairing}});
    }

    // The request ends without a pairing: reason is denied (the terminal said
    // no), cancelled (the device did) or timeout. The window stays open for
    // another try.
    void refuseAttempt(const std::string &reason)
    {
        if (!attempt_)
            return;
        const PairAttempt gone = *attempt_;
        attempt_.reset();
        if (gone.confirmer > 0)
            killConfirmer(gone.confirmer);
        if (reason != "cancelled")
            if (Peer *app = peerBySerial(gone.app)) {
                rejectUnnumbered(app, reason);
                app->conn->closeAfterFlush();
            }
        logLine(gone.address + ": comparison request ended: " + reason);
        if (gone.screen || !window_)
            return;
        if (Peer *terminal = window_->waiter ? peerBySerial(window_->waiter) : nullptr)
            terminal->conn->send({{"type", "pair-denied"}, {"reason", reason}});
    }

    void notifyWaiter(unsigned long long serial, const json &message)
    {
        if (Peer *waiter = serial ? peerBySerial(serial) : nullptr) {
            waiter->conn->send(message);
            waiter->conn->closeAfterFlush();
        }
    }

    // The optional `port` of a pair/share request: the public port behind a
    // tunnel or forward. Returns false for anything but an integer 1..65535.
    static bool linkPortOf(const json &message, int &port)
    {
        const auto it = message.find("port");
        if (it == message.end() || it->is_null())
            return true;
        if (!it->is_number_integer())
            return false;
        const long long value = it->get<long long>();
        if (value < 1 || value > 65535)
            return false;
        port = static_cast<int>(value);
        return true;
    }

    // pvai pair: a window for one device. Local only.
    void onPairOpen(Peer *peer, const json &message)
    {
        if (direct_.fd < 0 || !tls_) {
            peer->conn->send({{"type", "error"}, {"code", "not-listening"}, {"text", kNotListening}});
            peer->conn->closeAfterFlush();
            return;
        }
        int linkPort = direct_.port;
        if (!linkPortOf(message, linkPort)) {
            peer->conn->send({{"type", "error"}, {"code", "bad-request"}, {"text", "port must be an integer from 1 to 65535"}});
            peer->conn->closeAfterFlush();
            return;
        }
        const std::string given = message.value("to", "");
        const std::string to = oneLine(given, kDeviceNameMax);
        if (!given.empty() && to.empty()) {
            peer->conn->send({{"type", "error"}, {"code", "bad-request"}, {"text", "to is no name"}});
            peer->conn->closeAfterFlush();
            return;
        }
        // Loopback is not announced: no app could see the name.
        const bool thisComputerOnly = isLoopbackBind(direct_.address) && direct_.loopback < 0;
        if (!to.empty() && thisComputerOnly) {
            peer->conn->send({{"type", "error"}, {"code", "loopback-only"}, {"text", kLoopbackOnly}});
            peer->conn->closeAfterFlush();
            return;
        }
        if (window_) {
            notifyWaiter(window_->waiter, {{"type", "pair-closed"}, {"reason", "replaced"}});
            closeWindow();
        }
        const int ttl = std::clamp(message.value("ttl", kPairWindowSeconds), 1, kPairWindowSeconds);
        std::string host = message.value("host", "");
        if (host.empty())
            host = linkHost();
        const std::string name = message.value("name", "").empty() ? hostName() : message.value("name", "");
        helloNotes_ = 0;
        window_ = PairWindow{pairCode(), Clock::now() + std::chrono::seconds(ttl),
                             message.value("wait", false) ? peer->serial : 0};
        window_->to = window_->waiter ? to : std::string();
        if (window_->waiter)
            peer->deadline.reset(); // the waiter stays as long as the window does, not just the pre-login time
        json opened = {{"type", "pair-window"},
                       {"link", pairLink(host, linkPort, tls_->fingerprint(), tls_->fingerprint2(), window_->code, name)},
                       {"seconds", ttl}};
        if (thisComputerOnly)
            opened["thisComputerOnly"] = true;
        if (!window_->to.empty()) {
            opened["to"] = window_->to;
            opened["announce"] = announce_;
        }
        peer->conn->send(opened);
        if (!window_->waiter)
            peer->conn->closeAfterFlush();
        announceNow();
        logLine("pairing window open for " + std::to_string(ttl) + " s");
    }

    // The address a device should dial: the listening one, or for a
    // wildcard the address the host uses on its default route (a virtual
    // adapter, VirtualBox's 192.168.56.1 or a container bridge, often comes
    // first in the list and is not reachable from a phone), else the first
    // non-loopback, non-link-local IPv4 address.
    std::string linkHost() const
    {
        if (direct_.address != "0.0.0.0" && direct_.address != "::")
            return direct_.address;
        if (const std::string routed = defaultRouteAddress(); !routed.empty())
            return routed;
        std::string found;
        ifaddrs *list = nullptr;
        if (::getifaddrs(&list) != 0)
            return hostName();
        for (ifaddrs *i = list; i && found.empty(); i = i->ifa_next) {
            if (!i->ifa_addr || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)
                || i->ifa_addr->sa_family != AF_INET)
                continue;
            const auto *in = reinterpret_cast<sockaddr_in *>(i->ifa_addr);
            if ((ntohl(in->sin_addr.s_addr) >> 16) == 0xA9FE) // 169.254/16: no DHCP answer
                continue;
            char text[INET_ADDRSTRLEN];
            if (::inet_ntop(AF_INET, &in->sin_addr, text, sizeof text))
                found = text;
        }
        ::freeifaddrs(list);
        return found.empty() ? hostName() : found;
    }

    // The source address of the default route: a UDP socket "connected" to a
    // documentation address (192.0.2.1, nothing is sent) gets it from the
    // kernel. Empty without a default route.
    static std::string defaultRouteAddress()
    {
        const int fd = sys::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0)
            return {};
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(9);
        to.sin_addr.s_addr = htonl(0xC0000201u);
        sockaddr_in self{};
        socklen_t length = sizeof self;
        std::string out;
        char text[INET_ADDRSTRLEN];
        if (sys::connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof to) == 0
            && sys::getsockname(fd, reinterpret_cast<sockaddr *>(&self), &length) == 0 && self.sin_addr.s_addr != 0
            && (ntohl(self.sin_addr.s_addr) >> 24) != 127
            && ::inet_ntop(AF_INET, &self.sin_addr, text, sizeof text))
            out = text;
        sys::close(fd);
        return out;
    }

    // pvai revoke: drops the device and its connections. Local only.
    // A removed device: its connections end, and its share is no longer remembered as expired.
    void dropDevice(const Device &device)
    {
        for (auto &other : peers_)
            if (other->device == device.fingerprint) {
                other->conn->closeAfterFlush();
                dead_.push_back(other.get());
            }
        expiredSeen_.erase(device.fingerprint);
        if (device.guest) { // what the share started goes with it
            stopGuestSessions(device.fingerprint);
            releaseOwned(device.guest->session);
        }
    }

    void onRevoke(Peer *peer, const json &message)
    {
        bool saved = true;
        const auto removed = Devices(devicesPath()).remove(message.value("device", ""), &saved);
        if (!saved) {
            logLine("revoke: could not write " + devicesPath());
            peer->conn->send({{"type", "error"}, {"code", "save-failed"}, {"text", "the device list could not be written"}});
            peer->conn->closeAfterFlush();
            return;
        }
        json names = json::array();
        for (const auto &device : removed) {
            names.push_back(device.name);
            revoked_.add(device.fingerprint, Clock::now());
            logLine("revoked \"" + device.name + "\" " + device.fingerprint + (device.guest ? " (guest of " + device.guest->session + ")" : std::string()));
            dropDevice(device);
        }
        refreshGuests(true);
        peer->conn->send({{"type", "revoked"}, {"devices", names}});
        peer->conn->closeAfterFlush();
    }

    // ---- Sharing a session (PROTOCOL.md, "Sharing a session") ----

    static bool expiredShare(const Guest &g) { return g.expires > 0 && unixNow() >= g.expires; }

    // ---- The demo host (PROTOCOL.md, "Demo mode") ----

    // The empty folders the demo's sessions run in (an agent needs a working directory; this one has no files).
    static std::string demoDir() { return configDir() + "/demo"; }
    // How many sessions the host holds at most; an open invitation counts through its session.
    static std::size_t demoMax()
    {
        static const std::size_t max = [] {
            const char *text = std::getenv("PVAI_DEMO_MAX");
            const long n = text ? std::atol(text) : 0;
            return static_cast<std::size_t>(n > 0 ? n : 20);
        }();
        return max;
    }
    static constexpr std::size_t kGuestDemoSessions = 3; // live sessions one guest may have started

    // Demo mode raises the cap on open invitations to the cap on sessions.
    std::size_t maxInvites() const { return demo_ ? std::max(kMaxInvites, demoMax()) : kMaxInvites; }

    // The sessions that exist or are being started.
    std::size_t demoLoad() const
    {
        std::size_t n = demoStarting_;
        for (const auto &[id, live] : sessions_)
            if (!live->ended())
                ++n;
        return n;
    }

    // Starts a session of the demo assistant in a folder of its own; `done` as for Backend::start.
    void startDemo(const std::string &label, std::function<void(const std::string &session, const std::string &reason)> done)
    {
        Backend *demo = backend("demo");
        if (!demo)
            return done({}, "unknown-assistant");
        if (demoLoad() >= demoMax())
            return done({}, "too-many");
        const std::string cwd = demoDir() + "/" + randomHex(6);
        std::error_code ec;
        fs::create_directories(cwd, ec);
        if (ec)
            return done({}, "bad-cwd");
        StartRequest request;
        request.cwd = cwd;
        request.label = label.empty() ? "Demo" : label;
        ++demoStarting_;
        demo->start(request, [this, cwd, done](const std::string &id, const std::string &reason) {
            --demoStarting_;
            if (!reason.empty()) {
                std::error_code gone;
                fs::remove_all(cwd, gone);
                return done({}, reason);
            }
            demoDirs_[id] = cwd;
            done(id, {});
        });
    }

    // A session the guest started itself.
    bool ownsSession(const Device &device, const std::string &id) const
    {
        const auto it = guestSessions_.find(id);
        return it != guestSessions_.end() && it->second == device.fingerprint;
    }

    // The sessions a guest may see and work with: the shared one and the ones it started.
    bool guestSees(const Device &device, const std::string &id) const
    {
        return id == device.guest->session || ownsSession(device, id);
    }

    // Dialogs of the shared session are the owner's to allow; a session the guest started is its own.
    static bool dialogsFor(const Device &device, const std::string &id) { return id != device.guest->session || device.guest->dialogs; }

    // The sessions a guest started end with its share.
    void stopGuestSessions(const std::string &fingerprint)
    {
        for (const auto &[id, owner] : guestSessions_)
            if (owner == fingerprint)
                if (Session *live = session(id))
                    live->stop();
    }

    // A session that `share --new` started goes when nothing holds it any more: no open invitation,
    // no guest of it (a guest's entry is deleted when it expires or is revoked).
    void releaseOwned(const std::string &id)
    {
        if (!shareOwned_.count(id))
            return;
        refreshGuests(true);
        const auto now = Clock::now();
        for (const Invite &invite : invites_)
            if (invite.session == id && !(invite.until && now >= *invite.until))
                return;
        for (const auto &[fingerprint, device] : guests_)
            if (device.guest->session == id && device.guest->state != "ended")
                return;
        shareOwned_.erase(id);
        if (Session *live = session(id)) {
            logLine(id + ": stopped, its share is over");
            live->stop();
        }
    }

    // `start` of a guest on the demo host: a session of the demo assistant, in a folder of its own
    // (the request's `cwd` does not count), at most kGuestDemoSessions live ones per guest.
    void onGuestStart(Peer *peer, const json &message)
    {
        const json ref = member(message, "ref");
        if (str(message, "assistant") != "demo")
            return rejectWith(peer, ref, "unknown-assistant");
        const std::string fingerprint = peer->device;
        std::size_t mine = static_cast<std::size_t>(guestStarting_[fingerprint]);
        for (const auto &[id, owner] : guestSessions_)
            if (owner == fingerprint)
                ++mine;
        if (mine >= kGuestDemoSessions) {
            logLine("guest \"" + peer->deviceName + "\": start refused: too-many");
            return rejectWith(peer, ref, "too-many");
        }
        const auto serial = peer->serial;
        ++guestStarting_[fingerprint];
        startDemo(oneLine(str(message, "label"), 64), [this, serial, ref, fingerprint](const std::string &id, const std::string &reason) {
            if (--guestStarting_[fingerprint] == 0)
                guestStarting_.erase(fingerprint);
            Peer *asker = peerBySerial(serial);
            refreshGuests(true);
            if (reason.empty() && !guests_.count(fingerprint)) { // its share ended meanwhile
                if (Session *live = session(id))
                    live->stop();
                return;
            }
            if (reason.empty())
                guestSessions_[id] = fingerprint;
            if (!asker)
                return;
            if (!reason.empty())
                return rejectWith(asker, ref, reason);
            logLine("guest \"" + asker->deviceName + "\" started the demo session " + id);
            sessionsDirty_ = true;
            asker->conn->send({{"type", "started"}, {"ref", ref}, {"session", id}});
        });
    }

    FileSig devicesSig() const { return fileSig(devicesFile_); }

    static FileSig fileSig(const std::string &path)
    {
        struct stat st;
        if (::stat(path.c_str(), &st) != 0)
            return {};
#if defined(__APPLE__)
        const long long nanos = st.st_mtimespec.tv_nsec;
#elif defined(_WIN32)
        const long long nanos = 0; // seconds only; the size and the content check carry the rest
#else
        const long long nanos = st.st_mtim.tv_nsec;
#endif
#ifdef _WIN32
        std::uint64_t device = 0, file = 0; // st_ino is always 0 there
        sys::fileIdentity(path, device, file);
        const long long ino = static_cast<long long>(file);
#else
        const long long ino = static_cast<long long>(st.st_ino);
#endif
        return {static_cast<long long>(st.st_mtime), nanos, static_cast<long long>(st.st_size), ino};
    }

    // Looks whether an update replaced the binary this daemon runs from; only a
    // file that changed is asked for its version, in a child of its own.
    void checkInstalled()
    {
        exeChecked_ = Clock::now();
        const FileSig sig = fileSig(exe_);
        if (sig == exeSeen_)
            return;
        exeSeen_ = sig;
        installedVersion_.clear();
        if (sig == exeStarted_ || sig == FileSig{})
            return;
        runProcess({exe_, "--version"}, std::chrono::seconds(10), [this, sig](int status, const std::string &output) {
            const std::string version = trim(output, " \n\r\t");
            // One word that starts with a digit: anything else is not an answer.
            if (status == 0 && sig == exeSeen_ && version != kVersion && !version.empty() && version.size() <= 32
                && std::isdigit(static_cast<unsigned char>(version[0])) && version.find_first_of(" \n\r\t") == std::string::npos)
                installedVersion_ = version;
        }, {});
    }

    // The guests of devices.json, read again when the file changed.
    void refreshGuests(bool force = false)
    {
        const FileSig sig = devicesSig();
        if (!force && sig == guestsSig_)
            return;
        guestsSig_ = sig;
        guests_.clear();
        for (const Device &device : Devices(devicesPath()).load())
            if (device.guest)
                guests_[device.fingerprint] = device;
    }

    // The assistant's own id of a session's conversation: Claude Code's, else
    // the session's id (a Codex thread and a Kimi session are their conversation).
    static std::string conversationOf(Session &session)
    {
        std::string id = session.conversationId();
        if (id.empty() && session.assistant() != "claude")
            id = session.id();
        return id;
    }

    // The peer's guest entry, with its scope checked against the session's
    // conversation as it is now.
    Device *guestDevice(const Peer &peer)
    {
        const auto it = guests_.find(peer.device);
        if (it == guests_.end())
            return nullptr;
        checkScope(it->second);
        return &it->second;
    }

    void checkScope(Device &device)
    {
        if (device.guest->state != "active")
            return;
        Session *live = session(device.guest->session);
        if (!live)
            return;
        const std::string now = conversationOf(*live);
        if (!now.empty() && now != device.guest->conversation)
            setGuestState(device, "scope-moved", "the conversation changed");
    }

    void persistGuest(const Device &device)
    {
        if (Devices(devicesPath()).setGuest(device.fingerprint, *device.guest)) {
            guestsSig_ = devicesSig(); // our own write: no need to read it back
        } else {
            logLine("share: cannot write " + devicesPath());
            guestsSig_ = FileSig{-2, -2, -2, -2}; // matches no file: the next tick reads it again
        }
    }

    void tellGuest(const Device &device, const std::string &state)
    {
        for (auto &peer : peers_)
            if (peer->guest && peer->device == device.fingerprint && !peer->conn->closing())
                peer->conn->send({{"type", "share-state"}, {"state", state}, {"session", device.guest->session}});
    }

    void setGuestState(Device &device, const std::string &state, const std::string &why)
    {
        if (device.guest->state == state)
            return;
        device.guest->state = state;
        if (state == "ended") {
            missing_.erase(device.guest->session); // nothing left to wait for
            stopGuestSessions(device.fingerprint);
        }
        persistGuest(device);
        sessionsDirty_ = true;
        logLine("share of \"" + device.name + "\" (" + device.guest->session + "): " + state + " (" + why + ")");
        tellGuest(device, state);
    }

    // A session is gone for good (its wrapper ended, stop, an assistant that
    // closed the thread); a restart that replaces it does not come here.
    void sessionEndedForShares(const std::string &id)
    {
        for (auto &[fingerprint, device] : guests_)
            if (device.guest->session == id && device.guest->state != "ended")
                setGuestState(device, "ended", "the session ended");
    }

    // A conversation was forgotten: its guest prompts go, and a share on it is over.
    void forgetConversation(const std::string &id)
    {
        prompts_->forget(id);
        for (auto &[fingerprint, device] : guests_)
            if (device.guest->conversation == id && device.guest->state != "ended")
                setGuestState(device, "ended", "the conversation was forgotten");
    }

    // Attention of these kinds is a dialog (the others are about the account, the process, the model).
    static bool dialogKind(const std::string &kind)
    {
        return kind != "login" && kind != "ended" && kind != "model" && kind != "limited" && kind != "stuck";
    }

    // What a guest is told of something sent to all apps: its session's
    // events only, and nothing at all while the share is not active.
    std::optional<json> guestView(Peer &peer, const json &message)
    {
        const Device *device = guestDevice(peer);
        if (!device)
            return std::nullopt;
        const Guest &g = *device->guest;
        const bool open = g.state == "active" && !expiredShare(g);
        const std::string type = str(message, "type");
        if (type == "sessions") {
            json list = json::array();
            if (open && message.contains("sessions"))
                for (const json &entry : message["sessions"])
                    if (guestSees(*device, str(entry, "id"))) {
                        json copy = entry;
                        copy.erase("cwd"); // the owner's directories
                        if (!dialogsFor(*device, str(entry, "id"))) { // the dialog is the owner's to see unless the share has dialogs on
                            copy["dialog"] = nullptr;
                            copy["dialogInfo"] = nullptr;
                        }
                        if (copy.contains("queue") && copy["queue"].is_array()) { // only the guest's own prompts, no other device's fingerprint
                            json mine = json::array();
                            for (const json &queued : copy["queue"])
                                if (str(queued, "origin") == peer.device)
                                    mine.push_back(queued);
                            copy["queue"] = std::move(mine);
                        }
                        list.push_back(std::move(copy));
                    }
            return json({{"type", "sessions"}, {"sessions", list}});
        }
        if (!open)
            return std::nullopt;
        if (type == "dropped") {
            json mine = json::array();
            for (const json &prompt : message["prompts"])
                if (guestSees(*device, str(prompt, "session")))
                    mine.push_back(prompt);
            if (mine.empty())
                return std::nullopt;
            return json({{"type", "dropped"}, {"prompts", mine}});
        }
        static const std::set<std::string> events = {"history", "entry", "say", "attention", "usage", "delivered", "uploaded",
                                                     "model", "effort", "mode", "dialog-answered"};
        if (!events.count(type) || !guestSees(*device, str(message, "session")))
            return std::nullopt;
        if (type == "attention" && !dialogsFor(*device, str(message, "session")) && dialogKind(str(message, "kind")))
            return std::nullopt;
        if ((type == "say" || type == "attention") && message.contains("origin") && message["origin"].is_string()) {
            // Another device's fingerprint is not the guest's to know: it hears "other".
            const std::string origin = message["origin"].get<std::string>();
            if (origin != "owner" && origin != peer.device) {
                json copy = message;
                copy["origin"] = "other";
                return copy;
            }
        }
        if (type == "uploaded") { // the inbox path is the owner's; the uploader got it in its own answer
            json copy = message;
            copy.erase("path");
            return copy;
        }
        return message;
    }

    // A guest's request: false when it was refused (and answered). Expiry and
    // the scope are checked on every request; `ping` always goes through.
    bool guestAllows(Peer *peer, const std::string &type, const json &message)
    {
        const json ref = member(message, "ref");
        const json sessionField = message.contains("session") && message["session"].is_string() ? message["session"] : json();
        auto refuse = [&](const std::string &reason) {
            logLine("guest \"" + peer->deviceName + "\": " + type + " refused: " + reason);
            rejectWith(peer, ref, reason, {{"session", sessionField}});
            if (type == "upload" || type == "download" || type == "fetch")
                peer->conn->closeAfterFlush(); // what follows is not lines, or not for it
            return false;
        };
        if (type == "ping")
            return true;
        const Device *device = guestDevice(*peer);
        if (!device)
            return refuse("ended"); // its entry is gone (the connection is closing)
        const Guest &g = *device->guest;
        if (expiredShare(g))
            return refuse("expired");
        if (g.state != "active")
            return refuse(g.state);
        static const std::set<std::string> allowed = {"hello", "subscribe", "unsubscribe", "prompt", "interrupt", "upload", "fetch", "answer"};
        // The demo host: no files either way, and the guest runs sessions of its own.
        static const std::set<std::string> demoAllowed = {"hello", "subscribe", "unsubscribe", "prompt", "interrupt", "answer", "start", "stop"};
        if (!(demo_ ? demoAllowed : allowed).count(type))
            return refuse("guest-denied");
        if (type == "hello" || type == "start") // (onGuestStart decides)
            return true;
        if (!sessionField.is_string() || !guestSees(*device, sessionField.get<std::string>()))
            return refuse("guest-denied");
        const std::string target = sessionField.get<std::string>();
        if (type == "stop" && (!ownsSession(*device, target) || message.value("force", false)))
            return refuse("guest-denied"); // only its own sessions, and no signal to a process
        if (type == "answer" && !dialogsFor(*device, target))
            return refuse("guest-denied");
        return true;
    }

    // Who answered: a guest by its device's name (never by what it sent), an
    // owner device by its name, an owner on this host (loopback, app socket, CLI) as "owner".
    static std::string answerer(const Peer &peer)
    {
        return peer.deviceName.empty() ? "owner" : peer.deviceName;
    }

    // Who sent a prompt, as `origin` says: the paired device's fingerprint
    // (a guest's too), "owner" for this host's own clients.
    static std::string originOf(const Peer &peer)
    {
        return peer.device.empty() ? "owner" : peer.device;
    }

    // A dialog was answered: every app hears who did, and the history says so.
    void noteAnswer(Peer *peer, Session &target, const std::string &choice)
    {
        const std::string by = answerer(*peer);
        const std::string shown = cut(oneLine(choice, 400), 200);
        logLine(target.id() + ": answer " + oneLine(choice, 40) + " by " + by);
        broadcast({{"type", "dialog-answered"}, {"session", target.id()}, {"choice", shown}, {"answeredBy", by}});
        json entry = {{"id", "a" + randomHex(6)}, {"time", nowIso()}, {"kind", "answer"}, {"text", shown}, {"answeredBy", by}};
        auto &own = daemonEntries_[target.id()];
        own.push_back(entry);
        while (own.size() > kMaxDaemonEntries)
            own.pop_front();
        toSubscribers(target.id(), {{"type", "entry"}, {"session", target.id()}, {"entry", entry}});
    }

    // A guest's prompt went into its session: the log (size, not the text) and
    // the record that lets the history say who sent it.
    void noteGuestPrompt(Peer *peer, Session &target, const std::string &text, const std::vector<std::string> &files)
    {
        const Device *device = guestDevice(*peer);
        if (!device)
            return;
        logLine("guest \"" + peer->deviceName + "\" prompt to " + target.id() + ": " + std::to_string(text.size()) + " bytes"
                + (files.empty() ? "" : ", " + std::to_string(files.size()) + " file(s)"));
        const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        const std::string conversation = target.id() == device->guest->session ? device->guest->conversation : conversationOf(target);
        prompts_->record(conversation, text, files.empty() ? std::string() : withFiles(text, files), now, peer->deviceName);
    }

    bool invitesOpen()
    {
        const auto now = Clock::now();
        std::vector<std::string> ran; // sessions of invitations that ran out unused
        std::erase_if(invites_, [&](const Invite &i) {
            if (!i.until || now < *i.until)
                return false;
            ran.push_back(i.session);
            return true;
        });
        for (const std::string &id : ran)
            releaseOwned(id);
        return !invites_.empty();
    }

    std::string uniqueDeviceName(const std::string &wanted)
    {
        std::set<std::string> taken = {"owner"};
        for (const Device &device : Devices(devicesPath()).load())
            taken.insert(device.name);
        if (!taken.count(wanted))
            return wanted;
        const std::string base = wanted.size() > 56 ? wanted.substr(0, utf8Boundary(wanted, 56)) : wanted;
        for (int n = 2;; ++n)
            if (const std::string candidate = base + " " + std::to_string(n); !taken.count(candidate))
                return candidate;
    }

    // The device that proved an invitation's code becomes a guest of its session.
    void pairGuest(Peer *peer, const PairRequest &request, const Invite &invite)
    {
        auto reject = [&](const char *reason) { rejectUnnumbered(peer, reason); };
        Session *target = session(invite.session);
        if (!target) {
            reject("no-window");
            logLine(peer->address + ": invitation " + invite.id + ": the session " + invite.session + " is gone");
            return;
        }
        Device device{peer->pairing, uniqueDeviceName(request.name), unixNow(), 0, std::nullopt};
        Guest guest{invite.assistant, invite.session, invite.conversation, invite.expires, invite.dialogs, "active"};
        const std::string now = conversationOf(*target);
        if (!now.empty() && now != invite.conversation)
            guest.state = "scope-moved"; // the conversation moved on since the invitation: the owner confirms
        device.guest = guest;
        device.tls12 = peer->tls12;
        if (!Devices(devicesPath()).add(device)) {
            logLine("share: cannot write " + devicesPath());
            peer->conn->send({{"type", "error"}, {"code", "save-failed"}, {"text", "the device list could not be written"}});
            return;
        }
        refreshGuests(true);
        peer->conn->send({{"type", "paired"}, {"host", hostName()}, {"fingerprint", peer->pairing}, {"session", invite.session}, {"guest", true}});
        logLine(peer->address + ": paired guest \"" + device.name + "\" " + peer->pairing + " for session " + invite.session
                + (invite.dialogs ? " (dialogs on)" : "") + (guest.state != "active" ? ", " + guest.state : std::string()));
        sessionsDirty_ = true;
    }

    // A session by id, or by label when exactly one has it.
    Session *sessionFor(const std::string &key)
    {
        if (Session *exact = session(key))
            return exact;
        Session *found = nullptr;
        for (Session *candidate : sessions())
            if (candidate->label() == key) {
                if (found)
                    return nullptr;
                found = candidate;
            }
        return found;
    }

    Device *findGuest(const std::string &key)
    {
        for (auto &[fingerprint, device] : guests_)
            if (fingerprint == key || device.name == key)
                return &device;
        return nullptr;
    }

    json shareJson(const Device &device)
    {
        const Guest &g = *device.guest;
        const Session *live = session(g.session);
        return {{"name", device.name}, {"fingerprint", device.fingerprint}, {"added", device.added}, {"lastSeen", device.lastSeen},
                {"session", g.session}, {"assistant", g.assistant}, {"label", live ? json(live->label()) : json()},
                {"conversation", g.conversation}, {"expires", g.expires > 0 ? json(g.expires) : json()},
                {"expired", expiredShare(g)}, {"dialogs", g.dialogs}, {"state", g.state}};
    }

    // What a `share` request asks for, as parsed.
    struct ShareOpts {
        long long ttl = kShareDefaultSeconds; // 0: never
        bool dialogs = false;
        int port = 0;
        std::string host, name;
    };

    // Reads the options of a `share` request (and, for the link, PVAI_PUBLIC_HOST / PVAI_PUBLIC_PORT of this
    // daemon where the request names none); the reason for a `rejected` and its `text`, or empty.
    std::string parseShareOpts(const json &message, ShareOpts &opts, std::string &text)
    {
        if (message.contains("ttl") && !message["ttl"].is_null()) {
            const json &value = message["ttl"];
            if (value.is_string() && value.get<std::string>() == "none") {
                opts.ttl = 0;
            } else if (value.is_string()) {
                const auto parsed = parseDuration(value.get<std::string>());
                if (!parsed)
                    return "bad-ttl";
                opts.ttl = *parsed;
            } else if (value.is_number_integer() && value.get<long long>() >= 1 && value.get<long long>() <= kShareMaxSeconds) {
                opts.ttl = value.get<long long>();
            } else {
                return "bad-ttl";
            }
        }
        if (message.contains("dialogs") && !message["dialogs"].is_null() && !message["dialogs"].is_boolean())
            return "bad-request";
        opts.dialogs = message.value("dialogs", false);
        opts.port = direct_.port;
        if (!linkPortOf(message, opts.port)) {
            text = "port must be an integer from 1 to 65535";
            return "bad-request";
        }
        if (!message.contains("port") || message["port"].is_null())
            if (const char *env = std::getenv("PVAI_PUBLIC_PORT"); env && *env) {
                const long port = std::atol(env);
                if (port >= 1 && port <= 65535)
                    opts.port = static_cast<int>(port);
            }
        opts.host = str(message, "host");
        if (opts.host.empty())
            if (const char *env = std::getenv("PVAI_PUBLIC_HOST"); env && *env)
                opts.host = env;
        if (opts.host.empty())
            opts.host = linkHost();
        opts.name = str(message, "name").empty() ? hostName() : oneLine(str(message, "name"), kDeviceNameMax);
        return {};
    }

    void shareAnswer(Peer *peer, const json &reply)
    {
        peer->conn->send(reply);
        if (peer->kind == Kind::Unknown)
            peer->conn->closeAfterFlush();
    }

    // The invitation to `target`; `owned`: its session was started for it (`share --new`) and is
    // stopped when the share is over (the invitation ran out or was cancelled, the guest's entry is gone).
    void makeInvite(Peer *peer, const json &ref, Session &target, const ShareOpts &opts, bool owned)
    {
        Invite invite;
        invite.id = "i" + randomHex(3);
        invite.code = pairCode();
        invite.session = target.id();
        invite.assistant = target.assistant();
        invite.conversation = conversationOf(target);
        invite.dialogs = opts.dialogs;
        if (opts.ttl > 0) {
            invite.expires = unixNow() + opts.ttl;
            invite.until = Clock::now() + std::chrono::seconds(opts.ttl);
        }
        const std::string link = shareLink(opts.host, opts.port, tls_->fingerprint(), tls_->fingerprint2(), invite.code, opts.name, invite.session);
        helloNotes_ = 0;
        invites_.push_back(invite);
        logLine("share created: session " + invite.session + " (" + invite.assistant + "), invitation " + invite.id
                + (invite.dialogs ? ", dialogs on" : "") + (opts.ttl > 0 ? ", " + std::to_string(opts.ttl) + " s" : ", no expiry")
                + (owned ? ", session started for it" : ""));
        json reply = {{"type", "shared"}, {"ref", ref}, {"id", invite.id}, {"link", link}, {"session", invite.session},
                      {"assistant", invite.assistant}, {"label", target.label()}, {"dialogs", invite.dialogs},
                      {"expires", invite.expires > 0 ? json(invite.expires) : json()}, {"warning", kShareWarning},
                      {"host", opts.host}, {"port", opts.port}, {"fp", tls_->fingerprint()}, {"fp2", tls_->fingerprint2()}, {"code", invite.code}};
        if (owned)
            reply["owned"] = true;
        shareAnswer(peer, reply);
    }

    // The requests of the owner (share, shares, share-revoke, share-confirm,
    // share-move): from the CLI on the daemon's socket, or from an app that
    // is not a guest (a guest never gets this far).
    void onShareRequest(Peer *peer, const std::string &type, const json &message)
    {
        const json ref = member(message, "ref");
        auto answer = [&](const json &reply) {
            peer->conn->send(reply);
            if (peer->kind == Kind::Unknown)
                peer->conn->closeAfterFlush();
        };
        auto reject = [&](const std::string &reason, const std::string &text = {}) {
            logLine(type + " refused: " + reason);
            answer(rejection(ref, reason, text.empty() ? json::object() : json{{"text", text}}));
        };
        auto field = [&](const char *key) {
            return str(message, key);
        };
        refreshGuests();
        if (type == "shares") {
            json list = json::array(), open = json::array();
            for (auto &[fingerprint, device] : guests_) {
                checkScope(device);
                list.push_back(shareJson(device));
            }
            invitesOpen();
            for (const Invite &invite : invites_) {
                const Session *live = session(invite.session);
                open.push_back({{"id", invite.id}, {"session", invite.session}, {"assistant", invite.assistant},
                                {"label", live ? json(live->label()) : json()}, {"dialogs", invite.dialogs},
                                {"expires", invite.expires > 0 ? json(invite.expires) : json()}});
            }
            return answer({{"type", "shares"}, {"ref", ref}, {"shares", list}, {"invites", open}});
        }
        if (type == "share") {
            // `share --new` (since 0.13.0): a session of the demo assistant is started for this
            // invitation and goes with it.
            if (message.contains("new") && !message["new"].is_null()) {
                if (!message["new"].is_string() || message["new"].get<std::string>() != "demo" || !demo_)
                    return reject("unknown-assistant", "share --new takes the assistant demo, which a daemon started with --demo has");
                if (direct_.fd < 0 || !tls_)
                    return reject("not-listening", kNotListening);
                ShareOpts opts;
                std::string text;
                if (const std::string reason = parseShareOpts(message, opts, text); !reason.empty())
                    return reject(reason, text);
                invitesOpen();
                if (invites_.size() >= maxInvites() || demoLoad() >= demoMax())
                    return reject("too-many");
                const auto serial = peer->serial;
                startDemo({}, [this, serial, ref, opts](const std::string &id, const std::string &reason) {
                    Peer *asker = peerBySerial(serial);
                    Session *started = reason.empty() ? session(id) : nullptr;
                    auto refuse = [&](const std::string &why) {
                        logLine("share refused: " + why);
                        if (asker)
                            shareAnswer(asker, rejection(ref, why, json::object()));
                        if (started)
                            started->stop();
                    };
                    if (!reason.empty() || !started)
                        return refuse(reason.empty() ? "bad-start" : reason);
                    if (conversationOf(*started).empty())
                        return refuse("not-ready");
                    if (!asker) { // nobody to give the link to
                        started->stop();
                        return;
                    }
                    shareOwned_.insert(id);
                    makeInvite(asker, ref, *started, opts, true);
                });
                return;
            }
            const std::string key = field("session");
            Session *target = key.empty() ? nullptr : sessionFor(key);
            if (!target)
                return reject("unknown-session");
            if (direct_.fd < 0 || !tls_)
                return reject("not-listening", kNotListening);
            ShareOpts opts;
            std::string text;
            if (const std::string reason = parseShareOpts(message, opts, text); !reason.empty())
                return reject(reason, text);
            if (conversationOf(*target).empty())
                return reject("not-ready", "the session has not reported its conversation yet");
            invitesOpen();
            if (invites_.size() >= maxInvites())
                return reject("too-many");
            return makeInvite(peer, ref, *target, opts, false);
        }
        const std::string key = field("name");
        if (type == "share-revoke") {
            if (key.empty())
                return reject("bad-request");
            bool saved = true;
            const auto removed = Devices(devicesPath()).removeGuests(key, &saved);
            if (!saved)
                return reject("save-failed", "the device list could not be written");
            json names = json::array(), cancelled = json::array();
            for (const Device &device : removed) {
                names.push_back(device.name);
                revoked_.add(device.fingerprint, Clock::now());
                logLine("share revoked: \"" + device.name + "\" " + device.fingerprint + " (" + device.guest->session + ")");
                dropDevice(device);
            }
            refreshGuests(true);
            for (auto it = invites_.begin(); it != invites_.end();) {
                if (it->id == key) {
                    cancelled.push_back(it->id);
                    logLine("share invitation cancelled: " + it->id + " (" + it->session + ")");
                    const std::string session = it->session;
                    it = invites_.erase(it);
                    releaseOwned(session);
                } else {
                    ++it;
                }
            }
            if (names.empty() && cancelled.empty())
                return reject("unknown-share");
            return answer({{"type", "share-revoked"}, {"ref", ref}, {"shares", names}, {"invites", cancelled}});
        }
        Device *device = key.empty() ? nullptr : findGuest(key);
        if (!device)
            return reject(key.empty() ? "bad-request" : "unknown-share");
        checkScope(*device);
        Guest &g = *device->guest;
        if (type == "share-confirm") {
            if (g.state != "scope-moved")
                return reject("not-scope-moved");
            Session *live = session(g.session);
            if (!live)
                return reject("unknown-session");
            const std::string conversation = conversationOf(*live);
            if (conversation.empty())
                return reject("not-ready", "the session has not reported its conversation yet");
            g.conversation = conversation;
            g.state = "active";
            persistGuest(*device);
            logLine("share of \"" + device->name + "\" (" + g.session + ") confirmed for conversation " + conversation);
            reopenGuests(*device);
            return answer({{"type", "share-confirmed"}, {"ref", ref}, {"name", device->name}, {"session", g.session}, {"conversation", conversation}});
        }
        // share-move: the same conversation under another session id (a Claude `start.resume`).
        Session *to = sessionFor(field("session"));
        if (!to)
            return reject("unknown-session");
        if (to->assistant() != g.assistant || conversationOf(*to) != g.conversation || g.conversation.empty())
            return reject("conversation-mismatch");
        const std::string from = g.session;
        g.session = to->id();
        g.state = "active";
        persistGuest(*device);
        missing_.erase(from);
        logLine("share of \"" + device->name + "\" moved from " + from + " to " + g.session);
        reopenGuests(*device);
        return answer({{"type", "share-moved"}, {"ref", ref}, {"name", device->name}, {"session", g.session}, {"from", from}});
    }

    // The share is active again (confirmed, or moved): the guest's connections
    // are told, and get the session list; they subscribe again.
    void reopenGuests(const Device &device)
    {
        sessionsDirty_ = true;
        for (auto &peer : peers_)
            if (peer->guest && peer->device == device.fingerprint && !peer->conn->closing()) {
                peer->subscriptions.clear();
                peer->sentSessions.clear(); // it gets the list again
                peer->conn->send({{"type", "share-state"}, {"state", "active"}, {"session", device.guest->session}});
            }
    }

    // Once per loop: invitations that ran out, shares that expired (their
    // connections close), conversations that moved, sessions that did not come back.
    void shareTick()
    {
        invitesOpen();
        const auto now = Clock::now();
        std::vector<Device> expired; // their entries go (since 0.13.0)
        for (auto &[fingerprint, device] : guests_) {
            Guest &g = *device.guest;
            if (expiredShare(g)) {
                if (expiredSeen_.insert(fingerprint).second)
                    logLine("share of \"" + device.name + "\" (" + g.session + ") expired, the guest is removed");
                for (auto &peer : peers_)
                    if (peer->guest && peer->kind == Kind::App && peer->device == fingerprint && !peer->conn->closing())
                        peer->conn->send({{"type", "share-state"}, {"state", "expired"}, {"session", g.session}});
                expired.push_back(device);
                continue;
            }
            if (g.state == "ended")
                continue;
            checkScope(device);
            if (session(g.session)) {
                missing_.erase(g.session);
            } else if (const auto since = missing_.find(g.session); since == missing_.end()) {
                missing_[g.session] = now;
            } else if (now - since->second >= shareGrace()) {
                setGuestState(device, "ended", "the session did not come back");
            }
        }
        for (const Device &device : expired) {
            bool saved = true;
            Devices(devicesPath()).removeGuests(device.fingerprint, &saved);
            if (!saved) { // the entry stays and is tried again; the guest is out meanwhile
                for (auto &peer : peers_)
                    if (peer->guest && peer->device == device.fingerprint && !peer->conn->closing()) {
                        peer->conn->closeAfterFlush();
                        dead_.push_back(peer.get());
                    }
                continue;
            }
            revoked_.add(device.fingerprint, Clock::now());
            dropDevice(device);
        }
        if (!expired.empty())
            refreshGuests(true);
    }

    // When shareTick is due: the next expiry of a connected guest, the end of
    // a grace period, an invitation's end; every 5 s while a share is open.
    std::optional<Clock::time_point> shareDeadline() const
    {
        std::optional<Clock::time_point> next;
        auto take = [&](Clock::time_point at) {
            if (!next || at < *next)
                next = at;
        };
        const auto now = Clock::now();
        for (const Invite &invite : invites_)
            if (invite.until)
                take(*invite.until);
        for (const auto &[fingerprint, device] : guests_) {
            const Guest &g = *device.guest;
            if (g.state != "ended")
                take(now + std::chrono::seconds(5));
            if (g.expires > 0 && !expiredSeen_.count(fingerprint))
                take(now + std::chrono::seconds(std::max<long long>(0, g.expires - unixNow())));
            if (g.state != "ended")
                if (const auto since = missing_.find(g.session); since != missing_.end())
                    take(since->second + shareGrace());
        }
        return next;
    }

    // Deadlines before login, the pairing window, the lockout's memory.
    void directTick()
    {
        const auto now = Clock::now();
        for (auto &h : handshakes_)
            if (!h.done && now >= h.deadline) {
                h.done = true; // first: a timed out one must not stay
                directFailure(h.address, "handshake timed out");
            }
        std::erase_if(handshakes_, [](const Handshake &h) { return h.done; });
        for (auto &peer : peers_) {
            if (!peer->pairing.empty() && peer->deadline && now >= *peer->deadline) {
                peer->deadline.reset();
                directFailure(peer->address, "pairing timed out");
                dead_.push_back(peer.get());
            } else if (peer->pairing.empty() && peer->deadline && now >= *peer->deadline) {
                // No hello, register or attach in time.
                peer->deadline.reset();
                if (peer->kind == Kind::Unknown)
                    dead_.push_back(peer.get());
            } else if (peer->upload && !peer->conn->closing() && now - peer->lastReceived >= uploadIdle()) {
                uploadEnded(peer.get(), "short"); // nothing came for too long
            } else if (peer->download && !peer->conn->closing() && now - peer->download->progress >= downloadIdle()) {
                logLine("download: no progress, the peer is gone");
                dead_.push_back(peer.get()); // 60 s without a byte leaving
            } else if (silent(*peer, now) || peer->conn->pending() > kMaxOut) {
                logLine((peer->address.empty() ? std::string("a peer") : peer->address) + ": dropped, "
                        + (peer->conn->pending() > kMaxOut ? "too much unsent" : "silent"));
                dead_.push_back(peer.get());
            }
        }
        if (attempt_ && now >= attempt_->deadline)
            refuseAttempt("timeout");
        if (window_ && now >= window_->until) {
            notifyWaiter(window_->waiter, {{"type", "pair-closed"}, {"reason", "expired"}});
            closeWindow();
            logLine("pairing window closed");
        }
        lockout_.prune(now);
        unknownHere_.prune(now);
    }

    // An app on TCP (loopback or direct) pings every 15 s. Unix-socket peers
    // (CLI, hooks, wrappers, processes) may wait as long as they like.
    static bool silent(const Peer &peer, Clock::time_point now)
    {
        return peer.tcp && peer.kind == Kind::App && !peer.detached() && now - peer.lastReceived >= kAppSilence;
    }

    std::optional<Clock::time_point> directDeadline() const
    {
        std::optional<Clock::time_point> next;
        auto take = [&](Clock::time_point at) {
            if (!next || at < *next)
                next = at;
        };
        for (const auto &h : handshakes_)
            take(h.deadline);
        for (const Refused &r : refused_)
            take(r.deadline);
        for (const auto &peer : peers_)
            if (peer->deadline)
                take(*peer->deadline);
            else if (peer->upload)
                take(peer->lastReceived + uploadIdle());
            else if (peer->download)
                take(peer->download->progress + downloadIdle());
            else if (peer->tcp && peer->kind == Kind::App)
                take(peer->lastReceived + kAppSilence);
        if (window_)
            take(window_->until);
        if (attempt_)
            take(attempt_->deadline);
        return next;
    }


    int unixFd_;
    int appFd_;                 // the app socket; -1 without
    int tcpFd_;                 // 127.0.0.1:port; -1 when taken
    int port_;
    json skill_ = json::object(); // welcome.skill, set at start
    std::string appSocket_;     // its path; empty without
    std::string listenError_;   // why direct access is not up
    std::string token_ = token();
    std::vector<std::unique_ptr<Peer>> peers_;
    std::vector<Peer *> dead_;
    std::map<std::string, std::unique_ptr<Session>> sessions_;
    json savedLabels_ = json::object(); // "<assistant>/<id>" -> the owner's label (labels.json)
    // Prompts of ended Claude sessions, by conversation and folder (see
    // sessionGone); in memory only, oldest first.
    std::deque<KeptPrompt> kept_;
    unsigned long long keptSeq_ = 0;
    bool sessionsDirty_ = false;
    Clock::time_point nextSweep_; // the next pass over the inbox
    Clock::time_point nextStaleSweep_; // the next pass over the runtime directory
    unsigned long long serial_ = 0;
    std::vector<std::unique_ptr<Backend>> backends_;
    ClaudeBackend *claude_ = nullptr; // its sessions come from wrappers
    Clock::time_point versionsRead_;
    // The binary on disk at this daemon's path (checkInstalled).
    const std::string exe_ = stableExe();
    const FileSig exeStarted_ = fileSig(exe_);
    FileSig exeSeen_ = exeStarted_; // as last looked at
    Clock::time_point exeChecked_ = Clock::now();
    std::string installedVersion_; // empty while it is the running one
    // Looked up at the start: an update can replace the file later.
    const std::string installedBy_ = installedBy(selfExe());
    // startFolder(), looked up once: a home on a network drive that is gone
    // would hold up the loop at every welcome.
    std::string startFolder_;
    const long long since_ = static_cast<long long>(std::time(nullptr));
    const std::optional<JournalUnit> journal_ = ownJournalUnit(); // set when the log goes to the journal
    bool reporting_ = false; // the helper of a `report` runs
    std::vector<Job> jobs_;
    bool sweeping_ = false;                // the helper of the hourly inbox pass runs
    bool janitor_ = false;                 // the helper that removes directories runs
    std::vector<std::string> doomed_;      // directories renamed away, waiting for it
    std::set<std::string> copying_;        // proposals whose files a helper is still copying
    unsigned long long copyingBytes_ = 0;  // what those files will hold

    // Direct access
    std::string listenSpec_;
    bool listenDefault_ = false; // listenSpec_ is the default, nothing was chosen
    bool defaultBusy_ = false;   // and its port is taken
    std::deque<std::chrono::steady_clock::time_point> screenRequests_; // dialogs started lately
    int helloNotes_ = 0; // log lines for unknown devices saying hello since a window or invitation was opened
    bool announce_ = true; // the stored setting: announce on the local network while direct access listens
    DirectListener direct_;
    std::unique_ptr<TlsServer> tls_;
    std::vector<Handshake> handshakes_;
    std::vector<Refused> refused_;
    std::optional<PairWindow> window_;
    std::optional<PairAttempt> attempt_;
    bool announcedPair_ = false; // the TXT record in the air carries pair=1
    std::string announcedTo_;    // and this to=
    Lockout lockout_;
    Lockout unknownHere_; // unknown devices on this computer, by certificate (see directFailure)
    RevokedLately revoked_;
    std::string refusedPrint_; // the certificate admit() refused in the handshake step now running
    bool refusedUnmarked_ = false; // and it was a paired device's, over TLS 1.2 without the mark
    Clock::time_point nextGateNote_{}; // the next log line for a TLS 1.2 ClientHello refused

    // Sharing a session: open invitations, the guests (the devices that have
    // a share, as devices.json holds them, read again when it changes), what
    // guests sent, and the daemon's own history entries.
    std::vector<Invite> invites_;
    std::map<std::string, Device> guests_;
    std::string devicesFile_; // devicesPath(), looked up once
    FileSig guestsSig_;
    std::unique_ptr<GuestPrompts> prompts_;
    std::map<std::string, std::deque<json>> daemonEntries_; // per session: dialog answers
    // Agent messages released into a session here ("HOST PROPOSALID"), oldest
    // first: a second release of one is `already-sent`.
    static constexpr std::size_t kMaxReleased = 1024;
    std::set<std::string> releasedSet_;
    std::deque<std::string> releasedOrder_;
    std::map<int, Clock::time_point> fdPaused_; // listeners that hit the descriptor limit, until
    std::map<std::string, Clock::time_point> missing_;      // a share's session that is not there, since
    std::set<std::string> expiredSeen_;                     // guests whose expiry was logged
    // The demo host: sessions started for a share (`share --new`), sessions a guest started and by whom
    // (fingerprint), those being started, and the folder of each session.
    std::set<std::string> shareOwned_;
    std::map<std::string, std::string> guestSessions_;
    std::map<std::string, int> guestStarting_;
    std::size_t demoStarting_ = 0;
    std::map<std::string, std::string> demoDirs_;
    static constexpr std::size_t kMaxDaemonEntries = 100;

    // Agent messages
    std::vector<Proposal> proposals_;
    json otherHosts_ = json::array(); // sessions on other hosts, from the app's last `peers`
    bool stopping_ = false;           // `shutdown` accepted: the loop ends after this round
    const bool demo_;                 // the demo host: see "Demo mode" in PROTOCOL.md
    std::unique_ptr<Setup> setup_;
    std::string peersSelf_;      // the app's name for this host
    long long peersAt_ = 0;      // when it came, Unix time
    std::map<std::string, std::vector<Clock::time_point>> proposalTimes_; // per sender and per connection, the last minute

    // Restoring after a reboot
    restore::Store restoreStore_{configDir() + "/restore.json", restore::bootId()};
    unsigned restoreSeen_ = ~0u;                   // the store's version the apps were told about
    struct Restored {
        std::string conversation;
        bool detached = false;
        Clock::time_point since = Clock::now();
    };
    std::map<std::string, Restored> restoredNext_; // a session a restore started, until its record is made
    std::set<std::string> deliberate_;             // sessions ended by the owner's `stop`
    std::vector<PendingLaunch> launches_;
    std::vector<PendingTake> takes_;
    std::map<std::string, Clock::time_point> starting_; // started by `start`, wrapper not registered yet
    static constexpr std::chrono::seconds kStartingGrace{120};
    struct Resuming {
        std::string conversation;
        Clock::time_point since;
    };
    // Claude Code sessions `start` (or a restart) brought up on a conversation:
    // until they report it themselves, or end.
    std::map<std::string, Resuming> resuming_;
    std::set<std::string> abandoned_;              // wrapper ids of terminals that opened too late
    std::map<unsigned, RestoreJob> restoreJobs_;
    unsigned restoreJobSeq_ = 0;

};

} // namespace

int runDaemon(int port, bool demo, const std::string &listen)
{
#ifndef _WIN32
    ::openlog("pvai", LOG_PID, LOG_AUTH);
#endif
    // One daemon per user and host: whoever holds the lock owns the socket.
    const std::string lockPath = runtimeDir() + "/daemon.lock";
    const int lock = ::open(lockPath.c_str(), O_RDWR | O_CREAT, 0600);
    if (lock < 0 || !sys::tryLock(lock)) {
        std::fprintf(stderr, "pvai daemon: already running\n");
        return 1;
    }
    setCloseOnExec(lock);
    const int unixFd = listenUnix(daemonSocket());
    if (unixFd < 0) {
        std::fprintf(stderr, "pvai daemon: cannot listen on %s: %s\n", daemonSocket().c_str(), std::strerror(errno));
        return 1;
    }
    // The app socket: the same apps as on 127.0.0.1, for a host with several
    // users. The lock above makes this daemon its only owner, so an old file is stale.
    const std::string appPath = appSocket();
    int appFd = -1;
    if (appPath.size() >= sizeof(sockaddr_un::sun_path)) {
        std::fprintf(stderr, "pvai daemon: app socket path too long, no app socket: %s\n", appPath.c_str());
    } else if ((appFd = listenUnix(appPath)) < 0) {
        std::fprintf(stderr, "pvai daemon: cannot listen on %s: %s; no app socket\n", appPath.c_str(), std::strerror(errno));
    }
    const int tcpFd = listenTcp("127.0.0.1", port);
    if (tcpFd < 0) {
        const int saved = errno;
        std::fprintf(stderr, "pvai daemon: app port 127.0.0.1:%d is %s%s; apps reach this daemon over %s only\n", port,
                     saved == EADDRINUSE ? "taken (another user's daemon?)" : "not available: ",
                     saved == EADDRINUSE ? "" : std::strerror(saved), appFd >= 0 ? appPath.c_str() : daemonSocket().c_str());
    }
    std::fprintf(stderr, "pvai daemon %s: %s", kVersion, daemonSocket().c_str());
    if (appFd >= 0)
        std::fprintf(stderr, ", %s", appPath.c_str());
    if (tcpFd >= 0)
        std::fprintf(stderr, ", 127.0.0.1:%d", port);
    std::fprintf(stderr, "\n");
    if (!listen.empty()) {
        // `--listen` (since 0.13.0) is `pvai listen ADDR[:PORT] --no-announce` made by the daemon itself, so a
        // container needs no second command: the key is made when missing, the setting is kept for the next start.
        ListenSetting setting;
        setting.spec = listen.find(':') == std::string::npos ? listen + ":" + std::to_string(kDirectPort) : listen;
        setting.announce = false;
        if (serverIdentity().fingerprint.empty() || !writeListenSetting(configDir() + "/listen", setting)) {
            std::fprintf(stderr, "pvai daemon: cannot make the server key or write the listen setting in %s\n", configDir().c_str());
            return 1;
        }
    }
    // The demo host has nothing of the owner's to teach: no skill goes into any home folder.
    const std::vector<SkillResult> skills = demo ? std::vector<SkillResult>() : installSkills(homeDir());
    for (const SkillResult &r : skills)
        std::fprintf(stderr, "pvai daemon: %s\n", skillLogLine(r).c_str());
    Daemon daemon(unixFd, appFd, tcpFd, port, demo);
    daemon.setSkills(skills);
    daemon.setAppSocket(appFd >= 0 ? appPath : std::string());
    return daemon.run();
}

} // namespace pvai
