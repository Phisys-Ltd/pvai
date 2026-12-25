// Restoring sessions after a host reboot (PROTOCOL.md, "Restoring sessions after a reboot"):
// the store, the daemon keeping its list, telling a reboot from a restart, the app's
// `restore` and `restoreDismiss`, a terminal opened for a session (a fake terminal
// program), and `pvai run` continuing a restored session in the owner's terminal.
// A reboot is simulated with PVAI_TEST_BOOT_ID, a graphical session with PVAI_TEST_GUI
// and PVAI_TEST_TERMINAL.
//
// usage: pvai-restore-test /path/to/pvai
#include "restore.h"
#include "procctl.h"
#include "support.h"

#include <csignal>
#include <map>
#include <set>
#ifndef _WIN32
#include <fcntl.h>
#endif

#ifdef __linux__
#include <atomic>
#include <pty.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#endif

using namespace pvai;
using namespace pvai::test;
namespace fs = std::filesystem;

#ifdef __linux__
// The test's own fsync, in front of the C library's: counts what reaches the disk.
static std::atomic<int> g_fsyncs{0};
extern "C" int fsync(int fd)
{
    ++g_fsyncs;
    return static_cast<int>(::syscall(SYS_fsync, fd));
}
#endif

namespace {

// The session `id` in a `sessions` message, or an empty object.
json sessionIn(const json &sessions, const std::string &id)
{
    if (sessions.is_object() && sessions.contains("sessions"))
        for (const auto &s : sessions["sessions"])
            if (s.value("id", "") == id)
                return s;
    return json::object();
}

std::string slurp(const std::string &path)
{
    std::ifstream in(path);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void put(const std::string &path, const std::string &text, bool executable = false)
{
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream(path) << text;
    if (executable)
        fs::permissions(path, fs::perms::owner_all);
}

bool waitFor(const std::function<bool()> &condition, int ms = 5000)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until) {
        if (condition())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return condition();
}

// ---- The store, without a daemon.

void storeTests(const std::string &dir)
{
    using namespace restore;
    fs::create_directories(dir);
    const std::string file = dir + "/store.json";
    auto record = [](const std::string &id, const std::string &conversation, const std::string &ran = "terminal") {
        Record r;
        r.id = id;
        r.assistant = "claude";
        r.cwd = "/tmp";
        r.label = "L" + id;
        r.conversation = conversation;
        r.ran = ran;
        return r;
    };
    const long long t0 = 1'800'000'000;
    {
        Store store(file, "boot-A");
        store.load(t0);
        check(!store.rebooted() && store.restorables().empty(), "store: a first start has nothing to restore");
        store.sync(record("w1", "c1"), t0);
        store.sync(record("w2", "c2", "detached"), t0);
        store.sync(record("w3", "c3"), t0);
        store.sync(record("w4", ""), t0); // no conversation yet
        store.ended("w3", true, t0 + 5);   // a normal end: leaves the list
        store.ended("w2", false, t0 + 5);  // an unexplained one: stays
        check(store.records().count("w3") == 0 && store.records().count("w2") == 1 && store.find("w2")->endedAt == t0 + 5,
              "store: a normal end leaves, an unexplained one is marked");
#ifdef __linux__
        const int synced = g_fsyncs;
        check(store.save(), "store: saved");
        check(g_fsyncs == synced + 1, "store: and on disk before it takes the old file's place (fsync)");
        check(store.save() && g_fsyncs == synced + 1, "store: nothing changed, nothing written");
#else
        check(store.save(), "store: saved");
#endif
    }
    {
        Store store(file, "boot-A");
        store.load(t0 + 10);
        check(!store.rebooted() && store.restorables().empty() && store.records().size() == 3,
              "store: the same boot (a daemon restart) keeps the records and makes no restorable");
        store.sync(record("w1", "c1"), t0 + 11); // came back
        check(!store.prune(t0 + 20), "store: nothing stale yet");
        check(store.prune(t0 + 10 + Store::kUnconfirmed) && store.records().count("w1") == 1 && store.records().count("w4") == 0,
              "store: a record that did not come back is dropped after the wait, the one that did stays");
        check(store.records().count("w2") == 0, "store: an unexplained end older than kEndedKeep is dropped");
        store.save();
    }
    {
        Store store(file, "boot-A");
        store.load(t0 + 30);
        store.sync(record("w5", "c5", "detached"), t0 + 30);
        store.sync(record("w6", ""), t0 + 30);
        store.ended("w1", false, t0 + 31); // killed by the host going down
        store.save();
    }
    {
        Store store(file, "boot-B");
        store.load(t0 + 100);
        check(store.rebooted(), "store: another boot identity is a reboot");
        const auto &list = store.restorables();
        check(list.size() == 2 && store.records().empty(), "store: the records became restorables (the one without a conversation did not)");
        std::set<std::string> conversations;
        for (const auto &r : list)
            conversations.insert(r.record.conversation);
        check(conversations == std::set<std::string>({"c1", "c5"}), "store: with their conversations");
        check(!list.empty() && list[0].expires == t0 + 100 + Store::kExpire && list[0].record.endedAt == 0, "store: they expire after 7 days");
        const std::string token = list[0].token;
        store.save();
        Store again(file, "boot-B");
        again.load(t0 + 200);
        check(!again.rebooted() && again.restorables().size() == 2 && again.findRestorable(token),
              "store: restorables survive a daemon restart, with their tokens");
        check(again.prune(t0 + 100 + Store::kExpire) && again.restorables().empty(), "store: and expire after 7 days");
        Store third(file, "boot-B");
        third.load(t0 + 300);
        auto taken = third.take(token);
        check(taken && third.restorables().size() == 1 && !third.take(token), "store: a restorable is taken once");
        check(third.dismiss({}) == 1 && third.restorables().empty(), "store: dismiss without tokens takes the rest");
    }
    {
        // A file that is no store is kept beside it, not written over.
        std::ofstream(file, std::ios::trunc) << "{\"sessions\": [";
        Store store(file, "boot-B");
        store.load(t0 + 400);
        std::ifstream aside(file + ".corrupt");
        const std::string kept((std::istreambuf_iterator<char>(aside)), {});
        check(!fs::exists(file) && kept == "{\"sessions\": [", "store: an unreadable file is moved aside");
        store.sync(record("w7", "c7"), t0 + 400);
        check(store.save() && fs::exists(file), "store: and a new one is written");
        // One of a newer version stays as it is.
        const std::string newer = "{\"version\": 2, \"boot\": \"boot-B\"}\n";
        std::ofstream(file, std::ios::trunc) << newer;
        Store old(file, "boot-B");
        old.load(t0 + 500);
        old.sync(record("w8", "c8"), t0 + 500);
        check(old.save(), "store: saving over a newer file is no error");
        std::ifstream in(file);
        check(std::string((std::istreambuf_iterator<char>(in)), {}) == newer, "store: and leaves it untouched");
    }
    check(sameBoot("a", "a") && !sameBoot("a", "b") && sameBoot("1800000000", "1800000003") && !sameBoot("1800000000", "1800000100"),
          "boot ids: equal text, or numeric ones within a few seconds");
    {
        const auto args = restorableArgs({"--model", "opus", "--resume", "x", "hello there", "--permission-mode", "plan", "--effort=high",
                                          "--dangerously-skip-permissions", "-c", "--model"});
        check(args == std::vector<std::string>({"--model", "opus", "--permission-mode", "plan", "--effort=high", "--dangerously-skip-permissions"}),
              "args: the model and mode carry over; a prompt, --resume and --continue do not");
    }
}

// ---- Terminals

void terminalTests(const std::string &dir)
{
    for (const char *name : {"KONSOLE_VERSION", "WT_SESSION", "GNOME_TERMINAL_SERVICE", "KITTY_WINDOW_ID", "ALACRITTY_SOCKET", "ALACRITTY_LOG",
                             "WEZTERM_PANE", "WEZTERM_EXECUTABLE", "ITERM_SESSION_ID", "__CFBundleIdentifier", "TERM_PROGRAM", "VTE_VERSION"})
        ::unsetenv(name);
    ::setenv("KONSOLE_VERSION", "230800", 1);
    check(restore::detectTerminal() == "konsole", "terminal: KONSOLE_VERSION is konsole");
    ::unsetenv("KONSOLE_VERSION");
    ::setenv("TERM_PROGRAM", "Apple_Terminal", 1);
    check(restore::detectTerminal() == "apple-terminal", "terminal: TERM_PROGRAM Apple_Terminal");
    ::setenv("TERM_PROGRAM", "iTerm.app", 1);
    check(restore::detectTerminal() == "iterm2", "terminal: TERM_PROGRAM iTerm.app");
    ::unsetenv("TERM_PROGRAM");
    ::setenv("__CFBundleIdentifier", "com.googlecode.iterm2", 1);
    check(restore::detectTerminal() == "iterm2", "terminal: the macOS bundle id");
    ::unsetenv("__CFBundleIdentifier");
    ::setenv("WT_SESSION", "x", 1);
    check(restore::detectTerminal() == "windows-terminal", "terminal: WT_SESSION");
    ::unsetenv("WT_SESSION");

#ifdef __linux__
    // The command lines (Linux's; macOS and Windows build theirs differently): fake terminal programs on PATH.
    const std::string bin = dir + "/termbin";
    for (const char *name : {"konsole", "gnome-terminal", "xterm", "x-terminal-emulator"})
        put(bin + "/" + name, "#!/bin/sh\n", true);
    const std::string oldPath = std::getenv("PATH");
    ::setenv("PATH", bin.c_str(), 1);
    ::setenv("PVAI_TEST_GUI", "1", 1);
    std::string why;
    auto konsole = restore::terminalLaunch("konsole", "/work", {"pvai", "run", "--id", "w1"}, why);
    check(konsole && konsole->argv == std::vector<std::string>({"konsole", "--workdir", "/work", "-e", "pvai", "run", "--id", "w1"}),
          "terminal: konsole takes --workdir and -e");
    auto gnome = restore::terminalLaunch("gnome-terminal", "/work", {"pvai", "run"}, why);
    check(gnome && gnome->argv == std::vector<std::string>({"gnome-terminal", "--working-directory=/work", "--", "pvai", "run"}),
          "terminal: gnome-terminal takes --working-directory and --");
    auto other = restore::terminalLaunch("kitty", "/work", {"pvai"}, why);
    check(other && other->argv.size() >= 2 && other->argv[0] == "x-terminal-emulator" && other->argv[1] == "-e",
          "terminal: a terminal that is not installed falls back to the system's");
    auto unknown = restore::terminalLaunch("", "/work", {"pvai"}, why);
    check(unknown && unknown->terminal == "x-terminal-emulator", "terminal: an unknown terminal uses the system's too");
    fs::remove(bin + "/x-terminal-emulator");
    auto none = restore::terminalLaunch("kitty", "/work", {"pvai"}, why);
    check(none && none->terminal == "konsole", "terminal: without the system's, any known one");
    ::setenv("PVAI_TEST_GUI", "0", 1);
    check(!restore::terminalLaunch("konsole", "/work", {"pvai"}, why) && why == "no-graphical-session", "terminal: no graphical session, no launch");
    ::unsetenv("PVAI_TEST_GUI");
    ::setenv("PATH", oldPath.c_str(), 1);
#else
    (void)dir;
#endif
}

} // namespace

#ifndef __linux__
// The daemon part needs /proc and forkpty; elsewhere only the store and the terminal detection run.
int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    TestHome home;
    storeTests(home.path + "/store");
    terminalTests(home.path + "/term");
    return finish();
}
#else

// One daemon on a fake HOME, restartable with other environment; the tests' fake
// wrappers (a client on the daemon's socket each) and the app.
struct Box {
    TestHome testHome;
    std::string home = testHome.path;
    std::string project, transcripts, bin = home + "/bin", configFile = home + "/.config/pvai/restore.json";
    std::string pvai;
    int appPort = 0;
    DaemonProcess daemon;
    std::string logFile; // when set, what the daemons started from now on log
    std::unique_ptr<LineClient> a;
    std::map<std::string, std::unique_ptr<LineClient>> wrappers;
    json welcome;

    Box(const char *pvaiPath)
    {
        ::signal(SIGPIPE, SIG_IGN);
        pvai = fs::canonical(pvaiPath).string();
        put(bin + "/claude", R"SH(#!/bin/sh
d=$(dirname "$0")
case "$1" in
--version) echo "1.0.0 (Claude Code)";;
auth) echo '{"loggedIn": true, "authMethod": "claude.ai"}';;
*) echo "$@" >> "$d/claude.args"; exec sleep 120;;
esac
)SH",
            true);
        // The fake terminal: `<program> <terminal> <cwd> <command...>`; it runs the command, unless told not to.
        put(bin + "/terminal", "#!/bin/sh\nd=$(dirname \"$0\")\necho \"$1 $2\" >> \"$d/terminal.calls\"\n[ -e \"$d/terminal.ignore\" ] && exit 0\nterm=$1; cwd=$2; shift 2\ncd \"$cwd\" && exec \"$@\"\n", true);
        ::setenv("PATH", (bin + ":" + std::getenv("PATH")).c_str(), 1);
        ::setenv("PVAI_CLAUDE", (bin + "/claude").c_str(), 1);
        ::unsetenv(kEnvId);
        ::unsetenv(kEnvClaudeToken);
        ::unsetenv("PVAI_TEST_GUI");
        ::unsetenv("PVAI_TEST_TERMINAL");
        char real[PATH_MAX];
        const std::string realHome = ::realpath(home.c_str(), real) ? real : home;
        project = realHome + "/proj";
        fs::create_directories(project);
        std::string encoded = project;
        for (char &c : encoded)
            if (!std::isalnum(static_cast<unsigned char>(c)))
                c = '-';
        transcripts = home + "/.claude/projects/" + encoded;
        for (const char *conversation : {"conv-aaa", "conv-bbb", "conv-ccc", "conv-ddd", "conv-eee"})
            put(transcripts + "/" + conversation + ".jsonl",
                json({{"type", "user"}, {"message", {{"role", "user"}, {"content", std::string("first prompt of ") + conversation}}}}).dump() + "\n");
        appPort = freePortPair();
    }

    void startDaemon(const std::string &boot, const std::vector<std::pair<std::string, std::string>> &more = {})
    {
        std::vector<std::pair<std::string, std::string>> env = {{"PVAI_TEST_BOOT_ID", boot}, {"PVAI_QUIET_DIV", "40"}};
        env.insert(env.end(), more.begin(), more.end());
        const int saved = ::dup(STDERR_FILENO);
        if (const int fd = logFile.empty() ? -1 : ::open(logFile.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600); fd >= 0) {
            ::dup2(fd, STDERR_FILENO);
            ::close(fd);
        }
        daemon.start(pvai, appPort, 800, true, env);
        ::dup2(saved, STDERR_FILENO);
        ::close(saved);
        a = std::make_unique<LineClient>();
        a->send({{"type", "hello"}, {"client", "test-app"}, {"version", "0"}});
        welcome = a->next("welcome");
    }
    void stopDaemon()
    {
        wrappers.clear();
        a.reset();
        daemon.stop();
    }
    void hook(const std::string &id, json event)
    {
        LineClient c;
        c.send({{"type", "hook"}, {"claudePid", 4242}, {"id", id}, {"event", std::move(event)}});
        c.next(300);
    }
    // A wrapper that registers by hand and says which conversation it holds.
    void wrapper(const std::string &id, const std::string &label, const std::string &conversation, bool detached, const std::string &terminal,
                 json args = json::array(), bool running = false)
    {
        auto w = std::make_unique<LineClient>();
        w->send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", id}, {"cwd", project}, {"label", label},
                 {"detached", detached}, {"terminal", terminal}, {"args", args}, {"running", running}, {"restart", true}, {"verify", true}});
        wrappers[id] = std::move(w);
        if (!conversation.empty())
            hook(id, {{"hook_event_name", "SessionStart"}, {"session_id", conversation}, {"source", "startup"}});
    }
    json file() const { return json::parse(slurp(configFile), nullptr, false); }
    // With `conversation`: also that the record holds it. A record is written at `register`, the conversation
    // only at the SessionStart after it, and a record without one is not offered after a reboot.
    bool recorded(const std::string &id, const std::string &conversation = {}) const
    {
        const json f = file();
        if (f.is_object() && f.contains("sessions"))
            for (const auto &s : f["sessions"])
                if (s.value("id", "") == id && (conversation.empty() || s.value("conversation", "") == conversation))
                    return true;
        return false;
    }
    json sessionsNow()
    {
        LineClient c;
        c.send({{"type", "hello"}, {"client", "test-app"}, {"version", "0"}});
        return c.next("sessions");
    }
    // The `pvai run` wrappers of this box (the fake claude is theirs): ended by SIGTERM, by pid.
    void endWrappers()
    {
        std::vector<pid_t> mine;
        std::error_code ec;
        for (const auto &entry : fs::directory_iterator("/proc", ec)) {
            const std::string name = entry.path().filename().string();
            if (name.empty() || !std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isdigit(c); }))
                continue;
            const pid_t pid = static_cast<pid_t>(std::atol(name.c_str()));
            const auto words = proc::cmdline(pid);
            if (words.size() < 3 || words[1] != "run" || proc::exePath(pid) != pvai)
                continue;
            for (const auto &word : words)
                if (word.find(home) != std::string::npos) {
                    mine.push_back(pid);
                    break;
                }
        }
        for (const pid_t pid : mine)
            ::kill(pid, SIGTERM);
        for (const pid_t pid : mine)
            if (!waitFor([&] { return !proc::startOf(pid); }, 3000))
                ::kill(pid, SIGKILL);
    }
    // The host goes down and comes up: the daemon stops, what ran is gone, a new boot identity.
    void reboot(const std::string &boot, const std::vector<std::pair<std::string, std::string>> &more = {})
    {
        stopDaemon();
        endWrappers();
        startDaemon(boot, more);
    }
};

static json restorableFor(const json &list, const std::string &label)
{
    for (const auto &s : list.value("sessions", json::array()))
        if (s.value("label", "") == label)
            return s;
    return json::object();
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s /path/to/pvai\n", argv[0]);
        return 2;
    }
    Box box(argv[1]);
    storeTests(box.home + "/store");
    terminalTests(box.home + "/term");

    // ---- A daemon keeps its sessions.
    box.startDaemon("boot-1");
    check(box.welcome.value("restore", false), "welcome: restore is true");
    check(box.a->next("restorable", {}, 300).empty(), "no restorable (and no attention) is sent on a fresh host");
    box.wrapper("w1", "alpha", "conv-aaa", false, "konsole", json::array({"--model", "opus"}));
    box.wrapper("w2", "beta", "conv-bbb", true, "");
    box.wrapper("w3", "gamma", "conv-ccc", false, "xterm");
    box.wrapper("w4", "delta", "conv-ddd", false, "gnome-terminal");
    box.wrapper("w5", "eps", "", false, "");
    check(waitFor([&] { return box.recorded("w1", "conv-aaa") && box.recorded("w2", "conv-bbb") && box.recorded("w3", "conv-ccc") && box.recorded("w4", "conv-ddd") && box.recorded("w5"); }),
          "the daemon writes its running sessions to restore.json");
    const json saved = box.file();
    check(saved.is_object() && saved.value("boot", "") == "boot-1", "the file holds the boot identity");
    json w1;
    for (const auto &s : saved.value("sessions", json::array()))
        if (s.value("id", "") == "w1")
            w1 = s;
    check(w1.value("assistant", "") == "claude" && w1.value("cwd", "") == box.project && w1.value("label", "") == "alpha"
              && w1.value("conversation", "") == "conv-aaa" && w1.value("ran", "") == "terminal" && w1.value("terminal", "") == "konsole"
              && w1.value("args", json()) == json::array({"--model", "opus"}),
          "a record has assistant, cwd, label, conversation, how it ran, the terminal and its arguments: " + w1.dump());
    for (const auto &s : saved.value("sessions", json::array()))
        if (s.value("id", "") == "w2")
            check(s.value("ran", "") == "detached", "a detached session is recorded as detached");
    // w3 ends by itself (Claude exits 0), w4 is killed by the host going down (the wrapper got SIGTERM).
    box.wrappers["w3"]->send({{"type", "exited"}, {"status", 0}, {"signal", 0}, {"screen", ""}});
    box.wrappers.erase("w3");
    box.wrappers["w4"]->send({{"type", "exited"}, {"status", 143}, {"signal", 15}, {"screen", ""}});
    box.wrappers.erase("w4");
    check(waitFor([&] { return !box.recorded("w3"); }), "a session that ended by itself leaves the list");
    check(box.recorded("w4"), "a session that ended by a signal stays (a reboot ends sessions that way)");

    // ---- A plain daemon restart makes no restorables.
    box.stopDaemon();
    box.startDaemon("boot-1");
    check(box.a->next("restorable", {}, 300).empty() && box.a->next("attention", [](const json &m) { return m.value("kind", "") == "restore"; }, 300).empty(),
          "a daemon restart on the same boot offers nothing to restore");
    check(box.recorded("w1") && box.recorded("w2"), "and the records wait for their wrappers");

    // ---- A reboot does.
    box.reboot("boot-2", {{"PVAI_TEST_GUI", "0"}});
    json offered = box.a->next("restorable");
    const json &list = offered.value("sessions", json::array());
    check(list.size() == 3, "after a reboot the sessions of the last run are restorable (w1, w2, w4; w5 has no conversation): " + offered.dump());
    const json alpha = restorableFor(offered, "alpha"), beta = restorableFor(offered, "beta"), delta = restorableFor(offered, "delta");
    check(alpha.value("assistant", "") == "claude" && alpha.value("cwd", "") == box.project && alpha.value("conversation", "") == "conv-aaa"
              && alpha.value("wasTerminal", false) && !alpha.value("terminalAvailable", true) && alpha.contains("id") && alpha.contains("expires"),
          "a restorable: assistant, cwd, label, conversation, wasTerminal, terminalAvailable: " + alpha.dump());
    check(!beta.value("wasTerminal", true), "a detached one was not a terminal session");
    check(restorableFor(offered, "gamma").empty() && restorableFor(offered, "eps").empty(), "one that ended by itself, and one without a conversation, are not offered");
    json attention = box.a->next("attention", [](const json &m) { return m.value("kind", "") == "restore"; });
    check(attention.value("count", 0) == 3 && attention.value("session", json(1)).is_null(), "an attention tells how many: " + attention.dump());
    check(box.recorded("w1") == false, "the list starts empty on the new boot");
    const std::string alphaToken = alpha.value("id", ""), betaToken = beta.value("id", ""), deltaToken = delta.value("id", "");

    // The offer survives a daemon restart.
    box.reboot("boot-2", {{"PVAI_TEST_GUI", "0"}});
    offered = box.a->next("restorable");
    check(offered.value("sessions", json::array()).size() == 3 && restorableFor(offered, "alpha").value("id", "") == alphaToken,
          "the restorables stay (same tokens) over another daemon restart");

    // ---- Guests and unknown requests.
    box.a->send({{"type", "restore"}, {"ref", 1}, {"sessions", json::array()}});
    check(box.a->next("rejected").value("reason", "") == "bad-request", "restore: an empty list is bad-request");
    box.a->send({{"type", "restore"}, {"ref", 2}, {"sessions", json::array({{{"id", alphaToken}, {"as", "sideways"}}})}});
    check(box.a->next("rejected").value("reason", "") == "bad-request", "restore: an unknown `as` is bad-request");
    box.a->send({{"type", "restore"}, {"ref", 3}, {"sessions", json::array({{{"id", "nope"}}})}, {"dismissRest", false}});
    json unknownResult = box.a->next("restored");
    check(unknownResult.value("ref", 0) == 3 && unknownResult["results"][0].value("reason", "") == "unknown-restorable" && !unknownResult["results"][0].value("ok", true),
          "restore: an unknown id fails per session: " + unknownResult.dump());

    // A folder that cannot even be looked at (a link to itself) is bad-cwd, not the daemon's end.
    fs::rename(box.project, box.project + ".off");
    fs::create_symlink("proj", box.project);
    box.a->send({{"type", "restore"}, {"ref", 31}, {"dismissRest", false}, {"sessions", json::array({{{"id", alphaToken}, {"as", "detached"}}})}});
    check(box.a->next("restored", [](const json &m) { return m.value("ref", 0) == 31; }).value("results", json::array({json::object()}))[0].value("reason", "") == "bad-cwd",
          "restore: an unreadable folder is bad-cwd");
    fs::remove(box.project);
    fs::rename(box.project + ".off", box.project);

    // ---- Restore detached (the app asks for a terminal, there is no graphical session: detached, and it says so).
    box.a->send({{"type", "restore"}, {"ref", 4}, {"dismissRest", false},
                 {"sessions", json::array({{{"id", alphaToken}, {"as", "terminal"}}, {{"id", betaToken}, {"as", "detached"}}})}});
    json restored = box.a->next("restored", [](const json &m) { return m.value("ref", 0) == 4; }, 8000);
    check(restored.contains("results") && restored["results"].size() == 2, "restored: one result per session: " + restored.dump());
    json rAlpha = restored.contains("results") ? restored["results"][0] : json::object();
    json rBeta = restored.contains("results") ? restored["results"][1] : json::object();
    check(rAlpha.value("ok", false) && rAlpha.value("as", "") == "detached" && rAlpha.value("fellBack", false) && rAlpha.value("note", "") == "no-graphical-session"
              && !rAlpha.value("session", "").empty(),
          "a terminal restore without a graphical session is restored detached and says so: " + rAlpha.dump());
    check(rBeta.value("ok", false) && rBeta.value("as", "") == "detached" && !rBeta.value("fellBack", false), "a detached restore: " + rBeta.dump());
    check(waitFor([&] { return slurp(box.bin + "/claude.args").find("--resume conv-aaa") != std::string::npos && slurp(box.bin + "/claude.args").find("--resume conv-bbb") != std::string::npos; }),
          "the conversations were resumed: " + slurp(box.bin + "/claude.args"));
    check(slurp(box.bin + "/claude.args").find("--model opus") != std::string::npos, "with the model argument it had");
    json after = box.a->next("restorable", [](const json &m) { return m.value("sessions", json::array()).size() == 1; });
    check(!after.empty() && restorableFor(after, "delta").value("id", "") == deltaToken, "the restored ones leave the list, the other stays");
    json running = box.sessionsNow();
    json betaSession = sessionIn(running, rBeta.value("session", ""));
    check(betaSession.value("label", "") == "beta" && betaSession.value("detached", false), "the restored session keeps its label and is detached: " + betaSession.dump());
    box.a->send({{"type", "restore"}, {"ref", 5}, {"sessions", json::array({betaToken})}, {"dismissRest", false}});
    check(box.a->next("restored", [](const json &m) { return m.value("ref", 0) == 5; }).value("results", json::array())[0].value("reason", "") == "unknown-restorable",
          "a restorable that was restored is gone");

    // ---- Dismiss, with and without tokens.
    box.a->send({{"type", "restoreDismiss"}, {"ref", 6}, {"sessions", "x"}});
    check(box.a->next("rejected").value("reason", "") == "bad-request", "restoreDismiss: sessions must be a list");
    // (delta stays for the terminal tests below)

    // ---- A terminal for a session (fake terminal program).
    box.stopDaemon();
    box.startDaemon("boot-2", {{"PVAI_TEST_GUI", "1"}, {"PVAI_TEST_TERMINAL", box.bin + "/terminal"}, {"PVAI_TEST_RESTORE_WAIT_MS", "2500"}});
    offered = box.a->next("restorable");
    const json delta2 = restorableFor(offered, "delta");
    check(delta2.value("terminalAvailable", false) && delta2.value("wasTerminal", false), "with a graphical session the terminal is available: " + delta2.dump());
    box.a->send({{"type", "restore"}, {"ref", 7}, {"sessions", json::array({{{"id", deltaToken}, {"as", "terminal"}}})}});
    json term = box.a->next("restored", [](const json &m) { return m.value("ref", 0) == 7; }, 10000);
    json rt = term.contains("results") ? term["results"][0] : json::object();
    check(rt.value("ok", false) && rt.value("as", "") == "terminal" && !rt.value("session", "").empty() && !rt.value("fellBack", false),
          "a terminal restore: the terminal opens and the session registers: " + rt.dump());
    check(slurp(box.bin + "/terminal.calls").find("gnome-terminal " + box.project) == 0, "it opened the terminal the session had run in, in its folder: " + slurp(box.bin + "/terminal.calls"));
    check(waitFor([&] { return slurp(box.bin + "/claude.args").find("--resume conv-ddd") != std::string::npos; }), "and continues the conversation");
    json inTerminal = box.sessionsNow();
    json deltaSession = sessionIn(inTerminal, rt.value("session", ""));
    check(deltaSession.value("label", "") == "delta" && !deltaSession.value("detached", true), "with its label, not detached: " + deltaSession.dump());

    // The terminal that never shows the session: detached after the wait.
    box.reboot("boot-3", {{"PVAI_TEST_GUI", "1"}, {"PVAI_TEST_TERMINAL", box.bin + "/terminal"}, {"PVAI_TEST_RESTORE_WAIT_MS", "1500"}});
    // (the sessions the last run had became restorable: the restored detached ones and the terminal one)
    offered = box.a->next("restorable");
    check(offered.value("sessions", json::array()).size() >= 2, "a second reboot offers the restored sessions again: " + offered.dump());
    const json again1 = restorableFor(offered, "delta");
    put(box.bin + "/terminal.ignore", "");
    box.a->send({{"type", "restore"}, {"ref", 8}, {"dismissRest", false}, {"sessions", json::array({{{"id", again1.value("id", "")}, {"as", "terminal"}}})}});
    json late = box.a->next("restored", [](const json &m) { return m.value("ref", 0) == 8; }, 10000);
    json rl = late.contains("results") ? late["results"][0] : json::object();
    check(rl.value("ok", false) && rl.value("as", "") == "detached" && rl.value("fellBack", false) && rl.value("note", "") == "terminal-timeout",
          "a terminal that does not show the session: restored detached, with the note: " + rl.dump());
    fs::remove(box.bin + "/terminal.ignore");

    // ---- `pvai run` and `pvai codex`'s side: restore-here / restore-take (what the wrapper asks).
    {
        json here;
        waitFor([&] {
            LineClient q;
            q.send({{"type", "restore-here"}, {"assistant", "claude"}, {"cwd", box.project}});
            here = q.next("restore-here");
            for (const auto &c : here.value("candidates", json::array()))
                if (c.value("kind", "") == "running")
                    return true;
            return false;
        });
        check(here.contains("candidates") && here["candidates"].size() >= 1, "restore-here lists the restorables of this folder: " + here.dump());
        const json restorableCandidate = [&] {
            for (const auto &c : here.value("candidates", json::array()))
                if (c.value("kind", "") == "restorable")
                    return c;
            return json::object();
        }();
        const json runningCandidate = [&] {
            for (const auto &c : here.value("candidates", json::array()))
                if (c.value("kind", "") == "running")
                    return c;
            return json::object();
        }();
        check(!runningCandidate.empty() && !runningCandidate.value("conversation", "").empty(),
              "and the sessions a restore started detached that still run: " + here.dump());
        LineClient other;
        other.send({{"type", "restore-here"}, {"assistant", "claude"}, {"cwd", "/nonexistent"}});
        check(other.next("restore-here").value("candidates", json::array()).empty(), "another folder: nothing");
        LineClient wrongKind;
        wrongKind.send({{"type", "restore-take"}, {"assistant", "claude"}, {"cwd", box.project}, {"kind", "restorable"}, {"id", "nope"}});
        check(!wrongKind.next("restore-take").value("ok", true), "taking an unknown candidate fails");
        if (!restorableCandidate.empty()) {
            LineClient take;
            take.send({{"type", "restore-take"}, {"assistant", "claude"}, {"cwd", box.project}, {"kind", "restorable"}, {"id", restorableCandidate.value("id", "")}});
            json taken = take.next("restore-take");
            check(taken.value("ok", false) && taken.value("conversation", "") == restorableCandidate.value("conversation", "") && taken.value("label", "") == restorableCandidate.value("label", ""),
                  "taking a restorable gives its conversation and label: " + taken.dump());
            LineClient twice;
            twice.send({{"type", "restore-take"}, {"assistant", "claude"}, {"cwd", box.project}, {"kind", "restorable"}, {"id", restorableCandidate.value("id", "")}});
            check(!twice.next("restore-take").value("ok", true), "and a taken one leaves the list");
        }
        if (!runningCandidate.empty()) {
            LineClient take;
            take.send({{"type", "restore-take"}, {"assistant", "claude"}, {"cwd", box.project}, {"kind", "running"}, {"id", runningCandidate.value("id", "")}});
            json taken = take.next("restore-take", {}, 12000);
            check(taken.value("ok", false) && taken.value("kind", "") == "running" && !taken.value("conversation", "").empty(),
                  "taking a running detached session ends it first, then answers: " + taken.dump());
            json gone = box.sessionsNow();
            check(sessionIn(gone, runningCandidate.value("id", "")).empty(), "it is gone from the sessions");
            check(box.recorded(runningCandidate.value("id", "")) == false, "and no longer in the list (it ended on purpose)");
        }
    }

    // ---- `pvai run` itself, in a terminal (a pty): it continues a restorable session; `--new` does not.
    {
        box.wrapper("w6", "zeta", "conv-eee", false, "konsole");
        check(waitFor([&] { return box.recorded("w6", "conv-eee"); }), "one more session to lose");
        box.reboot("boot-4", {{"PVAI_TEST_GUI", "0"}});
        json off = box.a->next("restorable");
        json cand = restorableFor(off, "zeta");
        check(!cand.empty(), "another reboot: there is something to continue: " + off.dump());
        // Only zeta is left in the folder.
        std::vector<std::string> others;
        for (const auto &s : off.value("sessions", json::array()))
            if (s.value("id", "") != cand.value("id", ""))
                others.push_back(s.value("id", ""));
        if (!others.empty()) {
            box.a->send({{"type", "restoreDismiss"}, {"ref", 20}, {"sessions", others}});
            check(box.a->next("restoreDismissed").value("count", 0) == others.size(), "restoreDismiss with tokens dismisses those");
        }
        auto runInPty = [&](const std::vector<std::string> &args, const std::string &input, const std::function<void()> &during = {}) {
            fs::remove(box.bin + "/claude.args");
            int master = -1;
            winsize ws{40, 120, 0, 0};
            const pid_t pid = ::forkpty(&master, nullptr, nullptr, &ws);
            if (pid == 0) {
                if (::chdir(box.project.c_str()) != 0)
                    ::_exit(126);
                std::vector<char *> av;
                av.push_back(const_cast<char *>(box.pvai.c_str()));
                for (const auto &arg : args)
                    av.push_back(const_cast<char *>(arg.c_str()));
                av.push_back(nullptr);
                ::execv(box.pvai.c_str(), av.data());
                ::_exit(127);
            }
            if (!input.empty())
                (void)!::write(master, input.data(), input.size());
            std::string out;
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(8);
            while (std::chrono::steady_clock::now() < until && !fs::exists(box.bin + "/claude.args")) {
                pollfd p{master, POLLIN, 0};
                if (::poll(&p, 1, 100) > 0) {
                    char buf[4096];
                    const ssize_t n = ::read(master, buf, sizeof buf);
                    if (n > 0)
                        out.append(buf, static_cast<std::size_t>(n));
                }
            }
            const std::string args2 = slurp(box.bin + "/claude.args");
            if (during)
                during();
            ::kill(pid, SIGTERM);
            int status = 0;
            ::waitpid(pid, &status, 0);
            ::close(master);
            return std::pair<std::string, std::string>(args2, out);
        };
        const auto [withNew, outNew] = runInPty({"run", "--new"}, "");
        check(!withNew.empty() && withNew.find("--resume") == std::string::npos, "pvai run --new starts a new conversation: " + withNew);
        check(!off.value("sessions", json::array()).empty(), "(restorables are still there)");
        bool labelled = false;
        const auto [continued, outCont] = runInPty({"run"}, "", [&] {
            waitFor([&] {
                const json now = box.sessionsNow();
                for (const auto &s : now.value("sessions", json::array()))
                    if (s.value("label", "") == cand.value("label", "?") && !s.value("detached", true))
                        labelled = true;
                return labelled;
            });
        });
        check(continued.find("--resume " + cand.value("conversation", "?")) != std::string::npos,
              "pvai run in a folder with a restorable session continues its conversation: " + continued + " / " + outCont);
        json left = box.a->next("restorable", [&](const json &m) { return restorableFor(m, cand.value("label", "?")).empty(); });
        check(!left.empty(), "and the restorable leaves the list");
        check(labelled, "the session in the terminal has the old label");
    }

    // ---- Several sessions in the folder: `pvai run` asks which.
    {
        box.wrapper("w7", "eta", "conv-aaa", false, "konsole");
        box.wrapper("w8", "theta", "conv-bbb", false, "konsole");
        check(waitFor([&] { return box.recorded("w7", "conv-aaa") && box.recorded("w8", "conv-bbb"); }), "two more sessions to lose");
        box.reboot("boot-5", {{"PVAI_TEST_GUI", "0"}});
        json off = box.a->next("restorable");
        check(restorableFor(off, "eta").contains("id") && restorableFor(off, "theta").contains("id"), "two restorables in one folder: " + off.dump());
        std::vector<std::string> others;
        for (const auto &s : off.value("sessions", json::array()))
            if (s.value("label", "") != "eta" && s.value("label", "") != "theta")
                others.push_back(s.value("id", ""));
        if (!others.empty()) {
            box.a->send({{"type", "restoreDismiss"}, {"ref", 21}, {"sessions", others}});
            box.a->next("restoreDismissed");
        }
        // The candidates come in the order the daemon lists them; the owner picks the one named theta.
        LineClient q;
        q.send({{"type", "restore-here"}, {"assistant", "claude"}, {"cwd", box.project}});
        const json here = q.next("restore-here");
        std::size_t thetaAt = 0;
        for (std::size_t i = 0; i < here.value("candidates", json::array()).size(); ++i)
            if (here["candidates"][i].value("label", "") == "theta")
                thetaAt = i + 1;
        check(here.value("candidates", json::array()).size() == 2 && thetaAt > 0, "restore-here lists both: " + here.dump());
        fs::remove(box.bin + "/claude.args");
        int master = -1;
        winsize ws{40, 120, 0, 0};
        const pid_t pid = ::forkpty(&master, nullptr, nullptr, &ws);
        if (pid == 0) {
            if (::chdir(box.project.c_str()) != 0)
                ::_exit(126);
            ::execl(box.pvai.c_str(), "pvai", "run", static_cast<char *>(nullptr));
            ::_exit(127);
        }
        std::string out;
        const std::string answer = std::to_string(thetaAt) + "\n";
        bool asked = false;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < until && !fs::exists(box.bin + "/claude.args")) {
            pollfd p{master, POLLIN, 0};
            if (::poll(&p, 1, 100) > 0) {
                char buf[4096];
                const ssize_t n = ::read(master, buf, sizeof buf);
                if (n > 0)
                    out.append(buf, static_cast<std::size_t>(n));
            }
            if (!asked && out.find("Which one?") != std::string::npos) {
                (void)!::write(master, answer.data(), answer.size());
                asked = true;
            }
        }
        const std::string args = slurp(box.bin + "/claude.args");
        ::kill(pid, SIGTERM);
        int status = 0;
        ::waitpid(pid, &status, 0);
        ::close(master);
        check(out.find("several sessions") != std::string::npos && out.find("eta") != std::string::npos && out.find("theta") != std::string::npos,
              "with several, pvai run lists them and asks: " + out);
        check(args.find("--resume conv-bbb") != std::string::npos, "and continues the one chosen: " + args);
        json left = box.a->next("restorable", [](const json &m) { return restorableFor(m, "theta").empty(); });
        check(!left.empty() && !restorableFor(left, "eta").empty(), "only the chosen one left the list");
    }

    // ---- `start` of a conversation that is being restored is refused (two processes would write one transcript).
    {
        for (const char *conversation : {"conv-fff", "conv-ggg", "conv-hhh", "conv-iii"})
            put(box.transcripts + "/" + conversation + ".jsonl",
                json({{"type", "user"}, {"message", {{"role", "user"}, {"content", "x"}}}}).dump() + "\n");
        const std::vector<std::pair<std::string, std::string>> env = {
            {"PVAI_TEST_GUI", "1"}, {"PVAI_TEST_TERMINAL", box.bin + "/terminal"}, {"PVAI_TEST_RESTORE_WAIT_MS", "1500"}};
        box.stopDaemon();
        box.endWrappers();
        box.startDaemon("boot-7", env);
        box.wrapper("z1", "iota", "conv-fff", false, "konsole");
        box.wrapper("z2", "kappa", "conv-ggg", true, "");
        box.wrapper("z3", "lambda", "conv-hhh", true, "");
        box.wrapper("z4", "mu", "conv-iii", true, "");
        check(waitFor([&] { return box.recorded("z1", "conv-fff") && box.recorded("z2", "conv-ggg") && box.recorded("z3", "conv-hhh") && box.recorded("z4", "conv-iii"); }),
              "four sessions recorded");
        box.logFile = box.home + "/daemon.log";
        box.reboot("boot-8", env);
        const json offer = box.a->next("restorable");
        const std::string iota = restorableFor(offer, "iota").value("id", ""), kappa = restorableFor(offer, "kappa").value("id", "");
        auto start = [&](int ref, const std::string &conversation) {
            box.a->send({{"type", "start"}, {"ref", ref}, {"cwd", box.project}, {"resume", conversation}});
        };
        // The answers with these refs, in whatever order they come.
        auto answers = [&](std::set<int> refs) {
            std::map<int, json> got;
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (got.size() < refs.size() && std::chrono::steady_clock::now() < until) {
                const json m = box.a->next(200);
                if (m.is_object() && m.contains("ref") && m["ref"].is_number() && refs.count(m.value("ref", 0)))
                    got[m.value("ref", 0)] = m;
            }
            return got;
        };
        auto resumed = [&](const std::string &conversation) {
            const std::string args = slurp(box.bin + "/claude.args");
            std::size_t n = 0;
            for (std::size_t at = args.find(conversation); at != std::string::npos; at = args.find(conversation, at + 1))
                ++n;
            return n;
        };

        // Detached, the case seen: `start` right behind `restore`, before the restored `pvai run` can register.
        ::kill(box.daemon.pid(), SIGSTOP);
        box.a->send({{"type", "restore"}, {"ref", 600}, {"dismissRest", false}, {"sessions", json::array({{{"id", kappa}, {"as", "detached"}}})}});
        start(601, "conv-ggg");
        ::kill(box.daemon.pid(), SIGCONT);
        auto got = answers({600, 601});
        check(got[601].value("type", "") == "rejected" && got[601].value("reason", "") == "already-running",
              "start during a detached restore of the conversation is refused: " + got[601].dump());
        check(got[600].value("type", "") == "restored" && got[600]["results"][0].value("ok", false), "the restore goes on: " + got[600].dump());
        const std::string restored = got[600].contains("results") ? got[600]["results"][0].value("session", "") : "";
        check(waitFor([&] { return !sessionIn(box.sessionsNow(), restored).empty(); }), "the restored session registered");
        start(602, "conv-ggg");
        got = answers({602});
        check(got[602].value("reason", "") == "already-running" && got[602].value("session", "") == restored,
              "and afterwards, with its id: " + got[602].dump());
        check(waitFor([&] { return resumed("conv-ggg") > 0; }) && resumed("conv-ggg") == 1, "one claude on it: " + slurp(box.bin + "/claude.args"));

        // What happened: `restore`, then `pvai start DIR -- --resume ID`, which names the conversation in args only.
        const std::string lambda = restorableFor(offer, "lambda").value("id", ""), mu = restorableFor(offer, "mu").value("id", "");
        ::kill(box.daemon.pid(), SIGSTOP);
        box.a->send({{"type", "restore"}, {"ref", 610}, {"dismissRest", false}, {"sessions", json::array({{{"id", lambda}, {"as", "detached"}}})}});
        box.a->send({{"type", "start"}, {"ref", 611}, {"cwd", box.project}, {"args", json::array({"--resume", "conv-hhh"})}});
        ::kill(box.daemon.pid(), SIGCONT);
        got = answers({610, 611});
        check(got[611].value("reason", "") == "already-running", "start with --resume in args during a restore is refused: " + got[611].dump());
        check(got[610].value("type", "") == "restored" && got[610]["results"][0].value("ok", false), "the restore goes on: " + got[610].dump());
        check(waitFor([&] { return resumed("conv-hhh") > 0; }) && resumed("conv-hhh") == 1, "one claude on it: " + slurp(box.bin + "/claude.args"));

        // The reverse order: `start` has the conversation, then `restore` of its restorable.
        ::kill(box.daemon.pid(), SIGSTOP);
        start(620, "conv-iii");
        box.a->send({{"type", "restore"}, {"ref", 621}, {"dismissRest", false}, {"sessions", json::array({{{"id", mu}, {"as", "detached"}}})}});
        ::kill(box.daemon.pid(), SIGCONT);
        got = answers({620, 621});
        const std::string byStart = got[620].value("session", "");
        auto refusedRestore = [&](const json &m) {
            const json r = m.contains("results") ? m["results"][0] : json::object();
            return !r.value("ok", true) && r.value("reason", "") == "already-running" && r.value("session", "") == byStart;
        };
        check(!byStart.empty() && refusedRestore(got[621]), "restore of a conversation a start has taken is refused: " + got[621].dump());
        check(waitFor([&] { return !sessionIn(box.sessionsNow(), byStart).empty(); }), "the started session registered");
        box.a->send({{"type", "restore"}, {"ref", 622}, {"dismissRest", false}, {"sessions", json::array({{{"id", mu}, {"as", "detached"}}})}});
        got = answers({622});
        check(refusedRestore(got[622]), "the restorable stays, and is still refused: " + got[622].dump());
        check(waitFor([&] { return resumed("conv-iii") > 0; }) && resumed("conv-iii") == 1, "one claude on it: " + slurp(box.bin + "/claude.args"));

        // A terminal that is still opening.
        put(box.bin + "/terminal.ignore", "");
        box.a->send({{"type", "restore"}, {"ref", 603}, {"dismissRest", false}, {"sessions", json::array({{{"id", iota}, {"as", "terminal"}}})}});
        start(604, "conv-fff");
        got = answers({603, 604});
        check(got[604].value("reason", "") == "already-running" && !got[604].value("session", "").empty(),
              "start while the restore's terminal opens is refused: " + got[604].dump());
        check(got[603].value("type", "") == "restored", "the restore falls back: " + got[603].dump());
        fs::remove(box.bin + "/terminal.ignore");
        const std::string log = slurp(box.logFile);
        check(log.find("start: claude in " + box.project + ", resume conv-ggg: refused already-running, asked for by owner") != std::string::npos,
              "the refusal is logged: " + log);
    }

    box.stopDaemon();
    box.endWrappers();
    return finish();
}
#endif
