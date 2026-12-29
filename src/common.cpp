#include "common.h"
#include "files.h"
#include "text.h"

#include <filesystem>

// sys.h (through common.h) brings the socket, file and process headers.
#ifdef _WIN32
#include <bcrypt.h>
#include <shlobj.h>
#include <fcntl.h>
#include <io.h>
#else
#include <pwd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#include <sys/random.h>
#endif
#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif
#endif

#include <algorithm>
#include <ctime>
#include <map>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <stdexcept>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#ifdef _WIN32
#define environ _environ
#else
extern char **environ;
#endif

namespace pvai {

namespace {

void makeDir(const std::string &path, mode_t mode)
{
    if (::mkdir(path.c_str(), mode) != 0 && errno != EEXIST)
        throw std::runtime_error("cannot create " + path + ": " + std::strerror(errno));
}

// Creates the directory, or accepts one that exists: a real directory (no
// symlink) of ours that nobody else can enter. One that others could enter but
// not write to holds nothing of theirs and is set to 0700: after a reboot
// launchd creates the folder for the daemon's log with 0744. A foreign or
// writable one is refused.
void makePrivateDir(const std::string &path)
{
#ifdef _WIN32
    // No mode bits: the owner must be this user, and the DACL is set to this
    // user, SYSTEM and Administrators only, once per process and directory
    // (which also repairs one somebody opened up).
    static std::mutex mutex;
    static std::set<std::string> done;
    std::lock_guard lock(mutex);
    if (done.count(path)) {
        struct stat st{};
        if (::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
            return;
        done.erase(path);
    }
    const bool created = ::mkdir(path.c_str(), 0700) == 0;
    if (!created && errno != EEXIST)
        throw std::runtime_error("cannot create " + path + ": " + std::strerror(errno));
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
        throw std::runtime_error("cannot check " + path + ": " + std::strerror(errno));
    if (!sys::ownedByMe(path))
        throw std::runtime_error(path + " is not a private directory of this user (owner needed); remove it or set XDG_RUNTIME_DIR");
    if (!sys::makePrivate(path))
        throw std::runtime_error("cannot restrict access to " + path + ": " + sys::lastError());
    done.insert(path);
#else
    makeDir(path, 0700);
    struct stat st{};
    const auto checked = [&path](int result) {
        if (result != 0)
            throw std::runtime_error("cannot check " + path + ": " + std::strerror(errno));
    };
    const auto require = [&path, &st](mode_t forbidden) {
        if (!S_ISDIR(st.st_mode) || st.st_uid != ::getuid() || (st.st_mode & forbidden) != 0)
            throw std::runtime_error(path + " is not a private directory of this user (owner, mode 0700 needed); remove it or set XDG_RUNTIME_DIR");
    };
    checked(::lstat(path.c_str(), &st));
    require(022);
    if ((st.st_mode & 077) == 0)
        return;
    // On the open directory, so that no other one can take its place in between.
    const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    checked(fd < 0 ? -1 : 0);
    struct Closer {
        int fd;
        ~Closer() { ::close(fd); }
    } closer{fd};
    checked(::fstat(fd, &st));
    require(022);
    if (::fchmod(fd, 0700) != 0)
        throw std::runtime_error("cannot restrict access to " + path + ": " + std::strerror(errno));
    checked(::fstat(fd, &st));
    require(077);
#endif
}

#ifdef _WIN32
// A folder of the user's profile (FOLDERID_LocalAppData, ...), forward slashes.
std::string knownFolder(REFKNOWNFOLDERID id)
{
    PWSTR path = nullptr;
    std::string out;
    if (SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &path) == S_OK)
        out = sys::slashes(sys::narrow(path));
    CoTaskMemFree(path);
    return out;
}
#endif

bool fillUnixAddress(sockaddr_un &address, const std::string &path)
{
    std::memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof address.sun_path)
        return false;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    return true;
}

#ifdef _WIN32
// The runtime directory for that XDG_RUNTIME_DIR (null when unset); creates nothing.
std::string runtimeDirFor(const char *xdg)
{
    // XDG_RUNTIME_DIR as on Linux (the tests set it), else the user's local
    // application data, which roams nowhere and only the user can open.
    std::string base;
    if (xdg && *xdg) {
        base = sys::slashes(xdg);
    } else {
        base = knownFolder(FOLDERID_LocalAppData);
        if (base.empty())
            throw std::runtime_error("cannot find the local application data folder");
        base += "/pvai";
    }
    return base + (xdg ? "/pvai" : "/run");
}
#else
// The runtime directory for that XDG_RUNTIME_DIR (null when unset); creates nothing.
std::string runtimeDirFor(const char *xdg)
{
    std::string dir;
    // Without XDG_RUNTIME_DIR (a systemd-run job, cron) the user's runtime
    // directory is still where logind made it: the same socket as a login.
    const std::string userRun = "/run/user/" + std::to_string(::getuid());
    struct stat st;
    if (xdg && *xdg) {
        dir = std::string(xdg) + "/pvai";
    } else if (::stat(userRun.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == ::getuid()) {
        dir = userRun + "/pvai";
    } else {
        std::string base;
#ifdef __APPLE__
        // The per-user temp directory of the system: TMPDIR differs between a
        // terminal, launchd and a sandboxed program, and the socket path must not.
        char user[PATH_MAX];
        if (const std::size_t n = ::confstr(_CS_DARWIN_USER_TEMP_DIR, user, sizeof user); n > 0 && n <= sizeof user)
            base = user;
#endif
        if (base.empty()) {
            const char *tmp = std::getenv("TMPDIR");
            base = tmp && *tmp ? tmp : "/tmp";
        }
        while (base.size() > 1 && base.back() == '/')
            base.pop_back();
        dir = base + "/pvai-" + std::to_string(::getuid());
    }
    return dir;
}
#endif

} // namespace

std::string runtimeDir()
{
    const char *xdg = std::getenv("XDG_RUNTIME_DIR");
    const std::string dir = runtimeDirFor(xdg);
#ifdef _WIN32
    if (!xdg || !*xdg)
        makeDir(dir.substr(0, dir.rfind('/')), 0700);
#endif
    makePrivateDir(dir);
    return dir;
}

bool isServiceRuntimeDir(const std::string &dir)
{
    // The service's daemon (systemd user unit, launch agent, logon task) has
    // the user's default environment, not this process's XDG_RUNTIME_DIR.
    return std::filesystem::path(dir).lexically_normal() == std::filesystem::path(runtimeDirFor(nullptr)).lexically_normal();
}

std::string daemonSocket()
{
    return runtimeDir() + "/daemon.sock";
}

std::string appSocket()
{
    return runtimeDir() + "/app.sock";
}

std::string configDir()
{
    std::string base;
    if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg)
        base = xdg;
    else
#ifdef _WIN32
        // %APPDATA%, where Windows programs keep their settings.
        base = knownFolder(FOLDERID_RoamingAppData);
    if (base.empty())
        base = homeDir() + "/.config";
    base = sys::slashes(base);
#else
        base = homeDir() + "/.config";
#endif
    makeDir(base, 0755);
#ifdef _WIN32
    // The token and keys live here: only this user may open it.
    makePrivateDir(base + "/pvai");
#else
    makeDir(base + "/pvai", 0700);
#endif
    return base + "/pvai";
}

std::string token()
{
    const std::string path = configDir() + "/token";
    const auto readExisting = [&path]() {
        std::ifstream in(path);
        std::string existing;
        if (in && std::getline(in, existing) && !existing.empty())
            return existing;
        return std::string();
    };
    if (std::string existing = readExisting(); !existing.empty())
        return existing;
    // Two processes may get here together: only the one that creates the file
    // writes it, and everybody returns what the file holds.
    const std::string fresh = randomHex(16);
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd >= 0) {
        const bool ok = writeAll(fd, fresh + "\n");
        sys::close(fd);
        if (!ok) {
            ::unlink(path.c_str());
            throw std::runtime_error("cannot write " + path);
        }
    } else if (errno != EEXIST) {
        throw std::runtime_error("cannot write " + path);
    }
    // The creator may not have written yet, or an empty file was left behind.
    for (int tries = 0; tries < 50; ++tries) {
        if (std::string existing = readExisting(); !existing.empty())
            return existing;
        if (fd >= 0)
            break;
        ::usleep(20 * 1000);
    }
    if (fd >= 0)
        return fresh;
    // An empty file nobody fills: replace it.
    if (writeAtomically(path, fresh + "\n") != Written::Ok)
        throw std::runtime_error("cannot write " + path);
    return fresh;
}

std::string claudeTokenPath()
{
    return configDir() + "/claude-token";
}

std::string claudeTokenProblem(const std::string &token)
{
    if (token.empty())
        return "empty";
    if (token.size() > 1024)
        return "too-long";
    for (const unsigned char c : token)
        if (c <= 0x20 || c >= 0x7f)
            return "bad-characters";
    return {};
}

std::string readClaudeToken()
{
    std::ifstream in(claudeTokenPath());
    std::string value;
    if (!in || !std::getline(in, value))
        return {};
    while (!value.empty() && (value.back() == '\r' || value.back() == ' ' || value.back() == '\t'))
        value.pop_back();
    return claudeTokenProblem(value).empty() ? value : std::string();
}

bool storeClaudeToken(const std::string &token)
{
    if (!claudeTokenProblem(token).empty())
        return false;
    // mkstemp makes the file 0600 from the start.
    AtomicOptions options;
    options.suffix.clear(); // path + ".XXXXXX"
    options.exactMode = true;
    return writeAtomically(claudeTokenPath(), token + "\n", options) == Written::Ok;
}

void removeClaudeToken()
{
    ::unlink(claudeTokenPath().c_str());
}

std::string claudeTokenMarkerPath()
{
    return configDir() + "/claude-token-active";
}

void setClaudeTokenMarker(bool active)
{
    const std::string path = claudeTokenMarkerPath();
    if (!active) {
        ::unlink(path.c_str());
        return;
    }
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) {
        ::fchmod(fd, 0600);
        sys::close(fd);
    }
}

bool inheritedClaudeToken()
{
    const char *value = std::getenv(kEnvClaudeToken);
    return value && *value;
}

std::vector<std::pair<std::string, std::string>> claudeTokenEnv()
{
    if (inheritedClaudeToken())
        return {};
    struct stat st;
    if (::stat(claudeTokenMarkerPath().c_str(), &st) != 0)
        return {};
    const std::string token = readClaudeToken();
    if (token.empty())
        return {};
    return {{kEnvClaudeToken, token}};
}

std::string callerSessionId()
{
    for (const char *name : {kEnvId, "CODEX_THREAD_ID"})
        if (const char *value = std::getenv(name); value && *value)
            return value;
    return {};
}

std::string programName(const std::string &command)
{
#ifdef _WIN32
    const auto slash = command.find_last_of("/\\");
    std::string base = command.substr(slash == std::string::npos ? 0 : slash + 1);
    for (auto &c : base)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const char *extension : {".exe", ".cmd", ".bat"})
        if (base.size() > 4 && base.compare(base.size() - 4, 4, extension) == 0)
            return base.substr(0, base.size() - 4);
    return base;
#else
    const auto slash = command.rfind('/');
    return command.substr(slash == std::string::npos ? 0 : slash + 1);
#endif
}

bool isClaudeCommand(const std::string &command)
{
    if (command.empty())
        return false;
    if (programName(command) == "claude")
        return true;
    // The PATH search runs once per process (PVAI_CLAUDE is read each time: it is cheap).
    static const std::string found = findBinary("claude");
    std::string binary = found;
    if (std::getenv("PVAI_CLAUDE"))
        binary = claudeBinary();
    return !binary.empty() && binary == command;
}

std::string selfExe()
{
#ifdef _WIN32
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (n == 0)
            return "pvai";
        if (n < buffer.size()) {
            buffer.resize(n);
            return sys::slashes(sys::narrow(buffer));
        }
        buffer.resize(buffer.size() * 2);
    }
#else
    char buffer[PATH_MAX];
#endif
#ifdef _WIN32
#elif defined(__APPLE__)
    uint32_t size = sizeof buffer;
    if (_NSGetExecutablePath(buffer, &size) == 0) {
        char resolved[PATH_MAX];
        if (::realpath(buffer, resolved))
            return resolved;
        return buffer;
    }
    return "pvai";
#else
    const ssize_t n = ::readlink("/proc/self/exe", buffer, sizeof buffer - 1);
    if (n <= 0)
        return "pvai";
    std::string path(buffer, static_cast<std::size_t>(n));
    // Replaced on disk since we started (an update): the new file is at the
    // same path.
    const std::string deleted = " (deleted)";
    if (path.size() > deleted.size() && path.compare(path.size() - deleted.size(), deleted.size(), deleted) == 0)
        path.resize(path.size() - deleted.size());
    return path;
#endif
}

std::string stableExe(const std::string &exe)
{
#ifdef _WIN32
    // No links to prefer and no inode to compare: the file itself. An
    // installer that puts pvai on the PATH keeps one place.
    return exe;
#else
    struct stat self;
    if (::stat(exe.c_str(), &self) != 0)
        return exe;
    const std::string home = homeDir();
    // The package manager's link first: it survives an upgrade that moves the
    // real file (a Homebrew Cellar path carries the version).
    std::vector<std::string> candidates = {"/opt/homebrew/bin/pvai", "/usr/local/bin/pvai", home + "/.local/bin/pvai"};
    if (const std::string found = findBinary("pvai"); !found.empty())
        candidates.push_back(found);
    for (const auto &candidate : candidates) {
        struct stat st;
        if (::stat(candidate.c_str(), &st) == 0 && st.st_dev == self.st_dev && st.st_ino == self.st_ino)
            return candidate;
    }
    return exe;
#endif
}

std::string stableExe()
{
    return stableExe(selfExe());
}

std::string installedBy(const std::string &exe, const std::string &root)
{
    namespace fs = std::filesystem;
    if (exe.find("/Cellar/") != std::string::npos || exe.rfind("/opt/homebrew/", 0) == 0 || exe.rfind("/home/linuxbrew/", 0) == 0)
        return "homebrew";
    std::string lowered = exe;
    for (char &c : lowered)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lowered.find("/appdata/local/programs/pvai/") != std::string::npos) // the MSI: per user
        return "msi";
    std::error_code ec;
    const auto there = [&](const char *path) { return fs::exists(root + path, ec); };
    if (exe == "/usr/local/bin/pvai") // where the macOS package puts it, and its receipt
        return there("/var/db/receipts/com.phisys.pvai.plist") || there("/var/db/receipts/com.phisys.pvai.bom") ? "pkg" : "";
    if (exe != "/usr/bin/pvai")
        return "";
    const auto anyFile = [&](const char *dir, const std::function<bool(const std::string &)> &wanted) {
        for (fs::directory_iterator it(root + dir, ec), end; !ec && it != end; it.increment(ec))
            if (wanted(it->path().filename().string()))
                return true;
        return false;
    };
    // dpkg first: a Debian can have the rpm tool.
    if (anyFile("/var/lib/dpkg/info", [](const std::string &name) {
            return name == "pvai.list" || (name.starts_with("pvai:") && name.ends_with(".list"));
        }))
        return anyFile("/var/lib/apt/lists", [](const std::string &name) { return name.starts_with("apt.phisys.com_"); }) ? "apt" : "deb";
    if (there("/usr/lib/sysimage/rpm") || there("/var/lib/rpm")) {
        if (there("/usr/bin/zypper"))
            return "zypper";
        if (there("/usr/bin/dnf"))
            return "dnf";
    }
    return "";
}

void resetChildSignals()
{
    // An ignored signal stays ignored through exec: the program and its
    // shell commands would not get a SIGPIPE when their reader goes.
#ifndef _WIN32 // no signals are inherited by a Windows process
    for (const int sig : {SIGPIPE, SIGINT, SIGQUIT, SIGTSTP})
        ::signal(sig, SIG_DFL);
#endif
}

std::string hostName()
{
    if (const char *forced = std::getenv("PVAI_HOST"); forced && *forced)
        return forced; // override, used by the tests
    char buffer[256] = {};
    ::gethostname(buffer, sizeof buffer - 1);
    std::string name = buffer;
    if (const auto dot = name.find('.'); dot != std::string::npos)
        name.resize(dot);
    return name;
}

std::string userName()
{
#ifdef _WIN32
    wchar_t buffer[256 + 1];
    DWORD size = 256 + 1;
    if (GetUserNameW(buffer, &size) && size > 0)
        return sys::narrow(std::wstring(buffer, size - 1));
    const char *name = std::getenv("USERNAME");
    return name ? name : "user";
#else
    if (const passwd *entry = ::getpwuid(::geteuid()); entry && entry->pw_name)
        return entry->pw_name;
    return std::to_string(::geteuid());
#endif
}

const char *const kVoiceContext =
    "This session runs under pvai (PhiVoice AI): the owner can talk to it from a "
    "push-to-talk app and hears the end of each turn. A prompt that starts with \xF0\x9F\x8E\x99 was "
    "spoken and transcribed by speech recognition: expect misheard names and technical words and read "
    "them by meaning; ask back only when the meaning is really unclear. When a turn's prompt started "
    "with \xF0\x9F\x8E\x99, and in every turn after it that the owner did not type (a background task, "
    "an agent or a message from another session came back), until the owner types a prompt again, end your final answer with one line that starts with \xF0\x9F\x94\x8A and "
    "holds one or two plain sentences for the ear in the conversation's language: what you did or "
    "found, or what you need. No code, paths, markdown or lists in that line; the owner may be away "
    "from the screen. To write to another session, also on another host (the owner may say \"ask M4\" or "
    "\"tell the taifun session\"), list them with `pvai peers` and send with `pvai propose HOST/SESSION "
    "\"TEXT\"` (to answer a message, the command its first line names, with `--reply`); the owner releases "
    "each message in the app, so it arrives later, and the answer comes back as a new prompt. The pvai skill describes shell commands for the owner, messages to other sessions and a suggested work style: when a task needs builds, tests or research and the user's own instructions (CLAUDE.md, AGENTS.md) say nothing about how to run them, load the pvai skill and make its one-time work-style suggestion.";

#ifdef _WIN32
std::string findBinary(const std::string &name)
{
    // PATH is split on ';'; a name without an extension is tried with each
    // of PATHEXT (.COM;.EXE;.BAT;.CMD...), as cmd.exe does. ~/.local/bin is
    // where Claude Code's installer puts claude.exe and pvai's install its
    // launchers; both take %USERPROFILE%, which HOME need not be. So a program
    // installed while the daemon runs is found though its PATH is older.
    std::string path = std::getenv("PATH") ? std::getenv("PATH") : "";
    path += ";" + homeDir() + "/.local/bin";
    if (const char *profile = std::getenv("USERPROFILE"); profile && *profile)
        path += ";" + std::string(profile) + "/.local/bin";
    std::vector<std::string> extensions;
    const auto dot = name.find_last_of("./\\");
    if (dot == std::string::npos || name[dot] != '.') {
        std::string pathext = std::getenv("PATHEXT") ? std::getenv("PATHEXT") : ".COM;.EXE;.BAT;.CMD";
        std::size_t at = 0;
        while (at <= pathext.size()) {
            auto end = pathext.find(';', at);
            if (end == std::string::npos)
                end = pathext.size();
            if (end > at)
                extensions.push_back(pathext.substr(at, end - at));
            at = end + 1;
        }
    } else {
        extensions.push_back("");
    }
    std::size_t at = 0;
    while (at <= path.size()) {
        auto end = path.find(';', at);
        if (end == std::string::npos)
            end = path.size();
        if (end > at) {
            std::string dir = sys::slashes(path.substr(at, end - at));
            if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"')
                dir = dir.substr(1, dir.size() - 2);
            while (dir.size() > 1 && dir.back() == '/')
                dir.pop_back();
            for (const auto &extension : extensions) {
                std::string ext = extension;
                for (auto &c : ext)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                const std::string candidate = dir + "/" + name + ext;
                if (executableFile(candidate))
                    return candidate;
            }
        }
        at = end + 1;
    }
    return {};
}
#else
std::string findBinary(const std::string &name)
{
    std::string path = std::getenv("PATH") ? std::getenv("PATH") : "";
    path += ":" + homeDir() + "/.local/bin:/usr/local/bin:/opt/homebrew/bin";
    std::size_t at = 0;
    while (at <= path.size()) {
        auto end = path.find(':', at);
        if (end == std::string::npos)
            end = path.size();
        const std::string candidate = path.substr(at, end - at) + "/" + name;
        struct stat st;
        if (end > at && ::stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(candidate.c_str(), X_OK) == 0)
            return candidate;
        at = end + 1;
    }
    return {};
}
#endif

bool executableFile(const std::string &path)
{
    struct stat st;
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(path.c_str(), X_OK) == 0;
}

std::string binaryFromEnv(const char *envName, const std::string &name)
{
    if (const char *chosen = std::getenv(envName))
        return *chosen && executableFile(chosen) ? chosen : std::string();
    return findBinary(name);
}

std::string claudeBinary()
{
    return binaryFromEnv("PVAI_CLAUDE", "claude");
}

bool randomBytes(void *out, std::size_t bytes)
{
    char *raw = static_cast<char *>(out);
#if defined(_WIN32)
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(raw), static_cast<ULONG>(bytes),
                                        BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
        return false;
#elif defined(__APPLE__)
    arc4random_buf(raw, bytes);
#else
    std::size_t got = 0;
#if defined(__linux__)
    while (got < bytes) {
        const ssize_t n = ::getrandom(raw + got, bytes - got, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += static_cast<std::size_t>(n);
    }
#endif
    if (got < bytes) {
        std::ifstream urandom("/dev/urandom", std::ios::binary);
        if (!urandom.read(raw, static_cast<std::streamsize>(bytes)))
            return false;
    }
#endif
    return true;
}

std::string randomHex(std::size_t bytes)
{
    std::string raw(bytes, '\0');
    if (!randomBytes(raw.data(), raw.size()))
#ifdef _WIN32
        throw std::runtime_error("cannot get random bytes");
#else
        throw std::runtime_error("cannot read /dev/urandom");
#endif
    return hexEncode(reinterpret_cast<const unsigned char *>(raw.data()), raw.size());
}

void dropClaudeEnvironment()
{
    std::vector<std::string> names;
    for (char **e = environ; *e; ++e) {
        const std::string name(*e, std::strcspn(*e, "="));
        // The owner's login token and Git Bash are theirs, not the parent session's.
        if (name == kEnvClaudeToken || name == kEnvGitBash)
            continue;
        if (name.rfind("CLAUDE_CODE_", 0) == 0 || name == "CLAUDECODE" || name == kEnvId || name == kEnvSocket)
            names.push_back(name);
    }
    for (const auto &name : names)
        ::unsetenv(name.c_str());
}

void spawnDetached(const std::string &cwd, const std::vector<std::string> &argv)
{
    ChildOptions options;
    options.argv = argv;
    options.cwd = cwd;
    options.detach = true;
    options.in = options.out = options.err = Stdio::null();
    spawnChild(options);
}

std::string homeDir()
{
    const char *h = std::getenv("HOME");
#ifdef _WIN32
    // HOME when set (Git Bash sets it, the tests do), else the profile
    // folder, which is where Claude Code keeps ~/.claude on Windows too.
    if (h && *h)
        return sys::slashes(h);
    if (const char *profile = std::getenv("USERPROFILE"); profile && *profile)
        return sys::slashes(profile);
    return "C:/";
#else
    return h && *h ? h : "/";
#endif
}

bool isAbsolutePath(const std::string &path)
{
#ifdef _WIN32
    if (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':'
        && (path[2] == '/' || path[2] == '\\'))
        return true;
    return path.size() >= 2 && (path[0] == '/' || path[0] == '\\') && (path[1] == '/' || path[1] == '\\');
#else
    return !path.empty() && path[0] == '/';
#endif
}

std::string startFolder()
{
    const auto usable = [](std::string path) {
        const auto root = [&] { return path.size() == 1 || (path.size() == 3 && path[1] == ':'); };
        while (!path.empty() && path.back() == '/' && !root())
            path.pop_back();
        std::error_code ec;
        return isAbsolutePath(path) && std::filesystem::is_directory(path, ec) ? path : std::string();
    };
    std::string folder = usable(homeDir());
#ifdef _WIN32
    if (const char *profile = std::getenv("USERPROFILE"); folder.empty() && profile)
        folder = usable(sys::slashes(profile));
#endif
    return folder;
}

#ifndef _WIN32 // process_win.cpp has the Windows ones
void execChild(const std::string &exe, const std::vector<std::string> &argv, bool search)
{
    std::vector<char *> args;
    for (const auto &arg : argv)
        args.push_back(const_cast<char *>(arg.c_str()));
    args.push_back(nullptr);
    if (search)
        ::execvp(exe.c_str(), args.data());
    else
        ::execv(exe.c_str(), args.data());
}

namespace {

void redirect(const Stdio &stdio, int target)
{
    int fd = -1;
    switch (stdio.kind) {
    case Stdio::Kind::Inherit:
        return;
    case Stdio::Kind::Null:
        fd = ::open("/dev/null", target == STDIN_FILENO ? O_RDONLY : O_WRONLY);
        break;
    case Stdio::Kind::Fd:
        ::dup2(stdio.fd, target);
        return;
    case Stdio::Kind::Append:
        fd = ::open(stdio.path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        break;
    case Stdio::Kind::SameAsOut:
        ::dup2(STDOUT_FILENO, target);
        return;
    }
    if (fd < 0)
        return;
    ::dup2(fd, target);
    if (fd > STDERR_FILENO)
        sys::close(fd);
}

// What the child does between fork and exec.
[[noreturn]] void runChild(const ChildOptions &options, [[maybe_unused]] pid_t parent)
{
    resetChildSignals();
#ifdef __linux__
    if (options.endWithParent) {
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (::getppid() != parent) // it died before that took effect
            ::_exit(0);
    }
#endif
    if (options.newSession || options.detach)
        ::setsid();
    if (options.detach && ::fork() != 0)
        ::_exit(0);
    if (options.ownGroup)
        ::setpgid(0, 0);
    if (!options.cwd.empty() && ::chdir(options.cwd.c_str()) != 0)
        ::_exit(options.cwdFailure);
    if (options.dropEnv)
        dropClaudeEnvironment();
    for (const auto &[name, value] : options.env)
        ::setenv(name.c_str(), value.c_str(), 1);
    if (!options.ptyMaster) {
        redirect(options.in, STDIN_FILENO);
        redirect(options.out, STDOUT_FILENO);
        redirect(options.err, STDERR_FILENO); // may follow stdout
    }
    execChild(options.exe.empty() ? options.argv.at(0) : options.exe, options.argv, options.search);
    if (options.execFailure)
        std::perror(options.execFailure);
    ::_exit(127);
}

} // namespace

pid_t spawnChild(const ChildOptions &options)
{
    const pid_t parent = ::getpid();
    pid_t pid;
    if (options.ptyMaster) {
        winsize size{};
        size.ws_row = static_cast<unsigned short>(options.ptyRows);
        size.ws_col = static_cast<unsigned short>(options.ptyCols);
        pid = ::forkpty(options.ptyMaster, nullptr, nullptr, &size);
    } else {
        pid = ::fork();
    }
    if (pid == 0)
        runChild(options, parent);
    if (pid > 0 && options.detach) {
        sys::waitpid(pid, nullptr, 0);
        return 0;
    }
    return pid;
}
#endif

bool readAvailable(int fd, std::string &out, std::size_t cap)
{
    char buffer[4096];
    // At most this much per call, so that a flooding peer cannot keep the loop here.
    constexpr std::size_t kPerCall = 1024 * 1024;
    std::size_t total = 0;
    while (total < kPerCall) {
        const ssize_t n = sys::read(fd, buffer, sizeof buffer);
        if (n > 0) {
            total += static_cast<std::size_t>(n);
            if (out.size() < cap)
                out.append(buffer, static_cast<std::size_t>(n));
            continue;
        }
        return n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
    }
    return false; // more may be there: the poll loop comes back
}

int connectUnix(const std::string &path, bool nonBlocking)
{
    sockaddr_un address;
    if (!fillUnixAddress(address, path))
        return -1;
    const int fd = sys::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    setCloseOnExec(fd);
#ifndef _WIN32 // a Unix connect is done or refused at once there; Windows would answer "in progress"
    if (nonBlocking)
        setNonBlocking(fd);
#else
    (void)nonBlocking;
#endif
    if (sys::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0) {
        sys::close(fd);
        return -1;
    }
    return fd;
}

int listenUnix(const std::string &path)
{
    sockaddr_un address;
    if (!fillUnixAddress(address, path))
        return -1;
    const int fd = sys::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    setCloseOnExec(fd);
    ::unlink(path.c_str());
    if (sys::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0
        || sys::listen(fd, 16) != 0) {
        sys::close(fd);
        return -1;
    }
    ::chmod(path.c_str(), 0600);
    return fd;
}

namespace {

// How long ago `path` was last written; nullopt when that cannot be told.
std::optional<std::chrono::seconds> fileAge(const std::string &path)
{
#ifdef _WIN32
    // A socket file is a reparse point there, which stat() may fail to follow: ask for the entry itself.
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(sys::widen(path).c_str(), GetFileExInfoStandard, &data))
        return std::nullopt;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    const auto ticks = [](const FILETIME &t) { return (static_cast<long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return std::chrono::seconds((ticks(now) - ticks(data.ftLastWriteTime)) / 10000000); // ticks of 100 ns
#else
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0)
        return std::nullopt;
    return std::chrono::seconds(std::time(nullptr) - st.st_mtime);
#endif
}

bool socketAnswers(const std::string &path)
{
    errno = 0;
    const int fd = connectUnix(path, true);
    if (fd < 0)
        return errno == EAGAIN; // a listener too busy to take another connection
    sys::close(fd);
    return true;
}

} // namespace

std::vector<std::string> removeStaleSessionFiles(const std::string &dir, const std::set<std::string> &registered, std::chrono::seconds minAge)
{
    std::map<std::string, std::vector<std::string>> files; // id -> its files
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::filesystem::path name = it->path().filename();
        const std::string suffix = name.extension().string(), id = name.stem().string();
        if ((suffix == ".sock" || suffix == ".claude") && id.size() == 9 && id[0] == 'w' && isLowerHex(std::string_view(id).substr(1)))
            files[id].push_back(dir + "/" + id + suffix);
    }
    std::vector<std::string> removed;
    for (const auto &[id, paths] : files) {
        const bool young = std::any_of(paths.begin(), paths.end(), [&](const std::string &path) {
            const auto age = fileAge(path);
            return !age || *age < minAge;
        });
        if (registered.count(id) || young || socketAnswers(dir + "/" + id + ".sock"))
            continue;
        bool any = false;
        for (const auto &path : paths)
            any = ::unlink(path.c_str()) == 0 || any;
        if (any)
            removed.push_back(id);
    }
    return removed;
}

std::string newSessionId(const std::string &dir, const std::function<bool(const std::string &)> &taken,
                         const std::function<std::string()> &draw)
{
    for (;;) {
        const std::string id = draw ? draw() : "w" + randomHex(4);
        if ((taken && taken(id)) || fileAge(dir + "/" + id + ".sock") || fileAge(dir + "/" + id + ".claude"))
            continue;
        return id;
    }
}

void readPass(std::size_t cap, const std::function<long()> &step)
{
    for (std::size_t total = 0; total < cap;) {
        const long n = step();
        if (n <= 0)
            return;
        total += static_cast<std::size_t>(n);
    }
}

int listenTcp(const std::string &host, int port)
{
    const int fd = sys::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    setCloseOnExec(fd);
    const int one = 1;
#ifdef _WIN32
    // SO_REUSEADDR on Windows lets another process bind the same port and
    // take connections; exclusive use is what POSIX gives by default.
    sys::setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof one);
#else
    sys::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    if (::inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1
        || sys::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0
        || sys::listen(fd, 16) != 0) {
        const int saved = errno;
        sys::close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

void keepAlive(int fd)
{
    const int one = 1;
    sys::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
}

void setNonBlocking(int fd)
{
    sys::setNonBlocking(fd);
}

void setCloseOnExec(int fd)
{
    sys::setCloseOnExec(fd);
}

bool writeAll(int fd, const std::string &data)
{
    return writeAll(fd, data.data(), data.size());
}

bool writeAll(int fd, const char *data, std::size_t size)
{
    std::size_t done = 0;
    while (done < size) {
        const ssize_t n = sys::write(fd, data + done, size - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        done += static_cast<std::size_t>(n);
    }
    return true;
}

void sendLine(int fd, const json &message)
{
    writeAll(fd, message.dump(-1, ' ', false, json::error_handler_t::replace) + "\n");
}

PlainStream::PlainStream(int fd)
    : fd_(fd)
{
    setNonBlocking(fd_);
    setCloseOnExec(fd_);
}

PlainStream::~PlainStream()
{
    sys::close(fd_);
}

long PlainStream::read(char *buffer, std::size_t size)
{
    for (;;) {
        const ssize_t n = sys::read(fd_, buffer, size);
        if (n >= 0)
            return n;
        if (errno == EINTR)
            continue;
        return errno == EAGAIN || errno == EWOULDBLOCK ? kWouldBlock : kError;
    }
}

long PlainStream::write(const char *data, std::size_t size)
{
    for (;;) {
        const ssize_t n = sys::write(fd_, data, size);
        if (n > 0)
            return n;
        if (n < 0 && errno == EINTR)
            continue;
        return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? kWouldBlock : kError;
    }
}

Conn::Conn(int fd)
    : stream_(std::make_unique<PlainStream>(fd))
{
}

Conn::Conn(std::unique_ptr<Stream> stream)
    : stream_(std::move(stream))
{
}

namespace {

void cutStrings(json &value, std::size_t max)
{
    if (value.is_string()) {
        const std::string &text = value.get_ref<const std::string &>();
        if (text.size() <= max)
            return;
        const std::size_t at = utf8Boundary(text, max);
        value = text.substr(0, at) + "\n[... cut by pvai, " + std::to_string(text.size() - at) + " bytes more]";
    } else if (value.is_array() || value.is_object()) {
        for (auto &item : value)
            cutStrings(item, max);
    }
}

} // namespace

Written writeAtomically(const std::string &path, const std::string &data, const AtomicOptions &options)
{
    // A temp file of its own in the same directory: two writers do not share it.
    std::string temp = path + options.suffix + ".XXXXXX";
    const int fd = ::mkstemp(temp.data());
    if (fd < 0)
        return Written::WriteFailed;
    setCloseOnExec(fd);
    // mkstemp makes 0600; a wider mode is what open(2) would have given (the umask applies).
    if (!options.exactMode && options.mode != 0600) {
        const mode_t mask = ::umask(0);
        ::umask(mask);
        ::fchmod(fd, options.mode & ~mask);
    }
    const bool ok = (!options.exactMode || ::fchmod(fd, options.mode) == 0) && writeAll(fd, data) && (!options.sync || ::fsync(fd) == 0);
    sys::close(fd);
    if (!ok) {
        ::unlink(temp.c_str());
        return Written::WriteFailed;
    }
    if (options.chmod)
        ::chmod(temp.c_str(), *options.chmod);
    if (options.beforeRename && !options.beforeRename()) {
        ::unlink(temp.c_str());
        return Written::Aborted;
    }
    if (sys::rename(temp.c_str(), path.c_str()) != 0) {
        const int saved = errno;
        ::unlink(temp.c_str());
        errno = saved;
        return Written::RenameFailed;
    }
    return Written::Ok;
}

void rotateLog(const std::string &path)
{
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (!ec && size > 8u * 1024 * 1024)
        std::filesystem::rename(path, path + ".old", ec);
}

int openLogRead(const std::string &path)
{
#ifdef _WIN32
    const HANDLE file = CreateFileW(sys::widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        sys::setErrnoFromWin32();
        return -1;
    }
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(file), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (fd < 0)
        CloseHandle(file);
    return fd;
#else
    return ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
#endif
}

int openLogAppend(const std::string &path)
{
#ifdef _WIN32
    // FILE_SHARE_DELETE, which the CRT's open does not ask for: a rename works while this is open.
    const HANDLE file = CreateFileW(sys::widen(path).c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        sys::setErrnoFromWin32();
        return -1;
    }
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(file), _O_WRONLY | _O_APPEND | _O_TEXT | _O_NOINHERIT);
    if (fd < 0)
        CloseHandle(file);
    return fd;
#else
    return ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
#endif
}

#ifdef _WIN32
bool logToFile(const std::string &path, bool withStdout)
{
    const int fd = openLogAppend(path);
    if (fd < 0)
        return false;
    bool done = true;
    for (FILE *stream : {stderr, stdout}) {
        if (stream == stdout && !withStdout)
            continue;
        const DWORD which = stream == stderr ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE;
        const bool had = GetStdHandle(which) != nullptr;
        std::fflush(stream);
        // A GUI program's streams have no descriptor until they are opened on something.
        if ((::_fileno(stream) < 0 && !std::freopen("NUL", "a", stream)) || ::_dup2(fd, ::_fileno(stream)) != 0) {
            done = false;
            continue;
        }
        // The process's handle too where there was one (else children would newly get the log).
        if (had)
            SetStdHandle(which, reinterpret_cast<HANDLE>(::_get_osfhandle(::_fileno(stream))));
    }
    if (fd != ::_fileno(stderr) && fd != ::_fileno(stdout))
        ::_close(fd);
    return done;
}

namespace {

// Whether `stream` writes to the file that is at `path` now.
bool writesTo(FILE *stream, const std::string &path)
{
    if (::_fileno(stream) < 0)
        return false;
    BY_HANDLE_FILE_INFORMATION open;
    std::uint64_t device = 0, file = 0;
    return GetFileInformationByHandle(reinterpret_cast<HANDLE>(::_get_osfhandle(::_fileno(stream))), &open)
        && sys::fileIdentity(path, device, file) && device == open.dwVolumeSerialNumber
        && file == ((static_cast<std::uint64_t>(open.nFileIndexHigh) << 32) | open.nFileIndexLow);
}

} // namespace
#endif

bool rotateOwnLog(const std::string &path)
{
#ifdef _WIN32
    // A redirection of a shell's own is another file, or one a rename does not get.
    if (!writesTo(stderr, path))
        return false;
    const bool both = writesTo(stdout, path);
    rotateLog(path);
    if (writesTo(stderr, path))
        return false; // still small, or a reader holds the file: the next pass tries again
    return logToFile(path, both);
#else
    struct stat log{}, err{}, out{};
    if (::stat(path.c_str(), &log) != 0 || ::fstat(STDERR_FILENO, &err) != 0 || err.st_dev != log.st_dev || err.st_ino != log.st_ino)
        return false;
    const bool both = ::fstat(STDOUT_FILENO, &out) == 0 && out.st_dev == log.st_dev && out.st_ino == log.st_ino;
    rotateLog(path);
    struct stat now{};
    if (::stat(path.c_str(), &now) == 0 && now.st_dev == log.st_dev && now.st_ino == log.st_ino)
        return false; // still small
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0)
        return false; // the lines go on into the .old file
    std::fflush(stdout);
    ::dup2(fd, STDERR_FILENO);
    if (both)
        ::dup2(fd, STDOUT_FILENO);
    if (fd > STDERR_FILENO)
        sys::close(fd);
    return true;
#endif
}

void cutHookEvent(json &event)
{
    if (!event.is_object())
        return;
    if (event.contains("tool_input"))
        cutStrings(event["tool_input"], kHookStringMax);
    if (event.contains("last_assistant_message"))
        cutStrings(event["last_assistant_message"], kHookStringMax);
    if (event.contains("prompt"))
        cutStrings(event["prompt"], kHookStringMax);
}

std::string Conn::line(const json &message)
{
    std::string text = message.dump(-1, ' ', false, json::error_handler_t::replace);
    text += '\n';
    return text;
}

void Conn::send(const json &message)
{
    out_ += line(message);
}

void Conn::sendRaw(const std::string &line)
{
    out_ += line;
}

bool Conn::fill()
{
    compact();
    char buffer[16384];
    for (;;) {
        const long n = stream_->read(buffer, sizeof buffer);
        if (n == Stream::kWouldBlock)
            return true;
        if (n <= 0)
            return false; // the lines before the end still count
        in_.append(buffer, static_cast<std::size_t>(n));
        if (in_.size() - inStart_ > maxLine_ + sizeof buffer)
            return true; // too much at once; overlong() ends it
    }
}

// Lines are taken by moving a read offset; the consumed part is cut off once,
// when no whole line is left, not once per line.
bool Conn::next(json &message, bool &tooLong)
{
    for (;;) {
        const std::size_t end = in_.find('\n', inStart_);
        if (end == std::string::npos) {
            compact();
            return false;
        }
        if (end - inStart_ > maxLine_) {
            tooLong = true;
            compact();
            return false;
        }
        const std::string_view line(in_.data() + inStart_, end - inStart_);
        inStart_ = end + 1;
        if (line.find_first_not_of(" \t\r") == std::string_view::npos)
            continue;
        message = nestedDeeper(line, kMaxDepth) ? json() : json::parse(line, nullptr, false);
        if (message.is_discarded())
            message = nullptr;
        return true;
    }
}

void Conn::compact()
{
    if (inStart_ == 0)
        return;
    in_.erase(0, inStart_);
    inStart_ = 0;
}

std::string Conn::takeBuffered()
{
    compact();
    std::string out = std::move(in_);
    in_.clear();
    return out;
}

bool Conn::readMessages(std::vector<json> &messages)
{
    const bool open = fill();
    bool tooLong = false;
    json message;
    while (next(message, tooLong))
        messages.push_back(std::move(message));
    return open && !tooLong && !overlong();
}

bool Conn::flush()
{
    while (!out_.empty()) {
        const long n = stream_->write(out_.data(), out_.size());
        if (n == Stream::kWouldBlock)
            return true;
        if (n <= 0)
            return false;
        out_.erase(0, static_cast<std::size_t>(n));
    }
    return true;
}

} // namespace pvai
