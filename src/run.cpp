// pvai run: Claude Code in a pseudo-terminal of ours. The owner's terminal is
// passed through unchanged; the daemon may type a prompt into it, which it
// only does while Claude's prompt is free (the daemon knows from the hooks).
#include "common.h"
#include "draft.h"
#include "run.h"
#include "screen.h"
#include "inbox.h"
#include "restore.h"
#include "service.h"
#include "text.h"

#include "sys.h"
#ifndef _WIN32
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>
#endif

#if defined(__APPLE__)
#include <util.h>
#elif !defined(_WIN32)
#include <pty.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <memory>
#include <deque>
#include <optional>
#include <thread>
#include <cctype>
#include <cstdint>
#include <map>

namespace pvai {

namespace {

using Clock = std::chrono::steady_clock;

// PVAI_TRACE_PTY=<file>: every chunk written to and read from the PTY master,
// and the wrapper's decisions around typing, one timestamped line each.
// Off (and free: one bool test) unless the variable names a file.
class PtyTrace {
public:
    explicit PtyTrace(const std::string &id) : id_(id)
    {
        const char *path = std::getenv("PVAI_TRACE_PTY");
        if (path && *path)
            out_.open(path, std::ios::app | std::ios::binary);
    }
    bool on() const { return out_.is_open(); }
    // ">" written to the master, "<" read from it.
    void data(char direction, const char *bytes, std::size_t size)
    {
        if (!on())
            return;
        static const char digits[] = "0123456789abcdef";
        std::string text;
        for (std::size_t i = 0; i < size; ++i) {
            const unsigned char c = static_cast<unsigned char>(bytes[i]);
            if (c == '\\') {
                text += "\\\\";
            } else if (c == '"') {
                text += "\\\"";
            } else if (c >= 0x20 && c < 0x7f) {
                text += static_cast<char>(c);
            } else {
                text += "\\x";
                text += digits[c >> 4];
                text += digits[c & 15];
            }
        }
        line(std::string(1, direction) + " " + std::to_string(size) + " \"" + text + "\"");
    }
    // A decision of the wrapper.
    void mark(const std::string &what)
    {
        if (on())
            line("# " + what);
    }

private:
    void line(const std::string &body)
    {
        const auto now = std::chrono::system_clock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
        const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
        std::tm parts{};
#ifdef _WIN32
        localtime_s(&parts, &seconds);
#else
        localtime_r(&seconds, &parts);
#endif
        char stamp[96];
        std::snprintf(stamp, sizeof stamp, "%04d-%02d-%02d %02d:%02d:%02d.%03d", parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday,
                      parts.tm_hour, parts.tm_min, parts.tm_sec, static_cast<int>(ms % 1000));
        out_ << stamp << ' ' << id_ << ' ' << body << '\n';
        out_.flush();
    }
    std::ofstream out_;
    std::string id_;
};

// -1 once the child is reaped: its pid may be another process's by then, and
// a signal handler reads this.
std::atomic<pid_t> g_child{-1};
static_assert(std::atomic<pid_t>::is_always_lock_free, "read in a signal handler");
int g_winchPipe[2] = {-1, -1};
// What the owner types: stdin, on Windows a socket the console reader fills
// (sys::consoleInput), since the loops poll sockets only there.
int g_input = STDIN_FILENO;
#ifndef _WIN32
termios g_savedTermios;
#endif
bool g_rawTerminal = false;

void restoreTerminal()
{
    if (g_rawTerminal) {
#ifndef _WIN32 // sys::consoleRaw restores the console at exit itself
        ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_savedTermios);
#endif
        g_rawTerminal = false;
    }
}

// The terminal's state before raw mode, to go back to (and, on POSIX, the
// modes the pseudo-terminal starts with).
void saveTerminal()
{
#ifndef _WIN32
    ::tcgetattr(STDIN_FILENO, &g_savedTermios);
#endif
}

// The owner's terminal size (TIOCGWINSZ); false when there is none.
bool terminalSize(winsize &size)
{
#ifdef _WIN32
    return sys::consoleSize(size);
#else
    return ::ioctl(STDIN_FILENO, TIOCGWINSZ, &size) == 0;
#endif
}

// The pseudo-terminal's size (TIOCSWINSZ): the child gets a resize.
void setPtySize(int master, const winsize &size)
{
#ifdef _WIN32
    sys::resizePty(master, size.ws_row, size.ws_col);
#else
    ::ioctl(master, TIOCSWINSZ, &size);
#endif
}

#ifndef _WIN32
void onWinch(int)
{
    const int saved = errno;
    [[maybe_unused]] const auto n = sys::write(g_winchPipe[1], "w", 1);
    errno = saved;
}
#endif

// The terminal as it is now (g_savedTermios) goes raw, and back at exit.
void enterRawTerminal()
{
#ifdef _WIN32
    sys::consoleRaw();
    g_rawTerminal = true;
#else
    termios raw = g_savedTermios;
    ::cfmakeraw(&raw);
    ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    g_rawTerminal = true;
    std::atexit(restoreTerminal);
#endif
}

// A resize of the terminal makes g_winchPipe[0] readable.
void watchWindowSize()
{
#ifdef _WIN32
    // One reader thread for both: the typed bytes become g_input, size
    // changes g_winchPipe[0]. A stdin that is no console (a pipe) is copied
    // into a socket by a thread of its own.
    g_input = sys::consoleInput(&g_winchPipe[0]);
    if (g_input < 0) {
        HANDLE in = GetStdHandle(STD_INPUT_HANDLE), copy = nullptr;
        if (in && in != INVALID_HANDLE_VALUE
            && DuplicateHandle(GetCurrentProcess(), in, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
            g_input = sys::bridgeFromHandle(copy);
    }
    if (g_input >= 0)
        setNonBlocking(g_input);
#else
    if (sys::pipe(g_winchPipe) == 0) {
        setNonBlocking(g_winchPipe[0]);
        setCloseOnExec(g_winchPipe[0]);
        setCloseOnExec(g_winchPipe[1]);
        ::signal(SIGWINCH, onWinch);
    }
#endif
}

void forwardSignal(int signal)
{
    if (const pid_t child = g_child; child > 0)
        sys::kill(child, signal);
}

// A signal the wrapper itself got (the terminal closing, a host going down),
// not one of the daemon's own `terminate` or restart: the daemon is told with
// `exited`, so that a session ended by a reboot is not taken for one the owner ended.
volatile std::sig_atomic_t g_hostSignal = 0;

#ifndef _WIN32
void onHostSignal(int signal)
{
    g_hostSignal = signal;
    forwardSignal(signal);
}
#else
// The console window closes, the user logs off or the system shuts down:
// what SIGHUP and SIGTERM are on POSIX. Ctrl+C and Ctrl+Break belong to the
// child (raw mode delivers Ctrl+C as a key anyway).
BOOL WINAPI onConsoleEvent(DWORD event)
{
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT)
        return TRUE;
    g_hostSignal = SIGHUP;
    forwardSignal(SIGHUP);
    return FALSE;
}
#endif

// True while a daemon holds its lock: it runs, or is just starting and has
// not bound its socket yet. Nobody should be started then.
bool daemonLockHeld()
{
    const int fd = ::open((runtimeDir() + "/daemon.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    const bool held = !sys::tryLock(fd) && errno == EWOULDBLOCK;
    sys::close(fd); // also gives up a lock we just took
    return held;
}

void spawnDaemon()
{
    if (daemonLockHeld())
        return; // starting: the socket comes
    // Started on purpose: a `pvai daemon stop` no longer holds (service.h).
    setDaemonStopped(false);
    // Installed as a service: the daemon belongs to systemd, not to us.
    if (startServiceDaemon())
        return;
    rotateLog(runtimeDir() + "/daemon.log");
    ChildOptions options;
    options.argv = {"pvai", "daemon"};
    options.exe = selfExe();
    options.detach = true;
    options.in = Stdio::null();
    options.out = Stdio::append(runtimeDir() + "/daemon.log");
    options.err = Stdio::sameAsOut();
    spawnChild(options);
}

// Connects to the daemon, starting it when nobody listens. Blocks up to 3 s
// for the socket: for the first connect of a command only.
int connectDaemon(bool start)
{
    int fd = connectUnix(daemonSocket());
    if (fd >= 0 || !start)
        return fd;
    spawnDaemon();
    for (int i = 0; i < 30 && fd < 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        fd = connectUnix(daemonSocket());
    }
    return fd;
}

// The daemon went away under a running wrapper: connects without waiting,
// and starts one at most once per backoff period (2 s, doubling to 30 s).
class Reconnect {
public:
    void lost() { backoff_ = std::chrono::seconds(2); spawnAt_ = Clock::now() + backoff_; }
    int attempt()
    {
        const int fd = connectUnix(daemonSocket());
        if (fd >= 0) {
            lost();
            return fd;
        }
        if (Clock::now() >= spawnAt_) {
            spawnDaemon();
            spawnAt_ = Clock::now() + backoff_;
            backoff_ = std::min(backoff_ * 2, std::chrono::seconds(30));
        }
        return -1;
    }

private:
    std::chrono::seconds backoff_{2};
    Clock::time_point spawnAt_ = Clock::now() + std::chrono::seconds(2);
};

// Writes to a terminal that may be non-blocking (the descriptor is shared
// with whatever else holds it): waits for room instead of failing, but not
// longer than a few seconds for a terminal that has stopped reading.
bool writeTerminal(int fd, const char *data, std::size_t size)
{
    std::size_t done = 0;
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (done < size) {
        const ssize_t n = sys::write(fd, data + done, size - done);
        if (n > 0) {
            done += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (Clock::now() >= deadline)
                return false;
            pollfd p{fd, POLLOUT, 0};
            ::poll(&p, 1, 100);
            continue;
        }
        return false;
    }
    return true;
}

bool writeTerminal(int fd, const std::string &data)
{
    return writeTerminal(fd, data.data(), data.size());
}

std::string currentDir()
{
    char buffer[PATH_MAX];
    return ::getcwd(buffer, sizeof buffer) ? buffer : "";
}

long long msUntil(Clock::time_point at)
{
    return std::max<long long>(0, std::chrono::duration_cast<std::chrono::milliseconds>(at - Clock::now()).count());
}

// Frames between `pvai attach` and a detached wrapper: a type byte, a
// big-endian 32-bit length, the data. 'd' is terminal data both ways, 'r'
// a resize from the viewer ("rows cols"), 'x' the end of the session.
void appendFrame(std::string &out, char type, const char *data, std::size_t size)
{
    out += type;
    const auto n = static_cast<std::uint32_t>(size);
    for (int shift = 24; shift >= 0; shift -= 8)
        out += static_cast<char>((n >> shift) & 0xff);
    out.append(data, size);
}

std::string frame(char type, const std::string &data)
{
    std::string out;
    appendFrame(out, type, data.data(), data.size());
    return out;
}

bool nextFrame(std::string &buffer, char &type, std::string &data)
{
    if (buffer.size() < 5)
        return false;
    std::uint32_t n = 0;
    for (int i = 1; i <= 4; ++i)
        n = (n << 8) | static_cast<unsigned char>(buffer[static_cast<std::size_t>(i)]);
    if (buffer.size() < 5 + static_cast<std::size_t>(n))
        return false;
    type = buffer[0];
    data = buffer.substr(5, n);
    buffer.erase(0, 5 + n);
    return true;
}

// The terminal modes Claude Code switched on (bracketed paste, cursor,
// keyboard protocols), so a viewer that attaches later gets them too.
class ModeTracker {
public:
    void feed(const char *data, std::size_t n)
    {
        constexpr std::size_t keep = 24;
        // A sequence cut by the chunk's start: the kept tail and the first bytes of the chunk.
        if (!tail_.empty()) {
            joined_.assign(tail_);
            joined_.append(data, std::min(n, keep));
            scan(joined_, tail_.size());
        }
        scan(std::string_view(data, n), n);
        // What may still become a sequence: the stream's last bytes from an ESC on.
        if (n >= keep) {
            tail_.assign(data + (n - keep), keep);
        } else {
            tail_.append(data, n);
            if (tail_.size() > keep)
                tail_.erase(0, tail_.size() - keep);
        }
        const auto esc = tail_.find('\x1b');
        if (esc == std::string::npos)
            tail_.clear();
        else
            tail_.erase(0, esc);
    }
    bool on(const std::string &mode) const
    {
        const auto it = modes_.find(mode);
        return it != modes_.end() && it->second == 'h';
    }
    // What a shell needs after the program has gone: the modes it switched on
    // (paste, focus, mouse, the alternate screen) off again, the keyboard
    // protocol entries it pushed popped, colours and the cursor back.
    std::string resetSequence() const
    {
        static const char *const known[] = {"2004", "1004", "1000", "1001", "1002", "1003", "1005", "1006", "1015", "1016",
                                            "1049", "1047", "47", "2026"};
        std::string out = "\x1b[0m";
        for (const char *mode : known)
            if (on(mode))
                out += std::string("\x1b[?") + mode + "l";
        if (kitty_ > 0)
            out += "\x1b[<" + std::to_string(kitty_) + "u";
        out += "\x1b[?25h";
        return out;
    }
    std::string replay() const
    {
        std::string out;
        for (const auto &[mode, state] : modes_)
            out += "\x1b[?" + mode + state;
        return out;
    }

private:
    // The sequences that start before `limit` in `text`.
    void scan(std::string_view text, std::size_t limit)
    {
        // The kitty keyboard protocol: ESC [ > flags u pushes, ESC [ < n u pops.
        for (std::size_t at = 0; at < limit && (at = text.find("\x1b[", at)) != std::string_view::npos && at < limit; ++at) {
            if (at + 2 >= text.size() || (text[at + 2] != '>' && text[at + 2] != '<'))
                continue;
            std::size_t end = at + 3;
            while (end < text.size() && std::isdigit(static_cast<unsigned char>(text[end])))
                ++end;
            if (end >= text.size() || text[end] != 'u')
                continue;
            if (text[at + 2] == '>') {
                kitty_ = std::min(kitty_ + 1, 64);
            } else {
                const std::string digits(text.substr(at + 3, end - at - 3));
                const int pops = digits.empty() ? 1 : std::atoi(digits.substr(0, 6).c_str());
                kitty_ = std::max(0, kitty_ - pops);
            }
        }
        for (std::size_t at = 0; at < limit && (at = text.find("\x1b[?", at)) != std::string_view::npos && at < limit; ++at) {
            std::size_t end = at + 3;
            while (end < text.size() && (std::isdigit(static_cast<unsigned char>(text[end])) || text[end] == ';'))
                ++end;
            if (end >= text.size() || (text[end] != 'h' && text[end] != 'l') || end == at + 3)
                continue;
            modes_[std::string(text.substr(at + 3, end - at - 3))] = text[end];
        }
    }

    std::string tail_, joined_;
    std::map<std::string, char> modes_;
    int kitty_ = 0; // pushed and not popped
};

// Spots Claude Code's folder trust question in the raw output: the letters
// outside escape sequences, since the screen is drawn with cursor moves
// instead of spaces.
class TrustSpotter {
public:
    bool feed(const char *data, std::size_t n)
    {
        if (seen_)
            return false; // asked once; no more scanning
        strip_.feed(data, n, letters_);
        if (letters_.size() > 400)
            letters_.erase(0, letters_.size() - 200);
        if (letters_.find("Itrustthisfolder") == std::string::npos)
            return false;
        seen_ = true;
        return true;
    }

private:
    LetterStripper strip_;
    std::string letters_;
    bool seen_ = false;
};

// Spots Claude Code's "Adding a new directory" question for pvai's own inbox
// (--add-dir): true once per such dialog. Any other directory is left alone.
// Letters only, like TrustSpotter.
class AddDirSpotter {
public:
    explicit AddDirSpotter(const std::string &dir) : want_(lowerLetters(dir)) {}

    bool feed(const char *data, std::size_t n)
    {
        strip_.feed(data, n, letters_);
        // Lower case: a drive letter may differ in case from the path asked for.
        for (char &c : letters_)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        // Structure, not sentences: "Adding a new directory", then exactly our
        // path; the explanation after it changes with Claude Code's versions
        // and is ignored. The repository variant is excluded later, off the
        // screen (addDirAction), which is also what decides the keys.
        static const std::string head = "addinganewdirectory";
        bool match = false;
        for (;;) {
            const auto at = letters_.find(head);
            if (at == std::string::npos)
                break;
            const auto from = at + head.size();
            if (letters_.size() < from + want_.size() && !want_.empty())
                break; // the path is not complete yet
            if (!want_.empty() && letters_.compare(from, want_.size(), want_) == 0) {
                match = true;
                letters_.erase(0, from + want_.size());
            } else {
                letters_.erase(0, from); // another directory: left alone
            }
        }
        if (letters_.size() > 400)
            letters_.erase(0, letters_.size() - 200);
        return match;
    }

private:
    LetterStripper strip_;
    std::string letters_, want_;
};

struct Viewer {
    std::unique_ptr<Conn> conn; // only its fd and buffers; frames are not lines
    std::string in;
    std::string out;
};

// The same command, going on with conversation `id`: an earlier
// --continue or --resume (with its id, if it had one) gives way to
// `--resume <id>`.
std::vector<std::string> resumeCommand(const std::vector<std::string> &command, const std::string &id)
{
    std::vector<std::string> out;
    for (std::size_t i = 0; i < command.size(); ++i) {
        const std::string &arg = command[i];
        if (i > 0 && (arg == "--continue" || arg == "-c" || arg.rfind("--resume=", 0) == 0))
            continue;
        if (i > 0 && (arg == "--resume" || arg == "-r")) {
            if (i + 1 < command.size() && command[i + 1].rfind("-", 0) != 0)
                ++i;
            continue;
        }
        out.push_back(arg);
    }
    if (!id.empty()) {
        out.push_back("--resume");
        out.push_back(id);
    }
    return out;
}

// For a wrapper the daemon launched: a `stop` can get there before it, and
// the program must then not start at all, which the answer to `register`
// comes too late for. A daemon that does not know the question answers with
// an error: go on, as when none answers.
bool endedBeforeStart(const std::string &id)
{
    const int fd = connectDaemon(false);
    if (fd < 0)
        return false;
    Conn conn(fd);
    conn.send({{"type", "starting"}, {"id", id}});
    std::vector<json> answer;
    const auto until = Clock::now() + std::chrono::seconds(2);
    while (answer.empty() && conn.flush() && Clock::now() < until) {
        pollfd p{fd, static_cast<short>(POLLIN | (conn.wantsWrite() ? POLLOUT : 0)), 0};
        if (::poll(&p, 1, 100) > 0 && !conn.readMessages(answer))
            break;
    }
    return !answer.empty() && pvai::str(answer.front(), "type") == "terminate";
}

} // namespace

bool childEnded(std::atomic<pid_t> &child)
{
    const pid_t pid = child;
    if (pid <= 0 || sys::waitpid(pid, nullptr, WNOHANG) != pid)
        return false;
    child = -1;
    return true;
}

// The child has ended or is going to: waits for it, and kills it when it is
// still there at `deadline`. Never waits for ever.
void reapChild(std::atomic<pid_t> &child, int *status, std::chrono::steady_clock::time_point deadline)
{
    const pid_t pid = child;
    if (pid <= 0)
        return; // reaped before (and waitpid(-1) would take any child)
    for (;;) {
        const pid_t r = sys::waitpid(pid, status, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR))
            break;
        if (r == 0 && Clock::now() >= deadline) {
            sys::kill(pid, SIGKILL);
            while (sys::waitpid(pid, status, 0) < 0 && errno == EINTR) {
            }
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    child = -1;
}

int runWrapper(const WrapperOptions &options)
{
    if (!options.id.empty() && endedBeforeStart(options.id))
        return 0;
    // (Its own id skips one whose files are there: a session that runs, or has just died.)
    const std::string id = options.id.empty() ? newSessionId(runtimeDir()) : options.id;
    const std::string cwd = currentDir();
    const bool detached = options.detached;
    PtyTrace trace(id);
    // Read once: Claude Code and its Bash tool children have no use for it.
    ::unsetenv("PVAI_TRACE_PTY");

    const bool tty = !detached && ::isatty(STDIN_FILENO);
    winsize size{};
    size.ws_row = 40;
    size.ws_col = 120;
    if (tty) {
        saveTerminal();
        terminalSize(size);
        // A terminal that does not know its size (an ssh without a pty size)
        // says 0x0.
        if (size.ws_row == 0 || size.ws_col == 0) {
            size.ws_row = 40;
            size.ws_col = 120;
        }
    }

    std::unique_ptr<Conn> daemon;
    if (const int fd = connectDaemon(true); fd >= 0)
        daemon = std::make_unique<Conn>(fd);
    else if (!detached)
        std::fprintf(stderr, "pvai: no daemon at %s, running without voice\r\n", daemonSocket().c_str());

    // A detached session is seen through `pvai attach` on this socket.
    const std::string viewerPath = runtimeDir() + "/" + id + ".sock";
    if (detached) {
        // listenUnix replaces a socket file: not one a live wrapper answers on.
        if (const int probe = connectUnix(viewerPath); probe >= 0) {
            sys::close(probe);
            std::fprintf(stderr, "pvai: session %s is running already\n", id.c_str());
            return 1;
        }
    }
    const int viewerListen = detached ? listenUnix(viewerPath) : -1;
    if (detached && viewerListen < 0)
        return 1;

    // The command runs in a pseudo-terminal; a `restart` from the daemon
    // runs it again in a new one, going on with the same conversation.
    std::vector<std::string> command = options.command;
    int master = -1;
    auto spawn = [&]() -> bool {
        // The stored Claude token is only a fallback: it is added when the
        // daemon's marker says the account login is missing, the file exists
        // and the environment has no token of its own. Checked at every
        // start, a restart's too, here and not in the child; the daemon is
        // not asked. Only Claude Code gets it, never another command.
        const auto tokenEnv = isClaudeCommand(command[0]) ? claudeTokenEnv() : std::vector<std::pair<std::string, std::string>>{};
        // Everything the child needs is made before the fork: between forkpty
        // and exec it only sets the environment and execs.
        std::vector<std::pair<std::string, std::string>> childEnv = {{kEnvId, id}, {kEnvSocket, daemonSocket()}};
        childEnv.insert(childEnv.end(), tokenEnv.begin(), tokenEnv.end());
        // Claude Code's prompt suggestions (dimmed ghost text in the prompt box)
        // break the typed check: a short prompt merges into the suggestion and
        // the box never equals the prompt, and the ghost hides a late paste. So
        // they are off in our sessions, unless the owner exported a choice.
        if (isClaudeCommand(command[0]) && !std::getenv("CLAUDE_CODE_ENABLE_PROMPT_SUGGESTION"))
            childEnv.emplace_back("CLAUDE_CODE_ENABLE_PROMPT_SUGGESTION", "false");
        std::vector<char *> childArgv;
        for (auto &arg : command)
            childArgv.push_back(arg.data());
        childArgv.push_back(nullptr);
        const std::string failure = "pvai: cannot run " + command[0] + ": ";
#ifdef _WIN32
        // A pseudo console (ConPTY) instead of forkpty; the environment is
        // ours plus childEnv, as after the setenv calls below.
        ChildOptions child;
        child.argv = command;
        child.search = true;
        child.dropEnv = false;
        child.env = childEnv;
        child.ptyRows = size.ws_row;
        child.ptyCols = size.ws_col;
        child.ptyMaster = &master;
        g_child = spawnChild(child);
        if (g_child < 0) {
            std::fprintf(stderr, "%s%s\n", failure.c_str(), std::strerror(errno));
            return false;
        }
        setNonBlocking(master);
        return true;
#else
        g_child = ::forkpty(&master, nullptr, tty ? &g_savedTermios : nullptr, &size);
        if (g_child < 0) {
            std::perror("pvai: forkpty");
            return false;
        }
        if (g_child == 0) {
            resetChildSignals();
            // The wrapper ends Claude Code with SIGHUP (the daemon's `stop`) and SIGTERM. A wrapper
            // that was started with them ignored (nohup, a CI job, an ssh command) would pass that on
            // through exec, and the first Claude Code it starts would never hear a stop; a relaunch
            // would pass on the wrapper's own handlers until exec instead.
            ::signal(SIGHUP, SIG_DFL);
            ::signal(SIGTERM, SIG_DFL);
            for (const auto &[name, value] : childEnv)
                ::setenv(name.c_str(), value.c_str(), 1);
            ::execvp(childArgv[0], childArgv.data());
            const char *reason = std::strerror(errno);
            [[maybe_unused]] const auto w1 = sys::write(STDERR_FILENO, failure.data(), failure.size());
            [[maybe_unused]] const auto w2 = sys::write(STDERR_FILENO, reason, std::strlen(reason));
            [[maybe_unused]] const auto w3 = sys::write(STDERR_FILENO, "\n", 1);
            ::_exit(127);
        }
        setNonBlocking(master);
        setCloseOnExec(master);
        return true;
#endif
    };
    if (!spawn())
        return 1;
    // The conversation to go on with once the child has ended; empty: a
    // fresh start (no transcript to resume yet).
    std::optional<std::string> restartWith;
    std::optional<Clock::time_point> restartKillAt;

    if (tty) {
        enterRawTerminal();
    }
    watchWindowSize();
#ifdef _WIN32
    SetConsoleCtrlHandler(onConsoleEvent, TRUE);
#else
    ::signal(SIGTERM, onHostSignal);
    ::signal(SIGHUP, onHostSignal);
#endif

    Draft draft;
    ModeTracker modes;
    TrustSpotter trust;
    bool trustAsked = false;
    AddDirSpotter addDir(inboxRoot());
    // The add-dir answer is read off the screen: Claude Code ignores keys in
    // the first moments after drawing the dialog, and a redraw (a viewer
    // with another size) shows it again. The spotter only starts it.
    std::optional<Clock::time_point> addDirAt; // next step while an answer is pending
    int addDirSteps = 0;
    bool addDirLatch = false; // gave up: no new answer until the dialog has left the screen
    // The dialog comes right at the start: once it was answered, or after
    // this window, the output is no longer scanned for it.
    bool addDirDone = false;
    auto addDirUntil = Clock::now() + std::chrono::minutes(10);
    auto addDirLog = [&](const std::string &what) {
        if (const int fd = openLogAppend(runtimeDir() + "/daemon.log"); fd >= 0) {
            const std::string line = "pvai: session " + id + ": add-dir dialog: " + what + "\n";
            writeAll(fd, line.data(), line.size());
            sys::close(fd);
        }
    };
    // Before the prompt box has shown for the first time, any screen that
    // takes its place is a start dialog for the owner, whatever its words.
    bool promptEver = false;
    bool startScreenLogged = false;
    const auto startedAt = Clock::now();
    auto startLog = [&](const std::string &what) {
        if (const int fd = openLogAppend(runtimeDir() + "/daemon.log"); fd >= 0) {
            const std::string line = "pvai: session " + id + ": start dialog: " + what + "\n";
            writeAll(fd, line.data(), line.size());
            sys::close(fd);
        }
    };
    // A dialog no hook reports (a picker, a notice to confirm): read off
    // the screen once the output has paused.
    Screen screen(size.ws_row, size.ws_col);
    std::string screenShown;
    bool promptShown = false; // the prompt box is on the screen, no dialog over it
    bool shellShown = false;  // that box is in shell mode ("!"): taken, like a draft
    bool draftSent = false;   // what the daemon last heard as `draft`
    std::string modeShown;    // the permission mode the footer shows
    bool loginShown = false;  // the footer says "Not logged in" (kept while a dialog hides the box)
    bool turnWorking = false; // a spinner line above the box says a turn, a compaction or a command works
    std::optional<Clock::time_point> screenCheckAt;
    // A dialog counts once the prompt box has stayed away a moment: it is
    // gone for a redraw, Ctrl+O or a picker page too.
    std::optional<Clock::time_point> dialogSince;
    auto sendScreen = [&] {
        daemon->send({{"type", "screen"}, {"dialog", screenShown.empty() ? json() : json(screenShown)}, {"prompt", promptShown},
                      {"mode", modeShown.empty() ? json() : json(modeShown)}, {"login", loginShown},
                      {"working", turnWorking}});
    };
    // Keys that go in one small group at a time: Claude Code drops control
    // keys that arrive in one large chunk.
    std::deque<std::string> paced;
    std::optional<Clock::time_point> pacedAt;
    std::chrono::milliseconds pacedGap{20};
    // The owner's unsent words, a box in shell mode, or one being emptied:
    // no prompt goes in.
    auto reportDraft = [&](bool force) {
        const bool dirty = draft.dirty() || shellShown || !paced.empty();
        if (daemon && (force || dirty != draftSent))
            daemon->send({{"type", "draft"}, {"dirty", dirty}});
        draftSent = dirty;
    };
    // A prompt typed with `verify`: pasted only into a free prompt box, and
    // Return only once the box shows it; else it did not go in.
    struct Typing {
        std::string before; // the box before the paste
        Clock::time_point until;
        std::string text;
        int seen = 0; // lines already showing it as a prompt before the paste
        bool already = false; // the box held it before: no paste, only the Return
        bool noReturn = false; // a test: the paste stays in the box, no Return, no submit check
    };
    // Claude Code redraws its box in several writes (taller for a long
    // paste): a screen read in the middle shows the new box above the old
    // empty one. A decision about the box waits for a screen that stood
    // still for kSettle; a synchronized-update frame left open counts as
    // done after kSyncStale, so a program that died mid-frame cannot block it.
    constexpr std::chrono::milliseconds kSettle{300};
    constexpr std::chrono::milliseconds kSyncStale{1000};
    Clock::time_point lastOutputAt{};
    auto screenSettled = [&] {
        const auto quiet = Clock::now() - lastOutputAt;
        return quiet >= kSettle && (!screen.syncOpen() || quiet >= kSyncStale);
    };
    // Something above the box may move without an end (the start screen of a
    // fresh Claude Code 2.1.358 did for over a minute, and no first prompt went
    // in): the prompt box and what stands under it, unchanged and at the same
    // row for kAreaSettle, will do as well. Asked again on every pass.
    constexpr std::chrono::milliseconds kAreaSettle{1000};
    std::string areaShown;
    Clock::time_point areaSince{};
    auto areaSettled = [&] {
        if (screen.syncOpen())
            return false; // half a frame says nothing
        std::string box, area;
        int top = -1;
        if (promptBox(screen, box, nullptr, &top)) {
            area = std::to_string(top);
            for (int r = top; r < screen.rows(); ++r)
                area += "\n" + screen.row(r);
        }
        if (area.empty() || area != areaShown) {
            areaShown = area;
            areaSince = Clock::now();
            return false;
        }
        return Clock::now() - areaSince >= kAreaSettle;
    };
    std::optional<Typing> typing;
    // A verified prompt that arrives while Claude Code is still drawing (its
    // answer just ended, a status line runs, the screen moves) waits for a
    // settled screen without one: typed on the Stop hook, the Return of a
    // prompt went into Claude Code's own queue, behind the turn that was
    // still closing. Past kHoldMax the daemon hears `typed` false and
    // retries as usual.
    struct Held {
        json message;
        Clock::time_point until;
    };
    constexpr std::chrono::milliseconds kHoldMax{3000};
    std::optional<Held> held;
    auto drawing = [&] { return (!screenSettled() && !areaSettled()) || turnWorkingShown(screen); };
    // After the Return of a verified paste: the box must change (emptied by
    // the submit, or anything else); else Claude Code ignored the Return and
    // it is pressed again, up to four times (1.5 s after the first Return, then 3 s
    // apart), and given up on only kSubmitGiveUp after the Return: a big session
    // may take many seconds to read its input while it is busy.
    struct SubmitCheck {
        std::string box; // the box as it was after the paste
        std::string text;
        int seen = 0;
        int presses = 0;
        Clock::time_point at;
        Clock::time_point giveUpAt;
    };
    constexpr std::chrono::milliseconds kSubmitGiveUp{14000};
    constexpr int kSubmitPresses = 4;
    std::optional<SubmitCheck> submitCheck;
    // A paste the check did not see go in may still stand in the box: it is
    // emptied before anything is typed again, else the retry adds to it.
    bool leftover = false;
    // Windows (ConPTY): a paste into an idle Claude Code can stay unread until the
    // next input byte. While the typing check still runs and the box does not show
    // the paste, one Ctrl+E (end of line: a no-op in a box that holds only the paste)
    // wakes it: up to 3 times, 800, 1800 and 3000 ms after the paste.
    std::optional<Clock::time_point> wakeAt;
    Clock::time_point pastedAt{};
    int wakeCount = 0; // wake keys sent for the current paste
    // Empties the prompt box wherever the cursor is, also a long or
    // multi-line one, and leaves shell mode: Ctrl+K and Ctrl+U each take
    // one line, Backspace into an empty box ends shell mode. Esc does neither.
    // An open dialog (a selection list over or under a box that stays) takes
    // every key: pvai's own keys (clearBox, the Return, a retried Return) stay
    // out while one stands. Only the daemon's explicit answers (keys, paced
    // from an answer) go in. The box is cleared once the dialog is gone
    // (`leftover`), the dialog is reported at once.
    bool pacedClear = false; // the paced keys are clearBox's own
    auto dialogStands = [&] { return !screenDialog(screen).empty(); };
    auto clearBox = [&] {
        if (dialogStands()) {
            trace.mark("clearBox skipped: a dialog stands");
            leftover = true;
            screenCheckAt = Clock::now();
            return;
        }
        trace.mark("clearBox");
        pacedClear = true;
        pacedGap = std::chrono::milliseconds(20);
        paced.assign(40, "\x0b\x15");
        paced.insert(paced.end(), 3, "\x7f");
        pacedAt = Clock::now();
        draft = Draft();
        reportDraft(false);
    };
    // how: "shown" (the box shows it, Return follows) or "taken" (a
    // conversation line shows it already, no Return), for the daemon's log.
    // reason, on a failure, says why for the daemon's log and the owner:
    // typing (keys still going), drawing (the screen is not settled), dialog,
    // no-box, draft (shell mode, the owner's words or a paste left over),
    // held (a prompt waits already, or the held one was dropped),
    // paste-not-shown (the paste went in, the box never showed it, the paste
    // is cleared; `box` and `expected` then say what the box held and what
    // was pasted, for the daemon's log: an encoding, emoji-width or timing
    // mismatch shows there).
    auto typed = [&](bool ok, const char *how = "", const char *reason = "", const std::string *box = nullptr, const std::string *expected = nullptr, bool withScreen = false) {
        if (trace.on())
            trace.mark(std::string("typed ok=") + (ok ? "true" : "false") + " how=" + how + (ok ? std::string() : std::string(" reason=") + reason) + (ok ? " (shown)" : (std::string(reason) == "paste-not-shown" ? " (not shown)" : "")) + (box ? " box=" + std::to_string(box->size()) + " bytes" : ""));
        if (daemon) {
            json message = {{"type", "typed"}, {"ok", ok}, {"how", how}, {"screen", ok && !withScreen ? json() : json(screenSnapshot(screen))}};
            if (!ok && *reason)
                message["reason"] = reason;
            if (wakeCount > 0)
                message["wakes"] = wakeCount;
            // Bytes cut at 200, on a character boundary; the log shortens further.
            auto shortText = [](std::string text) {
                if (text.size() > 200)
                    text.resize(utf8Boundary(text, 200));
                return text;
            };
            if (!ok && box)
                message["box"] = shortText(*box);
            if (!ok && expected)
                message["expected"] = shortText(*expected);
            daemon->send(message);
        }
        wakeCount = 0;
        wakeAt.reset();
        // The daemon retries once it hears the prompt is free: it needs the
        // screen as it is now, also when it did not change.
        if (daemon && !ok)
            sendScreen();
    };
    bool registered = false;
    std::string label = options.label; // the owner's rename (daemon `label`) replaces it
    // For a restore after a reboot (PROTOCOL.md): the terminal program this runs in, and the
    // arguments of Claude Code worth carrying over (the model, the permission mode).
    const std::string terminal = detached ? std::string() : restore::detectTerminal();
    const std::vector<std::string> restoreArgs =
        options.command.size() > 1 ? restore::restorableArgs({options.command.begin() + 1, options.command.end()}) : std::vector<std::string>();
    auto registerSelf = [&] {
        daemon->send({{"type", "register"}, {"version", kVersion}, {"id", id}, {"label", label}, {"cwd", cwd},
                      {"terminal", terminal}, {"args", restoreArgs},
                      {"pid", static_cast<int>(::getpid())}, {"claudePid", static_cast<long long>(g_child)}, {"running", registered}, {"detached", detached},
                      {"restart", true}, {"verify", true}, {"modes", true}, {"clear", true}, {"paced", true}, {"submitCheck", true}, {"typedUnchecked", true}, {"clearIf", true}});
        if (draft.dirty() || shellShown)
            reportDraft(true);
        if (trustAsked)
            daemon->send({{"type", "dialog"}, {"kind", "trust"}});
        if (!screenShown.empty())
            sendScreen();
        registered = true;
    };
    if (daemon)
        registerSelf();

    std::vector<std::unique_ptr<Viewer>> viewers;
    std::string toMaster;
    bool stdinOpen = !detached;
    std::optional<Clock::time_point> returnAt;
    std::optional<Clock::time_point> resizeBackAt; // the second half of a redraw nudge
    Clock::time_point lastInputNote{};
    Clock::time_point nextReconnect = Clock::now() + std::chrono::seconds(2);
    Reconnect reconnect;

    // Keys from the owner, from the terminal or an attached viewer.
    auto userBytes = [&](const char *data, std::size_t n) {
        toMaster.append(data, n);
        draft.feed(data, n);
        if (!daemon)
            return;
        reportDraft(false);
        // A lone Esc (not the start of a key sequence) may interrupt the turn.
        // `key` tells the daemon what may answer a dialog: Return, Esc or an
        // option digit; arrow keys and the terminal's own replies do not.
        const bool escape = n == 1 && data[0] == '\x1b';
        const bool digit = n == 1 && data[0] >= '0' && data[0] <= '9';
        const bool enter = std::memchr(data, '\r', n) || std::memchr(data, '\n', n);
        if (escape || digit || enter) {
            json note = {{"type", "input"}, {"key", escape ? "escape" : enter ? "return" : "digit"}};
            if (escape)
                note["escape"] = true;
            daemon->send(note);
            lastInputNote = Clock::now();
        } else if (Clock::now() - lastInputNote > std::chrono::seconds(1)) {
            daemon->send({{"type", "input"}, {"key", "other"}});
            lastInputNote = Clock::now();
        }
    };

    // Claude Code redraws its whole screen on a size change; a viewer that
    // just attached needs that.
    auto resize = [&](unsigned short rows, unsigned short cols, bool nudge) {
        if (rows == 0 || cols < 2)
            return;
        size.ws_row = rows;
        size.ws_col = cols;
        screen.resize(rows, cols);
        if (nudge) {
            winsize smaller = size;
            --smaller.ws_col;
            setPtySize(master, smaller);
            resizeBackAt = Clock::now() + std::chrono::milliseconds(120);
        } else {
            setPtySize(master, size);
        }
    };

    // After a restart's child has ended: the same conversation in a fresh
    // pseudo-terminal, with the screen state of a new start.
    auto relaunch = [&]() -> bool {
        sys::close(master);
        command = resumeCommand(command, *restartWith);
        restartWith.reset();
        restartKillAt.reset();
        if (!spawn())
            return false;
        if (daemon)
            daemon->send({{"type", "claude-pid"}, {"pid", static_cast<long long>(g_child)}});
        draft = Draft();
        modes = ModeTracker();
        trust = TrustSpotter();
        trustAsked = false;
        addDir = AddDirSpotter(inboxRoot());
        addDirAt.reset();
        addDirSteps = 0;
        addDirLatch = false;
        addDirDone = false;
        addDirUntil = Clock::now() + std::chrono::minutes(10);
        screen.reset();
        screenCheckAt.reset();
        if (daemon && !screenShown.empty()) {
            screenShown.clear();
            sendScreen();
        }
        screenShown.clear();
        promptShown = false;
        turnWorking = false;
        shellShown = false;
        modeShown.clear();
        loginShown = false; // a relaunch (a restart): the new screen says
        if (typing) {
            typing.reset();
            typed(false, "", "typing");
        }
        if (held) {
            held.reset();
            typed(false, "", "held");
        }
        toMaster.clear();
        returnAt.reset();
        submitCheck.reset();
        paced.clear();
        pacedAt.reset();
        reportDraft(false);
        return true;
    };

    // A prompt typed with `verify`, from the daemon or after it was held.
    auto startType = [&](const json &message) {
        std::string text = pvai::str(message, "text");
        std::string box;
        const bool verify = pvai::flag(message, "verify");
        const bool noReturn = pvai::flag(message, "noReturn");
        // Why the prompt cannot go in now, in a fixed order (one code). The
        // dialog comes before the box: a dialog hides it, and it is the more
        // useful word. Without `verify` the owner says the prompt is free
        // ("send anyway"): the free-box check is skipped, nothing else. Never
        // into a dialog the screen shows, and the Return still waits for the
        // paste to show in the box.
        const char *why = nullptr;
        bool shell = false;
        if (typing || submitCheck || !paced.empty())
            why = "typing";
        else if (screen.syncOpen())
            why = "drawing";
        else if (!screenDialog(screen).empty())
            why = "dialog";
        else if (verify && !promptBox(screen, box, &shell))
            why = "no-box";
        else if (verify && (shell || leftover))
            why = "draft";
        if (why) {
            typed(false, "", why);
            return;
        }
        if (!verify) {
            leftover = false;
            promptBox(screen, box);
        }
        // The text already stands in the box (a retry, or "send
        // anyway" after a Return that did not take): pasted again
        // it would stand there twice. Only the Return follows.
        if (promptStands(screen, text)) {
            trace.mark("typing: text already in the box, only Return follows, deadline 2000 ms");
            typing = Typing{box, Clock::now() + std::chrono::milliseconds(2000), text, promptLinesShown(screen, text), true, noReturn};
            return;
        }
        trace.mark(std::string("paste start: ") + std::to_string(text.size()) + " bytes, bracketed=" + (modes.on("2004") ? "yes" : "no") + ", deadline 5000 ms, box before=" + std::to_string(box.size()) + " bytes");
        if (modes.on("2004")) {
            toMaster += "\x1b[200~" + text + "\x1b[201~";
        } else {
            for (char &c : text)
                if (c == '\n' || c == '\r')
                    c = ' ';
            toMaster += text;
        }
        // Return as a separate keystroke, once the prompt box
        // shows the paste.
        // Claude Code draws a paste late and unevenly: 0.2 to 1.8 s measured (2.1.337,
        // ConPTY, steps of about 0.2 s), with or without a suggestion in the box. Until
        // then the box still shows what it held (on Windows the dimmed suggestion, on
        // Linux an empty prompt), which looked like a paste that was lost.
        typing = Typing{box, Clock::now() + std::chrono::milliseconds(5000), text, promptLinesShown(screen, text), false, noReturn};
        areaShown.clear();
#ifdef _WIN32
        pastedAt = Clock::now();
        wakeCount = 0;
        wakeAt = pastedAt + std::chrono::milliseconds(800);
#endif
    };
    for (;;) {
        std::vector<pollfd> fds;
        fds.push_back({master, static_cast<short>(POLLIN | (toMaster.empty() ? 0 : POLLOUT)), 0});
        fds.push_back({stdinOpen ? g_input : -1, POLLIN, 0});
        fds.push_back({g_winchPipe[0], POLLIN, 0});
        fds.push_back({daemon ? daemon->fd() : -1, static_cast<short>(POLLIN | (daemon && daemon->wantsWrite() ? POLLOUT : 0)), 0});
        fds.push_back({viewerListen, POLLIN, 0});
        for (const auto &viewer : viewers)
            fds.push_back({viewer->conn->fd(), static_cast<short>(POLLIN | (viewer->out.empty() ? 0 : POLLOUT)), 0});
        const std::size_t polled = viewers.size(); // one accepted below has no pollfd yet

        long long timeout = -1;
        auto soonest = [&](long long ms) { timeout = timeout < 0 ? ms : std::min(timeout, ms); };
        if (returnAt)
            soonest(msUntil(*returnAt));
        if (addDirAt)
            soonest(msUntil(*addDirAt));
        if (pacedAt)
            soonest(msUntil(*pacedAt));
        if (resizeBackAt)
            soonest(msUntil(*resizeBackAt));
        if (screenCheckAt)
            soonest(msUntil(*screenCheckAt));
        if (!promptEver && daemon && screenShown.empty() && !screenCheckAt)
            soonest(std::max<long long>(250, msUntil(startedAt + std::chrono::seconds(5)))); // start watchdog
        if (typing)
            soonest(std::min(msUntil(typing->until), 50LL));
        if (wakeAt)
            soonest(msUntil(*wakeAt));
        if (held)
            soonest(50);
        if (submitCheck)
            soonest(std::min(msUntil(submitCheck->at), 100LL));
        if (!daemon)
            soonest(msUntil(nextReconnect));
        if (restartWith)
            soonest(100);
        if (::poll(fds.data(), fds.size(), static_cast<int>(timeout)) < 0 && errno != EINTR)
            break;

        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            char buffer[65536];
            const ssize_t n = sys::read(master, buffer, sizeof buffer);
            if (n > 0) {
                trace.data('<', buffer, static_cast<std::size_t>(n));
                if (!detached)
                    writeTerminal(STDOUT_FILENO, buffer, static_cast<std::size_t>(n));
                for (auto &viewer : viewers) {
                    // A viewer that does not read gets no hole in the stream: it is dropped.
                    if (viewer->conn && viewer->out.size() >= 8 * 1024 * 1024)
                        viewer->conn.reset();
                    else if (viewer->conn)
                        appendFrame(viewer->out, 'd', buffer, static_cast<std::size_t>(n));
                }
                modes.feed(buffer, static_cast<std::size_t>(n));
                screen.feed(buffer, static_cast<std::size_t>(n));
                lastOutputAt = Clock::now();
                screenCheckAt = Clock::now() + std::chrono::milliseconds(250);
                if (!addDirDone && Clock::now() > addDirUntil && !addDirAt)
                    addDirDone = true;
                if (!addDirDone && addDir.feed(buffer, static_cast<std::size_t>(n))) {
                    if (!addDirAt && !addDirLatch) {
                        addDirAt = Clock::now() + std::chrono::milliseconds(700);
                        addDirSteps = 0;
                    }
                }
                if (trust.feed(buffer, static_cast<std::size_t>(n))) {
                    trustAsked = true;
                    if (daemon)
                        daemon->send({{"type", "dialog"}, {"kind", "trust"}});
                }
            } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                if (!restartWith)
                    break; // Claude Code is gone
                reapChild(g_child, nullptr, restartKillAt ? *restartKillAt : Clock::now() + std::chrono::seconds(2));
                if (!relaunch())
                    break;
                continue;
            }
        }
        if ((fds[0].revents & POLLOUT) && !toMaster.empty()) {
            const ssize_t n = sys::write(master, toMaster.data(), toMaster.size());
            if (n > 0) {
                trace.data('>', toMaster.data(), static_cast<std::size_t>(n));
                toMaster.erase(0, static_cast<std::size_t>(n));
            }
        }
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
            char buffer[4096];
            const ssize_t n = (fds[1].revents & POLLNVAL) ? -1 : sys::read(g_input, buffer, sizeof buffer);
            if (n > 0)
                userBytes(buffer, static_cast<std::size_t>(n));
            else if (n == 0 || (fds[1].revents & POLLNVAL) || (errno != EINTR && errno != EAGAIN))
                stdinOpen = false; // end, or an error such as EIO after an ssh drop: no busy loop
        }
        if (fds[2].revents & POLLIN) {
            char drain[64];
            while (sys::read(g_winchPipe[0], drain, sizeof drain) > 0) {
            }
            winsize now{};
            if (tty && terminalSize(now))
                resize(now.ws_row, now.ws_col, false);
        }
        if (daemon && fds[3].revents) {
            std::vector<json> messages;
            bool alive = daemon->readMessages(messages) && daemon->flush();
            for (const auto &message : messages) {
                const std::string type = pvai::str(message, "type");
                if (type == "type") {
                    if (pvai::flag(message, "verify") && held) {
                        typed(false, "", "held"); // one waits already
                        continue;
                    }
                    areaShown.clear(); // what stood there before does not count
                    if (pvai::flag(message, "verify") && drawing()) {
                        held = Held{message, Clock::now() + kHoldMax};
                        continue;
                    }
                    startType(message);
                } else if (type == "keys") {
                    toMaster += pvai::str(message, "data");
                    if (!promptEver && !screenShown.empty())
                        screenCheckAt = Clock::now() + std::chrono::milliseconds(700); // an answer to a start dialog: look soon
                    // The app's Esc: a prompt Claude Code puts back into the box is not
                    // a Return that did not take, no second Return for it.
                    if (pvai::str(message, "data") == "\x1b")
                        submitCheck.reset();
                } else if (type == "paced") {
                    // Keys for a dialog that needs a moment between them (a
                    // choice, then text into the field it opens, then Return).
                    const json keys = pvai::member(message, "keys");
                    if (keys.is_array() && paced.empty()) {
                        pacedClear = false;
                        for (const auto &k : keys)
                            if (k.is_string())
                                paced.push_back(k.get<std::string>());
                        pacedGap = std::chrono::milliseconds(std::clamp<long long>(pvai::integer(message, "gapMs", 300), 20, 2000));
                        if (!paced.empty())
                            pacedAt = Clock::now();
                        if (!promptEver && !screenShown.empty())
                            screenCheckAt = Clock::now() + std::chrono::milliseconds(700);
                    }
                } else if (type == "label") {
                    if (const std::string renamed = pvai::str(message, "label"); message.contains("label") && message["label"].is_string())
                        label = renamed;
                } else if (type == "clear") {
                    // With `if`: only when the box holds that text and the owner
                    // typed nothing (Claude Code put an interrupted prompt back).
                    const std::string only = pvai::str(message, "if");
                    if (only.empty() || (!draft.dirty() && !shellShown && !typing && paced.empty() && promptStands(screen, only))) {
                        leftover = false;
                        clearBox();
                    } else {
                        reportDraft(true); // the box stays: the daemon hears how things are
                    }
                } else if (type == "snapshot") {
                    daemon->send({{"type", "snapshot"}, {"screen", screenSnapshot(screen)}});
                } else if (type == "terminate") {
                    restartWith.reset();
                    forwardSignal(SIGHUP);
                } else if (type == "restart") {
                    restartWith = pvai::str(message, "resume");
                    forwardSignal(SIGHUP);
                    restartKillAt = Clock::now() + std::chrono::seconds(5);
                }
            }
            if (!alive) {
                daemon.reset();
                reconnect.lost();
                nextReconnect = Clock::now() + std::chrono::seconds(2);
            }
        }
        if (fds[4].revents & POLLIN) {
            if (const int fd = sys::accept(viewerListen, nullptr, nullptr); fd >= 0) {
                auto viewer = std::make_unique<Viewer>();
                viewer->conn = std::make_unique<Conn>(fd);
                viewer->out = frame('d', "\x1b[0m\x1b[2J\x1b[H" + modes.replay());
                viewers.push_back(std::move(viewer));
            }
        }
        for (std::size_t i = 0; i < polled; ++i) {
            Viewer &viewer = *viewers[i];
            if (!viewer.conn)
                continue; // dropped above
            const short revents = fds[5 + i].revents;
            bool alive = true;
            if (revents & (POLLIN | POLLHUP | POLLERR)) {
                char buffer[16384];
                const ssize_t n = sys::read(viewer.conn->fd(), buffer, sizeof buffer);
                if (n > 0)
                    viewer.in.append(buffer, static_cast<std::size_t>(n));
                else if (n == 0 || (errno != EAGAIN && errno != EINTR))
                    alive = false;
                char type;
                std::string data;
                while (nextFrame(viewer.in, type, data)) {
                    if (type == 'd') {
                        userBytes(data.data(), data.size());
                    } else if (type == 'r') {
                        unsigned rows = 0, cols = 0;
                        if (std::sscanf(data.c_str(), "%u %u", &rows, &cols) == 2)
                            resize(static_cast<unsigned short>(rows), static_cast<unsigned short>(cols), true);
                    }
                }
            }
            if (alive && !viewer.out.empty()) {
                const ssize_t n = sys::write(viewer.conn->fd(), viewer.out.data(), viewer.out.size());
                if (n > 0)
                    viewer.out.erase(0, static_cast<std::size_t>(n));
                else if (n < 0 && errno != EAGAIN && errno != EINTR)
                    alive = false;
            }
            if (!alive)
                viewer.conn.reset();
        }
        std::erase_if(viewers, [](const auto &v) { return !v->conn; });

        // A child that has ended while something it started still holds
        // the terminal open gives no end of file: look for it directly.
        if (restartWith) {
            if (childEnded(g_child)) {
                if (!relaunch())
                    break;
                continue;
            }
            if (restartKillAt && Clock::now() >= *restartKillAt) {
                forwardSignal(SIGKILL);
                restartKillAt.reset();
            }
        }
        if (resizeBackAt && Clock::now() >= *resizeBackAt) {
            setPtySize(master, size);
            resizeBackAt.reset();
        }
        if (held) {
            if (!drawing()) {
                const json message = held->message;
                held.reset();
                startType(message);
            } else if (Clock::now() >= held->until) {
                held.reset();
                typed(false, "", "drawing");
            }
        }
        if (const bool settled = typing && (screenSettled() || areaSettled()); typing && (settled || Clock::now() >= typing->until)) {
            // Taken is decided on a settled screen only; at the deadline the
            // screen is read as it is, for the Return or the failure.
            std::string box;
            const bool shown = promptBox(screen, box) && (typing->already || box != typing->before);
            // Claude Code may have taken the prompt already (a quick Return of
            // its own): it shows as a conversation line above the box. That
            // is delivered; a Return now would send it twice.
            // Only once the box no longer holds the paste: a long paste
            // still standing in it, with an equal line in the conversation
            // above, is not taken (no Return yet).
            const bool holds = promptHolds(screen, typing->text) && (typing->already || box != typing->before);
            if (settled && !holds && promptLinesShown(screen, typing->text) > typing->seen) {
                typing.reset();
                typed(true, "taken");
            } else if (shown || Clock::now() >= typing->until) {
                trace.mark(std::string(shown ? "box shows the paste" : "deadline reached, box does not show the paste") + ", settled=" + (settled ? "yes" : "no") + ", box=" + std::to_string(box.size()) + " bytes");
                const bool noReturn = typing->noReturn;
                if (shown && !noReturn) {
                    returnAt = Clock::now() + std::chrono::milliseconds(250);
                    submitCheck = SubmitCheck{box, typing->text, typing->seen, 0, *returnAt + std::chrono::milliseconds(1500), *returnAt + kSubmitGiveUp};
                }
                const std::string pastedText = typing->text;
                typing.reset();
                if (!shown)
                    leftover = true;
                typed(shown, shown ? (noReturn ? "pasted" : "shown") : "", "paste-not-shown", &box, &pastedText, shown && noReturn);
            }
        }
        // A side-question overlay (/btw) shows the text as its top line and
        // is no dialog the Return missed: it took. The daemon waits for the
        // overlay to close; nothing is cleared or typed again.
        if (submitCheck && Clock::now() >= submitCheck->at && !returnAt && sideOverlayShown(screen, submitCheck->text)) {
            trace.mark("Return check done: a side overlay stands");
            submitCheck.reset();
            leftover = false;
            if (daemon)
                daemon->send({{"type", "submitted"}, {"ok", true}, {"why", "overlay"}});
        }
        if (submitCheck && Clock::now() >= submitCheck->at && !returnAt && dialogStands()) {
            trace.mark("Return check dropped: a dialog stands");
            // The Return went in when no dialog stood: a slash command that
            // left the box was taken and opened this one ("Switch model?").
            const bool taken = submitCheck->text.rfind('/', 0) == 0 && !promptHolds(screen, submitCheck->text);
            submitCheck.reset();
            leftover = !taken;
            screenCheckAt = Clock::now();
            if (daemon && taken)
                daemon->send({{"type", "submitted"}, {"ok", true}, {"why", "dialog"}});
            else if (daemon)
                daemon->send({{"type", "submitted"}, {"ok", false}, {"screen", screenSnapshot(screen)}});
        }
        if (submitCheck && Clock::now() >= submitCheck->at && !returnAt) {
            std::string box;
            const bool inBox = promptBox(screen, box);
            // Only a box whose first row changed counts as emptied: one that
            // still starts with the paste (a Return taken as a new line, the
            // box drawn anew) did not take it.
            const auto firstRow = [](const std::string &b) { return b.substr(0, b.find('\n')); };
            const char *why = !inBox ? "no box"
                : firstRow(box) != firstRow(submitCheck->box) ? "box"
                : promptLinesShown(screen, submitCheck->text) > submitCheck->seen ? "line"
                : workingShown(screen) ? "working" : nullptr;
            if (why) {
                submitCheck.reset();
                if (daemon)
                    daemon->send({{"type", "submitted"}, {"ok", true}, {"why", why}});
            } else if (Clock::now() < submitCheck->giveUpAt) {
                // Not yet: press again at a slow pace, then only look until the end.
                if (submitCheck->presses < kSubmitPresses) {
                    ++submitCheck->presses;
                    toMaster += "\r";
                }
                submitCheck->at = std::min(submitCheck->giveUpAt, Clock::now() + std::chrono::milliseconds(submitCheck->presses < kSubmitPresses ? 3000 : 1000));
            } else {
                // Claude Code never took the Return: empty the box, the
                // daemon decides about the prompt. The box is emptied now
                // (the daemon hears `draft` first) so a retry waits for it.
                // The screen goes with it, as the box showed it before it is
                // emptied: the daemon logs the box and footer to tell later
                // why the Return did not take.
                submitCheck.reset();
                leftover = false;
                const std::string shown = screenSnapshot(screen);
                clearBox();
                if (daemon)
                    daemon->send({{"type", "submitted"}, {"ok", false}, {"screen", shown}});
            }
        }
        // The paste that did not go in leaves the box once no dialog is over
        // it; the owner's own typing since then keeps it.
        if (leftover && !typing && paced.empty()) {
            if (draft.dirty())
                leftover = false;
            else if (screenDialog(screen).empty()) {
                leftover = false;
                clearBox();
            }
        }
        if (!promptEver && daemon && screenShown.empty() && !screenCheckAt && Clock::now() - startedAt > std::chrono::seconds(5))
            screenCheckAt = Clock::now(); // start watchdog
        if (screenCheckAt && Clock::now() >= *screenCheckAt && screen.syncOpen() && !screenSettled()) {
            // A frame is half drawn: its dialog (or lack of one) is not yet
            // what the screen shows.
            screenCheckAt = Clock::now() + std::chrono::milliseconds(50);
        }
        if (screenCheckAt && Clock::now() >= *screenCheckAt) {
            screenCheckAt.reset();
            std::string box;
            bool shell = false;
            std::string shown = screenDialog(screen);
            // Start watchdog: no prompt box yet after 5 s and a settled screen
            // with text on it (a wording the structure rules do not know).
            if (shown.empty() && !promptEver && Clock::now() - startedAt > std::chrono::seconds(5) && !screen.syncOpen()
                && !promptBox(screen, box, &shell))
                shown = screenSnapshot(screen);
            if (shown.empty()) {
                dialogSince.reset();
            } else if (screenShown.empty()) {
                const auto now = Clock::now();
                if (!dialogSince)
                    dialogSince = now;
                if (now - *dialogSince < std::chrono::seconds(1)) {
                    shown.clear(); // not yet: look again when the second is up
                    screenCheckAt = *dialogSince + std::chrono::seconds(1);
                }
            }
            const bool prompt = shown.empty() && promptBox(screen, box, &shell);
            if (prompt)
                promptEver = true;
            if (!shown.empty() && !promptEver && shown != screenShown)
                startLog("reported to the app, not answered: " + shown.substr(0, 300));
            if (!shown.empty() && !promptEver && !startScreenLogged) {
                startScreenLogged = true;
                std::string flat = shown.size() > 400 ? shown.substr(0, utf8Boundary(shown, 400)) : shown;
                for (std::size_t p = 0; (p = flat.find('\n', p)) != std::string::npos; p += 3)
                    flat.replace(p, 1, " | ");
                startLog("first screen dialog (" + std::to_string(screen.rows()) + "x" + std::to_string(screen.cols())
                         + ", sync output " + (screen.syncOpen() ? "open" : "closed") + "): " + flat);
            }
            const std::string mode = shown.empty() ? screenMode(screen) : modeShown;
            if (prompt && shell != shellShown) {
                shellShown = shell;
                reportDraft(false);
            }
            const bool login = prompt ? screenLoginShown(screen) : loginShown;
            const bool working = prompt && turnWorkingShown(screen);
            if (shown != screenShown || prompt != promptShown || mode != modeShown || login != loginShown || working != turnWorking) {
                screenShown = std::move(shown);
                promptShown = prompt;
                modeShown = mode;
                loginShown = login;
                turnWorking = working;
                if (daemon)
                    sendScreen();
            }
            // Self-heal: a start dialog stands and the prompt box has never
            // shown: look again every 2 s (the box may be drawn later, or
            // after the owner's key); ends with the first box.
            if (!promptEver && daemon && !screenShown.empty() && !screenCheckAt)
                screenCheckAt = Clock::now() + std::chrono::seconds(2);
        }
        if (wakeAt && !typing)
            wakeAt.reset();
        if (wakeAt && Clock::now() >= *wakeAt) {
            // Up to 3 per paste, while the check still runs and the box does not show
            // the paste yet; never over an open dialog. Output of the child does not
            // count: it may draw (mode re-set, title) without reading its input.
            static const int offsetsMs[] = {800, 1800, 3000};
            wakeAt.reset();
            std::string box;
            const bool shownNow = promptBox(screen, box) && (typing->already || box != typing->before);
            if (!shownNow && !dialogStands()) {
                trace.mark("wake key sent");
                toMaster += "\x05";
                ++wakeCount;
                if (wakeCount < 3)
                    wakeAt = pastedAt + std::chrono::milliseconds(offsetsMs[wakeCount]);
            }
        }
        if (pacedAt && pacedClear && dialogStands()) {
            // The clearBox keys would answer the dialog that opened since.
            trace.mark("clearBox stopped: a dialog stands");
            paced.clear();
            pacedAt.reset();
            pacedClear = false;
            leftover = true;
            screenCheckAt = Clock::now();
        }
        if (pacedAt && Clock::now() >= *pacedAt) {
            toMaster += paced.front();
            paced.pop_front();
            if (paced.empty()) {
                pacedAt.reset();
                reportDraft(false); // the screen says when shell mode is gone
            } else
                pacedAt = Clock::now() + pacedGap;
        }
        if (addDirLatch && !addDirAt && addDirAction(screen, inboxRoot()) == AddDirAction::Gone)
            addDirLatch = false;
        if (addDirAt && Clock::now() >= *addDirAt) {
            if (screen.syncOpen()) {
                addDirAt = Clock::now() + std::chrono::milliseconds(100);
            } else {
                const auto action = addDirAction(screen, inboxRoot());
                if (action == AddDirAction::Gone && addDirSteps == 0) {
                    addDirLog("not answered (another directory, or the repository note): left to the owner");
                    addDirAt.reset();
                    addDirDone = true;
                } else if (action == AddDirAction::Gone) {
                    addDirLog("answered after " + std::to_string(addDirSteps) + " keys");
                    addDirAt.reset();
                    addDirDone = true;
                } else if (addDirSteps >= 8) {
                    addDirLog("gave up after 8 keys, the dialog is still shown");
                    addDirAt.reset();
                    addDirLatch = true;
                } else {
                    ++addDirSteps;
                    toMaster += action == AddDirAction::Enter ? "\r" : "\x1b[B";
                    addDirLog(std::string("sent ") + (action == AddDirAction::Enter ? "Enter" : "Down"));
                    addDirAt = Clock::now() + std::chrono::milliseconds(700);
                }
            }
        }
        if (returnAt && Clock::now() >= *returnAt && dialogStands()) {
            // A dialog opened since the paste showed: its select would take the Return.
            trace.mark("Return skipped: a dialog stands");
            returnAt.reset();
            submitCheck.reset();
            leftover = true;
            screenCheckAt = Clock::now();
            if (daemon)
                daemon->send({{"type", "submitted"}, {"ok", false}, {"screen", screenSnapshot(screen)}});
        }
        if (returnAt && Clock::now() >= *returnAt) {
            trace.mark("Return sent");
            toMaster += "\r";
            returnAt.reset();
        }
        if (!daemon && Clock::now() >= nextReconnect) {
            if (const int fd = reconnect.attempt(); fd >= 0) {
                daemon = std::make_unique<Conn>(fd);
                registerSelf();
            }
            nextReconnect = Clock::now() + std::chrono::seconds(1);
        }
    }

    int status = 0;
    reapChild(g_child, &status, restartKillAt ? *restartKillAt : Clock::now() + std::chrono::seconds(5));
    // How it ended, with the last lines it showed ("command not found",
    // "Not logged in"): the daemon tells the app when a session ends early.
    if (daemon) {
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        daemon->send({{"type", "exited"}, {"status", code}, {"signal", static_cast<int>(g_hostSignal)}, {"screen", screenSnapshot(screen)}});
        const auto until = Clock::now() + std::chrono::seconds(1);
        while (daemon->wantsWrite() && Clock::now() < until) {
            pollfd p{daemon->fd(), POLLOUT, 0};
            ::poll(&p, 1, 100);
            if (!daemon->flush())
                break;
        }
    }
    // Leave the terminal as a shell expects it, whatever the program switched on.
    const std::string terminalReset = modes.resetSequence();
    if (tty)
        writeTerminal(STDOUT_FILENO, terminalReset);
    restoreTerminal();
    // The rest of the screen for the viewers, without waiting on one that has
    // stopped reading: it must not keep the wrapper from exiting.
    for (auto &viewer : viewers)
        viewer->out += frame('d', terminalReset) + frame('x', "");
    const auto viewersUntil = Clock::now() + std::chrono::seconds(2);
    while (Clock::now() < viewersUntil) {
        std::vector<pollfd> full;
        for (auto &viewer : viewers) {
            if (!viewer->conn || viewer->out.empty())
                continue;
            const ssize_t n = sys::write(viewer->conn->fd(), viewer->out.data(), viewer->out.size());
            if (n > 0)
                viewer->out.erase(0, static_cast<std::size_t>(n));
            else if (n < 0 && errno != EAGAIN && errno != EINTR)
                viewer->conn.reset();
            if (viewer->conn && !viewer->out.empty())
                full.push_back({viewer->conn->fd(), POLLOUT, 0});
        }
        if (full.empty())
            break;
        ::poll(full.data(), full.size(), 100);
    }
    if (detached)
        ::unlink(viewerPath.c_str());
    // What the daemon reads back after its own restart: no use once this
    // wrapper is gone for good.
    ::unlink((runtimeDir() + "/" + id + ".claude").c_str());
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

int openDaemon(bool start)
{
    return connectDaemon(start);
}

// pvai attach: a terminal onto a detached session; Ctrl+\ leaves it running.
int runAttach(const std::string &id)
{
    const int fd = connectUnix(runtimeDir() + "/" + id + ".sock");
    if (fd < 0) {
        std::fprintf(stderr, "pvai: no detached session %s on this host\n", id.c_str());
        return 1;
    }
    if (!::isatty(STDIN_FILENO)) {
        std::fprintf(stderr, "pvai: attach needs a terminal\n");
        return 1;
    }
    saveTerminal();
    enterRawTerminal();
    watchWindowSize();
    auto sendSize = [&] {
        winsize ws{};
        terminalSize(ws);
        writeAll(fd, frame('r', std::to_string(ws.ws_row) + " " + std::to_string(ws.ws_col)));
    };
    sendSize();

    std::string in;
    ModeTracker modes;
    bool ended = false;
    for (;;) {
        pollfd fds[3] = {{g_input, POLLIN, 0}, {fd, POLLIN, 0}, {g_winchPipe[0], POLLIN, 0}};
        if (::poll(fds, 3, -1) < 0 && errno != EINTR)
            break;
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
            char buffer[4096];
            const ssize_t n = (fds[0].revents & POLLNVAL) ? -1 : sys::read(g_input, buffer, sizeof buffer);
            if (n < 0 && (errno == EINTR || errno == EAGAIN) && !(fds[0].revents & POLLNVAL))
                continue;
            if (n <= 0)
                break;
            std::string keys(buffer, static_cast<std::size_t>(n));
            if (const auto quit = keys.find('\x1c'); quit != std::string::npos) {
                keys.resize(quit);
                if (!keys.empty())
                    writeAll(fd, frame('d', keys));
                break;
            }
            writeAll(fd, frame('d', keys));
        }
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            char buffer[65536];
            const ssize_t n = sys::read(fd, buffer, sizeof buffer);
            if (n <= 0) {
                ended = true;
                break;
            }
            in.append(buffer, static_cast<std::size_t>(n));
            char type;
            std::string data;
            while (nextFrame(in, type, data)) {
                if (type == 'd') {
                    modes.feed(data.data(), data.size());
                    writeTerminal(STDOUT_FILENO, data);
                }
                else if (type == 'x')
                    ended = true;
            }
            if (ended)
                break;
        }
        if (fds[2].revents & POLLIN) {
            char drain[64];
            while (sys::read(g_winchPipe[0], drain, sizeof drain) > 0) {
            }
            sendSize();
        }
    }
    sys::close(fd);
    // Leave the screen as a shell expects it.
    writeTerminal(STDOUT_FILENO, modes.resetSequence() + "\x1b[?2004l\r\n");
    restoreTerminal();
    std::fprintf(stderr, ended ? "pvai: the session ended\n" : "pvai: detached from %s, it keeps running\n", id.c_str());
    return 0;
}

} // namespace pvai
