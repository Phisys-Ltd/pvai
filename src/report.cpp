// The support report (report.h).
#include "report.h"

#include "pairing.h"
#include "text.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>

#ifdef _WIN32
#include <io.h>
#endif
#ifdef __linux__
#include <sys/utsname.h>
#endif
#ifdef __APPLE__
#include <sys/sysctl.h>
#include <sys/utsname.h>
#endif

namespace pvai {

namespace {

bool taskStarted = false;

// ---- Small helpers

std::string isoTime(long long when)
{
    const std::time_t t = static_cast<std::time_t>(when);
    std::tm local{}, utc{};
    ::localtime_r(&t, &local);
    ::gmtime_r(&t, &utc);
    // The offset as the difference of the two (%z is not the same everywhere).
    const int days = local.tm_year != utc.tm_year ? (local.tm_year > utc.tm_year ? 1 : -1) : local.tm_yday - utc.tm_yday;
    const int minutes = days * 24 * 60 + (local.tm_hour - utc.tm_hour) * 60 + local.tm_min - utc.tm_min;
    char text[32], offset[16];
    std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%S", &local);
    std::snprintf(offset, sizeof offset, "%c%02d:%02d", minutes < 0 ? '-' : '+', std::abs(minutes) / 60, std::abs(minutes) % 60);
    return std::string(text) + offset;
}

#ifdef __linux__
std::string readSmallFile(const std::string &path)
{
    std::string out;
    if (std::FILE *file = std::fopen(path.c_str(), "rb")) {
        char block[4096];
        for (std::size_t n; out.size() < 64 * 1024 && (n = std::fread(block, 1, sizeof block, file)) > 0;)
            out.append(block, n);
        std::fclose(file);
    }
    return out;
}
#endif

// ---- Replacements

bool alnum(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; }
bool tokenChar(char c) { return alnum(c) || c == '_' || c == '-'; }

bool startsAt(std::string_view text, std::size_t at, std::string_view word, bool anyCase = false)
{
    if (text.size() - at < word.size())
        return false;
    for (std::size_t i = 0; i < word.size(); ++i) {
        const char a = text[at + i], b = word[i];
        if (anyCase ? std::tolower(static_cast<unsigned char>(a)) != std::tolower(static_cast<unsigned char>(b)) : a != b)
            return false;
    }
    return true;
}

// Where a link in the text ends.
bool linkEnd(char c)
{
    return static_cast<unsigned char>(c) <= ' ' || c == '"' || c == '\'' || c == '<' || c == '>' || c == '`';
}

// A URL with a query or a fragment keeps scheme, host and path; a pairing link
// goes whole.
std::string redactLinks(std::string_view text)
{
    std::string out;
    std::size_t done = 0, end = 0, noQueryBefore = 0; // the last two: no run of characters is read twice
    for (std::size_t colon = text.find(':'); colon != std::string_view::npos; colon = text.find(':', colon + 1)) {
        if (colon < done)
            continue;
        std::size_t start = colon;
        while (start > done && (alnum(text[start - 1]) || text[start - 1] == '+' || text[start - 1] == '-' || text[start - 1] == '.'))
            --start;
        const std::string_view scheme = text.substr(start, colon - start);
        if (end <= colon) {
            end = colon + 1;
            while (end < text.size() && !linkEnd(text[end]))
                ++end;
        }
        const bool pairing = scheme.size() == 4 && startsAt(scheme, 0, "pvai", true) && end > colon + 1 && text[colon + 1] != ':';
        if (pairing) {
            out.append(text.substr(done, start - done));
            out += "<pairing link>";
            done = end;
            continue;
        }
        if (colon < noQueryBefore || scheme.empty() || !std::isalpha(static_cast<unsigned char>(scheme[0])) || !startsAt(text, colon, "://"))
            continue;
        const std::string_view rest = text.substr(colon + 3, end - colon - 3);
        const std::size_t cutAt = rest.find_first_of("?#");
        std::string_view kept = rest.substr(0, cutAt);
        // A user and password before the host are no part of it.
        const std::size_t at = kept.substr(0, kept.find('/')).rfind('@');
        if (cutAt == std::string_view::npos && at == std::string_view::npos) {
            noQueryBefore = end;
            continue;
        }
        if (at != std::string_view::npos)
            kept.remove_prefix(at + 1);
        out.append(text.substr(done, colon + 3 - done));
        out.append(kept);
        if (cutAt != std::string_view::npos)
            out += "?…";
        done = end;
    }
    out.append(text.substr(done));
    return out;
}

std::string redactHomes(std::string text, const std::vector<std::string> &homes)
{
    for (std::string home : homes) {
        while (!home.empty() && (home.back() == '/' || home.back() == '\\'))
            home.pop_back();
        if (home.size() < 2 || (home.size() == 2 && home[1] == ':'))
            continue; // "/" or a drive is nobody's home
#ifdef _WIN32
        const bool anyCase = true;
#else
        const bool anyCase = false;
#endif
        std::string out;
        std::size_t done = 0;
        for (std::size_t at = 0; at + home.size() <= text.size(); ++at) {
            if (!startsAt(text, at, home, anyCase))
                continue;
            // Not a part of a longer name: /home/ann is not in /home/anna.
            const std::size_t after = at + home.size();
            const auto name = [&](std::size_t i) { return i < text.size() && tokenChar(text[i]); };
            if (name(after) || (after < text.size() && text[after] == '.' && name(after + 1)) || (at > 0 && tokenChar(text[at - 1])))
                continue;
            out.append(text, done, at - done);
            out += '~';
            done = after;
            at = after - 1;
        }
        out.append(text, done, std::string::npos);
        text = std::move(out);
        // Claude Code names a project's folder after its path, with '-' for
        // every other character: /home/ann/proj is -home-ann-proj.
#ifdef _WIN32
        // One '-' for each UTF-16 code unit, as ClaudeBackend::projectDir()
        // does it: C:/Users/Jürgen is C--Users-J-rgen, not C--Users-J--rgen.
        std::string dashed;
        for (const char c : home) {
            const auto byte = static_cast<unsigned char>(c);
            if (byte < 0x80)
                dashed += alnum(c) ? c : '-';
            else if (byte >= 0xc0) // the lead byte of a character
                dashed += byte >= 0xf0 ? "--" : "-"; // two units beyond U+FFFF
        }
#else
        std::string dashed = home;
        for (char &c : dashed)
            if (!alnum(c))
                c = '-';
#endif
        if (dashed.size() < 4 || dashed == home)
            continue;
        out.clear();
        done = 0;
        for (std::size_t at = 0; at + dashed.size() <= text.size(); ++at) {
            // The start of a folder's name only, and not -home-anna.
            const std::size_t after = at + dashed.size();
            if ((at > 0 && text[at - 1] != '/' && text[at - 1] != '\\') || !startsAt(text, at, dashed, anyCase)
                || (after < text.size() && alnum(text[after])))
                continue;
            out.append(text, done, at - done);
            out += '~';
            done = after;
            at = after - 1;
        }
        out.append(text, done, std::string::npos);
        text = std::move(out);
    }
    return text;
}

// A fingerprint: 52 characters of lowercase base32 (pairing.h, base32()).
std::string redactFingerprints(const std::string &text)
{
    constexpr std::size_t kLength = 52;
    std::string out;
    for (std::size_t at = 0; at < text.size();) {
        if (!alnum(text[at])) {
            out += text[at++];
            continue;
        }
        std::size_t end = at;
        bool base32Only = true;
        for (; end < text.size() && alnum(text[end]); ++end)
            base32Only = base32Only && ((text[end] >= 'a' && text[end] <= 'z') || (text[end] >= '2' && text[end] <= '7'));
        if (end - at == kLength && base32Only)
            out += text.substr(at, 8) + "…";
        else
            out.append(text, at, end - at);
        at = end;
    }
    return out;
}

// sk- keys, the value after Bearer, JSON Web Tokens and long random words.
std::string redactTokens(const std::string &text)
{
    const std::string_view view = text;
    std::string out;
    const auto run = [&](std::size_t from, const char *more = "") {
        while (from < text.size() && (tokenChar(text[from]) || (text[from] && std::strchr(more, text[from]))))
            ++from;
        return from;
    };
    for (std::size_t at = 0; at < text.size();) {
        const bool wordStart = at == 0 || !alnum(text[at - 1]);
        if (wordStart && startsAt(view, at, "bearer ", true)) {
            std::size_t value = at + 7;
            while (value < text.size() && text[value] == ' ')
                ++value;
            const std::size_t end = run(value, ".~+/=");
            if (end - value >= 8) {
                out.append(text, at, value - at);
                out += "<token>";
                at = end;
                continue;
            }
        }
        if (!tokenChar(text[at])) {
            out += text[at++];
            continue;
        }
        // A whole word of token characters.
        const std::size_t end = run(at);
        const std::string_view word = view.substr(at, end - at);
        if ((word.starts_with("sk-ant-") && word.size() >= 12) || (word.starts_with("sk-") && word.size() >= 19)) {
            out += "<token>";
            at = end;
            continue;
        }
        // header.payload.signature; the header is base64url of `{"...`.
        if (word.starts_with("eyJ") && end < text.size() && text[end] == '.') {
            const std::size_t payload = run(end + 1);
            if (payload > end + 1 && payload < text.size() && text[payload] == '.') {
                const std::size_t signature = run(payload + 1);
                if (signature > payload + 1) {
                    out += "<token>";
                    at = signature;
                    continue;
                }
            }
        }
        const bool letters = std::any_of(word.begin(), word.end(), [](char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; });
        const bool digits = std::any_of(word.begin(), word.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; });
        if (word.size() >= 40 && letters && digits)
            out += "<token>";
        else
            out.append(word);
        at = end;
    }
    return out;
}

// ---- System

std::string osText()
{
#if defined(__linux__)
    std::string name = "Linux";
    std::string release = readSmallFile("/etc/os-release");
    if (release.empty())
        release = readSmallFile("/usr/lib/os-release");
    for (const std::string &line : splitLines(release))
        if (line.rfind("PRETTY_NAME=", 0) == 0)
            name = trim(line.substr(12), "\"' \r");
    utsname u{};
    if (::uname(&u) != 0)
        return "operating system: " + name;
    return "operating system: " + name + "\narchitecture: " + u.machine + "\nkernel: " + u.sysname + " " + u.release + " " + u.version;
#elif defined(__APPLE__)
    const auto value = [](const char *key) {
        char text[128] = {};
        std::size_t size = sizeof text - 1;
        return ::sysctlbyname(key, text, &size, nullptr, 0) == 0 ? std::string(text) : std::string("?");
    };
    utsname u{};
    ::uname(&u);
    return "operating system: macOS " + value("kern.osproductversion") + " (build " + value("kern.osversion") + ")\narchitecture: "
        + u.machine + "\nkernel: " + u.sysname + " " + u.release;
#elif defined(_WIN32)
    // RtlGetVersion: GetVersionEx answers by the program's manifest.
    std::string version = "Windows";
    using GetVersionFn = LONG(WINAPI *)(OSVERSIONINFOW *);
    if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
        if (const auto get = reinterpret_cast<GetVersionFn>(reinterpret_cast<void *>(GetProcAddress(ntdll, "RtlGetVersion")))) {
            OSVERSIONINFOW info{};
            info.dwOSVersionInfoSize = sizeof info;
            if (get(&info) == 0)
                version += " " + std::to_string(info.dwMajorVersion) + "." + std::to_string(info.dwMinorVersion) + " (build "
                    + std::to_string(info.dwBuildNumber) + ")";
        }
#if defined(__aarch64__)
    const char *arch = "aarch64";
#else
    const char *arch = "x86_64";
#endif
    return "operating system: " + version + "\narchitecture of pvai: " + arch;
#else
    return "operating system: not known";
#endif
}

// A guess from where the program is.
std::string installKind(const std::string &exe)
{
    const std::string path = lower(exe);
    if (path.find("/cellar/") != std::string::npos || path.rfind("/opt/homebrew/", 0) == 0)
        return "Homebrew";
    if (path.rfind("/usr/bin/", 0) == 0)
        return "a system package";
    if (path.rfind("/usr/local/", 0) == 0)
        return "installed by hand or built from source";
    if (path.find("program files") != std::string::npos)
        return "the Windows installer";
#ifdef _WIN32
    if (path.find("/appdata/local/programs/pvai/") != std::string::npos) // the MSI: per user, without admin
        return "the Windows installer";
#endif
    return "not known, a build or a copy";
}

// ---- The log

struct Tail {
    std::string text;  // whole lines
    bool more = false; // there is more before them
    bool found = false;
};

constexpr std::size_t kReadBytes = 2 * kReportLogBytes; // the replacements shorten lines

// The last kReadBytes of a file, from the start of a line.
Tail fileTail(const std::string &path)
{
    Tail tail;
    const int fd = openLogRead(path);
    if (fd < 0)
        return tail;
    tail.found = true;
#ifdef _WIN32
    const long long size = ::_lseeki64(fd, 0, SEEK_END);
    ::_lseeki64(fd, std::max<long long>(0, size - static_cast<long long>(kReadBytes)), SEEK_SET);
#else
    const long long size = ::lseek(fd, 0, SEEK_END);
    ::lseek(fd, std::max<long long>(0, size - static_cast<long long>(kReadBytes)), SEEK_SET);
#endif
    char block[65536];
    while (tail.text.size() < kReadBytes) {
        const auto n = sys::read(fd, block, std::min(sizeof block, kReadBytes - tail.text.size()));
        if (n <= 0)
            break;
        tail.text.append(block, static_cast<std::size_t>(n));
    }
    sys::close(fd);
    if (size > static_cast<long long>(kReadBytes)) {
        tail.more = true;
        const std::size_t first = tail.text.find('\n');
        tail.text.erase(0, first == std::string::npos ? std::string::npos : first + 1);
    }
    if (!tail.text.empty() && tail.text.back() != '\n')
        tail.text += '\n';
    return tail;
}

// The journal of `unit`; `problem` says why there is none.
Tail journalTail(const JournalUnit &unit, std::string &problem)
{
    Tail tail;
#ifdef __linux__
    const std::string program = findBinary("journalctl");
    if (program.empty()) {
        problem = "the journal could not be read: journalctl is not installed";
        return tail;
    }
    int out[2];
    if (sys::pipe(out) != 0) {
        problem = "the journal could not be read: no pipe";
        return tail;
    }
    ChildOptions options;
    options.argv = journalCommand(unit, kReportLogLines + 1, false); // one more tells that there is more
    options.exe = program;
    options.dropEnv = false;
    options.in = options.err = Stdio::null();
    options.out = Stdio::descriptor(out[1]);
    const pid_t pid = spawnChild(options);
    sys::close(out[1]);
    if (pid < 0) {
        sys::close(out[0]);
        problem = "the journal could not be read: journalctl did not start";
        return tail;
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    char block[65536];
    bool ended = false;
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
        if (left <= 0)
            break;
        pollfd p{out[0], POLLIN, 0};
        if (::poll(&p, 1, static_cast<int>(left)) <= 0)
            continue;
        const auto n = sys::read(out[0], block, sizeof block);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            ended = true;
            break;
        }
        tail.text.append(block, static_cast<std::size_t>(n));
        if (tail.text.size() > 2 * kReadBytes) { // only the end is kept
            const std::size_t next = tail.text.find('\n', tail.text.size() - kReadBytes);
            tail.text.erase(0, next == std::string::npos ? tail.text.size() - kReadBytes : next + 1);
            tail.more = true;
        }
    }
    sys::close(out[0]);
    if (!ended)
        sys::kill(pid, SIGKILL);
    int status = 0;
    while (sys::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (!ended)
        problem = "the journal could not be read: journalctl did not answer in time";
    else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        problem = "the journal could not be read: journalctl failed";
    else if (tail.text.empty() || tail.text.rfind("-- No entries --", 0) == 0)
        problem = "the journal holds no lines of " + unit.unit;
    else
        tail.found = true;
#else
    (void)unit;
    problem = "the journal is read on Linux only";
#endif
    return tail;
}

// Each line without what a terminal would act on.
std::string printableLines(const std::string &text)
{
    std::string out;
    for (std::string line : splitLines(text)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        out += printableLine(line) + "\n";
    }
    return out;
}

// The last lines of `text` within both limits, the note first when some are
// left out here or were before (`more`).
std::string lastLines(const std::string &text, std::size_t maxLines, std::size_t maxBytes, bool more)
{
    constexpr std::size_t kNote = 64;
    std::size_t start = text.size(), lines = 0;
    while (start > 0 && lines < maxLines) {
        const std::size_t before = start >= 2 ? text.rfind('\n', start - 2) : std::string::npos;
        const std::size_t from = before == std::string::npos ? 0 : before + 1;
        if (text.size() - from + kNote > maxBytes)
            break;
        start = from;
        ++lines;
    }
    const std::string kept = text.substr(start);
    if (start == 0 && !more)
        return kept;
    return "(the last " + std::to_string(lines) + " lines)\n" + kept;
}

} // namespace

// ---- The journal

std::optional<JournalUnit> journalUnit(const std::string &journalStream, unsigned long long device, unsigned long long inode,
                                       const std::string &cgroup)
{
    unsigned long long streamDevice = 0, streamInode = 0;
    char rest = 0;
    if (std::sscanf(journalStream.c_str(), "%llu:%llu%c", &streamDevice, &streamInode, &rest) != 2 || streamDevice != device
        || streamInode != inode)
        return std::nullopt;
    for (const std::string &line : splitLines(cgroup)) {
        // "0::/path" (cgroup v2) or "N:name=systemd:/path" (v1).
        std::size_t path;
        if (line.rfind("0::", 0) == 0)
            path = 3;
        else if (const std::size_t at = line.find(":name=systemd:"); at != std::string::npos)
            path = at + 14;
        else
            continue;
        const std::string where = line.substr(path);
        for (std::size_t end = where.size(); end > 0;) {
            const std::size_t slash = where.rfind('/', end - 1);
            if (slash == std::string::npos)
                break;
            const std::string part = where.substr(slash + 1, end - slash - 1);
            if (part.size() > 8 && part.ends_with(".service") && part.rfind("user@", 0) != 0)
                return JournalUnit{part, where.substr(0, slash + 1).find("/user@") != std::string::npos};
            end = slash;
        }
    }
    return std::nullopt;
}

std::optional<JournalUnit> ownJournalUnit()
{
#ifdef __linux__
    const char *stream = std::getenv("JOURNAL_STREAM");
    struct stat st;
    if (!stream || ::fstat(2, &st) != 0)
        return std::nullopt;
    const char *test = std::getenv("PVAI_TEST_CGROUP"); // tests: no unit of their own
    return journalUnit(stream, st.st_dev, st.st_ino, test ? std::string(test) : readSmallFile("/proc/self/cgroup"));
#else
    return std::nullopt;
#endif
}

std::optional<JournalUnit> installedJournalUnit()
{
#ifdef __linux__
    if (!isServiceRuntimeDir(runtimeDir()))
        return std::nullopt;
    const char *config = std::getenv("XDG_CONFIG_HOME");
    const std::string base = config && *config ? config : homeDir() + "/.config";
    struct stat st;
    if (::stat((base + "/systemd/user/pvai.service").c_str(), &st) == 0)
        return JournalUnit{"pvai.service", true};
    if (::stat("/etc/systemd/system/pvai.service", &st) == 0)
        return JournalUnit{"pvai.service", false};
#endif
    return std::nullopt;
}

std::vector<std::string> journalCommand(const JournalUnit &unit, std::size_t lines, bool follow)
{
    std::vector<std::string> argv = {"journalctl"};
    if (unit.user)
        argv.push_back("--user");
    argv.insert(argv.end(), {"-u", unit.unit});
    if (lines)
        argv.insert(argv.end(), {"-n", std::to_string(lines)});
    argv.insert(argv.end(), {"--no-pager", "--no-hostname", "-o", "short-iso"}); // the host name is in one place, "System"
    if (follow)
        argv.push_back("-f");
    return argv;
}

// ---- The replacements

std::vector<std::string> reportHomes()
{
    std::vector<std::string> homes = {homeDir()};
#ifdef _WIN32
    if (const char *profile = std::getenv("USERPROFILE"); profile && *profile)
        homes.push_back(profile);
    for (std::size_t i = 0, n = homes.size(); i < n; ++i) {
        std::string back = homes[i], forward = homes[i];
        std::replace(back.begin(), back.end(), '/', '\\');
        std::replace(forward.begin(), forward.end(), '\\', '/');
        homes.push_back(back);
        homes.push_back(forward);
    }
#endif
    // A home behind a link: sessions report the real path.
    std::error_code ec;
    if (const auto real = std::filesystem::canonical(homeDir(), ec); !ec)
        homes.push_back(real.generic_string());
    return homes;
}

std::string redact(std::string_view text, const std::vector<std::string> &homes)
{
    // Links first: a pairing link holds fingerprints and a code. Fingerprints
    // before tokens, so that they keep their short form.
    return redactTokens(redactFingerprints(redactHomes(redactLinks(text), homes)));
}

// ---- The sections

std::string systemText(const std::string &exe)
{
    const std::string now = isoTime(static_cast<long long>(std::time(nullptr)));
    std::string text = std::string("pvai ") + kVersion + "\n" + osText() + "\npvai program: " + exe + "\ninstalled as: "
        + installKind(exe) + " (guessed from the path)\ntime zone: UTC" + now.substr(now.size() - 6) + "\nhost name: " + hostName();
#ifndef _WIN32
    // Not the user's name: the home directory is `~` for the same reason.
    text += std::string("\nruns as root: ") + (::geteuid() == 0 ? "yes" : "no");
#endif
    return text;
}

std::string serviceText(const ReportService &service)
{
    if (!service.running)
        return service.problem;
    std::string text = "the daemon runs since " + isoTime(service.since) + "\nstarted: " + service.startedBy
        + "\nprotocol version: " + std::to_string(service.protocol) + "\napp port: " + service.appPort + "\n" + service.direct
        + "\npvai on disk: " + (service.installed.empty() ? "the running version" : "version " + service.installed + ", not the running one")
        + "\nsessions: " + std::to_string(service.sessions.size());
    for (const ReportSession &s : service.sessions)
        text += "\n  " + s.id + "  " + s.assistant + "  " + s.state + "  " + oneLine(s.cwd, 400);
    return text;
}

std::string assistantsText(const std::vector<ReportAssistant> &assistants)
{
    std::string text;
    for (const ReportAssistant &a : assistants) {
        if (!text.empty())
            text += "\n";
        text += a.title + ": ";
        if (!a.installed) {
            text += "not installed";
            continue;
        }
        text += "installed, version " + (a.version.empty() ? std::string("not known") : oneLine(a.version, 64)) + ", program "
            + (a.program.empty() ? std::string("not known") : a.program) + ", logged in: "
            + (a.loggedIn.is_boolean() ? (a.loggedIn.get<bool>() ? "yes" : "no") : "not known");
    }
    return text.empty() ? "no assistants" : text;
}

std::string accessText(const ReportAccess &access)
{
    bool readable = true;
    const std::vector<Device> devices = Devices(devicesPath()).load(&readable);
    std::string text = readable ? "paired devices: " + std::to_string(devices.size()) : "the device list could not be read";
    const auto day = [](long long when) { return when ? isoTime(when) : std::string("never"); };
    for (const Device &d : devices)
        text += "\n  \"" + oneLine(d.name, kDeviceNameMax) + "\": " + (d.guest ? "guest of session " + d.guest->session + " (" + d.guest->state + ")" : "owner")
            + ", added " + day(d.added) + ", last seen " + day(d.lastSeen) + (d.tls12 ? ", TLS 1.2" : "") + ", fingerprint " + d.fingerprint;
    const auto yes = [](const std::optional<bool> &value) { return !value ? "not known without the daemon" : *value ? "yes" : "no"; };
    text += "\naddresses blocked now: " + (access.blocked ? std::to_string(*access.blocked) : std::string("not known without the daemon"));
    text += std::string("\npairing window open: ") + yes(access.pairing) + "\ninvitation open: " + yes(access.invitation);
    return text;
}

std::string logText(const std::optional<JournalUnit> &unit, const std::vector<std::string> &homes, bool fileIfEmpty)
{
    const std::string path = runtimeDir() + "/daemon.log";
    Tail tail;
    std::string problem;
    if (unit)
        tail = journalTail(*unit, problem);
    if (!unit || (!tail.found && fileIfEmpty && std::filesystem::exists(path))) {
        tail = fileTail(path);
        // The rotated file, when this one holds too little.
        if (!tail.more && static_cast<std::size_t>(std::count(tail.text.begin(), tail.text.end(), '\n')) <= kReportLogLines) {
            const Tail old = fileTail(path + ".old");
            if (old.found) {
                tail.text.insert(0, old.text);
                tail.more = old.more;
                tail.found = true;
            }
        }
        if (!tail.found)
            problem = "there is no daemon log at " + path;
        else if (tail.text.empty())
            problem = "the daemon log is empty";
    }
    if (!tail.found || tail.text.empty())
        return redact(problem, homes);
    return lastLines(redact(printableLines(tail.text), homes), kReportLogLines, kReportLogBytes, tail.more);
}

json reportSection(const std::string &id, const std::string &title, const std::string &text)
{
    return {{"id", id}, {"title", title}, {"text", text}};
}

json reportAnswer(const json &ref, const json &sections, const std::string &log, const std::vector<std::string> &homes)
{
    json list = json::array();
    for (const json &section : sections) {
        // Line by line: what a device or a folder is called cannot steer a terminal.
        std::string text = printableLines(str(section, "text"));
        if (!text.empty())
            text.pop_back();
        list.push_back(reportSection(str(section, "id"), str(section, "title"), redact(text, homes)));
    }
    std::string text = log;
    while (!text.empty() && text.back() == '\n')
        text.pop_back();
    list.push_back(reportSection("log", "Log", text));
    json answer = {{"type", "report"}, {"ref", ref}, {"version", 1},
                   {"time", isoTime(static_cast<long long>(std::time(nullptr)))}, {"sections", list}};
    // Escaping can make the line much longer than the text.
    for (std::size_t limit = text.size(); limit > 1024 && Conn::line(answer).size() >= kReportMaxLine;) {
        limit /= 2;
        std::string lines = log;
        if (lines.rfind("(the last ", 0) == 0)
            lines.erase(0, lines.find('\n') + 1);
        if (lines.empty() || lines.back() != '\n')
            lines += '\n';
        std::string shorter = lastLines(lines, kReportLogLines, limit, true);
        shorter.pop_back();
        answer["sections"].back()["text"] = shorter;
    }
    return answer;
}

std::string reportPlainText(const json &answer)
{
    std::string out;
    for (const json &section : member(answer, "sections")) {
        if (!out.empty())
            out += "\n";
        out += str(section, "title") + "\n" + str(section, "text") + "\n";
    }
    return out;
}

void noteStartedByTask() { taskStarted = true; }
bool startedByTask() { return taskStarted; }

} // namespace pvai
