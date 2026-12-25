// Shared pieces of the test programs: check(), a temp HOME, the daemon as a
// child process, a line client on its socket, a popen helper and a base for
// the fake agents. Header-only; every function is inline.
#pragma once

#include "common.h"
#include "sys.h"

#include <openssl/evp.h>

#ifdef __linux__
#include <dirent.h>
#include <fcntl.h>
#include <sys/prctl.h>
#endif
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#endif
#ifdef _WIN32
#include <aclapi.h>
#include <process.h>
#include <sddl.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace pvai::test {

// Claims a block of ports for this process until it ends: a lock file (a named
// mutex on Windows) that no other test program gets at the same time.
inline bool claimPortBlock(int first)
{
#ifdef _WIN32
    const std::string name = "Local\\pvai-test-ports-" + std::to_string(first);
    const HANDLE mutex = ::CreateMutexA(nullptr, FALSE, name.c_str());
    if (mutex && ::GetLastError() != ERROR_ALREADY_EXISTS)
        return true; // the handle stays open
    if (mutex)
        ::CloseHandle(mutex);
    return false;
#else
    const std::string dir = "/tmp/pvai-test-ports-" + std::to_string(::getuid());
    ::mkdir(dir.c_str(), 0700);
    const int fd = ::open((dir + "/" + std::to_string(first)).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) == 0)
        return true; // the descriptor stays open
    if (fd >= 0)
        ::close(fd);
    return false;
#endif
}

// A port P with P .. P + 9 free on 127.0.0.1 (the daemon takes P, tests use
// some above it) and claimed for this process, so tests running side by side
// never get the same ones. Below the kernels' ephemeral ranges (32768 and up),
// so that no outgoing connection takes one of them in between.
inline int freePortPair()
{
    constexpr int kFirst = 20000, kBlock = 10, kBlocks = 1200;
    const int from = static_cast<int>(getpid() % kBlocks);
    for (int attempt = 0; attempt < kBlocks; ++attempt) {
        const int port = kFirst + (from + attempt) % kBlocks * kBlock;
        if (!claimPortBlock(port))
            continue; // another test's, or one this process has had
        bool free = true;
        for (int i = 0; free && i < kBlock; ++i) {
            const int fd = sys::socket(AF_INET, SOCK_STREAM, 0);
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = htons(static_cast<uint16_t>(port + i));
            free = fd >= 0 && sys::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) == 0;
            if (fd >= 0)
                sys::close(fd);
        }
        if (free)
            return port;
    }
    std::fprintf(stderr, "FAIL no free block of test ports\n");
    std::exit(2);
}

// ---- check() and the summary

// A close-on-exec stream socket; SOCK_CLOEXEC is Linux only, so set the flag afterwards.
inline int cloexecSocket(int domain)
{
    const int fd = sys::socket(domain, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    sys::setCloseOnExec(fd);
    return fd;
}

inline int &failures()
{
    static int count = 0;
    return count;
}

inline void check(bool ok, const std::string &what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    std::fflush(stdout); // an abort must not hide the last checks
    if (!ok)
        ++failures();
}

// Prints the summary; the exit code of the test.
inline int finish()
{
    std::printf("%s\n", failures() ? "FAILED" : "all passed");
    return failures() ? 1 : 0;
}

// ---- A temporary directory. With `setEnv` it is HOME, and its run/ is
// XDG_RUNTIME_DIR. Removed with the object.

// A fresh directory: `prefix` plus six random characters (mkdtemp).
inline std::string makeTempDir(const std::string &prefix)
{
#ifdef _WIN32
    // /tmp/ is %TEMP% there.
    std::error_code ec;
    const std::string base = prefix.rfind("/tmp/", 0) == 0
        ? (std::filesystem::temp_directory_path(ec) / prefix.substr(5)).generic_string()
        : prefix;
    for (int attempt = 0; attempt < 100; ++attempt) {
        const std::string path = base + randomHex(3);
        if (::_mkdir(path.c_str()) == 0)
            return path;
    }
    std::exit(2);
#else
    std::string pattern = prefix + "XXXXXX";
    if (!::mkdtemp(pattern.data()))
        std::exit(2);
    return pattern;
#endif
}

#ifdef __linux__
// A guardian for a test's HOME: a process of its own (own session) that holds the
// read end of a pipe whose write end only the test has (close-on-exec). When the
// test ends, however (exit, SIGKILL from a timeout), the pipe closes; the
// guardian then kills every process whose environment has that HOME (what the test
// started and detached: daemons, their sessions, a Codex app server) and removes
// the directory.
inline void startHomeGuardian(const std::string &home)
{
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0)
        return;
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(fds[0]);
        ::close(fds[1]);
        return;
    }
    if (pid > 0) {
        ::close(fds[0]); // the write end stays open in the test until it ends
        return;
    }
    ::setsid();
    ::signal(SIGTERM, SIG_IGN);
    ::signal(SIGINT, SIG_IGN);
    ::signal(SIGHUP, SIG_IGN);
    ::signal(SIGPIPE, SIG_IGN);
    ::close(fds[1]);
    char buffer[16];
    for (;;) {
        const ssize_t n = ::read(fds[0], buffer, sizeof buffer);
        if (n == 0 || (n < 0 && errno != EINTR))
            break;
    }
    const std::string wanted = "HOME=" + home;
    const pid_t self = ::getpid();
    for (int round = 0; round < 5; ++round) {
        int killed = 0;
        if (DIR *proc = ::opendir("/proc")) {
            while (const dirent *entry = ::readdir(proc)) {
                const long other = std::strtol(entry->d_name, nullptr, 10);
                if (other <= 1 || other == self)
                    continue;
                std::string environ;
                if (FILE *file = std::fopen((std::string("/proc/") + entry->d_name + "/environ").c_str(), "r")) {
                    char chunk[4096];
                    std::size_t n;
                    while ((n = std::fread(chunk, 1, sizeof chunk, file)) > 0)
                        environ.append(chunk, n);
                    std::fclose(file);
                }
                // Entries are NUL separated: an exact HOME entry.
                std::size_t at = 0;
                while (at < environ.size()) {
                    const std::size_t end = environ.find('\0', at);
                    const std::size_t stop = end == std::string::npos ? environ.size() : end;
                    if (stop - at == wanted.size() && environ.compare(at, stop - at, wanted) == 0) {
                        ::kill(static_cast<pid_t>(other), SIGKILL);
                        ++killed;
                        break;
                    }
                    at = stop + 1;
                }
            }
            ::closedir(proc);
        }
        if (!killed)
            break;
        ::usleep(200 * 1000); // a killed supervisor can have started another one meanwhile
    }
    std::error_code ec;
    std::filesystem::remove_all(home, ec);
    ::_exit(0);
}

// What the test environment resolves a program name to (`command -v`), empty when nothing.
inline std::string resolveInTestEnv(const std::string &name)
{
    std::string out;
    if (FILE *pipe = ::popen(("command -v " + name + " 2>/dev/null").c_str(), "r")) {
        char chunk[512];
        while (std::fgets(chunk, sizeof chunk, pipe))
            out += chunk;
        ::pclose(pipe);
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
        out.pop_back();
    return out;
}
#endif

// The variables that name the agents' programs, and the value that means "none":
// empty. Windows' CRT holds no empty variable, so there it is a path below HOME
// that is no program.
inline constexpr const char *kAgentVariables[] = {"PVAI_CLAUDE", "PVAI_CODEX", "PVAI_KIMI"};

inline std::string noAgent()
{
#ifdef _WIN32
    return homeDir() + "/no-agent";
#else
    return "";
#endif
}

// A test must never reach the machine's real claude, codex or kimi: each name
// resolves to nothing or to a file below `home` (`expectCodex`: the fake codex),
// both on PATH and as pvai itself looks for it (findBinary looks beyond PATH).
inline void guardAgainstRealAgents(const std::string &home, const std::string &expectCodex = {})
{
#ifdef __linux__
    for (const char *name : {"codex", "claude", "kimi"}) {
        const std::string found = resolveInTestEnv(name);
        const bool expectedHere = std::string(name) == "codex" && !expectCodex.empty();
        const bool ok = expectedHere ? found == expectCodex : (found.empty() || found.rfind(home + "/", 0) == 0);
        if (!ok) {
            std::fprintf(stderr, "FAIL the test environment reaches a real %s: %s\n", name, found.c_str());
            std::_Exit(2);
        }
    }
#else
    (void)expectCodex;
#endif
    for (const auto &[variable, name] : {std::pair{"PVAI_CLAUDE", "claude"}, {"PVAI_CODEX", "codex"}, {"PVAI_KIMI", "kimi"}}) {
        const std::string chosen = binaryFromEnv(variable, name);
        if (!chosen.empty() && chosen.rfind(home + "/", 0) != 0) {
            std::fprintf(stderr, "FAIL pvai would reach a real %s: %s\n", name, chosen.c_str());
            std::_Exit(2);
        }
    }
}

class TestHome {
public:
    // "/tmp/" is %TEMP% on Windows (makeTempDir).
    explicit TestHome(const std::string &prefix = "/tmp/pvai-test-", bool setEnv = true)
    {
        path = makeTempDir(prefix);
        if (!setEnv)
            return;
        runtime = path + "/run";
        std::filesystem::create_directories(runtime);
        std::filesystem::permissions(runtime, std::filesystem::perms::owner_all);
        ::setenv("HOME", path.c_str(), 1);
        ::setenv("XDG_RUNTIME_DIR", runtime.c_str(), 1);
        // The config (token, devices) below HOME too: on Windows it would be
        // the real %APPDATA% otherwise.
        ::setenv("XDG_CONFIG_HOME", (path + "/.config").c_str(), 1);
#ifndef _WIN32
        // Hermetic: system directories only (no ~/.local/bin).
        ::setenv("PATH", "/usr/bin:/bin", 1);
#endif
        // No Claude Code, Codex or Kimi unless a test names a fake one afterwards: a run that
        // outlived its test would start the real ones.
        for (const char *variable : kAgentVariables)
            ::setenv(variable, noAgent().c_str(), 1);
#ifdef __linux__
        startHomeGuardian(path);
#endif
        guardAgainstRealAgents(path);
        ::setenv("PVAI_HOST", "testhost", 1); // daemons and CLIs see one host name everywhere
        ::setenv("PVAI_INBOX_TRUST", "0", 1); // no hidden Claude Code run to trust the inbox (tests/trust_test.cpp turns it on)
        ::unsetenv("CLAUDE_CONFIG_DIR");
    }
    ~TestHome()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    TestHome(const TestHome &) = delete;
    TestHome &operator=(const TestHome &) = delete;

    std::string path;
    std::string runtime;
};

// ---- The daemon as a child process.

class DaemonProcess {
public:
    DaemonProcess() = default;
    ~DaemonProcess() { stop(); }
    DaemonProcess(const DaemonProcess &) = delete;
    DaemonProcess &operator=(const DaemonProcess &) = delete;

    // Forks `pvai daemon --port`, with `env` set in the child, waits for the
    // socket and then `settleMs` more. `dieWithParent`: gone with the test,
    // even when it crashes.
    void start(const std::string &pvai, int port, int settleMs = 500, bool dieWithParent = false,
               const std::vector<std::pair<std::string, std::string>> &env = {})
    {
#ifdef _WIN32
        // A Job Object of its own (ownGroup): stop() ends it with whatever
        // it started. Dying with a crashed test is not wired up there.
        (void)dieWithParent;
        ChildOptions options;
        options.argv = {pvai, "daemon", "--port", std::to_string(port)};
        options.exe = pvai;
        options.ownGroup = true;
        options.dropEnv = false;
        options.env = env;
        // No real agent either (see noAgent()): an empty value in `env` means none.
        for (auto &[name, value] : options.env)
            if (value.empty() && (name == "PVAI_CLAUDE" || name == "PVAI_CODEX" || name == "PVAI_KIMI"))
                value = noAgent();
        for (const char *variable : kAgentVariables)
            if (!std::getenv(variable)
                && std::none_of(env.begin(), env.end(), [&](const auto &entry) { return entry.first == variable; }))
                options.env.emplace_back(variable, noAgent());
        pid_ = spawnChild(options);
#else
        pid_ = ::fork();
        if (pid_ == 0) {
            // Its own process group, so that stop() ends what it started too; on Linux it dies with the
            // test whatever happens to that (the HOME guardian ends the detached rest).
            ::setpgid(0, 0);
#ifdef __linux__
            ::prctl(PR_SET_PDEATHSIG, SIGKILL);
            if (::getppid() == 1)
                ::_exit(1);
#endif
            (void)dieWithParent;
            for (const char *variable : kAgentVariables)
                ::setenv(variable, noAgent().c_str(), 0); // unless the test names a program
            for (const auto &[name, value] : env)
                ::setenv(name.c_str(), value.c_str(), 1);
            const std::string portText = std::to_string(port);
            ::execl(pvai.c_str(), "pvai", "daemon", "--port", portText.c_str(), static_cast<char *>(nullptr));
            ::_exit(127);
        }
#endif
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!socketUp() && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        std::this_thread::sleep_for(std::chrono::milliseconds(settleMs));
    }

    // SIGTERM and reap; nothing when it is gone already.
    void stop()
    {
        if (pid_ <= 0)
            return;
        sys::kill(pid_, SIGTERM);
        sys::waitpid(pid_, nullptr, 0);
#ifndef _WIN32
        ::kill(-pid_, SIGKILL); // whatever of its process group is left
#endif
        pid_ = -1;
    }

    pid_t pid() const { return pid_; }

    // Waits for it to end by itself; its wait status.
    int wait()
    {
        int status = -1;
        if (pid_ > 0)
            sys::waitpid(pid_, &status, 0);
        pid_ = -1;
        return status;
    }

private:
    static bool socketUp()
    {
        const int fd = connectUnix(daemonSocket());
        if (fd < 0)
            return false;
        sys::close(fd);
        return true;
    }

    pid_t pid_ = -1;
};

// ---- A line client on the daemon's unix socket.

class LineClient {
public:
    LineClient() : LineClient(daemonSocket()) {}
    // On another unix socket (the app socket).
    explicit LineClient(const std::string &path) : path_(path) { dial(); }
    ~LineClient() { sys::close(fd_); }
    LineClient(const LineClient &) = delete;
    LineClient &operator=(const LineClient &) = delete;

    // A new connection on the same socket (after the daemon restarted).
    void reconnect()
    {
        sys::close(fd_);
        buffer_.clear();
        dial();
    }

    void send(const json &message)
    {
        const std::string line = message.dump() + "\n";
        (void)sys::write(fd_, line.data(), line.size());
    }

    // Bytes as they are (a file after an `upload` line).
    void sendRaw(const std::string &data)
    {
        for (std::size_t at = 0; at < data.size();) {
            const ssize_t n = sys::write(fd_, data.data() + at, data.size() - at);
            if (n <= 0)
                return;
            at += static_cast<std::size_t>(n);
        }
    }
    // No more bytes from here; the answer can still be read.
    void shutdownWrite() { sys::shutdown(fd_, SHUT_WR); }

    // The next message within `ms`; an empty object after (so that a
    // missing answer fails a check instead of the test).
    json next(int ms = 2000)
    {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        for (;;) {
            if (const auto end = buffer_.find('\n'); end != std::string::npos) {
                const std::string line = buffer_.substr(0, end);
                buffer_.erase(0, end + 1);
                return json::parse(line, nullptr, false);
            }
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
            pollfd p{fd_, POLLIN, 0};
            if (left <= 0 || ::poll(&p, 1, static_cast<int>(left)) <= 0)
                return json::object();
            char chunk[65536];
            const ssize_t n = sys::read(fd_, chunk, sizeof chunk);
            if (n <= 0)
                return json::object();
            buffer_.append(chunk, static_cast<std::size_t>(n));
        }
    }

    // The next message of that type (and, if given, matching `pred`).
    json next(const std::string &type, const std::function<bool(const json &)> &pred = {}, int ms = 3000)
    {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < until) {
            const json message =
                next(static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count()));
            if (message.empty())
                break;
            if (message.is_object() && message.value("type", "") == type && (!pred || pred(message)))
                return message;
        }
        return json::object();
    }

    void drain()
    {
        while (!next(100).empty()) {
        }
    }

    // Raw bytes after a line (a download's file): up to `n`, fewer at the end
    // of the connection or after `ms` without a byte.
    std::string readRaw(std::size_t n, int ms = 5000)
    {
        while (buffer_.size() < n) {
            pollfd p{fd_, POLLIN, 0};
            char chunk[65536];
            ssize_t got = 0;
            if (::poll(&p, 1, ms) <= 0 || (got = sys::read(fd_, chunk, sizeof chunk)) <= 0)
                break;
            buffer_.append(chunk, static_cast<std::size_t>(got));
        }
        const std::string out = buffer_.substr(0, std::min(n, buffer_.size()));
        buffer_.erase(0, out.size());
        return out;
    }
    // Whether the other end has closed (nothing more to read, within `ms`).
    bool atEnd(int ms = 3000)
    {
        if (!buffer_.empty())
            return false;
        pollfd p{fd_, POLLIN, 0};
        char chunk[1];
        return ::poll(&p, 1, ms) > 0 && sys::read(fd_, chunk, 1) == 0;
    }

private:
    void dial()
    {
        fd_ = cloexecSocket(AF_UNIX);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path_.c_str());
        sys::connect(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof addr);
    }

    std::string path_;
    int fd_ = -1;
    std::string buffer_;
};

// ---- Waiting for a condition

inline bool waitUntil(const std::function<bool()> &done, int ms = 5000)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!done()) {
        if (std::chrono::steady_clock::now() >= until)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

// Waits until the daemon's `sessions` list, as a fresh client reads it, matches.
inline bool waitList(const std::function<bool(const json &)> &pred, int ms = 5000)
{
    return waitUntil(
        [&] {
            LineClient client;
            client.send({{"type", "hello"}, {"client", "test-wait"}, {"version", "0"}});
            const json list = client.next("sessions", {}, 1000);
            return list.contains("sessions") && pred(list["sessions"]);
        },
        ms);
}

// Every id is listed, with `state` if one is given.
inline bool waitListed(const std::vector<std::string> &ids, const std::string &state = "", int ms = 5000)
{
    return waitList(
        [&](const json &sessions) {
            return std::all_of(ids.begin(), ids.end(), [&](const std::string &id) {
                return std::any_of(sessions.begin(), sessions.end(), [&](const json &s) {
                    return s.value("id", "") == id && (state.empty() || s.value("state", "") == state);
                });
            });
        },
        ms);
}

// ---- Private files

// Whether `path` is private like mode `mode` (0600, 0700) says. Windows has no
// mode bits: there the file must exist and its DACL may only let this user,
// SYSTEM and the Administrators in (sys::makePrivate's entries).
inline bool privateMode(const std::string &path, unsigned mode)
{
#ifdef _WIN32
    (void)mode;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (GetNamedSecurityInfoW(sys::widen(path).c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl,
                              nullptr, &descriptor)
            != ERROR_SUCCESS
        || !dacl) {
        if (descriptor)
            LocalFree(descriptor);
        return false; // missing, or no DACL at all: open to everyone
    }
    HANDLE token = nullptr;
    OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token);
    unsigned char userBuffer[256] = {};
    DWORD size = sizeof userBuffer;
    const bool haveUser = token && GetTokenInformation(token, TokenUser, userBuffer, size, &size);
    if (token)
        CloseHandle(token);
    PSID me = haveUser ? reinterpret_cast<TOKEN_USER *>(userBuffer)->User.Sid : nullptr;
    unsigned char systemSid[SECURITY_MAX_SID_SIZE], adminsSid[SECURITY_MAX_SID_SIZE];
    DWORD systemSize = sizeof systemSid, adminsSize = sizeof adminsSid;
    CreateWellKnownSid(WinLocalSystemSid, nullptr, systemSid, &systemSize);
    CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, adminsSid, &adminsSize);
    bool ok = me != nullptr;
    for (DWORD i = 0; ok && i < dacl->AceCount; ++i) {
        void *ace = nullptr;
        if (!GetAce(dacl, i, &ace))
            continue;
        const auto *header = static_cast<ACE_HEADER *>(ace);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE)
            continue;
        PSID sid = &static_cast<ACCESS_ALLOWED_ACE *>(ace)->SidStart;
        ok = EqualSid(sid, me) || EqualSid(sid, systemSid) || EqualSid(sid, adminsSid);
    }
    LocalFree(descriptor);
    return ok;
#else
    struct stat st;
    return ::stat(path.c_str(), &st) == 0 && (st.st_mode & 07777) == mode;
#endif
}

// ---- Symbolic links

// symlink(target, link). Windows lets only an administrator or Developer
// Mode make one: false there without that, and the checks that need links
// are skipped (linksSkipped says so once).
inline bool makeSymlink(const std::string &target, const std::string &link)
{
#ifdef _WIN32
    std::error_code ec;
    if (std::filesystem::is_directory(target, ec))
        std::filesystem::create_directory_symlink(target, link, ec);
    else
        std::filesystem::create_symlink(target, link, ec);
    return !ec;
#else
    return ::symlink(target.c_str(), link.c_str()) == 0;
#endif
}

inline void linksSkipped(const char *what)
{
    std::printf("skip %s: no symbolic links here (Windows without Developer Mode)\n", what);
}

// ---- Running a command

struct RunResult {
    int status = -1;
    std::string out; // stdout and stderr, trailing line ends cut
};

#ifdef _WIN32
// The tests write their commands for a POSIX shell (quotes, `NAME=value cmd`,
// pipes, $(...)). On Windows that is the sh of MSYS2 or Git for Windows:
// $PVAI_TEST_SH, else the first of the usual places that exists.
inline std::string posixShell()
{
    static const std::string shell = [] {
        if (const char *own = std::getenv("PVAI_TEST_SH"); own && *own)
            return std::string(own);
        for (const char *candidate : {"C:/msys64/usr/bin/sh.exe", "C:/Program Files/Git/usr/bin/sh.exe",
                                      "C:/Program Files/Git/bin/sh.exe"})
            if (std::filesystem::exists(candidate))
                return std::string(candidate);
        std::fprintf(stderr, "no POSIX sh found: install Git for Windows or MSYS2, or set PVAI_TEST_SH\n");
        std::exit(2);
    }();
    return shell;
}
#endif

// `command 2>&1` through popen. `trim`: cut the trailing line ends.
inline RunResult runCommand(const std::string &command, bool trim = true)
{
    RunResult result;
#ifdef _WIN32
    // The command goes to sh in a script file, which spares it cmd.exe's
    // quoting. MSYS turns arguments that look like POSIX paths into Windows
    // ones on the way to a native program; the tests pass such paths as
    // they are, so that is off.
    static int serial = 0;
    const std::string script = (std::filesystem::temp_directory_path() / ("pvai-test-" + std::to_string(::_getpid()) + "-"
                                                                          + std::to_string(++serial) + ".sh"))
                                   .generic_string();
    {
        std::ofstream out(script, std::ios::binary);
        out << "export MSYS2_ARG_CONV_EXCL='*' MSYS_NO_PATHCONV=1\n" << command << "\n";
    }
    // cmd.exe /c runs the line; it drops the first and the last quote of a
    // line that starts with one, so the whole line gets a pair of its own.
    FILE *pipe = ::_popen(("\"\"" + posixShell() + "\" \"" + script + "\" 2>&1\"").c_str(), "rb");
#else
    FILE *pipe = ::popen((command + " 2>&1").c_str(), "r");
#endif
    if (!pipe)
        return result;
    char buffer[4096];
    while (std::fgets(buffer, sizeof buffer, pipe))
        result.out += buffer;
#ifdef _WIN32
    result.status = ::_pclose(pipe); // the exit code itself
    std::filesystem::remove(script);
    // A native program's stdout in text mode ends lines with \r\n.
    for (std::size_t at; (at = result.out.find("\r\n")) != std::string::npos;)
        result.out.erase(at, 1);
#else
    const int status = ::pclose(pipe);
    result.status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
    while (trim && !result.out.empty() && (result.out.back() == '\n' || result.out.back() == '\r'))
        result.out.pop_back();
    return result;
}

// Runs `pvai args` with `env` before it and `input` on stdin.
inline RunResult runPvai(const std::string &pvai, const std::string &args, const std::string &env = "", const std::string &input = "")
{
    // (quoted: a Windows path has a drive colon and maybe spaces)
    return runCommand((input.empty() ? "" : "printf %s '" + input + "' | ") + env + " '" + pvai + "' " + args);
}

// ---- The base of the fake agents: a unix socket with one client at a time
// and a thread that moves messages. A subclass decides how they are framed
// (encode, onData) and answers (onMessage); it calls start() at the end of
// its constructor and stop() at the start of its destructor.

class FakeServer {
public:
    // `holdUntilConnected`: messages sent while nobody is connected wait for
    // the client; otherwise they are dropped.
    explicit FakeServer(const std::string &path, bool holdUntilConnected = false) : hold_(holdUntilConnected)
    {
        std::filesystem::create_directories(std::filesystem::path(path).parent_path());
        listen_ = sys::socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path.c_str());
        sys::bind(listen_, reinterpret_cast<sockaddr *>(&addr), sizeof addr);
        sys::listen(listen_, 4);
    }
    virtual ~FakeServer() { stop(); }
    FakeServer(const FakeServer &) = delete;
    FakeServer &operator=(const FakeServer &) = delete;

    // To the client, from any thread.
    void send(const json &message)
    {
        std::lock_guard lock(mutex_);
        out_.push_back(message);
    }
    void respond(const json &request, const json &result)
    {
        send({{"jsonrpc", "2.0"}, {"id", request["id"]}, {"result", result}});
    }

    // Drops what was received so far.
    void clearReceived()
    {
        std::lock_guard lock(mutex_);
        in_.clear();
    }

    // The first message from the daemon that matches, waiting up to `ms`;
    // null when none came. `remove`: take it off the list.
    json take(const std::function<bool(const json &)> &pred, int ms = 3000, bool remove = true)
    {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < until) {
            {
                std::lock_guard lock(mutex_);
                for (auto it = in_.begin(); it != in_.end(); ++it)
                    if (pred(*it)) {
                        json m = *it;
                        if (remove)
                            in_.erase(it);
                        return m;
                    }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return nullptr;
    }

protected:
    void start() { thread_ = std::thread([this] { loop(); }); }
    void stop()
    {
        if (!thread_.joinable())
            return;
        stop_ = true;
        thread_.join();
        sys::close(listen_);
    }

    // A connection came in (the loop thread); the client after this.
    virtual void onAccept(int /*fd*/) {}
    // Bytes from the client (the loop thread). By default lines of JSON.
    virtual void onData(const std::string &chunk)
    {
        lines_.append(chunk);
        for (auto end = lines_.find('\n'); end != std::string::npos; end = lines_.find('\n')) {
            json m = json::parse(lines_.substr(0, end), nullptr, false);
            lines_.erase(0, end + 1);
            push(m);
            onMessage(m);
        }
    }
    // One message was received and stored (the loop thread).
    virtual void onMessage(const json & /*message*/) {}
    // A message on the wire.
    virtual std::string encode(const json &message) { return message.dump() + "\n"; }

    // Stores a received message for take().
    void push(const json &message)
    {
        std::lock_guard lock(mutex_);
        in_.push_back(message);
    }
    // Writes at once; the loop thread only.
    void writeNow(const json &message)
    {
        const std::string data = encode(message);
        if (client_ >= 0)
            (void)sys::write(client_, data.data(), data.size());
    }

private:
    void loop()
    {
        while (!stop_) {
            pollfd p[2] = {{listen_, POLLIN, 0}, {client_, POLLIN, 0}};
            ::poll(p, 2, 20);
            if (p[0].revents & POLLIN) {
                const int fd = sys::accept(listen_, nullptr, nullptr);
                onAccept(fd);
                client_ = fd;
            }
            if (client_ >= 0 && (p[1].revents & (POLLIN | POLLHUP))) {
                char chunk[65536];
                const ssize_t n = sys::read(client_, chunk, sizeof chunk);
                if (n <= 0) {
                    sys::close(client_);
                    client_ = -1;
                } else {
                    onData(std::string(chunk, static_cast<std::size_t>(n)));
                }
            }
            std::deque<json> out;
            {
                std::lock_guard lock(mutex_);
                if (!hold_ || client_ >= 0)
                    out.swap(out_);
            }
            for (const auto &m : out)
                writeNow(m);
        }
        if (client_ >= 0)
            sys::close(client_);
    }

    bool hold_;
    int listen_ = -1;
    int client_ = -1;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::mutex mutex_;
    std::deque<json> out_;
    std::deque<json> in_;
    std::string lines_;
};

// SHA-256 of `data` in lower-case hex.
inline std::string sha256(const std::string &data)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    EVP_Digest(data.data(), data.size(), digest, &length, EVP_sha256(), nullptr);
    static const char hex[] = "0123456789abcdef";
    std::string out;
    for (unsigned int i = 0; i < length; ++i) {
        out += hex[digest[i] >> 4];
        out += hex[digest[i] & 15];
    }
    return out;
}

// Files as they are, byte for byte.
namespace binfile {
inline std::string readFile(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

inline void writeFile(const std::string &path, const std::string &text)
{
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream(path, std::ios::binary) << text;
}
} // namespace binfile

// Files in text mode (CR LF on Windows); `executable`: for the owner only.
namespace textfile {
inline void writeFile(const std::string &path, const std::string &text, bool executable = false)
{
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream(path) << text;
    if (executable)
        std::filesystem::permissions(path, std::filesystem::perms::owner_all);
}

inline std::string readFile(const std::string &path)
{
    std::ifstream in(path);
    return std::string(std::istreambuf_iterator<char>(in), {});
}
} // namespace textfile

// The session `id` in a `sessions` message, or an empty object.
inline json sessionIn(const json &sessions, const std::string &id)
{
    if (sessions.is_object() && sessions.contains("sessions"))
        for (const auto &s : sessions["sessions"])
            if (s.value("id", "") == id)
                return s;
    return json::object();
}

// The next `sessions` list in which `id` matches `pred`.
inline json waitSession(LineClient &client, const std::string &id, const std::function<bool(const json &)> &pred, int ms = 3000)
{
    const json found = client.next("sessions", [&](const json &m) {
        const json s = sessionIn(m, id);
        return !s.empty() && pred(s);
    }, ms);
    return sessionIn(found, id);
}

// A hook event of the session `id` whose Claude Code has the pid 4242.
namespace pid4242 {
inline void hook(const std::string &id, json event)
{
    LineClient c;
    c.send({{"type", "hook"}, {"claudePid", 4242}, {"id", id}, {"event", std::move(event)}});
    c.next(300);
}

} // namespace pid4242

} // namespace pvai::test
