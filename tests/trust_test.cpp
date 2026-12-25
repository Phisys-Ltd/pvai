// Workspace trust of the inbox folder in Claude Code (src/inbox_trust.h):
// reading ~/.claude.json (ancestors, Windows paths, CLAUDE_CONFIG_DIR), the
// reasons to skip, what may be an entry of the inbox, and the one hidden run
// the daemon starts before its first Claude session, against a fake claude.
//
// usage: pvai-trust-test /path/to/pvai
#include "support.h"

#include "inbox.h"
#include "inbox_trust.h"

#include <fstream>
#include <sstream>

using namespace pvai;
using namespace pvai::test;
using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

void writeFile(const std::string &path, const std::string &text, bool executable = false)
{
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream(path) << text;
    if (executable)
        fs::permissions(path, fs::perms::owner_all);
}

std::string readFile(const std::string &path)
{
    std::ifstream in(path);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

int lines(const std::string &path)
{
    const std::string text = readFile(path);
    return static_cast<int>(std::count(text.begin(), text.end(), '\n'));
}

bool waitFor(const std::function<bool()> &done, int ms)
{
    for (int i = 0; i < ms / 50; ++i) {
        if (done())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return done();
}

#ifdef _WIN32
// The fake claude on Windows: CreateProcess cannot start the sh script, so the
// test program copies itself to claude.exe and answers as that (the same trick
// as tests/procctl_win_test.cpp). It does what the script does: --version,
// auth, the trust dialog in the inbox root, otherwise record the arguments and
// stay until the test says stop (bin/claude.stop) or 30 s have passed.
int fakeClaude(int argc, char **argv)
{
    // The pseudo console starts in the OEM code page: without this the UTF-8
    // pointer arrow arrives as other characters and the question is not seen.
    SetConsoleOutputCP(CP_UTF8);
    char self[MAX_PATH];
    GetModuleFileNameA(nullptr, self, MAX_PATH);
    const std::string d = fs::path(self).parent_path().generic_string();
    const std::string first = argc > 1 ? argv[1] : "";
    if (first == "--version") {
        std::printf("2.1.333\n");
        return 0;
    }
    if (first == "auth") {
        std::printf("{\"loggedIn\": true, \"authMethod\": \"claude.ai\"}\n");
        return 0;
    }
    auto stay = [&] {
        for (int i = 0; i < 300 && !fs::exists(d + "/claude.stop"); ++i)
            Sleep(100);
        return 0;
    };
    char buf[PATH_MAX];
    const std::string cwd = ::realpath(".", buf) ? buf : "";
    const std::string suffix = "/.cache/pvai/inbox";
    if (cwd.size() < suffix.size() || cwd.compare(cwd.size() - suffix.size(), suffix.size(), suffix) != 0) {
        std::string line;
        for (int i = 1; i < argc; ++i)
            line += (i > 1 ? " " : "") + std::string(argv[i]);
        std::ofstream(d + "/claude.args", std::ios::app) << line << "\n";
        return stay();
    }
    std::string line;
    for (int i = 1; i < argc; ++i)
        line += (i > 1 ? " " : "") + std::string(argv[i]);
    std::ofstream(d + "/trust.runs", std::ios::app) << line << "\n";
    if (fs::exists(d + "/trust.fail"))
        return 1;
    const bool old = fs::exists(d + "/trust.old");
    if (old)
        std::printf("\033[2J\033[1;1HAccessing workspace:\r\n\r\n\033[4;1H\xe2\x9d\xaf 1. Yes, I trust this folder\r\n  2. No, exit\r\n");
    else
        std::printf("\033[2J\033[1;1HAccessing workspace: Quick safety check\r\n\r\n\033[4;1H\xe2\x9d\xaf No, exit\r\n  Yes, I trust this folder\r\n\r\n Enter to confirm \xc2\xb7 Esc to cancel\r\n");
    std::fflush(stdout);
    // Raw input, so the arrow keys arrive as escape sequences like on a tty.
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(in, &mode))
        SetConsoleMode(in, ENABLE_VIRTUAL_TERMINAL_INPUT);
    std::string typed;
    while (typed.find('\r') == std::string::npos && typed.find('\n') == std::string::npos) {
        char c[64];
        DWORD n = 0;
        if (!ReadFile(in, c, sizeof c, &n, nullptr) || n == 0)
            return 1;
        typed.append(c, n);
    }
    const bool down = typed.find("[B") != std::string::npos;
    if (old ? down : !down)
        return 1;
    std::ofstream(claudeConfigFile()) << json({{"projects", {{cwd, {{"hasTrustDialogAccepted", true}}}}}}).dump();
    return stay();
}
#endif

} // namespace

int main(int argc, char **argv)
{
#ifdef _WIN32
    if (fs::path(argv[0]).filename() == "claude.exe" || fs::path(argv[0]).filename() == "claude")
        return fakeClaude(argc, argv);
#endif
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s /path/to/pvai\n", argv[0]);
        return 2;
    }
    ::signal(SIGPIPE, SIG_IGN);
    const std::string pvai = fs::absolute(argv[1]).string();
    const TestHome home;
    char buf[PATH_MAX];
    const std::string realHome = ::realpath(home.path.c_str(), buf) ? buf : home.path;

    // ---- Parsing: the entry itself, an ancestor, the strict flag, Windows paths.
    {
        const json config = {{"projects",
                              {{"/srv/work", {{"hasTrustDialogAccepted", true}}},
                               {"/srv/other", {{"hasTrustDialogAccepted", false}}},
                               {"/srv/odd", {{"hasTrustDialogAccepted", "true"}}},
                               {"C:/Users/Me/proj", {{"hasTrustDialogAccepted", true}}}}}};
        check(pathTrustedIn(config, "/srv/work"), "the folder itself");
        check(pathTrustedIn(config, "/srv/work/a/b/c"), "an ancestor trusts everything below");
        check(!pathTrustedIn(config, "/srv"), "a child does not trust its parent");
        check(!pathTrustedIn(config, "/srv/other/x"), "false is no trust");
        check(!pathTrustedIn(config, "/srv/odd/x"), "only boolean true counts");
        check(!pathTrustedIn(config, "/srv/workshop"), "a sibling with the same prefix is no ancestor");
        check(pathTrustedIn(config, "C:\\Users\\Me\\proj\\.cache\\pvai\\inbox"), "a Windows path with backslashes");
        check(pathTrustedIn(config, "c:/users/me/proj/x"), "a Windows path: case does not matter");
        check(!pathTrustedIn(config, "C:/Users/Me"), "a Windows parent is not trusted");
        check(pathTrustedIn({{"projects", {{"/", {{"hasTrustDialogAccepted", true}}}}}}, "/any/where"), "the root trusts all");
        check(pathTrustedIn({{"projects", {{"D:/", {{"hasTrustDialogAccepted", true}}}}}}, "D:/a/b"), "a drive root trusts its tree");
        check(!pathTrustedIn(json::array(), "/srv/work") && !pathTrustedIn({{"projects", 3}}, "/srv/work")
                  && !pathTrustedIn(json::object(), "/srv/work"),
              "no projects, wrong shapes: not trusted");
    }

    // ---- The file: CLAUDE_CONFIG_DIR, missing, broken, read only.
    {
        check(claudeConfigFile() == home.path + "/.claude.json", "the config file is ~/.claude.json");
        ::setenv("CLAUDE_CONFIG_DIR", (home.path + "/cc").c_str(), 1);
        check(claudeConfigFile() == home.path + "/cc/.claude.json", "CLAUDE_CONFIG_DIR/.claude.json when it is set");
        ::unsetenv("CLAUDE_CONFIG_DIR");
        check(!inboxTrusted(), "no file: not trusted");
        writeFile(home.path + "/.claude.json", "{ not json");
        check(!inboxTrusted(), "a broken file: not trusted");
        check(readFile(home.path + "/.claude.json") == "{ not json", "and never rewritten");
        const std::string root = inboxRoot();
        writeFile(home.path + "/.claude.json", json({{"projects", {{fs::path(root).parent_path().string(), {{"hasTrustDialogAccepted", true}}}}}}).dump());
        check(inboxTrusted(), "inboxTrusted: an ancestor of the inbox root is trusted");
        fs::remove(home.path + "/.claude.json");
    }

    // ---- When it is skipped.
    {
        const std::string root = inboxRoot();
        check(trustSkipReason(root, home.path).empty(), "a plain inbox below home: no reason to skip");
        check(!trustSkipReason(root, root).empty(), "the inbox root is the home: skipped");
        fs::create_directories(root + "/h/deeper");
        check(!trustSkipReason(root, root + "/h/deeper").empty(), "home below the inbox root: skipped");
        fs::remove_all(root + "/h");
        fs::create_directories(home.path + "/.git");
        check(trustSkipReason(root, home.path).find("git") != std::string::npos, "inside a git repository: skipped");
        fs::remove_all(home.path + "/.git");
        check(trustSkipReason(root, home.path).empty(), "and again fine without it");
    }

    // ---- What may be an entry of the inbox.
    {
        const std::string root = inboxRoot();
        check(inboxDir("wabc").size() > root.size(), "an ordinary session id");
        check(inboxDir(".claude").empty() && inboxDir(".git").empty() && inboxDir(".mcp.json").empty() && inboxDir("..").empty()
                  && inboxDir(".").empty(),
              "no dot entry as a session directory");
        check(inboxDir("CLAUDE.md").empty() && inboxDir("claude.local.md").empty() && inboxDir("CLAUDE.local.md").empty(),
              "no CLAUDE* entry as a session directory");
        check(inboxDir("a\\b").empty() && inboxDir("a/b").empty(), "no separator");
        for (const char *name : {".claude", "..", ".mcp.json", "a/../.git", ".git/hooks", "..\\.claude"}) {
            const std::string clean = sanitizeUploadName(name);
            check(clean.empty() || clean[0] != '.', std::string("sanitized name of ") + name + " is no dot entry: " + clean);
        }
        // The stored name always carries the stamp, so it is never a dot entry or CLAUDE.md.
        {
            ::mkdir((home.path + "/.cache").c_str(), 0700);
            InboxUpload up("wstamp", "CLAUDE.md", 0, bytesSha256(""));
            check(up.open().empty(), "an upload named CLAUDE.md opens");
            const std::string stored = up.name();
            check(!stored.empty() && std::isdigit(static_cast<unsigned char>(stored[0])) && stored != "CLAUDE.md"
                      && stored.find("CLAUDE.md") != 0,
                  "and is stored with the stamp: " + stored);
            InboxUpload dot("wstamp", ".mcp.json", 0, bytesSha256(""));
            check(dot.open().empty() && std::isdigit(static_cast<unsigned char>(dot.name()[0])), "a dot name too: " + dot.name());
            up.abort();
            dot.abort();
        }
        fs::remove_all(root);
    }

    // ---- The hidden run, against a fake claude and a real daemon.
    const std::string bin = realHome + "/bin";
#ifdef _WIN32
    const std::string claude = bin + "/claude.exe";
    {
        char self[MAX_PATH];
        GetModuleFileNameA(nullptr, self, MAX_PATH);
        fs::create_directories(bin);
        fs::copy_file(fs::path(self), fs::path(claude), fs::copy_options::overwrite_existing);
    }
#else
    const std::string claude = bin + "/claude";
    writeFile(claude, R"SH(#!/bin/sh
d=$(dirname "$0")
case "$1" in
--version) echo 2.1.333;;
auth) echo '{"loggedIn": true, "authMethod": "claude.ai"}';;
*) case "$(pwd -P)" in
   */.cache/pvai/inbox)
     echo "$@" >> "$d/trust.runs"
     [ -e "$d/trust.fail" ] && exit 1
     if [ -e "$d/trust.old" ]; then
       printf '\033[2J\033[1;1HAccessing workspace:\r\n\r\n\033[4;1H\342\235\257 1. Yes, I trust this folder\r\n  2. No, exit\r\n'
       read x; case "$x" in *'[B'*) exit 1;; esac
     else
       printf '\033[2J\033[1;1HAccessing workspace: Quick safety check\r\n\r\n\033[4;1H\342\235\257 No, exit\r\n  Yes, I trust this folder\r\n\r\n Enter to confirm \302\267 Esc to cancel\r\n'
       read x; case "$x" in *'[B'*) ;; *) exit 1;; esac
     fi
     printf '{"projects":{"%s":{"hasTrustDialogAccepted":true}}}' "$(pwd -P)" > "$HOME/.claude.json"
     exec sleep 30;;
   *) echo "$@" >> "$d/claude.args"; exec sleep 30;;
   esac;;
esac
)SH",
              true);
#endif
    ::setenv("PVAI_CLAUDE", claude.c_str(), 1);
    ::setenv("PVAI_INBOX_TRUST", "1", 1); // whichever daemon answers is the one under test
    ::unsetenv(kEnvId);
    const std::string project = realHome + "/proj";
    fs::create_directories(project);
    const std::string runs = bin + "/trust.runs", started = bin + "/claude.args", config = home.path + "/.claude.json";

    // One daemon, two sessions started: returns when both reached the fake claude.
    auto startTwo = [&](const std::string &what) {
        const int port = freePortPair();
        DaemonProcess daemon;
        daemon.start(pvai, port, 500, true, {{"PVAI_INBOX_TRUST", "1"}});
        LineClient app;
        app.send({{"type", "hello"}, {"client", "test-trust"}, {"version", "0"}});
        app.next("welcome");
        app.send({{"type", "start"}, {"ref", 1}, {"assistant", "claude"}, {"cwd", project}});
        check(waitFor([&] { return lines(started) >= 1; }, 40000), what + ": the first session starts");
        app.send({{"type", "start"}, {"ref", 2}, {"assistant", "claude"}, {"cwd", project}});
        check(waitFor([&] { return lines(started) >= 2; }, 15000), what + ": the second session starts");
        check(readFile(started).find("--add-dir " + inboxRoot()) != std::string::npos, what + ": sessions still get --add-dir");
        // The sessions' wrappers end before the daemon does: a wrapper that
        // outlives its daemon starts a new one (with this process's environment), which
        // would then answer the next scenario in place of its own daemon.
#ifdef _WIN32
        writeFile(bin + "/claude.stop", ""); // the stand-ins leave on their own
#else
        (void)std::system(("pkill -f -- '" + bin + "/claude' >/dev/null 2>&1").c_str());
#endif
        // The daemon's own word that they are gone.
        check(!app.next("sessions", [](const json &m) { return !m.value("sessions", json::array()).empty(); }, 10000).empty(),
              what + ": the sessions were listed");
        check(!app.next("sessions", [](const json &m) { return m.value("sessions", json::array()).empty(); }, 10000).empty(),
              what + ": and are gone before the daemon stops");
#ifdef _WIN32
        fs::remove(bin + "/claude.stop");
#endif
        daemon.stop();
    };
    auto reset = [&] {
        fs::remove(runs);
        fs::remove(started);
    };

    // Untrusted: one run in the inbox root, trust written by the fake Claude Code, the sessions follow.
    reset();
    startTwo("untrusted");
    check(lines(runs) == 1, "untrusted: exactly one trust run: " + std::to_string(lines(runs)));
    check(readFile(runs) == "\n", "the trust run starts Claude Code with no arguments, no prompt: [" + readFile(runs) + "]");
    check(pathTrusted(config, inboxRoot()), "untrusted: the inbox root is trusted afterwards");
    const json written = json::parse(readFile(config), nullptr, false);
    check(written.is_object() && written["projects"].contains(inboxRoot()), "the entry is the canonical inbox root: " + readFile(config));

    // The older dialog, "Yes" preselected: Return alone answers it (Down would say no).
    reset();
    fs::remove(config);
    writeFile(bin + "/trust.old", "");
    startTwo("old dialog");
    check(lines(runs) == 1 && pathTrusted(config, inboxRoot()), "old dialog: trusted by Return alone");
    fs::remove(bin + "/trust.old");

    // Trusted: no run at all.
    reset();
    startTwo("trusted");
    check(!fs::exists(runs), "trusted: no trust run");

    // The run fails: once per daemon, the sessions start anyway.
    reset();
    fs::remove(config);
    writeFile(bin + "/trust.fail", "");
    startTwo("failing");
    check(lines(runs) == 1, "failing: one run, no retry loop: " + std::to_string(lines(runs)));
    check(!pathTrusted(config, inboxRoot()), "failing: nothing trusted");
    fs::remove(bin + "/trust.fail");

    // Inside a git repository: skipped.
    reset();
    fs::remove(config);
    fs::create_directories(home.path + "/.git");
    startTwo("git");
    check(!fs::exists(runs), "inside a git repository: no trust run");
    check(!pathTrusted(config, inboxRoot()), "git: nothing trusted");
    // A trusted ancestor inside a git repository: already covered, no run.
    reset();
    writeFile(config, json({{"projects", {{home.path, {{"hasTrustDialogAccepted", true}}}}}}).dump());
    startTwo("git, trusted");
    check(!fs::exists(runs), "trusted ancestor inside a git repository: no trust run");
    fs::remove_all(home.path + "/.git");

    return finish();
}
