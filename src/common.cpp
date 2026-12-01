#include "common.h"
#include "files.h"
#include "text.h"

#include <filesystem>

#include <arpa/inet.h>
#include <fcntl.h>
#include <pwd.h>
#include <netinet/in.h>
#include <sys/socket.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif

#include <cerrno>
#include <climits>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <stdexcept>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

extern char **environ;

namespace pvai {

namespace {

void makeDir(const std::string &path, mode_t mode)
{
    if (::mkdir(path.c_str(), mode) != 0 && errno != EEXIST)
        throw std::runtime_error("cannot create " + path + ": " + std::strerror(errno));
}

// Creates the directory, or accepts one that exists: it must be a real
// directory (no symlink) of ours that nobody else can enter. A foreign or
// open one is refused, not repaired.
void makePrivateDir(const std::string &path)
{
    makeDir(path, 0700);
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0)
        throw std::runtime_error("cannot check " + path + ": " + std::strerror(errno));
    if (!S_ISDIR(st.st_mode) || st.st_uid != ::getuid() || (st.st_mode & 077) != 0)
        throw std::runtime_error(path + " is not a private directory of this user (owner, mode 0700 needed); remove it or set XDG_RUNTIME_DIR");
}

bool fillUnixAddress(sockaddr_un &address, const std::string &path)
{
    std::memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof address.sun_path)
        return false;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    return true;
}

} // namespace

std::string runtimeDir()
{
    std::string dir;
    // Without XDG_RUNTIME_DIR (a systemd-run job, cron) the user's runtime
    // directory is still where logind made it: the same socket as a login.
    const std::string userRun = "/run/user/" + std::to_string(::getuid());
    struct stat st;
    if (const char *xdg = std::getenv("XDG_RUNTIME_DIR"); xdg && *xdg) {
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
    makePrivateDir(dir);
    return dir;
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
        base = homeDir() + "/.config";
    makeDir(base, 0755);
    makeDir(base + "/pvai", 0700);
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
        ::close(fd);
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
    const std::string path = claudeTokenPath();
    // mkstemp makes the file 0600 from the start.
    std::string temp = path + ".XXXXXX";
    const int fd = ::mkstemp(temp.data());
    if (fd < 0)
        return false;
    setCloseOnExec(fd);
    const bool ok = ::fchmod(fd, 0600) == 0 && writeAll(fd, token + "\n") && ::fsync(fd) == 0;
    ::close(fd);
    if (!ok || ::rename(temp.c_str(), path.c_str()) != 0) {
        ::unlink(temp.c_str());
        return false;
    }
    return true;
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
        ::close(fd);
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

bool isClaudeCommand(const std::string &command)
{
    if (command.empty())
        return false;
    const auto slash = command.rfind('/');
    if (command.substr(slash == std::string::npos ? 0 : slash + 1) == "claude")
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
    char buffer[PATH_MAX];
#ifdef __APPLE__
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
}

std::string stableExe()
{
    return stableExe(selfExe());
}

void resetChildSignals()
{
    // An ignored signal stays ignored through exec: the program and its
    // shell commands would not get a SIGPIPE when their reader goes.
    for (const int sig : {SIGPIPE, SIGINT, SIGQUIT, SIGTSTP})
        ::signal(sig, SIG_DFL);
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
    if (const passwd *entry = ::getpwuid(::geteuid()); entry && entry->pw_name)
        return entry->pw_name;
    return std::to_string(::geteuid());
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

std::string randomHex(std::size_t bytes)
{
    std::string raw(bytes, '\0');
#if defined(__APPLE__)
    arc4random_buf(raw.data(), raw.size());
#else
    std::size_t got = 0;
#if defined(__linux__)
    while (got < raw.size()) {
        const ssize_t n = ::getrandom(raw.data() + got, raw.size() - got, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += static_cast<std::size_t>(n);
    }
#endif
    if (got < raw.size()) {
        std::ifstream urandom("/dev/urandom", std::ios::binary);
        if (!urandom.read(raw.data(), static_cast<std::streamsize>(bytes)))
            throw std::runtime_error("cannot read /dev/urandom");
    }
#endif
    return hexEncode(reinterpret_cast<const unsigned char *>(raw.data()), raw.size());
}

void dropClaudeEnvironment()
{
    std::vector<std::string> names;
    for (char **e = environ; *e; ++e) {
        const std::string name(*e, std::strcspn(*e, "="));
        // The owner's login token is theirs, not the parent session's.
        if (name == kEnvClaudeToken)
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
    return h && *h ? h : "/";
}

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
        ::close(fd);
}

// What the child does between fork and exec.
[[noreturn]] void runChild(const ChildOptions &options)
{
    resetChildSignals();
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
        runChild(options);
    if (pid > 0 && options.detach) {
        ::waitpid(pid, nullptr, 0);
        return 0;
    }
    return pid;
}

bool readAvailable(int fd, std::string &out, std::size_t cap)
{
    char buffer[4096];
    // At most this much per call, so that a flooding peer cannot keep the loop here.
    constexpr std::size_t kPerCall = 1024 * 1024;
    std::size_t total = 0;
    while (total < kPerCall) {
        const ssize_t n = ::read(fd, buffer, sizeof buffer);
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

int connectUnix(const std::string &path)
{
    sockaddr_un address;
    if (!fillUnixAddress(address, path))
        return -1;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    setCloseOnExec(fd);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

int listenUnix(const std::string &path)
{
    sockaddr_un address;
    if (!fillUnixAddress(address, path))
        return -1;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    setCloseOnExec(fd);
    ::unlink(path.c_str());
    if (::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0
        || ::listen(fd, 16) != 0) {
        ::close(fd);
        return -1;
    }
    ::chmod(path.c_str(), 0600);
    return fd;
}

int listenTcp(const std::string &host, int port)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    setCloseOnExec(fd);
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    if (::inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1
        || ::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0
        || ::listen(fd, 16) != 0) {
        const int saved = errno;
        ::close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

void keepAlive(int fd)
{
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
}

void setNonBlocking(int fd)
{
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
}

void setCloseOnExec(int fd)
{
    ::fcntl(fd, F_SETFD, ::fcntl(fd, F_GETFD) | FD_CLOEXEC);
}

bool writeAll(int fd, const std::string &data)
{
    return writeAll(fd, data.data(), data.size());
}

bool writeAll(int fd, const char *data, std::size_t size)
{
    std::size_t done = 0;
    while (done < size) {
        const ssize_t n = ::write(fd, data + done, size - done);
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
    ::close(fd_);
}

long PlainStream::read(char *buffer, std::size_t size)
{
    for (;;) {
        const ssize_t n = ::read(fd_, buffer, size);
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
        const ssize_t n = ::write(fd_, data, size);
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
    if (options.mode != 0600) {
        const mode_t mask = ::umask(0);
        ::umask(mask);
        ::fchmod(fd, options.mode & ~mask);
    }
    const bool ok = writeAll(fd, data) && (!options.sync || ::fsync(fd) == 0);
    ::close(fd);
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
    if (::rename(temp.c_str(), path.c_str()) != 0) {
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
        message = json::parse(line, nullptr, false);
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
