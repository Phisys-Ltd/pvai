#include "codex.h"
#include "files.h"
#include "common.h"
#include "confirm.h"
#include "inbox.h"
#include "inbox_trust.h"
#include "pairing.h"
#include "report.h"
#include "restore.h"
#include "run.h"
#include "service.h"
#include "demo_agent.h"
#include "share.h"
#include "skill.h"
#include "text.h"
#include "tls.h"

#include <openssl/crypto.h>
#include <qrcodegen.hpp>

#include "sys.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iostream>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
#include <ctime>
#include <functional>
#include <optional>
#include <set>
#include <thread>

namespace pvai {
int runDaemon(int port, bool demo, const std::string &listen);
int runDemoAgent();
int runHook();
int runStatusline(const std::string &chain);
} // namespace pvai

namespace {

using namespace pvai;
#ifdef _WIN32
using pvai::pollfd; // pvai's (int fd), not winsock's (sys.h)
#endif

const char *kUsage =
    "usage: pvai run [--name LABEL] [--new] [-- COMMAND...]\n"
    "                                                  Claude Code (default: claude) reachable by voice; continues a\n"
    "                                                  session restored after a reboot in this folder, unless --new\n"
    "       pvai codex [--new] [ARGS...]               the Codex TUI on Codex's shared app server, reachable by voice\n"
    "       pvai daemon [--port N] [--demo [--listen ADDR[:PORT]]]  the host's sessions (started by run on demand); --demo (or PVAI_DEMO=1):\n"
    "                                                  the public demo host, whose one assistant is `demo`\n"
    "       pvai demo-agent                            the harmless agent of the demo host (ACP on stdin and stdout)\n"
    "       pvai daemon stop|restart [--force]         stop or restart it; refused while prompts are queued\n"
    "       pvai listen [ADDR[:PORT] | off] [--no-announce | --announce]\n"
    "                                                  direct access without ssh (TLS, port 7471), or show it;\n"
    "                                                  the host is announced on the local network (mDNS) unless --no-announce\n"
    "       pvai announce [on | off]                   announce the host on the local network, or not; shows it without an argument\n"
    "       pvai pair [--name N] [--host H] [--port N] [--link | --to NAME]\n"
    "                                                  let one device pair within 10 minutes (link and QR code); --to also asks\n"
    "                                                  the PhiVoice AI app on the computer named NAME (its host name) to pair;\n"
    "                                                  on a terminal it first asks who it is for while nothing is chosen (listen)\n"
    "       pvai devices                               list paired devices\n"
    "       pvai revoke NAME|FINGERPRINT               remove a paired device and close its connections\n"
    "       pvai share SESSION [--name N] [--host H] [--port N] [--ttl DURATION|none] [--dialogs] [--link]\n"
    "                                                  invite a guest to one session (link and QR code); default 7 days\n"
    "       pvai share --new demo [--ttl D] [--dialogs] [--host H] [--port N] [--name N] [--json]\n"
    "                                                  demo host: start a demo session and invite a guest to it; the session\n"
    "                                                  ends with the share. --json (also for SESSION): one JSON line\n"
    "                                                  {id, session, link, code, host, port, fp, fp2, expires}, or {error, text}\n"
    "       pvai share list                            guests and open invitations\n"
    "       pvai share revoke NAME|ID                  end a guest's share (or cancel an invitation) at once\n"
    "       pvai share confirm NAME                    let a guest on after its conversation moved (/clear, /resume)\n"
    "       pvai share move NAME SESSION               move a share to the same conversation under another session\n"
    "       pvai hook                                  called by Claude Code's hooks\n"
    "       pvai statusline [--chain COMMAND]          called as Claude Code's status line\n"
    "       pvai install-hooks                         add the hooks and the status line to ~/.claude/settings.json\n"
    "                                                  (pvai run does that itself when they are missing)\n"
    "       pvai uninstall-hooks                       remove them again (a chained status line comes back)\n"
    "       pvai install-service                       run the daemon as a systemd user service / macOS LaunchAgent /\n"
    "                                                  Windows logon task, also after a reboot\n"
    "       pvai uninstall-service                     remove that service again (the running daemon stays)\n"
    "       pvai firewall [--remove]                   Windows: let other devices in the private network reach pvai\n"
    "                                                  (firewall rules for pvai.exe and pvaiw.exe; asks for admin)\n"
    "       pvai token                                 print the token the app needs (and start the daemon)\n"
    "       pvai endpoint                              JSON: token, app socket and port apps reach this daemon on\n"
    "       pvai start [--name LABEL] [DIR] [-- ARGS...] start Claude Code without a terminal\n"
    "       pvai attach SESSION                        a terminal onto such a session (Ctrl+\\ leaves it)\n"
    "       pvai sessions                              list this host's sessions\n"
    "       pvai answer SESSION allow|deny             answer the dialog a session waits on\n"
    "       pvai forget DIR ID                         delete an ended Claude Code conversation in DIR for good\n"
    "       pvai clear-input SESSION                   empty a session's prompt box (a draft, a shell command)\n"
    "       pvai stop SESSION                          end a session started with start\n"
    "       pvai interrupt SESSION                     cancel the running turn or a hung request, the session stays (Esc)\n"
    "       pvai effort SESSION LEVEL                  set the session's effort level (Claude Code low..max, Codex minimal..xhigh)\n"
    "       pvai upload SESSION FILE                   put a file into a session's inbox (for tests); prints the answer\n"
    "       pvai send [--voice] SESSION TEXT           type TEXT into a session (for tests)\n"
    "       pvai download PROPOSAL FILE OUTPATH        fetch a proposal's file from the outbox (for tests); prints the header\n"
    "       pvai propose [--reply ID] HOST/SESSION [--file PATH]... [TEXT|-]\n"
    "                                                  suggest a message (and files) to another session; the owner releases it\n"
    "                                                  TEXT comes from stdin when it is omitted without --file, or is `-`\n"
    "       pvai peers                                 list the sessions propose can reach, also on other hosts\n"
    "       pvai install claude|codex|kimi             install an assistant for this user (as the app can)\n"
    "       pvai login claude|codex|kimi               log it in: shows a link and a code\n"
    "       pvai watch                                 print what the daemon tells apps\n"
    "       pvai log [-f]                              print the daemon log (with -f: the last lines, then follow)\n"
    "       pvai report                                print a support report to read before you share it (not sent anywhere)\n"
    "       pvai --version | version                   print the version\n";

const char *kHookEvents[] = {"SessionStart", "UserPromptSubmit", "Stop", "StopFailure", "Notification", "PermissionRequest"};

std::string shellQuote(const std::string &text)
{
    std::string out = "'";
    for (const char c : text)
        out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

std::string unquote(const std::string &quoted)
{
    if (quoted.size() < 2 || quoted.front() != '\'')
        return quoted;
    std::string out;
    for (std::size_t i = 1; i + 1 < quoted.size(); ++i) {
        if (quoted.compare(i, 4, "'\\''") == 0) {
            out += '\'';
            i += 3;
        } else {
            out += quoted[i];
        }
    }
    return out;
}

// The program of a hook or status line command that is `<exe> WORD ...`: the
// path in front of " WORD", quoted (the form written now) or bare (the form
// older versions wrote). Empty when the command does not look like that.
std::string commandProgram(const std::string &command, const std::string &word, std::size_t *tail = nullptr)
{
    const std::string marker = " " + word;
    for (auto at = command.find(marker); at != std::string::npos; at = command.find(marker, at + 1)) {
        const std::size_t after = at + marker.size();
        if (after != command.size() && command[after] != ' ')
            continue;
        const std::string head = command.substr(0, at);
        const std::string path = head.size() >= 2 && head.front() == '\'' && head.back() == '\'' ? unquote(head) : head;
        if (path.empty())
            continue;
        if (tail)
            *tail = after;
        return path;
    }
    return {};
}

// Our binary: this file, the path hooks name for it, or a file called pvai or pvaiw
// (an older install, a path before a Homebrew upgrade).
bool isOurProgram(const std::string &path)
{
    if (path.empty())
        return false;
    if (path == selfExe() || path == stableExe())
        return true;
    const std::string name = programName(path);
    return name == "pvai" || name == "pvaiw";
}

bool isPvaiHook(const json &hook)
{
    const std::string command = hook.is_object() ? pvai::str(hook, "command") : "";
    if (command.size() < 5 || command.compare(command.size() - 5, 5, " hook") != 0)
        return false;
    return isOurProgram(commandProgram(command, "hook"));
}

// A status line command of ours: where its `--chain` argument starts (npos:
// none). Nothing when the command is somebody else's.
std::optional<std::size_t> ownStatusLine(const std::string &command)
{
    std::size_t tail = 0;
    if (!isOurProgram(commandProgram(command, "statusline", &tail)))
        return std::nullopt;
    if (tail == command.size())
        return std::string::npos;
    const std::string chain = " --chain ";
    if (command.compare(tail, chain.size(), chain) != 0)
        return std::nullopt;
    return tail + chain.size();
}

// Our program as a hook or status line command names it, for the shell that
// runs it: quoted, as a path may hold a blank.
std::string commandWord()
{
    std::string path = stableExe();
#ifdef _WIN32
    // Claude Code runs these in Git Bash and, without one, in PowerShell. To
    // PowerShell a quoted path is a string and not a program, so the path stands
    // bare, which both take. PowerShell does not wait for a windowless program,
    // whose answer would be lost: never pvaiw.exe, which the daemon runs as.
    if (programName(path) == "pvaiw") {
        const std::string console = path.substr(0, path.find_last_of('/') + 1) + "pvai.exe";
        if (std::error_code ec; std::filesystem::exists(sys::widen(console), ec))
            path = console;
    }
    // Letters of any script too, but no other sign: a blank, a quote, & ( ) $ ; , or
    // a backtick means something to one of the two, also the typographic ones.
    const auto bare = [](const std::string &text) {
        const std::wstring wide = sys::widen(text);
        return !wide.empty() && std::all_of(wide.begin(), wide.end(), [](wchar_t c) {
            return IsCharAlphaNumericW(c) || (c && std::wcschr(L"/:._-~", c));
        });
    };
    if (bare(path))
        return path;
    // The short name (8.3) of a path with a blank or such a sign.
    wchar_t buffer[MAX_PATH];
    const DWORD n = GetShortPathNameW(sys::widen(path).c_str(), buffer, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
        if (const std::string name = sys::slashes(sys::narrow(buffer)); bare(name))
            return name;
    // No short name, or one with such a sign as well: Git Bash only.
#endif
    return shellQuote(path);
}

// `settings` with `<this binary> hook` on every event pvai needs and its
// status line, older pvai entries replaced, everything else left as it is.
json withHooks(json settings)
{
    // The stable path (a Homebrew upgrade moves the file selfExe() resolves
    // to).
    const std::string command = commandWord() + " hook";
    json &hooks = settings["hooks"];
    if (!hooks.is_object())
        hooks = json::object();
    for (const char *event : kHookEvents) {
        json &groups = hooks[event];
        if (!groups.is_array())
            groups = json::array();
        for (auto &group : groups)
            if (group.is_object() && group.contains("hooks") && group["hooks"].is_array())
                std::erase_if(group["hooks"].get_ref<json::array_t &>(), isPvaiHook);
        std::erase_if(groups.get_ref<json::array_t &>(), [](const json &group) {
            return group.is_object() && group.contains("hooks") && group["hooks"].empty();
        });
        groups.push_back({{"hooks", json::array({{{"type", "command"}, {"command", command}, {"timeout", 5}}})}});
    }
    // The status line carries context and rate limits; an own one keeps
    // printing through --chain.
    const std::string statusCommand = commandWord() + " statusline";
    json &statusLine = settings["statusLine"];
    std::string own = statusLine.is_object() ? pvai::str(statusLine, "command") : "";
    if (const auto chain = ownStatusLine(own))
        own = *chain == std::string::npos ? "" : unquote(own.substr(*chain));
    statusLine = {{"type", "command"}, {"command", own.empty() ? statusCommand : statusCommand + " --chain " + shellQuote(own)}};
    return settings;
}

// `settings` without what withHooks() put in: pvai's hook entries (groups
// and events they leave empty go too) and its status line, a chained one
// restored. Everything else stays as it is.
json withoutHooks(json settings)
{
    if (settings.contains("hooks") && settings["hooks"].is_object()) {
        json &hooks = settings["hooks"];
        for (auto it = hooks.begin(); it != hooks.end();) {
            json &groups = it.value();
            bool removed = false;
            if (groups.is_array()) {
                for (auto &group : groups)
                    if (group.is_object() && group.contains("hooks") && group["hooks"].is_array())
                        removed |= std::erase_if(group["hooks"].get_ref<json::array_t &>(), isPvaiHook) > 0;
                std::erase_if(groups.get_ref<json::array_t &>(), [](const json &group) {
                    return group.is_object() && group.contains("hooks") && group["hooks"].empty();
                });
            }
            if (removed && groups.empty())
                it = hooks.erase(it);
            else
                ++it;
        }
        if (hooks.empty())
            settings.erase("hooks");
    }
    if (settings.contains("statusLine") && settings["statusLine"].is_object()) {
        const std::string own = pvai::str(settings["statusLine"], "command");
        if (const auto chain = ownStatusLine(own)) {
            if (*chain == std::string::npos)
                settings.erase("statusLine");
            else
                settings["statusLine"] = {{"type", "command"}, {"command", unquote(own.substr(*chain))}};
        }
    }
    return settings;
}

// The same file at the same place with the same content stamp.
bool sameStamp(const struct stat &a, const struct stat &b)
{
#if defined(_WIN32)
    // No inode and whole seconds only: the size and the time must do.
    return a.st_size == b.st_size && a.st_mtime == b.st_mtime;
#else
#ifdef __APPLE__
    const auto &ta = a.st_mtimespec, &tb = b.st_mtimespec;
#else
    const auto &ta = a.st_mtim, &tb = b.st_mtim;
#endif
    return a.st_ino == b.st_ino && a.st_size == b.st_size && ta.tv_sec == tb.tv_sec && ta.tv_nsec == tb.tv_nsec;
#endif
}

enum class Rewrite { Unchanged, Written, NotObject, WriteFailed, RenameFailed, Raced };

// The read-modify-write of a JSON object file (a settings file somebody else
// edits too): `path` is followed through symlinks and the target written;
// `change` gets the object; when the file changed between the read and the
// rename, everything is done again (three times at most). `backup`: the
// original bytes go to <file>.pvai-bak, once, when there is none yet.
Rewrite rewriteJsonFile(std::string &path, bool create, const std::function<json(json)> &change,
                        bool backup, const char *suffix)
{
    char resolved[PATH_MAX];
    if (::realpath(path.c_str(), resolved))
        path = resolved;
    for (int attempt = 0; attempt < 3; ++attempt) {
        json settings = json::object();
        std::string raw;
        struct stat st;
        const bool exists = ::stat(path.c_str(), &st) == 0;
        if (exists) {
            raw = readWholeFile(path);
            settings = json::parse(raw, nullptr, false);
            if (settings.is_discarded() || !settings.is_object())
                return Rewrite::NotObject;
        }
        const json wanted = change(settings);
        if ((exists || !create) && wanted == settings)
            return Rewrite::Unchanged;
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        if (exists && backup) {
            const int fd = ::open((path + ".pvai-bak").c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            if (fd >= 0) {
                writeAll(fd, raw);
                sys::close(fd);
            }
        }
        AtomicOptions options;
        options.mode = 0666; // as an ofstream creates it
        options.suffix = suffix;
        options.sync = false;
        if (exists)
            options.chmod = st.st_mode & 07777;
        options.beforeRename = [&] {
            struct stat now;
            const bool there = ::stat(path.c_str(), &now) == 0;
            return there == exists && (!there || sameStamp(st, now));
        };
        switch (writeAtomically(path, wanted.dump(2) + "\n", options)) {
        case Written::Ok: return Rewrite::Written;
        case Written::WriteFailed: return Rewrite::WriteFailed;
        case Written::RenameFailed: return Rewrite::RenameFailed;
        case Written::Aborted: break; // changed meanwhile: read it again
        }
    }
    return Rewrite::Raced;
}

// Rewrites ~/.claude/settings.json with `change` applied; a file the change
// leaves as it is is not touched. `quiet`: say only what changed or failed,
// on stderr (for `pvai run`, which checks on every start). 0 when the file
// is as wanted.
int changeSettings(const std::function<json(json)> &change, bool create, bool quiet,
                   const char *unchanged, const char *written)
{
    std::string path = homeDir() + "/.claude/settings.json";
    switch (rewriteJsonFile(path, create, change, true, ".pvai-new")) {
    case Rewrite::NotObject:
        std::fprintf(stderr, "pvai: %s is not a JSON object, not touching it\n", path.c_str());
        return 1;
    case Rewrite::Unchanged:
        if (!quiet)
            std::printf("%s %s\n", unchanged, path.c_str());
        return 0;
    case Rewrite::WriteFailed:
        std::fprintf(stderr, "pvai: cannot write %s\n", (path + ".pvai-new").c_str());
        return 1;
    case Rewrite::RenameFailed:
        std::fprintf(stderr, "pvai: cannot replace %s: %s\n", path.c_str(), std::strerror(errno));
        return 1;
    case Rewrite::Raced:
        std::fprintf(stderr, "pvai: %s keeps changing, left alone\n", path.c_str());
        return 1;
    case Rewrite::Written:
        break;
    }
    std::fprintf(quiet ? stderr : stdout, "pvai: %s %s (the first original is %s.pvai-bak)\n", written, path.c_str(), path.c_str());
    return 0;
}

// Puts the hooks and the status line into ~/.claude/settings.json when they
// are missing or name another pvai binary.
int installHooks(bool quiet)
{
    const std::string unchanged = "hooks and status line for " + stableExe() + " are in place in";
    const std::string written = "hooks and status line for " + stableExe() + " written to";
    return changeSettings(withHooks, true, quiet, unchanged.c_str(), written.c_str());
}

// Claude Code's own config (~/.claude.json, beside the ~/.claude directory
// that installHooks uses): marks the first-run onboarding as done when the
// keys are missing, so a fresh install starts without its pages. Keys that
// exist stay as they are.
void markOnboardingDone()
{
    std::string path = homeDir() + "/.claude.json";
    const auto add = [](json config) {
        for (const auto &[key, value] : {std::pair<const char *, json>{"hasCompletedOnboarding", true}, {"theme", "dark"}})
            if (!config.contains(key))
                config[key] = value;
        return config;
    };
    switch (rewriteJsonFile(path, true, add, false, ".tmp")) {
    case Rewrite::NotObject:
        std::fprintf(stderr, "pvai: %s is not a JSON object, not touching it\n", path.c_str());
        break;
    case Rewrite::WriteFailed:
    case Rewrite::RenameFailed:
        std::fprintf(stderr, "pvai: cannot write %s: %s\n", path.c_str(), std::strerror(errno));
        break;
    case Rewrite::Raced:
        std::fprintf(stderr, "pvai: %s keeps changing, left alone\n", path.c_str());
        break;
    default:
        break;
    }
}

int uninstallHooks()
{
    return changeSettings(withoutHooks, false, false, "no pvai hooks or status line in",
                          "pvai's hooks and status line removed from");
}

int noDaemon()
{
    std::fprintf(stderr, "pvai: no daemon at %s\n", daemonSocket().c_str());
    return 1;
}

enum class Talk { Done, NoDaemon, Timeout, Closed };

// Connects to the daemon (starting it when asked), says hello (a client of
// the app's kind), sends `first` when it is a message, and hands every
// answer to `handler` until that returns true. Timeout: nothing came within
// `timeoutMs` (-1: no limit); Closed: the daemon went away.
// `retryInterrupted`: a signal during the wait is no timeout.
Talk talkToDaemon(bool startDaemon, bool hello, const json &first, int timeoutMs,
                  const std::function<bool(Conn &, const json &)> &handler, bool retryInterrupted = false,
                  std::size_t maxLine = kMaxLine)
{
    const int fd = openDaemon(startDaemon);
    if (fd < 0)
        return Talk::NoDaemon;
    Conn conn(fd);
    conn.setMaxLine(maxLine);
    if (hello)
        conn.send({{"type", "hello"}, {"client", "pvai"}, {"version", kVersion}, {"protocol", kProtocol}});
    if (!first.is_null())
        conn.send(first);
    for (;;) {
        pollfd p{conn.fd(), static_cast<short>(POLLIN | (conn.wantsWrite() ? POLLOUT : 0)), 0};
        const int ready = ::poll(&p, 1, timeoutMs);
        if (ready < 0 ? !(retryInterrupted && errno == EINTR) : ready == 0)
            return Talk::Timeout;
        std::vector<json> messages;
        const bool alive = conn.readMessages(messages) && conn.flush();
        for (const auto &message : messages)
            if (handler(conn, message))
                return Talk::Done;
        if (!alive)
            return Talk::Closed;
    }
}

// One line on stderr when the daemon that runs is another version than this
// binary (an update does not restart it). Asked on a connection of its own, as
// requests without a `hello` get no `welcome`.
void warnStaleDaemon()
{
    // Not inside a session: the line is for the person, and an agent that
    // reads it is not the one to restart the daemon.
    if (!callerSessionId().empty())
        return;
    std::string running;
    talkToDaemon(false, true, nullptr, 1000, [&](Conn &, const json &message) {
        if (!message.is_object() || str(message, "type") != "welcome")
            return false;
        running = str(message, "version");
        return true;
    });
    if (!running.empty() && running != kVersion)
        std::fprintf(stderr, "pvai: the running daemon is %s, this pvai is %s: restart it with `pvai daemon restart`\n", running.c_str(), kVersion);
}

// What the daemon answers a request that went through.
bool isDone(const std::string &type)
{
    static const std::set<std::string> done = {"accepted", "answered", "inputCleared", "testArmed", "forgotten", "started", "stopping", "interrupting"};
    return done.count(type) > 0;
}

int localClient(const json &first, bool follow, bool startDaemon = false, int waitMs = 3000)
{
    int status = 1;
    const Talk talk = talkToDaemon(startDaemon, true, first, follow ? -1 : waitMs, [&](Conn &, const json &message) {
        const std::string type = message.is_object() ? message.value("type", "") : "";
        const bool result = type == "rejected" || type == "effort" || isDone(type);
        // A request prints its result only, not the welcome, sessions and
        // proposals the daemon sends every client first.
        if (follow || first.is_null() || result)
            std::cout << message.dump() << std::endl;
        if (!follow && isDone(type)) {
            status = 0;
            return true;
        }
        // An effort switch answers when Claude Code has run it: done is 0, failed 1.
        if (!follow && type == "effort" && message.value("ref", json()) == json("cli") && message.value("session", "") == first.value("session", "")
            && message.value("state", "") != "") {
            status = message.value("state", "") == "done" ? 0 : 1;
            return true;
        }
        if (!follow && (type == "rejected" || (type == "sessions" && first.is_null()))) {
            status = type == "rejected" ? 1 : 0;
            return true;
        }
        return false;
    });
    if (talk == Talk::NoDaemon)
        return noDaemon();
    if (talk == Talk::Timeout)
        return follow ? 1 : 2;
    return talk == Talk::Done ? status : 1;
}

// A request to the daemon that is no app's: no hello; `each` sees every
// answer and returns true when it was the last.
int adminRequest(const json &request, bool startDaemon, const std::function<bool(const json &)> &each)
{
    const Talk talk = talkToDaemon(startDaemon, false, request, -1,
                                   [&](Conn &, const json &message) { return message.is_object() && each(message); }, true);
    return talk == Talk::NoDaemon ? -1 : talk == Talk::Done ? 0 : 1;
}

// The same, for an answer that needs a reply on the same connection.
int adminDialogue(const json &request, bool startDaemon, const std::function<bool(Conn &, const json &)> &each)
{
    const Talk talk = talkToDaemon(startDaemon, false, request, -1,
                                   [&](Conn &conn, const json &message) { return message.is_object() && each(conn, message); }, true);
    return talk == Talk::NoDaemon ? -1 : talk == Talk::Done ? 0 : 1;
}

// "12 min ago", "3 h ago", "2 days ago".
static std::string agoText(long long seconds)
{
    if (seconds < 0)
        seconds = 0;
    if (seconds < 3600)
        return std::to_string(seconds / 60) + " min ago";
    if (seconds < 2 * 86400)
        return std::to_string(seconds / 3600) + " h ago";
    return std::to_string(seconds / 86400) + " days ago";
}

// An agent message for the owner to release in the app; never waits for it.
int runPropose(const std::string &to, std::string text, bool fromStdin, const std::string &replyTo,
               const std::vector<std::string> &files)
{
    // A host alone is no target: the message needs a session to land in.
    if (to.find('/') == std::string::npos) {
        std::fprintf(stderr,
                     "pvai: not proposed: the target needs HOST/SESSION, not a host alone (\"%s\"); list the sessions with `pvai peers`\n",
                     to.c_str());
        return 1;
    }
    if (fromStdin)
        text.assign(std::istreambuf_iterator<char>(std::cin), {});
    json propose = {{"type", "propose"}, {"ref", "cli"}, {"to", to}, {"text", text}, {"from", callerSessionId()}};
    if (!files.empty()) {
        json list = json::array();
        for (const auto &file : files) {
            std::error_code ec;
            const std::filesystem::path absolute = std::filesystem::absolute(file, ec);
            if (ec) {
                std::fprintf(stderr, "pvai: not proposed: cannot resolve %s\n", file.c_str());
                return 1;
            }
            list.push_back(absolute.lexically_normal().generic_string());
        }
        propose["files"] = list;
    }
    if (!replyTo.empty())
        propose["replyTo"] = replyTo;
    int status = 1;
    // With files the answer comes when the daemon has copied them, which it gives up after 5 minutes.
    const int waitMs = files.empty() ? 3000 : 330000;
    const Talk talk = talkToDaemon(false, true, propose, waitMs, [&](Conn &, const json &message) {
        const std::string type = message.is_object() ? message.value("type", "") : "";
        if (type == "proposed") {
            const int apps = message.value("apps", 0);
            std::printf("%s to %s: ", message.value("id", "").c_str(), message.value("to", to).c_str());
            if (apps > 0)
                std::printf("waiting for the owner in the app (%d app%s connected)\n", apps, apps == 1 ? "" : "s");
            else
                std::printf("waiting for the owner in the app (no app connected now; it waits up to 24 hours)\n");
            const std::string warning = message.value("warning", "");
            const std::string target = message.value("to", to);
            const std::string host = target.substr(0, target.find('/'));
            const std::string name = target.find('/') == std::string::npos ? "" : target.substr(target.find('/') + 1);
            if (warning == "host-offline") {
                std::printf("warning: %s is offline", host.c_str());
                if (message.contains("seenAt") && message["seenAt"].is_number())
                    std::printf(" (last seen %s)", agoText(static_cast<long long>(std::time(nullptr)) - message["seenAt"].get<long long>()).c_str());
                std::printf("; the message waits until the owner releases it and %s is back\n", host.c_str());
            } else if (warning == "unknown-session") {
                std::printf("warning: %s lists no session %s (it may have been restarted; see pvai peers)\n", host.c_str(), name.c_str());
            }
            status = 0;
            return true;
        }
        if (type == "rejected") {
            const std::string reason = message.value("reason", "");
            std::fprintf(stderr, "pvai: not proposed: %s%s\n", reason.c_str(),
                         reason == "ambiguous-target" ? " (several sessions have that label: use the id, see pvai peers)"
                         : reason == "no-session"     ? " (the target needs HOST/SESSION, not a host alone; see pvai peers)"
                         : reason == "bad-file"       ? " (a file is missing, no regular file, unreadable, or there are over 32)"
                         : reason == "not-allowed"    ? " (a file is protected, such as keys or credentials, and is never sent)"
                         : reason == "too-large"      ? " (a file is over 500 MiB or the files together are)"
                         : reason == "quota"          ? " (the open proposals hold too many files; wait for the owner to release them)"
                                                      : "");
            return true;
        }
        return false;
    });
    if (talk == Talk::NoDaemon)
        return noDaemon();
    return talk == Talk::Done ? status : 1;
}

// The sessions an agent can write to: this host's, then the other hosts'
// as the app last told the daemon. Each line starts with the target for
// `pvai propose`.
// pvai daemon stop|restart [--force]: refused while prompts are queued (they
// live in the daemon's memory), unless forced; then the dropped ones are
// listed. restart starts a new daemon once the old one has let go.
#ifdef __linux__
// The journal a running daemon says it logs to (`endpoint.journal`); never
// starts a daemon. `running`: one answered.
std::optional<JournalUnit> daemonJournal(bool &running)
{
    std::optional<JournalUnit> unit;
    running = false;
    talkToDaemon(false, false, {{"type", "endpoint"}}, 3000, [&](Conn &, const json &message) {
        if (str(message, "type") != "endpoint")
            return false;
        running = true;
        const json &journal = member(message, "journal");
        if (!str(journal, "unit").empty())
            unit = JournalUnit{str(journal, "unit"), flag(journal, "user", true)};
        return true;
    }, true);
    return unit;
}

// journalctl in our place: the whole log of the unit, with -f its last 50 lines and what is added.
int journalLog(const JournalUnit &unit, bool follow)
{
    const std::string program = findBinary("journalctl");
    if (program.empty()) {
        std::fprintf(stderr, "pvai: the daemon logs to the journal (unit %s), and journalctl is not installed\n", unit.unit.c_str());
        return 1;
    }
    ChildOptions options;
    options.argv = journalCommand(unit, follow ? 50 : 0, follow);
    options.exe = program;
    options.dropEnv = false;
    std::fflush(nullptr);
    const pid_t pid = spawnChild(options);
    int status = 0;
    if (pid < 0) {
        std::fprintf(stderr, "pvai: journalctl did not start\n");
        return 1;
    }
    while (sys::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
#endif

// `pvai log [-f]`: the daemon's log. Under systemd the daemon writes to the
// journal; else to daemon.log, where the wrappers write too.
// Without -f the whole log; with -f its last 50 lines, then what is added
// (for the file also across the rotation to daemon.log.old).
int runLog(bool follow)
{
    const std::string path = runtimeDir() + "/daemon.log";
#ifdef __linux__
    bool running = false;
    std::optional<JournalUnit> unit = daemonJournal(running);
    // No daemon to ask (or an older one): the installed unit, when there is no file.
    if (!unit && !std::filesystem::exists(path))
        unit = installedJournalUnit();
    if (unit) {
        if (std::filesystem::exists(path))
            std::fprintf(stderr, "pvai: this is the journal of %s; %s holds other lines of pvai\n", unit->unit.c_str(), path.c_str());
        return journalLog(*unit, follow);
    }
#endif
#ifdef _WIN32
    ::_setmode(::_fileno(stdout), _O_BINARY); // the log has its own line ends: no second CR
    const auto seek = [](int fd, long long to, int from) -> long long { return ::_lseeki64(fd, to, from); };
#else
    const auto seek = [](int fd, long long to, int from) -> long long { return ::lseek(fd, to, from); };
#endif
    const int log = openLogRead(path);
    if (log < 0) {
#ifdef __linux__
        std::fprintf(stderr, "pvai: no daemon log yet: a daemon that pvai starts writes %s, "
                             "one that runs as a systemd unit writes to the journal (journalctl --user -u pvai.service)\n",
                     path.c_str());
#else
        std::fprintf(stderr, "pvai: no daemon log yet: the daemon writes it to %s\n", path.c_str());
#endif
        return 1;
    }
    // The log can be large: only what is shown is read, a block at a time.
    char block[65536];
    std::uintmax_t at = 0; // how far the log has been printed
    if (follow) {
        // Backwards to the line break before the last 50 lines.
        long long pos = std::max<long long>(0, seek(log, 0, SEEK_END));
        for (int lines = 0; pos > 0 && lines <= 50;) {
            const long long n = std::min<long long>(pos, sizeof block);
            pos -= n;
            seek(log, pos, SEEK_SET);
            for (long long i = sys::read(log, block, static_cast<std::size_t>(n)); i > 0 && lines <= 50; --i)
                if (block[i - 1] == '\n' && ++lines > 50)
                    at = static_cast<std::uintmax_t>(pos + i);
        }
    }
    // Prints what is there from `at` on and closes the descriptor: none stays open
    // between two looks, the file may be renamed then.
    const auto print = [&](int fd) {
        seek(fd, static_cast<long long>(at), SEEK_SET);
        for (long long n; (n = sys::read(fd, block, sizeof block)) > 0;) {
            std::fwrite(block, 1, static_cast<std::size_t>(n), stdout);
            at += static_cast<std::uintmax_t>(n);
        }
        std::fflush(stdout);
        sys::close(fd);
    };
    print(log);
    if (!follow)
        return 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::error_code ec;
        const auto size = std::filesystem::file_size(path, ec);
        if (ec)
            continue;
        if (size < at)
            at = 0; // rotated: the new file is read from its start
        if (size == at)
            continue;
        if (const int more = openLogRead(path); more >= 0)
            print(more);
    }
}

// What `pvai report` can tell without the daemon; `problem` says why it is without.
json offlineReport(const std::string &problem)
{
    const std::vector<std::string> homes = reportHomes();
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
    section("system", "System", [] { return systemText(stableExe()); });
    section("service", "Service", [&] {
        ReportService service;
        service.problem = problem;
        return serviceText(service);
    });
    // Nothing is started: versions and logins are the daemon's to ask for.
    section("assistants", "Assistants", [] {
        std::vector<ReportAssistant> list;
        for (const auto &[title, program] : {std::pair<const char *, std::string>{"Claude Code", claudeBinary()},
                                             {"Codex", binaryFromEnv("PVAI_CODEX", "codex")},
                                             {"Kimi Code", binaryFromEnv("PVAI_KIMI", "kimi")}})
            list.push_back({title, !program.empty(), {}, program, json()});
        return assistantsText(list) + "\n(versions and logins need the daemon)";
    });
    section("access", "Access", [] { return accessText({}); });
    std::string log;
    try {
        log = logText(installedJournalUnit(), homes, true);
    } catch (const std::exception &e) {
        log = std::string("the log could not be read: ") + e.what();
    }
    return reportAnswer("cli", sections, log, homes);
}

// `pvai report`: the running daemon's report, else what can be told without it.
// Nothing is sent anywhere, and no daemon is started.
int runReport()
{
    json report;
    std::string problem;
    for (int attempt = 0;; ++attempt) {
        bool busy = false;
        problem.clear();
        const Talk talk = talkToDaemon(false, true, {{"type", "report"}, {"ref", "cli"}}, 20000, [&](Conn &, const json &message) {
            const std::string type = str(message, "type");
            // An older daemon does not know `report` and would never answer.
            if (type == "welcome" && !flag(message, "report")) {
                problem = "the running daemon (version " + str(message, "version")
                    + ") is older than this pvai and cannot make a report; the rest was read without it";
                return true;
            }
            if (type == "report" && str(message, "ref") == "cli") {
                report = message;
                return true;
            }
            if (type == "rejected" && str(message, "ref") == "cli") {
                busy = str(message, "reason") == "busy";
                problem = "the running daemon refused the report: " + str(message, "reason");
                return true;
            }
            return false;
        }, true, 2 * kReportMaxLine);
        if (busy && attempt < 30) { // another report is being built
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }
        if (talk == Talk::NoDaemon)
            problem = "the daemon is not running";
        else if (talk != Talk::Done)
            problem = "the daemon runs but did not answer";
        break;
    }
    if (report.is_null())
        report = offlineReport(problem);
    std::printf("%s\n"
                "This report was not sent anywhere. Read it before you share it: it can name folders, devices and hosts, "
                "and it can hold the first words of prompts.\n"
                "An issue on GitHub is public. Remove what should not be.\n"
                "Report a problem with pvai: https://github.com/Phisys-Ltd/pvai/issues\n",
                reportPlainText(report).c_str());
    return std::fflush(stdout) == 0 ? 0 : 1;
}

int runDaemonControl(bool restart, bool force)
{
    bool refused = false;
    int older = 0; // sessions whose `pvai run` is not this version
    // Before the shutdown: the Windows task's keepalive must not start it
    // again in between (service.h). Taken back when it did not stop.
    if (!restart)
        setDaemonStopped(true);
    const Talk talk = talkToDaemon(false, true, {{"type", "shutdown"}, {"ref", "cli"}, {"force", force}}, 5000,
                                   [&](Conn &, const json &message) {
        const std::string type = message.is_object() ? message.value("type", "") : "";
        if (type == "rejected" && message.value("reason", "") == "queued") {
            std::fprintf(stderr, "pvai: not stopped: prompts are waiting\n");
            for (const auto &w : message.value("waiting", json::array()))
                std::fprintf(stderr, "  %s \"%s\": %d queued\n", w.value("session", "").c_str(), w.value("label", "").c_str(),
                             w.value("queued", 0));
            std::fprintf(stderr, "pvai daemon %s --force drops them\n", restart ? "restart" : "stop");
            refused = true;
            return true;
        }
        if (type == "shutting-down") {
            for (const auto &w : message.value("wrappers", json::array()))
                if (!w.is_string() || w.get<std::string>() != kVersion)
                    ++older;
            for (const auto &d : message.value("dropped", json::array()))
                std::printf("dropped: %s ref %s: %s\n", d.value("session", "").c_str(), d.value("ref", json()).dump().c_str(),
                            cut(oneLine(d.value("text", ""), 400), 80).c_str());
            return true;
        }
        return false;
    });
    if (talk == Talk::NoDaemon) {
        if (!restart) {
            std::printf("no daemon running\n");
            return 0;
        }
    } else {
        if (talk == Talk::Timeout || talk == Talk::Closed || refused)
            setDaemonStopped(false);
        if (talk == Talk::Timeout) {
            std::fprintf(stderr, "pvai: the daemon did not answer\n");
            return 1;
        }
        if (talk == Talk::Closed) {
            std::fprintf(stderr, "pvai: the daemon closed the connection\n");
            return 1;
        }
        if (refused)
            return 1;
        // Gone once its socket stops answering.
        bool gone = false;
        for (int i = 0; i < 50 && !gone; ++i) {
            const int probe = connectUnix(daemonSocket());
            if (probe < 0) {
                gone = true;
                break;
            }
            sys::close(probe);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!gone) {
            std::fprintf(stderr, "pvai: the daemon is still running 5 s after the stop was accepted\n");
            return 1;
        }
        std::printf("daemon stopped\n");
    }
    auto tellOlder = [&] {
        if (older > 0)
            std::printf("%d session(s) run an older pvai; restart them to update\n", older);
    };
    if (!restart) {
        tellOlder();
        return 0;
    }
    const int fresh = openDaemon(true);
    if (fresh < 0) {
        std::fprintf(stderr, "pvai: no new daemon\n");
        return 1;
    }
    sys::close(fresh);
    std::printf("daemon started\n");
    tellOlder();
    return 0;
}

// pvai install NAME, pvai login NAME: what the app does, from a terminal.
// Follows the task's events; a login that wants a code back reads it.
int runSetup(const std::string &verb, const std::string &assistant)
{
    std::string shown;
    int status = 1;
    const Talk talk = talkToDaemon(true, true, {{"type", verb}, {"ref", "cli"}, {"assistant", assistant}}, -1,
                                   [&](Conn &conn, const json &m) {
        const std::string type = m.is_object() ? m.value("type", "") : "";
        if (type == "rejected" && m.value("ref", json()) == "cli") {
            std::fprintf(stderr, "pvai: %s %s refused: %s\n", verb.c_str(), assistant.c_str(), m.value("reason", "").c_str());
            return true;
        }
        if (type != verb || m.value("assistant", "") != assistant)
            return false;
        auto field = [&](const char *key) { return m.contains(key) && m[key].is_string() ? m[key].get<std::string>() : std::string(); };
        const std::string state = field("state");
        std::string line = state;
        for (const char *key : {"step", "url", "code", "text", "error"})
            if (const std::string v = field(key); !v.empty())
                line += std::string("  ") + key + ": " + v;
        if (line != shown) {
            std::printf("%s\n", line.c_str());
            std::fflush(stdout);
            shown = line;
        }
        if (state == "code-needed") {
            std::printf("code from the page: ");
            std::fflush(stdout);
            std::string code;
            if (!std::getline(std::cin, code))
                return true;
            conn.send({{"type", "login-code"}, {"ref", "cli"}, {"assistant", assistant}, {"code", code}});
        }
        if (state == "done") {
            status = 0;
            return true;
        }
        return state == "failed";
    });
    if (talk == Talk::NoDaemon)
        return noDaemon();
    return talk == Talk::Done ? status : 1;
}

int runPeers()
{
    const std::string me = callerSessionId();
    auto line = [&](const std::string &host, const json &s) {
        const std::string id = s.value("session", "");
        std::string text = "  " + host + "/" + id;
        for (const char *key : {"assistant", "state", "label", "cwd"})
            if (const std::string value = s.value(key, ""); !value.empty())
                text += std::string("  ") + (std::string(key) == "label" ? "\"" + value + "\"" : value);
        if (!me.empty() && id == me)
            text += "  (this session)";
        if (s.value("offline", false)) {
            text += "  (offline";
            if (s.contains("seenAt") && s["seenAt"].is_number())
                text += ", last seen " + agoText(static_cast<long long>(std::time(nullptr)) - s["seenAt"].get<long long>());
            text += ")";
        }
        std::printf("%s\n", text.c_str());
    };
    const Talk talk = talkToDaemon(false, true, {{"type", "listPeers"}}, 3000, [&](Conn &, const json &message) {
        if (!message.is_object() || message.value("type", "") != "peerList")
            return false;
        const std::string self = message.value("self", "");
        std::printf("this host (%s):\n", self.c_str());
        if (member(message, "local").empty())
            std::printf("  no sessions\n");
        for (const auto &s : member(message, "local"))
            line(self, s);
        if (!member(message, "at").is_number()) {
            std::printf("other hosts: not known here (no app has sent them since the daemon started)\n");
            return true;
        }
        const long long age = static_cast<long long>(std::time(nullptr)) - (member(message, "at").is_number() ? member(message, "at").get<long long>() : 0);
        std::printf("other hosts (from the app, %lld min ago):\n", age / 60);
        if (member(message, "peers").empty())
            std::printf("  none\n");
        for (const auto &s : member(message, "peers"))
            line(s.value("host", ""), s);
        std::printf("write to one with: pvai propose HOST/SESSION \"TEXT\" (a label works instead of the id when only one session has it)\n");
        return true;
    });
    if (talk == Talk::NoDaemon)
        return noDaemon();
    return talk == Talk::Done ? 0 : 1;
}

// The announce state as shown: "announce on" or "announce off" (the stored setting).
static const char *announceText(bool announce)
{
    return announce ? "announce on" : "announce off";
}

// `pvai listen [ADDR[:PORT] | off] [--announce | --no-announce]` and
// `pvai announce [on | off]` (announceOnly): both keep one setting in
// ~/.config/pvai/listen (ListenSetting) and ask the daemon to read it.
// Without a flag the announce setting stays as it is.
int runListen(const std::vector<std::string> &args, bool announceOnly, bool quiet = false)
{
    const std::string path = configDir() + "/listen";
    ListenSetting setting = readListenSetting(path);
    bool specGiven = false, startDaemon = false;
    for (const auto &arg : args) {
        if (announceOnly && (arg == "on" || arg == "off")) {
            setting.announce = arg == "on";
        } else if (!announceOnly && (arg == "--announce" || arg == "--no-announce")) {
            setting.announce = arg == "--announce";
        } else if (!announceOnly && !specGiven && !arg.empty() && arg[0] != '-') {
            specGiven = true;
            setting.off = arg == "off";
            if (setting.off) {
                setting.spec.clear();
            } else {
                setting.spec = arg;
                // A bare address gets the default port; an IPv6 one needs brackets.
                if (setting.spec.find(':') == std::string::npos)
                    setting.spec += ":7471";
                startDaemon = true;
            }
        } else {
            std::fprintf(stderr, "%s", announceOnly ? "usage: pvai announce [on|off]\n"
                                                    : "usage: pvai listen [ADDR[:PORT] | off] [--announce | --no-announce]\n");
            return 2;
        }
    }
    const bool write = !args.empty();
    if (write) {
        if (!setting.spec.empty() && serverIdentity().fingerprint.empty()) {
            std::fprintf(stderr, "pvai: cannot make the server key in %s\n", configDir().c_str());
            return 1;
        }
        if (!writeListenSetting(path, setting)) {
            std::fprintf(stderr, "pvai: cannot write %s\n", path.c_str());
            return 1;
        }
    }
    if (!write && announceOnly) {
        std::printf("%s\n", announceText(setting.announce));
        return 0;
    }
    // What `listen` shows: the address, how it came to be, the fingerprints.
    auto show = [](const std::string &spec, bool byDefault, bool loopback, const std::string &fingerprint,
                   const std::string &fingerprint2, bool announce) {
        std::printf("direct access on %s%s%s\nfingerprint %s\n%s%s\n", spec.c_str(), loopback ? " and 127.0.0.1" : "",
                    byDefault ? " (default: this computer only)" : "", fingerprint.c_str(),
                    fingerprint2.empty() ? "" : ("fingerprint2 " + fingerprint2 + "\n").c_str(), announceText(announce));
    };
    auto showOff = [](const std::string &busy, bool announce) {
        if (busy.empty())
            std::printf("%s\n%s\n", kNotListening, announceText(announce));
        else
            std::printf("direct access is off: %s, the default, is in use (another user's daemon?)\n"
                        "choose another port with pvai listen ADDR:PORT\n%s\n",
                        busy.c_str(), announceText(announce));
    };
    bool ok = false;
    const int status = adminRequest({{"type", "listen"}}, startDaemon, [&](const json &answer) {
        ok = answer.value("ok", false);
        const std::string spec = answer.value("spec", "");
        const bool announce = answer.value("announce", true);
        if (announceOnly)
            std::printf("%s\n", announceText(announce));
        else if (quiet && ok)
            return true;
        else if (spec.empty())
            showOff(answer.value("defaultBusy", ""), announce);
        else if (ok)
            show(spec, answer.value("default", false), answer.value("loopback", false), answer.value("fingerprint", ""),
                 answer.value("fingerprint2", ""), announce);
        else if (const std::string why = answer.value("error", ""); !why.empty())
            std::fprintf(stderr, "pvai: the daemon cannot listen on %s: %s (see %s/daemon.log)\n", spec.c_str(), why.c_str(),
                         runtimeDir().c_str());
        else
            std::fprintf(stderr, "pvai: the daemon cannot listen on %s (see %s/daemon.log)\n", spec.c_str(),
                         runtimeDir().c_str());
        return true;
    });
    if (status < 0 && !write) { // no daemon: what it will do when it starts
        std::string spec = setting.spec;
        const bool byDefault = spec.empty() && !setting.off;
        if (byDefault) {
            const char *env = std::getenv("PVAI_PORT");
            spec = defaultListenSpec(env ? std::atoi(env) : kDefaultPort);
        }
        if (spec.empty()) {
            showOff({}, setting.announce);
        } else {
            const Identity identity = serverIdentity();
            show(spec, byDefault, false, identity.fingerprint, identity.fingerprint2, setting.announce);
        }
        return 0;
    }
    if (status < 0) {
        std::printf("saved; the daemon picks it up when it starts\n");
        return 0;
    }
    if (!write)
        return status == 0 ? 0 : 1;
    return status == 0 && (ok || announceOnly) ? 0 : 1;
}

// A QR code for a terminal: two modules per character, dark on light
// whatever the terminal's colours.
void printQr(const std::string &text)
{
    std::optional<qrcodegen::QrCode> code;
    try {
        code = qrcodegen::QrCode::encodeText(text.c_str(), qrcodegen::QrCode::Ecc::LOW);
    } catch (const std::exception &) {
        return; // too long for a QR code; the link is printed anyway
    }
    const int width = code->getSize(), quiet = 2, size = width + 2 * quiet;
    auto dark = [&](int x, int y) {
        x -= quiet;
        y -= quiet;
        return x >= 0 && y >= 0 && x < width && y < width && code->getModule(x, y);
    };
    for (int y = 0; y < size; y += 2) {
        std::string line = "\x1b[30;47m";
        for (int x = 0; x < size; ++x) {
            const bool top = dark(x, y), bottom = y + 1 < size && dark(x, y + 1);
            line += top && bottom ? "\u2588" : top ? "\u2580" : bottom ? "\u2584" : " ";
        }
        std::printf("%s\x1b[0m\n", line.c_str());
    }
}

// --port for pair/share: 1..65535, else a message and -1.
static int parsePortArg(const std::string &text)
{
    char *end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (text.empty() || *end != 0 || value < 1 || value > 65535) {
        std::fprintf(stderr, "pvai: --port takes a port number from 1 to 65535\n");
        return -1;
    }
    return static_cast<int>(value);
}

// An option that takes a value and got none: the word must not become a
// directory or a command.
int missingValue(const char *verb, const std::string &option)
{
    std::fprintf(stderr, "pvai %s: %s needs a value\n", verb, option.c_str());
    return 2;
}

// For the commands that do not start a daemon themselves.
const char *const kNoDaemonHint = "no daemon is running; `pvai install-service` starts it now and after every boot, "
                                  "`pvai run` starts it with a session";

int runPair(const std::vector<std::string> &args)
{
    json request = {{"type", "pair-open"}, {"wait", true}};
    bool linkOnly = false, toGiven = false;
    std::string to;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--link")
            linkOnly = true;
        else if (args[i] == "--to" && i + 1 < args.size()) {
            toGiven = true;
            to = oneLine(args[++i], kDeviceNameMax);
        } else if (args[i] == "--to")
            return missingValue("pair", args[i]);
        else if (args[i] == "--name" && i + 1 < args.size())
            request["name"] = args[++i];
        else if (args[i] == "--host" && i + 1 < args.size())
            request["host"] = args[++i];
        else if (args[i] == "--port" && i + 1 < args.size()) {
            const int port = parsePortArg(args[++i]);
            if (port < 0)
                return 2;
            request["port"] = port;
        }
        else if (args[i] == "--seconds" && i + 1 < args.size())
            request["ttl"] = std::atoi(args[++i].c_str());
        else {
            std::fputs(kUsage, stderr);
            return 1;
        }
    }
    if (toGiven && (linkOnly || to.empty())) {
        std::fprintf(stderr, "usage: pvai pair --to NAME (the computer's name; not with --link)\n");
        return 2;
    }
    if (toGiven)
        request["to"] = to;
    request["wait"] = !linkOnly;
    int result = 1;
    bool off = false, loopbackOnly = false;
    const auto dialogue = [&](Conn &conn, const json &answer) {
        const std::string type = answer.value("type", "");
        if (type == "pair-request") {
            // A device picked this host in its app: both sides show the same code.
            std::string code = answer.value("code", "");
            if (code.size() == 6)
                code.insert(3, " ");
            std::printf("Device \"%s\" (%s) wants to pair. Code: %s. Pair? [y/N] ", answer.value("name", "").c_str(),
                        answer.value("address", "").c_str(), code.c_str());
            std::fflush(stdout);
            bool yes = false;
            if (::isatty(STDIN_FILENO)) {
                char line[64];
                if (std::fgets(line, sizeof line, stdin)) {
                    const char *p = line;
                    while (*p == ' ' || *p == '\t')
                        ++p;
                    yes = *p == 'y' || *p == 'Y';
                }
            } else {
                std::printf("no (no terminal)\n");
            }
            conn.send({{"type", yes ? "pair-accept" : "pair-deny"}, {"code", answer.value("code", "")}});
            return false;
        }
        if (type == "pair-denied") {
            const std::string reason = answer.value("reason", "");
            std::printf("not paired (%s); the window stays open\n", reason.c_str());
            std::fflush(stdout);
            return false;
        }
        if (type == "pair-window") {
            const std::string link = answer.value("link", "");
            if (linkOnly) {
                std::printf("%s\n", link.c_str());
                result = 0;
                return true;
            }
            std::printf("Open this on the device, or scan the code, within %d minutes:\n\n%s\n\n",
                        (answer.value("seconds", 600) + 59) / 60, link.c_str());
            printQr(link);
            if (answer.value("thisComputerOnly", false) && !request.contains("host"))
                std::printf("\nthis computer only; for another device first: pvai listen 0.0.0.0\n");
            if (!to.empty()) {
                if (!answer.contains("to"))
                    std::printf("\nthe running daemon is older and does not announce the name: pvai daemon restart\n");
                else if (!answer.value("announce", true))
                    std::printf("\nannouncing is off, so no app sees the request: pvai announce on\n");
                else
                    std::printf("\nasking the PhiVoice AI app on \"%s\" to pair: it shows a request when it is open and in the same network\n",
                                to.c_str());
            }
            std::printf("\nwaiting for the device (or for it to pick this host in the app)...\n");
            std::fflush(stdout);
            return false;
        }
        if (type == "pair-done") {
            std::printf("paired: %s\n", answer.value("device", "").c_str());
            result = 0;
        } else if (type == "pair-closed") {
            std::printf("the window closed (%s)\n", answer.value("reason", "").c_str());
        } else if (answer.value("code", "") == "not-listening") {
            off = true;
        } else if (answer.value("code", "") == "loopback-only") {
            loopbackOnly = true;
        } else {
            std::fprintf(stderr, "pvai: %s\n", answer.value("text", answer.dump()).c_str());
        }
        return true;
    };
    const bool terminal = ::isatty(STDIN_FILENO) && ::isatty(STDOUT_FILENO);
    // Where direct access is to be turned on: the address, or empty (cancel).
    auto askScope = [](const char *question) -> std::string {
        std::printf("%s", question);
        std::fflush(stdout);
        char line[64];
        if (!std::fgets(line, sizeof line, stdin))
            return {};
        std::string choice = line;
        while (!choice.empty() && std::isspace(static_cast<unsigned char>(choice.back())))
            choice.pop_back();
        return choice.empty() || choice == "1" ? "127.0.0.1" : choice == "2" ? "0.0.0.0" : "";
    };
    // Nothing chosen yet (the default, this computer only): a link for this
    // computer is rarely what a plain `pvai pair` is after, so ask, once.
    if (terminal && !linkOnly && !toGiven && !request.contains("host")) {
        std::string spec; // of the default listen; an older daemon says nothing about one
        adminRequest({{"type", "listen"}}, false, [&](const json &answer) {
            if (answer.value("default", false) && answer.value("ok", false))
                spec = answer.value("spec", "");
            return true;
        });
        if (!spec.empty()) {
            const std::string address = askScope("Direct access is on for this computer only. Pair: "
                                                 "[1] an app on this computer or through an ssh tunnel (127.0.0.1)  "
                                                 "[2] another device in the network (0.0.0.0)  [Enter = 1, n = cancel] ");
            if (address.empty()) {
                std::printf("nothing changed\n");
                return 1;
            }
            // The port stays the default's (7471 unless the app port was moved).
            const std::string port = spec.substr(spec.rfind(':'));
            const std::string chosen = port == ":" + std::to_string(kDirectPort) ? address : address + port;
            if (const int stored = runListen({chosen}, false, true); stored != 0)
                return stored;
            std::printf("stored: pvai listen %s\n", chosen.c_str());
        }
    }
    int status = adminDialogue(request, false, dialogue);
    // --to is for another device: this computer only is no choice there.
    if (!to.empty() && (off || loopbackOnly)) {
        const char *what = off ? kNotListening : kLoopbackOnly;
        if (!terminal) {
            std::fprintf(stderr, "pvai: %s\n", what);
            return 1;
        }
        std::printf("Direct access is %s. Turn it on for other devices in the network (0.0.0.0)? [y/N] ",
                    off ? "off" : "on for this computer only");
        std::fflush(stdout);
        char line[64];
        if (!std::fgets(line, sizeof line, stdin) || (line[0] != 'y' && line[0] != 'Y')) {
            std::printf("nothing changed\n");
            return 1;
        }
        if (const int stored = runListen({"0.0.0.0"}, false, true); stored != 0)
            return stored;
        std::printf("stored: pvai listen 0.0.0.0\n");
        off = loopbackOnly = false;
        status = adminDialogue(request, false, dialogue);
        if (off || loopbackOnly) {
            std::fprintf(stderr, "pvai: %s\n", off ? kNotListening : kLoopbackOnly);
            return 1;
        }
    }
    if (off) {
        if (!terminal) {
            std::fprintf(stderr, "pvai: %s\n", kNotListening);
            return 1;
        }
        const std::string address = askScope("Direct access is off. Turn it on for: [1] this computer only (127.0.0.1)  "
                                             "[2] also other devices in the network (0.0.0.0)  [Enter = 1, n = cancel] ");
        if (address.empty()) {
            std::printf("nothing changed\n");
            return 1;
        }
        if (const int stored = runListen({address}, false, true); stored != 0)
            return stored;
        std::printf("stored: pvai listen %s\n", address.c_str());
        off = false;
        status = adminDialogue(request, false, dialogue);
        if (off) {
            std::fprintf(stderr, "pvai: %s\n", kNotListening);
            return 1;
        }
    }
    if (status < 0) {
        std::fprintf(stderr, "pvai: %s\n", kNoDaemonHint);
        return 1;
    }
    return status == 0 ? result : 1;
}

std::string when(long long time);

// "expires in 6 days", "expired", "never expires".
// "claude session ID (LABEL)" of a share or an invitation in a list.
static std::string shareSubject(const json &share)
{
    const json label = member(share, "label");
    return share.value("assistant", "") + " session " + share.value("session", "") + " ("
           + (label.is_string() ? label.get<std::string>() : std::string("not running")) + ")";
}

static std::string expiryText(const json &expires)
{
    if (!expires.is_number())
        return "no expiry";
    const long long left = expires.get<long long>() - static_cast<long long>(std::time(nullptr));
    if (left <= 0)
        return "expired";
    if (left < 3600)
        return "expires in " + std::to_string((left + 59) / 60) + " min";
    if (left < 2 * 86400)
        return "expires in " + std::to_string((left + 3599) / 3600) + " h";
    return "expires in " + std::to_string((left + 86399) / 86400) + " days";
}

// pvai share SESSION [...]: an invitation for one guest, `share list|revoke|confirm|move`.
int runShare(const std::vector<std::string> &args)
{
    auto usage = [] {
        std::fputs(kUsage, stderr);
        return 2;
    };
    if (args.empty())
        return usage();
    json request;
    bool linkOnly = false, jsonOut = false;
    const std::string &verb = args[0];
    // With --json every failure is one JSON line on stdout too (a program reads it), and the exit status is 1.
    auto fail = [&](const std::string &error, const std::string &text, int status = 1) {
        if (jsonOut)
            std::printf("%s\n", json({{"error", error}, {"text", text}}).dump().c_str());
        else
            std::fprintf(stderr, "pvai: %s\n", text.c_str());
        return jsonOut ? 1 : status;
    };
    if (verb == "list" && args.size() == 1) {
        request = {{"type", "shares"}, {"ref", "cli"}};
    } else if (verb == "revoke" && args.size() == 2) {
        request = {{"type", "share-revoke"}, {"ref", "cli"}, {"name", args[1]}};
    } else if (verb == "confirm" && args.size() == 2) {
        request = {{"type", "share-confirm"}, {"ref", "cli"}, {"name", args[1]}};
    } else if (verb == "move" && args.size() == 3) {
        request = {{"type", "share-move"}, {"ref", "cli"}, {"name", args[1]}, {"session", args[2]}};
    } else {
        request = {{"type", "share"}, {"ref", "cli"}};
        std::string session, assistant;
        for (std::size_t i = 0; i < args.size(); ++i) // (--json first: it decides how the rest fails)
            jsonOut = jsonOut || args[i] == "--json";
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (args[i] == "--link") {
                linkOnly = true;
            } else if (args[i] == "--json") {
                // (read above)
            } else if (args[i] == "--dialogs") {
                request["dialogs"] = true;
            } else if (args[i] == "--new" && i + 1 < args.size()) {
                assistant = args[++i];
            } else if (args[i] == "--name" && i + 1 < args.size()) {
                request["name"] = args[++i];
            } else if (args[i] == "--host" && i + 1 < args.size()) {
                request["host"] = args[++i];
            } else if (args[i] == "--port" && i + 1 < args.size()) {
                const int port = parsePortArg(args[++i]);
                if (port < 0)
                    return fail("bad-port", "--port takes a port number from 1 to 65535", 2);
                request["port"] = port;
            } else if (args[i] == "--ttl" && i + 1 < args.size()) {
                const std::string ttl = args[++i];
                if (ttl != "none" && !parseDuration(ttl))
                    return fail("bad-ttl", "--ttl takes a duration such as 90m, 12h, 7d, 2w, or none", 2);
                request["ttl"] = ttl;
            } else if (args[i].rfind("--", 0) != 0 && session.empty()) {
                session = args[i];
            } else {
                return jsonOut ? fail("bad-usage", "see pvai share in the usage text", 2) : usage();
            }
        }
        if (session.empty() == assistant.empty()) // exactly one: a session, or --new
            return jsonOut ? fail("bad-usage", "give a session, or --new ASSISTANT", 2) : usage();
        if (!assistant.empty())
            request["new"] = assistant;
        else
            request["session"] = session;
        // Where the link points when the flags do not say: the demo host's public address (also the daemon's own default).
        if (!request.contains("host"))
            if (const char *env = std::getenv("PVAI_PUBLIC_HOST"); env && *env)
                request["host"] = env;
        if (!request.contains("port"))
            if (const char *env = std::getenv("PVAI_PUBLIC_PORT"); env && *env) {
                const int port = parsePortArg(env);
                if (port < 0)
                    return fail("bad-port", "PVAI_PUBLIC_PORT is no port number from 1 to 65535", 2);
                request["port"] = port;
            }
    }
    int result = 1;
    const int status = adminRequest(request, false, [&](const json &answer) {
        const std::string type = answer.value("type", "");
        if (type == "shared" && jsonOut) {
            std::printf("%s\n", json({{"id", answer.value("id", "")}, {"session", answer.value("session", "")}, {"link", answer.value("link", "")},
                                      {"code", answer.value("code", "")}, {"host", answer.value("host", "")}, {"port", answer.value("port", 0)},
                                      {"fp", answer.value("fp", "")}, {"fp2", answer.value("fp2", "")}, {"expires", member(answer, "expires")}})
                                    .dump().c_str());
            result = 0;
        } else if (type == "shared") {
            const std::string link = answer.value("link", "");
            if (linkOnly) {
                std::printf("%s\n", link.c_str());
            } else {
                std::printf("Invitation %s for %s session %s (%s), %s%s.\n\n", answer.value("id", "").c_str(),
                            answer.value("assistant", "").c_str(), answer.value("session", "").c_str(), answer.value("label", "").c_str(),
                            expiryText(member(answer, "expires")).c_str(), answer.value("dialogs", false) ? ", dialogs on" : "");
                std::printf("Open this on the guest's device, or scan the code:\n\n%s\n\n", link.c_str());
                printQr(link);
                std::printf("\nWarning: %s\n", answer.value("warning", "").c_str());
            }
            // The warning goes to stderr as well when only the link is printed, so a script cannot miss it.
            if (linkOnly)
                std::fprintf(stderr, "pvai: warning: %s\n", answer.value("warning", "").c_str());
            result = 0;
        } else if (type == "shares") {
            if (member(answer, "shares").empty() && member(answer, "invites").empty())
                std::printf("no shares\n");
            for (const auto &g : member(answer, "shares"))
                std::printf("%-24s  %s  %s  %s%s  last seen %s\n  %s\n", g.value("name", "").c_str(), shareSubject(g).c_str(),
                            g.value("state", "").c_str(), expiryText(member(g, "expires")).c_str(),
                            g.value("dialogs", false) ? ", dialogs on" : "", when(g.value("lastSeen", 0LL)).c_str(),
                            g.value("fingerprint", "").c_str());
            for (const auto &i : member(answer, "invites"))
                std::printf("invitation %-8s  %s  %s%s  not used yet\n", i.value("id", "").c_str(), shareSubject(i).c_str(),
                            expiryText(member(i, "expires")).c_str(), i.value("dialogs", false) ? ", dialogs on" : "");
            result = 0;
        } else if (type == "share-revoked") {
            for (const auto &name : answer.value("shares", json::array()))
                std::printf("revoked: %s\n", name.get<std::string>().c_str());
            for (const auto &id : answer.value("invites", json::array()))
                std::printf("invitation cancelled: %s\n", id.get<std::string>().c_str());
            result = 0;
        } else if (type == "share-confirmed") {
            std::printf("confirmed: %s now follows conversation %s of session %s\n", answer.value("name", "").c_str(),
                        answer.value("conversation", "").c_str(), answer.value("session", "").c_str());
            result = 0;
        } else if (type == "share-moved") {
            std::printf("moved: %s from session %s to %s\n", answer.value("name", "").c_str(), answer.value("from", "").c_str(),
                        answer.value("session", "").c_str());
            result = 0;
        } else if (type == "rejected") {
            const std::string reason = answer.value("reason", "");
            const std::string text = answer.value("text", "");
            if (jsonOut)
                std::printf("%s\n", json({{"error", reason}, {"text", text.empty() ? reason : text}}).dump().c_str());
            else
                std::fprintf(stderr, "pvai: %s\n", (text.empty() ? reason : text + " (" + reason + ")").c_str());
        } else {
            return false; // anything else is not an answer
        }
        return true;
    });
    if (status < 0) {
        // No daemon: the list can be read from the device list, nothing else makes sense.
        if (verb == "list") {
            bool any = false;
            for (const auto &d : Devices(devicesPath()).load())
                if (d.guest) {
                    any = true;
                    std::printf("%-24s  %s session %s  %s  %s  last seen %s\n", d.name.c_str(), d.guest->assistant.c_str(),
                                d.guest->session.c_str(), d.guest->state.c_str(),
                                expiryText(d.guest->expires > 0 ? json(d.guest->expires) : json()).c_str(), when(d.lastSeen).c_str());
                }
            if (!any)
                std::printf("no shares\n");
            return 0;
        }
        return fail("no-daemon", kNoDaemonHint);
    }
    return status == 0 ? result : 1;
}

std::string when(long long time)
{
    if (time <= 0)
        return "never";
    const std::time_t t = static_cast<std::time_t>(time);
    std::tm tm{};
    ::localtime_r(&t, &tm);
    char text[32];
    std::strftime(text, sizeof text, "%Y-%m-%d %H:%M", &tm);
    return text;
}

int runDevices()
{
    const auto devices = Devices(devicesPath()).load();
    if (devices.empty()) {
        std::printf("no paired devices\n");
        return 0;
    }
    for (const auto &d : devices)
        std::printf("%-24s  added %s  last seen %s%s%s\n  %s\n", d.name.c_str(), when(d.added).c_str(), when(d.lastSeen).c_str(),
                    d.guest ? ("  guest of session " + d.guest->session + " (" + d.guest->state + ")").c_str() : "",
                    d.tls12 ? "  TLS 1.2" : "", d.fingerprint.c_str());
    return 0;
}

int runRevoke(const std::string &which)
{
    std::vector<std::string> names;
    bool failed = false;
    const int status = adminRequest({{"type", "revoke"}, {"device", which}}, false, [&](const json &answer) {
        if (answer.value("type", "") == "error") {
            failed = true;
            return true;
        }
        for (const auto &name : answer.value("devices", json::array()))
            names.push_back(name.get<std::string>());
        return true;
    });
    if (status < 0) { // no daemon, so no connections either
        bool saved = true;
        for (const auto &device : Devices(devicesPath()).remove(which, &saved))
            names.push_back(device.name);
        failed = !saved;
    }
    if (failed) {
        std::fprintf(stderr, "pvai: could not write %s, nothing revoked\n", devicesPath().c_str());
        return 1;
    }
    if (names.empty()) {
        std::fprintf(stderr, "pvai: no device %s\n", which.c_str());
        return 1;
    }
    for (const auto &name : names)
        std::printf("revoked: %s\n", name.c_str());
    return 0;
}

// The Codex TUI, on Codex's shared app server whatever their versions, so
// the daemon sees its thread. No wrapper: the app server is the interface.
// Claude Code may read the files the app uploads (`--add-dir`, the whole
// inbox so that no prompt asks). The option goes last, before a `--` if there
// is one: it takes every argument after it as another directory, a prompt
// among them. Not for one of Claude Code's own subcommands.
void addInboxDir(std::vector<std::string> &command)
{
    static const std::set<std::string> subcommands = {"agents", "auth", "doctor", "install", "mcp", "plugin", "plugins",
                                                      "setup-token", "update", "upgrade", "config", "migrate-installer"};
    if (command.size() > 1 && subcommands.count(command[1]))
        return;
    std::error_code ec;
    std::filesystem::create_directories(inboxRoot(), ec);
    ::chmod(inboxRoot().c_str(), 0700);
    const auto separator = std::find(command.begin() + 1, command.end(), "--");
    command.insert(separator, {"--add-dir", inboxRoot()});
}

// Reads lines from `fd` into `buffer` (what follows the last line stays in it)
// until `handler` takes one (returns true). False: no line came within 70 s,
// or the daemon closed the connection.
bool awaitMessage(int fd, std::string &buffer, const std::function<bool(const json &)> &handler)
{
    char chunk[65536];
    for (;;) {
        for (auto end = buffer.find('\n'); end != std::string::npos; end = buffer.find('\n')) {
            const std::string line = buffer.substr(0, end);
            const json message = nestedDeeper(line, kMaxDepth) ? json() : json::parse(line, nullptr, false);
            buffer.erase(0, end + 1);
            if (handler(message))
                return true;
        }
        pollfd p{fd, POLLIN, 0};
        ssize_t n = 0;
        if (::poll(&p, 1, 70000) <= 0 || (n = sys::read(fd, chunk, sizeof chunk)) <= 0)
            return false;
        buffer.append(chunk, static_cast<std::size_t>(n));
    }
}

// pvai upload: the app's upload connection (PROTOCOL.md, "Files") on the
// daemon's Unix socket; prints the answer line, 0 for `uploaded`.
int runUpload(const std::string &session, const std::string &file)
{
    struct stat st;
    if (::stat(file.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        std::fprintf(stderr, "pvai: %s is no file\n", file.c_str());
        return 1;
    }
    const std::string sum = fileSha256(file);
    const int in = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
    if (sum.empty() || in < 0) {
        if (in >= 0)
            sys::close(in);
        return std::fprintf(stderr, "pvai: cannot read %s\n", file.c_str()), 1;
    }
    const int fd = openDaemon(false);
    if (fd < 0) {
        sys::close(in);
        return noDaemon();
    }
    const std::string name = std::filesystem::path(file).filename().string();
    const json hello = {{"type", "hello"}, {"client", "pvai-upload"}, {"version", kVersion}, {"protocol", kProtocol}};
    const json line = {{"type", "upload"}, {"ref", "cli"}, {"session", session}, {"name", name},
                       {"size", static_cast<unsigned long long>(st.st_size)}, {"sha256", sum}};
    bool sent = writeAll(fd, Conn::line(hello)) && writeAll(fd, Conn::line(line));
    char chunk[65536];
    for (ssize_t n; sent && (n = sys::read(in, chunk, sizeof chunk)) > 0;)
        sent = writeAll(fd, chunk, static_cast<std::size_t>(n));
    sys::close(in);
    // The answer: the first `uploaded` or `rejected` (the welcome comes first).
    std::string buffer;
    int status = 1;
    const bool answered = awaitMessage(fd, buffer, [&](const json &message) {
        const std::string type = message.is_object() ? message.value("type", "") : "";
        if (type != "uploaded" && type != "rejected")
            return false;
        std::cout << message.dump() << std::endl;
        status = type == "uploaded" ? 0 : 1;
        return true;
    });
    sys::close(fd);
    if (!answered)
        std::fprintf(stderr, "pvai: no answer from the daemon%s\n", sent ? "" : " (it closed the connection)");
    return status;
}

// pvai download: the app's download connection (PROTOCOL.md, "Files") on the
// daemon's Unix socket; the file goes to OUTPATH, the header line is printed,
// 0 when the size and the SHA-256 match.
int runDownload(const std::string &proposal, const std::string &file, const std::string &outPath)
{
    const int fd = openDaemon(false);
    if (fd < 0)
        return noDaemon();
    const json hello = {{"type", "hello"}, {"client", "pvai-download"}, {"version", kVersion}, {"protocol", kProtocol}};
    const json line = {{"type", "download"}, {"ref", "cli"}, {"proposal", proposal}, {"file", file}};
    if (!writeAll(fd, Conn::line(hello)) || !writeAll(fd, Conn::line(line))) {
        sys::close(fd);
        return std::fprintf(stderr, "pvai: the daemon closed the connection\n"), 1;
    }
    std::string buffer;
    char chunk[65536];
    json header;
    bool rejected = false;
    // The header: the first `download` or `rejected` (the welcome comes first).
    const bool answered = awaitMessage(fd, buffer, [&](const json &message) {
        const std::string type = message.is_object() ? message.value("type", "") : "";
        if (type == "rejected") {
            std::cout << message.dump() << std::endl;
            rejected = true;
            return true;
        }
        if (type != "download")
            return false;
        header = message;
        return true;
    });
    if (!answered || rejected) {
        sys::close(fd);
        if (!answered)
            std::fprintf(stderr, "pvai: no answer from the daemon\n");
        return 1;
    }
    const unsigned long long size = header.value("size", 0ull);
    const int out = ::open(outPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (out < 0) {
        sys::close(fd);
        return std::fprintf(stderr, "pvai: cannot write %s\n", outPath.c_str()), 1;
    }
    unsigned long long got = 0;
    bool ok = true;
    auto take = [&](const char *data, std::size_t n) {
        const unsigned long long use = std::min<unsigned long long>(n, size - got);
        ok = ok && writeAll(out, data, static_cast<std::size_t>(use));
        got += use;
    };
    if (!buffer.empty())
        take(buffer.data(), buffer.size());
    while (ok && got < size) {
        pollfd p{fd, POLLIN, 0};
        ssize_t n = 0;
        if (::poll(&p, 1, 70000) <= 0 || (n = sys::read(fd, chunk, sizeof chunk)) <= 0)
            break;
        take(chunk, static_cast<std::size_t>(n));
    }
    sys::close(out);
    sys::close(fd);
    std::cout << header.dump() << std::endl;
    if (!ok || got != size)
        return std::fprintf(stderr, "pvai: the file is short (%llu of %llu bytes)\n", got, size), 1;
    if (fileSha256(outPath) != header.value("sha256", "")) {
        std::fprintf(stderr, "pvai: the checksum does not match\n");
        return 1;
    }
    return 0;
}

// ---- Continuing a restored session (PROTOCOL.md, "Restoring sessions after a reboot") ----

struct Continued {
    std::string conversation;
    std::string label;
};

// `pvai run` and `pvai codex` in a terminal, in a folder where the daemon holds a
// session to continue: a restorable one (the host rebooted) or one a restore
// started detached that still runs. One is continued with its label; several
// are asked about; none, `--new`, a script without a terminal: nothing here and
// the session starts new. A detached one is ended first; the daemon answers
// when it is gone.
std::optional<Continued> continueRestored(const std::string &assistant, const std::string &cwd, bool &failed)
{
    failed = false;
    if (cwd.empty() || !::isatty(STDIN_FILENO) || !::isatty(STDOUT_FILENO))
        return std::nullopt;
    json found;
    talkToDaemon(true, false, {{"type", "restore-here"}, {"assistant", assistant}, {"cwd", cwd}}, 3000,
                 [&](Conn &, const json &message) {
                     if (message.is_object() && message.value("type", "") == "restore-here") {
                         found = message;
                         return true;
                     }
                     return false;
                 },
                 true);
    const json candidates = found.is_object() && found.contains("candidates") && found["candidates"].is_array() ? found["candidates"] : json::array();
    if (candidates.empty())
        return std::nullopt;
    auto describe = [](const json &c) {
        const std::string label = c.value("label", "");
        return (label.empty() ? std::string("(no label)") : label) + (c.value("kind", "") == "running" ? " (running detached)" : " (restored after the reboot)");
    };
    std::size_t chosen = 0;
    if (candidates.size() == 1) {
        std::fprintf(stderr, "pvai: continuing the session \"%s\"; `--new` starts a new one\n", describe(candidates[0]).c_str());
    } else {
        std::fprintf(stderr, "pvai: several sessions in this folder can be continued:\n");
        for (std::size_t i = 0; i < candidates.size(); ++i)
            std::fprintf(stderr, "  %zu) %s\n", i + 1, describe(candidates[i]).c_str());
        std::fprintf(stderr, "  n) a new session\nWhich one? [1-%zu/n] (n) ", candidates.size());
        std::string line;
        if (!std::getline(std::cin, line))
            return std::nullopt;
        line = trim(line);
        const long pick = line.empty() ? 0 : std::atol(line.c_str());
        if (pick < 1 || static_cast<std::size_t>(pick) > candidates.size())
            return std::nullopt;
        chosen = static_cast<std::size_t>(pick - 1);
    }
    const json &pick = candidates[chosen];
    json answer;
    talkToDaemon(true, false,
                 {{"type", "restore-take"}, {"assistant", assistant}, {"cwd", cwd}, {"kind", pick.value("kind", "")}, {"id", pick.value("id", "")}},
                 12000,
                 [&](Conn &, const json &message) {
                     if (message.is_object() && message.value("type", "") == "restore-take") {
                         answer = message;
                         return true;
                     }
                     return false;
                 },
                 true);
    if (!answer.is_object() || !answer.value("ok", false)) {
        const std::string reason = answer.is_object() ? answer.value("reason", "") : "no answer";
        if (reason == "unknown") // gone meanwhile: nothing to continue
            return std::nullopt;
        std::fprintf(stderr, "pvai: cannot continue that session (%s); `--new` starts a new one\n", reason.c_str());
        failed = true;
        return std::nullopt;
    }
    return Continued{answer.value("conversation", ""), answer.value("label", "")};
}

int runCodex(std::vector<std::string> args)
{
    const bool freshStart = !args.empty() && args[0] == "--new"; // no continuing of a restored session
    if (freshStart)
        args.erase(args.begin());
    const std::string codex = codexBinary();
    if (codex.empty()) {
        std::fprintf(stderr, "pvai: codex is not installed\n");
        return 1;
    }
    if (std::error_code ec; !std::filesystem::exists(codexSocket(), ec)) {
        ChildOptions start;
        start.argv = {"codex", "app-server", "daemon", "start"};
        start.exe = codex;
        start.dropEnv = false;
        start.out = Stdio::null();
        if (const pid_t pid = spawnChild(start); pid > 0)
            sys::waitpid(pid, nullptr, 0);
    }
    if (const int fd = openDaemon(true); fd >= 0)
        sys::close(fd);

    // Subcommands that are no TUI get nothing added; resume, fork and agents
    // take the options after their name.
    static const std::set<std::string> other = {
        "exec", "e", "review", "login", "logout", "mcp", "plugin", "app-server", "remote-control", "completion",
        "update", "doctor", "sandbox", "debug", "apply", "a", "queue", "archive", "delete", "migrate-rollouts",
        "unarchive", "cloud", "exec-server", "features", "help"};
    const bool tui = args.empty() || !other.count(args[0]);
    // A restored thread in this folder is continued (`pvai codex --new` does not).
    if (tui && !freshStart && (args.empty() || args[0].rfind("-", 0) == 0)) {
        std::string where;
        for (std::size_t i = 0; i + 1 < args.size(); ++i)
            if (args[i] == "-C" || args[i] == "--cd")
                where = args[i + 1];
        char buffer[PATH_MAX], resolvedWhere[PATH_MAX];
        if (where.empty() && ::getcwd(buffer, sizeof buffer))
            where = buffer;
        if (::realpath(where.c_str(), resolvedWhere))
            where = resolvedWhere;
        bool failed = false;
        if (const auto taken = continueRestored("codex", where, failed); taken && !taken->conversation.empty())
            args.insert(args.begin(), {"resume", taken->conversation});
        else if (failed)
            return 1;
    }
    std::vector<std::string> argv(1, "codex");
    std::size_t at = 0;
    if (tui && !args.empty() && (args[0] == "resume" || args[0] == "fork" || args[0] == "agents"))
        argv.push_back(args[at++]);
    if (tui) {
        bool remote = false, cd = false;
        for (const auto &arg : args) {
            remote = remote || arg == "--remote" || arg.rfind("--remote=", 0) == 0;
            cd = cd || arg == "-C" || arg == "--cd" || arg.rfind("--cd=", 0) == 0;
        }
        if (!remote)
            argv.insert(argv.end(), {"--remote", "unix://"});
        if (!cd) {
            char cwd[PATH_MAX];
            if (::getcwd(cwd, sizeof cwd))
                argv.insert(argv.end(), {"-C", cwd});
        }
    }
    argv.insert(argv.end(), args.begin() + static_cast<long>(at), args.end());
    dropClaudeEnvironment();
    if (!tui) {
        execChild(codex, argv, false);
        std::perror("pvai: codex");
        return 127;
    }

    // A TUI: it runs as our child while we stay registered with the daemon,
    // so that its threads leave the session list when it ends.
    std::string cwd;
    for (std::size_t i = 0; i + 1 < argv.size(); ++i)
        if (argv[i] == "-C" || argv[i] == "--cd")
            cwd = argv[i + 1];
    for (const auto &arg : argv)
        if (arg.rfind("--cd=", 0) == 0)
            cwd = arg.substr(5);
    char resolved[PATH_MAX];
    if (::realpath(cwd.c_str(), resolved))
        cwd = resolved;
    std::string resume; // codex resume <id or name>
    if (!args.empty() && args[0] == "resume")
        for (std::size_t i = 1; i < args.size() && resume.empty(); ++i) {
            if (args[i].rfind("-", 0) != 0)
                resume = args[i];
            else if ((args[i] == "-C" || args[i] == "--cd" || args[i] == "-m" || args[i] == "--model" || args[i] == "-c"
                      || args[i] == "--config" || args[i] == "-p" || args[i] == "--profile")
                     && i + 1 < args.size())
                ++i;
        }
    ChildOptions tuiChild;
    tuiChild.argv = argv;
    tuiChild.exe = codex;
    tuiChild.dropEnv = false; // dropped above
    tuiChild.execFailure = "pvai: codex";
    const pid_t child = spawnChild(tuiChild);
    if (child < 0) {
        std::perror("pvai: fork");
        return 1;
    }
    // The terminal's keys and signals are the TUI's.
#ifdef _WIN32
    // Ctrl+C reaches the child through the shared console; we stay.
    SetConsoleCtrlHandler(nullptr, TRUE);
#else
    ::signal(SIGINT, SIG_IGN);
    ::signal(SIGQUIT, SIG_IGN);
    ::signal(SIGTSTP, SIG_IGN);
    static pid_t s_child;
    s_child = child;
    for (int sig : {SIGTERM, SIGHUP})
        ::signal(sig, [](int signal) { sys::kill(s_child, signal); });
#endif
    // The connection is the registration: it ends when we do.
    const int daemon = openDaemon(true);
    if (daemon >= 0) {
        setCloseOnExec(daemon);
        sendLine(daemon, {{"type", "attach"}, {"assistant", "codex"}, {"cwd", cwd}, {"resume", resume},
                          {"pid", static_cast<int>(child)}, {"terminal", restore::detectTerminal()}});
    }
    int status = 0;
    while (sys::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    if (daemon >= 0)
        sys::close(daemon);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

} // namespace

// One line (two when a target is not ours to manage) before the assistant takes
// over the owner's terminal. Read-only: the daemon does the installing.
static void announceSkill()
{
    if (!::isatty(STDERR_FILENO))
        return;
    const std::string home = pvai::homeDir();
    std::fprintf(stderr, "%s\n", pvai::kSkillSummary);
    for (const pvai::SkillResult &r : pvai::checkSkills(home)) {
        if (r.status != "user file" && r.status != "symlink" && r.status != "error")
            continue;
        std::string shown = r.path;
        if (!home.empty() && shown.rfind(home, 0) == 0)
            shown = "~" + shown.substr(home.size());
        std::fprintf(stderr, "pvai skill: %s left alone (%s)\n", shown.c_str(),
                     r.status == "error" ? ("error: " + r.detail).c_str() : r.status.c_str());
    }
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    sys::init(); // Winsock, UTF-8 console (Windows has no SIGPIPE)
#else
    ::signal(SIGPIPE, SIG_IGN);
#endif
#if defined(_WIN32) || defined(__APPLE__)
    // The OpenSSL in the packages looks for openssl.cnf in the folder it was
    // built in, which another user of this computer may be able to create, and
    // that file can name code to load. Linux keeps the distribution's file.
    OPENSSL_init_crypto(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr);
#endif
    const std::vector<std::string> args(argv + 1, argv + argc);
    const std::string verb = args.empty() ? "" : args[0];
    try {
        // The commands a person reads (not the wrapper, the hooks, the status
        // line, `daemon`, or what programs parse: token, endpoint, upload, --json).
        static const std::set<std::string> read = {"sessions", "watch", "answer", "forget", "clear-input", "stop", "interrupt", "effort",
                                                   "send", "propose", "peers", "start", "install", "login", "pair", "devices", "share",
                                                   "revoke", "listen", "announce"};
        if (read.count(verb) && !(verb == "share" && std::find(args.begin(), args.end(), "--json") != args.end()))
            warnStaleDaemon();
        if (verb == "run") {
            WrapperOptions options;
            bool freshStart = false; // `--new`: no continuing of a restored session
            for (std::size_t i = 1; i < args.size(); ++i) {
                if (args[i] == "--name" && i + 1 < args.size()) {
                    options.label = args[++i];
                } else if (args[i] == "--id" && i + 1 < args.size()) {
                    options.id = args[++i];
                } else if (args[i] == "--name" || args[i] == "--id") {
                    return missingValue("run", args[i]);
                } else if (args[i] == "--detached") {
                    options.detached = true;
                } else if (args[i] == "--new") {
                    freshStart = true;
                } else if (args[i] == "--") {
                    options.command.assign(args.begin() + static_cast<long>(i) + 1, args.end());
                    break;
                } else {
                    options.command.assign(args.begin() + static_cast<long>(i), args.end());
                    break;
                }
            }
            if (options.command.empty())
                options.command = {"claude"};
            // A restored session in this folder is continued, with its label (`--new` starts a new one).
            if (!options.detached && !freshStart && programName(options.command[0]) == "claude") {
                static const std::set<std::string> own = {"--resume", "-r", "--continue", "-c", "--session-id", "--fork-session", "--from-pr", "-p", "--print"};
                const bool explicitConversation = std::any_of(options.command.begin() + 1, options.command.end(), [&](const std::string &a) {
                    return own.count(a) > 0 || a.rfind("--resume=", 0) == 0 || a.rfind("--session-id=", 0) == 0;
                });
                char buffer[PATH_MAX];
                if (!explicitConversation && ::getcwd(buffer, sizeof buffer)) {
                    bool failed = false;
                    if (const auto taken = continueRestored("claude", buffer, failed); taken && !taken->conversation.empty()) {
                        options.command.insert(options.command.begin() + 1, {"--resume", taken->conversation});
                        if (options.label.empty())
                            options.label = taken->label;
                    } else if (failed) {
                        return 1;
                    }
                }
            }
            // An installed service that names a moved binary (a Homebrew
            // upgrade) is pointed at the stable path again.
            if (!options.detached)
                refreshServiceBinary();
            const std::string program = programName(options.command[0]);
            // A bare "claude" is looked up the way the daemon looks it up, so
            // a program the app installed under ~/.local/bin runs from a
            // shell or a daemon whose PATH does not hold that directory.
            if (program == "claude" && options.command[0] == "claude")
                if (const std::string found = claudeBinary(); !found.empty())
                    options.command[0] = found;
            if (!options.detached && (program == "claude" || program == "codex" || program == "kimi"))
                announceSkill();
            if (program == "codex" && !options.detached)
                return runCodex({options.command.begin() + 1, options.command.end()});
            // Claude Code reports through the hooks and the status line; a
            // missing or stale entry (another pvai binary) is fixed here.
            if (program == "claude") {
                installHooks(true);
                markOnboardingDone();
                addInboxDir(options.command);
            }
            return runWrapper(options);
        }
        if (verb == "listen" && args.size() <= 3)
            return runListen({args.begin() + 1, args.end()}, false);
        if (verb == "announce" && args.size() <= 2)
            return runListen({args.begin() + 1, args.end()}, true);
        if (verb == "pair")
            return runPair({args.begin() + 1, args.end()});
        if (verb == "devices")
            return runDevices();
        if (verb == "share")
            return runShare({args.begin() + 1, args.end()});
        if (verb == "revoke" && args.size() == 2)
            return runRevoke(args[1]);
        if (verb == "codex")
            return runCodex({args.begin() + 1, args.end()});
        if (verb == "start") {
            json message = {{"type", "start"}, {"ref", "cli"}, {"args", json::array()}};
            std::string dir;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if (args[i] == "--name" && i + 1 < args.size()) {
                    message["label"] = args[++i];
                } else if (args[i] == "--name") {
                    return missingValue("start", args[i]);
                } else if (args[i] == "--") {
                    for (++i; i < args.size(); ++i)
                        message["args"].push_back(args[i]);
                } else {
                    dir = args[i];
                }
            }
            char resolved[PATH_MAX];
            message["cwd"] = ::realpath(dir.empty() ? "." : dir.c_str(), resolved) ? resolved : dir;
            return localClient(message, false, true);
        }
        if (verb == "attach") {
            if (args.size() == 2)
                return runAttach(args[1]);
            std::fputs("pvai attach SESSION (see pvai sessions)\n", stderr);
            return 2;
        }
        if (verb == "sessions")
            return localClient(nullptr, false);
        if (verb == "log" && (args.size() == 1 || (args.size() == 2 && args[1] == "-f")))
            return runLog(args.size() == 2);
        if (verb == "report" && args.size() == 1)
            return runReport();
        if (verb == "answer" && args.size() == 3)
            return localClient({{"type", "answer"}, {"ref", "cli"}, {"session", args[1]}, {"choice", args[2]}}, false);
        if (verb == "forget" && args.size() == 3)
            return localClient({{"type", "forget"}, {"ref", "cli"}, {"assistant", "claude"}, {"cwd", args[1]}, {"id", args[2]}}, false);
        if (verb == "clear-input" && args.size() == 2)
            return localClient({{"type", "clearInput"}, {"ref", "cli"}, {"session", args[1]}}, false);
        if (verb == "test-undelivered" && args.size() >= 2) { // hidden: see PROTOCOL.md, "Testing"
            std::string reason = "paste-not-shown";
            bool inBox = false;
            for (std::size_t i = 2; i < args.size(); ++i) {
                if (args[i] == "--in-box")
                    inBox = true;
                else if (args[i] == "--reason" && i + 1 < args.size())
                    reason = args[++i];
                else {
                    std::fputs("pvai test-undelivered SESSION [--reason CODE] [--in-box]\n", stderr);
                    return 2;
                }
            }
            return localClient({{"type", "testUndelivered"}, {"ref", "cli"}, {"session", args[1]}, {"reason", reason}, {"inBox", inBox}}, false);
        }
        if (verb == "stop" && args.size() == 2)
            return localClient({{"type", "stop"}, {"ref", "cli"}, {"session", args[1]}}, false);
        if (verb == "interrupt" && args.size() == 2)
            return localClient({{"type", "interrupt"}, {"ref", "cli"}, {"session", args[1]}}, false);
        if (verb == "upload" && args.size() == 3)
            return runUpload(args[1], args[2]);
        if (verb == "download" && args.size() == 4)
            return runDownload(args[1], args[2], args[3]);
        if (verb == "effort" && args.size() == 3)
            return localClient({{"type", "effort"}, {"ref", "cli"}, {"session", args[1]}, {"effort", args[2]}}, false, false, 35000);
        if (verb == "daemon" && args.size() >= 2 && (args[1] == "stop" || args[1] == "restart")) {
            if (args.size() == 2 || (args.size() == 3 && args[2] == "--force"))
                return runDaemonControl(args[1] == "restart", args.size() == 3);
            std::fputs("usage: pvai daemon stop|restart [--force]\n", stderr);
            return 2;
        }
        if (verb == "daemon") {
            // Started by the Windows logon task, which also runs every minute
            // to bring a crashed daemon back: a deliberate stop stands.
            const bool fromTask = args.size() == 2 && args[1] == "--task";
            if (fromTask && daemonStoppedOnPurpose())
                return 0;
            if (fromTask)
                noteStartedByTask();
#ifdef _WIN32
            // Started without a console (pvaiw.exe from the logon task): no
            // stdout or stderr, so the daemon writes its log itself.
            if (!GetStdHandle(STD_ERROR_HANDLE)) {
                const std::string log = runtimeDir() + "/daemon.log";
                rotateLog(log);
                logToFile(log, true);
                std::setvbuf(stdout, nullptr, _IONBF, 0);
                std::setvbuf(stderr, nullptr, _IONBF, 0);
            }
#endif
            int port = kDefaultPort;
            if (const char *env = std::getenv("PVAI_PORT"))
                port = std::atoi(env);
            const char *demoEnv = std::getenv("PVAI_DEMO");
            bool demo = demoEnv && std::string(demoEnv) == "1";
            std::string listen;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if (args[i] == "--port" && i + 1 < args.size())
                    port = std::atoi(args[++i].c_str());
                else if (args[i] == "--demo")
                    demo = true;
                else if (args[i] == "--listen" && i + 1 < args.size())
                    listen = args[++i];
                else if (args[i] == "--port" || args[i] == "--listen")
                    return missingValue("daemon", args[i]);
                else if (args[i] == "--task")
                    continue;
                else if (args[i].rfind("-", 0) == 0)
                    break; // (as before, an option that is not understood is no reason to stay down)
                else {
                    // A mistyped word must not start a second daemon.
                    std::fputs("usage: pvai daemon [--port N] [--demo [--listen ADDR[:PORT]]]\n"
                               "       pvai daemon stop|restart [--force]\n",
                               stderr);
                    return 2;
                }
            }
#ifdef _WIN32
            if (demo) { // the demo agent's stdio is a socket, which a Windows console program cannot read
                std::fprintf(stderr, "pvai daemon: --demo runs on Linux and macOS only\n");
                return 2;
            }
#endif
            return runDaemon(port, demo, listen);
        }
        if (verb == "confirm-pair") // internal: the daemon's dialog (confirm.h)
            return runConfirmPair({args.begin() + 1, args.end()});
        if (verb == "demo-agent" && args.size() == 1)
            return runDemoAgent();
        if (verb == "trust-inbox" && args.size() == 1)
            return runTrustInbox();
        if (verb == "hook")
            return runHook();
        if (verb == "statusline")
            return runStatusline(args.size() == 3 && args[1] == "--chain" ? args[2] : "");
        if (verb == "install-hooks")
            return installHooks(false);
        if (verb == "uninstall-hooks")
            return uninstallHooks();
        if (verb == "install-service" && args.size() == 1)
            return installService();
        if (verb == "uninstall-service" && args.size() == 1)
            return uninstallService();
        if (verb == "firewall") {
            bool remove = false, elevated = false, bad = false;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if (args[i] == "--remove")
                    remove = true;
                else if (args[i] == "--elevated")
                    elevated = true;
                else
                    bad = true;
            }
            if (bad) {
                std::fputs("usage: pvai firewall [--remove]\n", stderr);
                return 2;
            }
            return runFirewall(remove, elevated);
        }
        if (verb == "token") {
            std::printf("%s\n", token().c_str());
            std::fflush(stdout);
            // The app asks for the token before it connects; on a host
            // where nothing has started the daemon yet, this does.
            if (const int fd = openDaemon(true); fd >= 0)
                sys::close(fd);
            return 0;
        }
        if (verb == "endpoint" && args.size() == 1) {
            // Where apps reach this daemon, from the daemon itself: the app
            // socket and the TCP port when it holds them.
            json endpoint;
            const int status = adminRequest({{"type", "endpoint"}}, true, [&](const json &answer) {
                endpoint = answer;
                return true;
            });
            if (status < 0) {
                std::fprintf(stderr, "pvai: the daemon did not start (see %s/daemon.log)\n", runtimeDir().c_str());
                return 1;
            }
            if (status != 0 || endpoint.value("type", "") != "endpoint") {
                std::fprintf(stderr, "pvai: the running daemon does not know `endpoint` (older than 0.6.3); pvai daemon restart\n");
                return 1;
            }
            std::printf("%s\n", json({{"token", token()}, {"socket", endpoint["socket"]}, {"port", endpoint["port"]}}).dump().c_str());
            return 0;
        }
        if (verb == "send" && args.size() >= 3) {
            const bool voice = args[1] == "--voice";
            const std::size_t at = voice ? 2 : 1;
            std::vector<std::string> rest(args.begin() + static_cast<long>(at), args.end()); // SESSION TEXT
            if (rest.size() == 3) { // a `--` before either of them: what follows is text
                if (const auto dashes = std::find(rest.begin(), rest.end() - 1, "--"); dashes != rest.end() - 1)
                    rest.erase(dashes);
            }
            if (rest.size() != 2) {
                std::fputs(kUsage, stderr);
                return 2;
            }
            return localClient({{"type", "prompt"}, {"ref", "cli"}, {"session", rest[0]},
                                {"text", rest[1]}, {"voice", voice}}, false);
        }
        if (verb == "propose") {
            // --reply ID and --file PATH (repeatable) anywhere; then HOST/SESSION and an optional TEXT.
            std::string replyTo;
            std::vector<std::string> files, positional;
            bool bad = false;
            bool literal = false; // after a bare `--` everything is target or text
            std::size_t literalText = 0; // where that began in `positional`
            for (std::size_t i = 1; i < args.size(); ++i) {
                if (literal)
                    positional.push_back(args[i]);
                else if (args[i] == "--") {
                    literal = true;
                    literalText = positional.size();
                } else if ((args[i] == "--reply" || args[i] == "--file") && i + 1 < args.size()) {
                    const bool reply = args[i] == "--reply";
                    const std::string &value = args[++i];
                    if (reply)
                        replyTo = value;
                    else
                        files.push_back(value);
                }
                else if (args[i].rfind("--", 0) == 0)
                    bad = true;
                else
                    positional.push_back(args[i]);
            }
            if (!bad && (positional.size() == 1 || positional.size() == 2)) {
                // Without a text, stdin is the text; with files it is only read for "-".
                const bool dash = positional.size() == 2 && positional[1] == "-" && !(literal && literalText <= 1);
                const bool hasText = positional.size() == 2 && !dash;
                const bool stdinText = positional.size() == 1 ? files.empty() : dash;
                return runPropose(positional[0], hasText ? positional[1] : "", stdinText, replyTo, files);
            }
        }
        if ((verb == "install" || verb == "login") && args.size() == 2)
            return runSetup(verb, args[1]);
        if (verb == "peers" && args.size() == 1)
            return runPeers();
        if (verb == "watch")
            return localClient(nullptr, true);
        if (verb == "--version" || verb == "version") {
            std::printf("%s\n", kVersion);
            return 0;
        }
    } catch (const std::exception &e) {
        std::fprintf(stderr, "pvai: %s\n", e.what());
        return verb == "hook" ? 0 : 1;
    }
    std::fputs(kUsage, stderr);
    return 2;
}
