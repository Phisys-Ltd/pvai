// Paths, the token, sockets and the line-framed connection every part of pvai
// shares. Everything here works on Linux, macOS and Windows (sys.h).
#pragma once

#include <nlohmann/json.hpp>

#include "sys.h"

#include <cctype>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace pvai {

using json = nlohmann::json;

constexpr int kDefaultPort = 7470;
extern const char *const kVersion; // version.cpp, generated from version.cpp.in
constexpr std::size_t kMaxLine = 256 * 1024;
// The protocol version the daemon speaks (`welcome.protocol`), and the lowest
// `hello.protocol` it still serves (PROTOCOL.md, "Protocol version").
constexpr int kProtocol = 2;
constexpr int kProtocolMin = 1;
// A line nested deeper than this is not parsed (nestedDeeper()).
constexpr std::size_t kMaxDepth = 128;
// Peers on the unix socket are the hooks and wrappers of this host: a hook
// event with a big tool input may be long.
constexpr std::size_t kMaxLocalLine = 4 * 1024 * 1024;
// What the hook sends of one string (a tool input, the last answer).
constexpr std::size_t kHookStringMax = 64 * 1024;
constexpr std::size_t kMaxPrompt = 32 * 1024;

// The wrapper's environment for Claude Code and so for its hooks.
constexpr const char *kEnvId = "PVAI_ID";
// The id the daemon knows the calling session by: PVAI_ID (a `pvai run` session), else CODEX_THREAD_ID
// (Codex sets it for the commands of a thread; the thread's id is its session id); empty for neither.
std::string callerSessionId();
constexpr const char *kEnvSocket = "PVAI_SOCK";

std::string runtimeDir(); // created with mode 0700 when missing
// Whether `dir` is the runtime directory the installed service's daemon uses:
// the one of an environment without XDG_RUNTIME_DIR (on Linux that is
// /run/user/<uid>/pvai, where logind made it).
bool isServiceRuntimeDir(const std::string &dir);
std::string daemonSocket();
std::string appSocket(); // runtimeDir()/app.sock: the apps' socket, token like on TCP
std::string configDir();  // ~/.config/pvai, created when missing
std::string token();      // created on first use, mode 0600
std::string selfExe();
// The path to put in hooks, a systemd unit or a plist: a link to this very
// file (same device and inode) in /opt/homebrew/bin, /usr/local/bin,
// ~/.local/bin or PATH when there is one, since selfExe() is the resolved
// file, which a Homebrew upgrade moves. Else `exe` itself.
std::string stableExe(const std::string &exe);
std::string stableExe(); // of selfExe()
// How pvai was installed (PROTOCOL.md, `welcome.installedBy`), by where `exe`
// (the resolved file, as selfExe() says it) is and what the package tools
// left: "homebrew", "apt", "deb", "zypper", "dnf", "pkg", "msi", or empty for
// a build or a copy by hand. `root` is put before the files looked at (for the
// tests). Starts nothing and throws nothing.
std::string installedBy(const std::string &exe, const std::string &root = "");
// SIGPIPE, SIGINT, SIGQUIT and SIGTSTP back to their defaults, for a child
// before exec (an ignored signal would survive into the program).
void resetChildSignals();
std::string hostName();   // short, without the domain
std::string userName();   // the user the process runs as
std::string randomHex(std::size_t bytes);
// `bytes` random bytes from the system's source to `out`; false when it gives none.
bool randomBytes(void *out, std::size_t bytes);
// `name` in PATH, ~/.local/bin, /usr/local/bin or /opt/homebrew/bin (the
// daemon may run with a bare PATH); empty when there is none.
std::string findBinary(const std::string &name);
/// A regular file the owner may run.
bool executableFile(const std::string &path);
/// The program a backend drives: the one `envName` names (an empty value
/// turns the backend off: empty result), else `name` found on the PATH.
std::string binaryFromEnv(const char *envName, const std::string &name);
/// Claude Code's program: PVAI_CLAUDE (an empty value: none), else
/// findBinary("claude"). The daemon and `pvai run` both use it, so a program
/// the app installed under ~/.local/bin runs from a PATH without it.
std::string claudeBinary();
// The Claude token login (PROTOCOL.md, "Claude token login"): a long-lived
// token in the file `claude-token` of configDir(), mode 0600, which is only
// a fallback for a host where the account login is missing. The daemon
// decides (from `claude auth status --json` without the token) and keeps
// the decision in the empty marker file `claude-token-active` beside it; a
// `pvai run` in a terminal reads the marker, not the daemon. A
// CLAUDE_CODE_OAUTH_TOKEN that is already in the environment always wins and
// is never touched. No function here logs or prints a token.
constexpr const char *kEnvClaudeToken = "CLAUDE_CODE_OAUTH_TOKEN";
// Where Claude Code finds Git Bash on Windows when it is not in the usual place:
// the owner's setting, which the environment of an assistant keeps as well.
constexpr const char *kEnvGitBash = "CLAUDE_CODE_GIT_BASH_PATH";
std::string claudeTokenPath();
std::string claudeTokenMarkerPath();
// Empty when the token is fine, else why not ("empty", "too-long",
// "bad-characters"): local syntax only, nothing is started.
std::string claudeTokenProblem(const std::string &token);
// The stored token, empty when there is no file or it holds nothing usable.
std::string readClaudeToken();
// Written through a 0600 temp file and renamed, so that nobody reads it
// half written or with a wider mode. False when it could not be stored.
bool storeClaudeToken(const std::string &token);
void removeClaudeToken();
// The fallback marker: created empty (0600) or removed; a no-op when it is
// that way already.
void setClaudeTokenMarker(bool active);
// The process environment holds CLAUDE_CODE_OAUTH_TOKEN (not empty).
bool inheritedClaudeToken();
// What `pvai run` adds to claude's environment at every (re)launch: the
// stored token when the marker and the file exist and the environment has
// no token of its own, else nothing.
std::vector<std::pair<std::string, std::string>> claudeTokenEnv();

// The program a command names, without its directory: "claude" for
// /usr/bin/claude; on Windows also lower case and without .exe, .cmd or .bat
// ("claude" for C:/Users/me/.local/bin/Claude.exe).
std::string programName(const std::string &command);
// True when `command` (argv[0] of a `pvai run`) is Claude Code: its basename
// is `claude`, or it is claudeBinary(). Only that gets the stored token.
bool isClaudeCommand(const std::string &command);
// The convention for spoken turns, given to every session as context:
// Claude Code gets it from the SessionStart hook, Codex as developer
// instructions.
extern const char *const kVoiceContext;

// Before a detached process starts: it is no child of whatever Claude Code
// session ran the command that started it.
void dropClaudeEnvironment();
// Starts `argv` in `cwd` as its own session, stdin and output on /dev/null,
// without the Claude Code environment; does not wait for it.
void spawnDetached(const std::string &cwd, const std::vector<std::string> &argv);

// $HOME, "/" when it is not set.
std::string homeDir();
// An absolute path: "/..." on POSIX; on Windows also "C:/...", "C:\..." and
// "//server/share" (pvai keeps paths with forward slashes there, sys.h).
bool isAbsolutePath(const std::string &path);
// The folder an app can offer for a new session: homeDir() without a slash at
// its end (on Windows the profile folder when HOME is none, such as /c/Users/x);
// empty when that is no absolute directory.
std::string startFolder();

// Where one of a child's standard streams goes.
struct Stdio {
    enum class Kind { Inherit, Null, Fd, Append, SameAsOut };
    Kind kind = Kind::Inherit;
    int fd = -1;        // Kind::Fd: a descriptor of ours, duplicated onto the stream
    std::string path;   // Kind::Append: a file opened for appending, mode 0600
    static Stdio null() { return {Kind::Null, -1, {}}; }
    static Stdio descriptor(int fd) { return {Kind::Fd, fd, {}}; }
    static Stdio append(const std::string &path) { return {Kind::Append, -1, path}; }
    static Stdio sameAsOut() { return {Kind::SameAsOut, -1, {}}; }
};

struct ChildOptions {
    std::vector<std::string> argv;
    std::string exe;      // the program; empty: argv[0]
    bool search = false;  // look `exe` up in PATH (execvp)
    std::string cwd;      // empty: stay where we are
    int cwdFailure = 1;   // exit status of a child that cannot change there
    bool detach = false;  // fork twice, setsid: the child belongs to nobody; spawnChild waits for the middle one
    bool newSession = false; // setsid
    bool ownGroup = false;   // setpgid(0, 0), so that kill(-pid) reaches the child and its children
    bool dropEnv = true;     // dropClaudeEnvironment() first
    // For a server only this process can talk to: the child gets SIGTERM when
    // this process dies, however it dies. Linux only; not with `detach`.
    bool endWithParent = false;
    std::vector<std::pair<std::string, std::string>> env; // set after that
    Stdio in, out, err;
    // The child's terminal: a pseudo-terminal of this size, its master in
    // *ptyMaster; the streams above are not touched then.
    int ptyRows = 0, ptyCols = 0;
    int *ptyMaster = nullptr;
    const char *execFailure = nullptr; // perror() label of a child whose exec failed
#ifdef _WIN32
    // A console window of its own (the default terminal shows it); the streams
    // above are not touched then.
    bool newConsole = false;
#endif
};
// Forks and starts the child. The pid, 0 for a detached child that started,
// -1 when the fork failed (errno as fork left it). Does not wait, except for
// the middle process of a detached child.
pid_t spawnChild(const ChildOptions &options);
// exec of `exe` with `argv`; returns only when that failed, errno kept.
void execChild(const std::string &exe, const std::vector<std::string> &argv, bool search);
// Reads what a non-blocking `fd` has and appends it to `out` while that is
// below `cap` (the rest is dropped). True on end of file or a read error.
bool readAvailable(int fd, std::string &out, std::size_t cap = std::string::npos);

// -1 on failure. `nonBlocking`: the descriptor is non-blocking before the
// connect, which then fails instead of waiting for room at the server.
int connectUnix(const std::string &path, bool nonBlocking = false);
int listenUnix(const std::string &path);  // -1 on failure
// Removes what a `pvai run` that crashed or was cut off by a reboot left in
// `dir`: `<id>.sock` and `<id>.claude` of a session that is not in
// `registered`, both at least `minAge` old, nobody answering on the socket.
// Only ids pvai makes itself (`w` and eight hex digits) are looked at.
// Returns the ids something was removed of.
std::vector<std::string> removeStaleSessionFiles(const std::string &dir, const std::set<std::string> &registered, std::chrono::seconds minAge);
// A new id for a `pvai run`: "w" and eight hex digits, drawn again while
// `taken` says it is in use or `dir` holds `<id>.sock` or `<id>.claude`.
// `draw` replaces the random source (for tests).
std::string newSessionId(const std::string &dir, const std::function<bool(const std::string &)> &taken = {},
                         const std::function<std::string()> &draw = {});
// One pass of a read loop: `step` reads once and returns the bytes it took, 0
// or less to stop; the pass ends once `cap` bytes came, so that a fast peer
// cannot keep the loop there.
void readPass(std::size_t cap, const std::function<long()> &step);
// While the daemon runs: rotateLog(path) when its stderr is that file, which is
// then opened anew for stderr (and stdout, when that was the file too). false:
// nothing was done (on Windows also while a reader holds the file).
bool rotateOwnLog(const std::string &path);
// A descriptor that appends to the log at `path`, created when missing; -1 on
// failure. On Windows the file can be renamed while it is open this way.
int openLogAppend(const std::string &path);
// A binary descriptor that reads the log at `path`; -1 on failure. On Windows
// it holds no rename up (the daemon rotates while `pvai log -f` reads).
int openLogRead(const std::string &path);
#ifdef _WIN32
// Makes stderr (and stdout with `withStdout`) append to the log at `path`,
// also in a program that started without them (pvaiw.exe).
bool logToFile(const std::string &path, bool withStdout);
#endif
int listenTcp(const std::string &address, int port);
void keepAlive(int fd); // SO_KEEPALIVE: a dead network path ends the connection
void setNonBlocking(int fd);
void setCloseOnExec(int fd);
bool writeAll(int fd, const std::string &data);
bool writeAll(int fd, const char *data, std::size_t size);
void sendLine(int fd, const json &message); // blocking, errors ignored
// A log above 8 MB moves to <path>.old before it is opened for appending
// (the runtime directory is RAM on Linux).
void rotateLog(const std::string &path);
enum class Written { Ok, WriteFailed, RenameFailed, Aborted };
struct AtomicOptions {
    mode_t mode = 0600;           // of a new temp file (before the umask)
    std::string suffix = ".new";  // the temp file is path + suffix
    bool sync = true;             // fsync before the rename
    bool exactMode = false;       // fchmod `mode` whatever the umask; WriteFailed when that fails
    std::optional<mode_t> chmod;  // set on the temp file before the rename
    // Asked right before the rename; false drops the temp file (Written::Aborted).
    std::function<bool()> beforeRename;
};
// `data` to path + suffix, then renamed over `path`, so that nobody reads half
// a file; the temp file is a fresh one (mkstemp) in the same directory, so
// writers do not share it. errno is the rename's after RenameFailed.
Written writeAtomically(const std::string &path, const std::string &data, const AtomicOptions &options = {});
// Cuts every string of a hook event's tool_input and its last_assistant_message
// to kHookStringMax (with a marker), so the event stays far below the line limit.
void cutHookEvent(json &event);

// The bytes under a connection: a plain socket, or TLS on one (tls.h).
// How a connection is set up (accept, handshake, pairing) is not its
// business; it only moves bytes.
class Stream {
public:
    static constexpr long kWouldBlock = -1;
    static constexpr long kError = -2;

    virtual ~Stream() = default;
    virtual int fd() const = 0;
    // > 0 bytes moved, 0 end of stream (read only), kWouldBlock, kError.
    virtual long read(char *buffer, std::size_t size) = 0;
    virtual long write(const char *data, std::size_t size) = 0;
};

class PlainStream : public Stream {
public:
    explicit PlainStream(int fd); // takes the fd
    ~PlainStream() override;
    int fd() const override { return fd_; }
    long read(char *buffer, std::size_t size) override;
    long write(const char *data, std::size_t size) override;

private:
    int fd_;
};

// A non-blocking stream that speaks one JSON object per line.
class Conn {
public:
    explicit Conn(int fd);
    explicit Conn(std::unique_ptr<Stream> stream);
    Conn(const Conn &) = delete;
    Conn &operator=(const Conn &) = delete;

    int fd() const { return stream_->fd(); }
    // Lines longer than this end the connection (kMaxLine by default).
    void setMaxLine(std::size_t limit) { maxLine_ = limit; }
    bool wantsWrite() const { return !out_.empty(); }
    std::size_t pending() const { return out_.size(); } // bytes not yet written
    void send(const json &message);
    // The wire form of a message (JSON and a newline), to dump once for many peers.
    static std::string line(const json &message);
    void sendRaw(const std::string &line);
    // Reads what is there and appends whole lines; a line that is not JSON
    // becomes a null value. False on EOF, error or an overlong line.
    bool readMessages(std::vector<json> &messages);
    // The same in two steps, for a reader that may leave line framing after
    // a message (an upload): fill() reads what is there (false on EOF or
    // error; what came stays buffered), next() takes the next whole line as a
    // message (false when none is buffered; `tooLong` when a line is over the limit).
    bool fill();
    bool next(json &message, bool &tooLong);
    bool overlong() const { return in_.size() - inStart_ > maxLine_; }
    // Raw bytes: what fill() buffered and next() did not take, and then the
    // stream itself (Stream::read's codes).
    std::string takeBuffered();
    long readRaw(char *buffer, std::size_t size) { return stream_->read(buffer, size); }
    bool flush(); // false on error
    void closeAfterFlush() { closing_ = true; }
    bool closing() const { return closing_; }

private:
    std::unique_ptr<Stream> stream_;
    std::size_t maxLine_ = kMaxLine;
    void compact(); // drops the lines already taken from in_

    std::string in_;
    std::size_t inStart_ = 0; // the first byte of in_ next() has not taken
    std::string out_;
    bool closing_ = false;
};

// Walks terminal output and hands the text outside escape sequences (CSI,
// OSC, two-byte escapes) to a callback; the state carries across chunks.
// Carriage returns are dropped.
class AnsiStripper {
public:
    template <class Emit>
    void feed(const char *data, std::size_t n, Emit &&emit)
    {
        for (std::size_t i = 0; i < n; ++i) {
            const unsigned char c = static_cast<unsigned char>(data[i]);
            switch (state_) {
            case State::Text:
                if (c == 0x1b)
                    state_ = State::Escape;
                else if (c != '\r')
                    emit(static_cast<char>(c));
                break;
            case State::Escape:
                state_ = c == '[' ? State::Csi : c == ']' ? State::Osc : State::Text;
                break;
            case State::Csi:
                if (c >= 0x40 && c <= 0x7e)
                    state_ = State::Text;
                break;
            case State::Osc:
                if (c == 0x07)
                    state_ = State::Text;
                else if (c == 0x1b)
                    state_ = State::Escape; // ESC \ ends it
                break;
            }
        }
    }

private:
    enum class State { Text, Escape, Csi, Osc };
    State state_ = State::Text;
};

// Appends only the letters outside escape sequences to `letters`.
class LetterStripper {
public:
    void feed(const char *data, std::size_t n, std::string &letters)
    {
        strip_.feed(data, n, [&](char c) {
            if (std::isalpha(static_cast<unsigned char>(c)))
                letters += c;
        });
    }

private:
    AnsiStripper strip_;
};

} // namespace pvai
