// Ended conversations, forget, start and resume without a login, restart in place, versions and updates,
// and the hooks pvai run puts in place.
//
// usage: pvai-session-conversations-test /path/to/pvai
#include "session_support.h"

using namespace pvai;
using namespace pvai::test;

int main(int argc, char **argv)
{
    if (argc == 3 && std::string(argv[1]) == "--fake-kimi")
        return relay(argv[2]);
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s /path/to/pvai\n", argv[0]);
        return 2;
    }
    Fixture fixture(argv[0], argv[1], {false, false});
    FIXTURE_NAMES
    json list, started;

    // The terminal session the checks below work on.
    LineClient wrapper;
    json term = startTerm(wrapper, a, project);

    // Ended Claude conversations: titles, no command-only ones, not the
    // running one.
    a.send({{"type", "conversations"}, {"assistant", "claude"}, {"cwd", project}});
    list = a.next("conversations");
    const json found = list.value("conversations", json());
    check(found.size() == 1 && found[0].value("id", "") == "c0ffee00-1111-2222-3333-444455556666"
              && found[0].value("title", "") == "Erste Frage hier" && found[0].value("at", 0LL) > 0,
          "claude conversations: " + found.dump());
    check(welcome.value("forget", false) && welcome.value("model", false), "welcome.forget and welcome.model");
    // forget: deletes an ended conversation and what lies beside it.
    writeFile(transcripts + "/feedface-2222-3333-4444-555566667777.jsonl", userLine("Weg damit"));
    writeFile(transcripts + "/feedface-2222-3333-4444-555566667777/subagents/agent-1.jsonl", userLine("sub"));
    a.send({{"type", "forget"}, {"ref", 50}, {"assistant", "claude"}, {"cwd", project}, {"id", "feedface-2222-3333-4444-555566667777"}});
    json forgotten = a.next("forgotten");
    check(forgotten.value("ref", 0) == 50 && forgotten.value("id", "") == "feedface-2222-3333-4444-555566667777", "forgotten: " + forgotten.dump());
    check(!fs::exists(transcripts + "/feedface-2222-3333-4444-555566667777.jsonl") && !fs::exists(transcripts + "/feedface-2222-3333-4444-555566667777"),
          "the transcript and its folder are gone");
    a.send({{"type", "forget"}, {"ref", 51}, {"assistant", "claude"}, {"cwd", project}, {"id", "running-1"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 51; }).value("reason", "") == "running", "not a running one");
    check(fs::exists(transcripts + "/running-1.jsonl"), "which stays");
    a.send({{"type", "forget"}, {"ref", 52}, {"assistant", "claude"}, {"cwd", project}, {"id", "../../etc/passwd"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 52; }).value("reason", "") == "unknown-conversation", "a bad id");
    a.send({{"type", "forget"}, {"ref", 53}, {"assistant", "codex"}, {"cwd", project}, {"id", "t-arch"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 53; }).value("reason", "") == "not-supported", "Codex: not yet");
    // No login on this host (the cached `claude auth status`), no token: the start is refused, and nothing is run for it.
    // Once the daemon has that answer: before it, a start goes ahead.
    for (int i = 0; i < 100; ++i) {
        LineClient probe;
        probe.send(app());
        const json assistants = probe.next("welcome").value("assistants", json::array());
        if (!assistants.empty() && assistants[0].value("name", "") == "claude" && assistants[0].value("loggedIn", json()) == false)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    fs::remove(bin + "/claude.calls");
    a.send({{"type", "start"}, {"ref", 1200}, {"assistant", "claude"}, {"cwd", project}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 1200; }).value("reason", "") == "not-logged-in",
          "claude without a login: rejected not-logged-in");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    check(readFile(bin + "/claude.calls").empty(), "and no claude (not even a status run) was started for it");
    a.send({{"type", "login"}, {"ref", 1201}, {"assistant", "claude"}});
    a.next("login", [](const json &m) { return m.value("assistant", "") == "claude" && m.value("state", "") == "code-needed"; }, 6000);
    a.send({{"type", "login-code"}, {"ref", 1202}, {"assistant", "claude"}, {"code", "good#s1"}});
    check(!a.next("login", [](const json &m) { return m.value("assistant", "") == "claude" && m.value("state", "") == "done"; }, 6000).empty(), "claude logs in");
    check(!a.next("assistants", [](const json &m) {
              const json list = m.value("assistants", json::array());
              return !list.empty() && list[0].value("loggedIn", json()) == true;
          }, 6000).empty(), "assistants: loggedIn true");
    a.send({{"type", "start"}, {"ref", 15}, {"assistant", "claude"}, {"cwd", project}, {"resume", "../../etc/passwd"}});
    check(a.next("rejected").value("reason", "") == "unknown-conversation", "a bad id is unknown-conversation");
    a.send({{"type", "start"}, {"ref", 16}, {"assistant", "claude"}, {"cwd", project}, {"resume", "c0ffee00-1111-2222-3333-444455556666"}});
    started = a.next("started");
    const std::string resumed = started.value("session", "");
    check(!resumed.empty(), "resume a claude conversation");
    json detached = waitSession(a, resumed, [](const json &) { return true; }, 5000);
    check(detached.value("detached", false), "a detached wrapper registers: " + detached.dump());
    for (int i = 0; i < 50 && readFile(bin + "/claude.args").empty(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    check(readFile(bin + "/claude.args").find("--resume c0ffee00-1111-2222-3333-444455556666") != std::string::npos,
          "claude runs with --resume: " + readFile(bin + "/claude.args"));
    a.send({{"type", "stop"}, {"ref", 17}, {"session", resumed}});
    check(!a.next("stopping").empty(), "a detached session stops");
    check(waitGone(resumed), "and leaves the list");

    fs::remove(bin + "/claude.args");
    a.send({{"type", "start"}, {"ref", 19}, {"assistant", "claude"}, {"cwd", project}, {"args", {"--model", "opus", "--continue"}}});
    const std::string fresh2 = a.next("started").value("session", "");
    check(!waitSession(a, fresh2, [](const json &s) { return !s.value("restartable", true); }, 5000).empty(),
          "not restartable before Claude Code's session id is known");
    // The fake claude must have written its arguments before the restart
    // ends it (macOS starts it slower than the hook below arrives).
    for (int i = 0; i < 50 && readFile(bin + "/claude.args").empty(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    hook(fresh2, {{"hook_event_name", "SessionStart"}, {"session_id", "sess-1"}, {"source", "startup"}});
    check(!waitSession(a, fresh2, [](const json &s) { return s.value("restartable", false) && s.value("state", "") == "idle"; }).empty(),
          "restartable once it is");
    hook(fresh2, {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "x"}});
    a.send({{"type", "restart"}, {"ref", 20}, {"session", fresh2}});
    check(a.next("rejected").value("reason", "") == "busy", "not during a turn");
    hook(fresh2, {{"hook_event_name", "Stop"}, {"last_assistant_message", "ok"}});
    // A restart resumes only a conversation Claude Code has written.
    writeFile(transcripts + "/sess-1.jsonl", userLine("x"));
    a.send({{"type", "restart"}, {"ref", 21}, {"session", fresh2}});
    check(a.next("restarting").value("session", "") == fresh2, "restarting");
    check(!waitSession(a, fresh2, [](const json &s) { return s.value("state", "") == "starting"; }).empty(), "starting again");
    std::string args;
    for (int i = 0; i < 50 && args.find("--resume sess-1") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        args = readFile(bin + "/claude.args");
    }
    // pvai run adds --add-dir (the inbox, for uploaded files) last; a resume goes after it.
    const std::string addDir = "--add-dir " + realHome + "/.cache/pvai/inbox";
    check(args == "--model opus --continue " + addDir + "\n--model opus " + addDir + " --resume sess-1\n",
          "the same arguments plus --add-dir, --continue gives way to --resume: " + args);
    check(fs::is_directory(home + "/.cache/pvai/inbox"), "pvai run creates the inbox root");
    hook(fresh2, {{"hook_event_name", "SessionStart"}, {"session_id", "sess-1"}, {"source", "resume"}});
    check(!waitSession(a, fresh2, [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "idle again with the same id");
    a.send({{"type", "stop"}, {"ref", 22}, {"session", fresh2}});
    check(!a.next("sessions", [&](const json &m) { return sessionIn(m, fresh2).empty(); }, 5000).empty(), "and it still stops");

    // A stop right after `started`, before the wrapper has registered: the
    // stop wins. It is answered, and the late wrapper is told to end, so the
    // session never shows up and Claude Code never runs.
    fs::remove(bin + "/claude.args");
    a.send({{"type", "start"}, {"ref", 23}, {"assistant", "claude"}, {"cwd", project}});
    const std::string early = a.next("started", [](const json &m) { return m.value("ref", 0) == 23; }).value("session", "");
    check(!early.empty(), "a session is started");
    a.send({{"type", "stop"}, {"ref", 24}, {"session", early}});
    check(a.next("stopping", [&](const json &m) { return m.value("ref", 0) == 24; }).value("session", "") == early, "a stop before the wrapper registered is answered");
    check(a.next("sessions", [&](const json &m) { return !sessionIn(m, early).empty(); }, 3000).empty(), "the late wrapper does not bring the session back");
    check(readFile(bin + "/claude.args").empty(), "and Claude Code never ran for it");

    // 0.5.61: a detached session under an older pvai run: the restart ends
    // that wrapper, and one of the installed pvai takes over the same id
    // and conversation.
    fs::remove(bin + "/claude.args");
    {
        LineClient old;
        old.send({{"type", "register"}, {"claudePid", 4242}, {"version", "0.5.56"}, {"id", "wold"}, {"cwd", project}, {"label", "old"},
                  {"detached", true}, {"restart", true}, {"verify", true}});
        hook("wold", {{"hook_event_name", "SessionStart"}, {"session_id", "c0ffee00-1111-2222-3333-444455556666"}, {"source", "startup"}});
        check(!waitSession(a, "wold", [](const json &s) {
                  return s.value("state", "") == "idle" && s.value("stale", false) && s.value("restartable", false);
              }).empty(), "stale: a detached session under pvai run 0.5.56");
        a.send({{"type", "restart"}, {"ref", 23}, {"session", "wold"}});
        check(a.next("restarting").value("session", "") == "wold", "stale: restarting");
        check(!old.next("terminate").empty(), "stale: the old wrapper is ended, not asked to restart claude");
    } // it goes
    json taken = waitSession(a, "wold", [](const json &s) { return s.value("wrapperVersion", "") == kVersion; }, 5000);
    check(taken.value("detached", false) && taken.value("label", "") == "old",
          "stale: a pvai run of this version takes the same id: " + taken.dump());
    std::string oldArgs;
    for (int i = 0; i < 50 && oldArgs.empty(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        oldArgs = readFile(bin + "/claude.args");
    }
    check(oldArgs.find("--resume c0ffee00-1111-2222-3333-444455556666") != std::string::npos,
          "stale: with the same conversation: " + oldArgs);
    a.send({{"type", "stop"}, {"ref", 24}, {"session", "wold"}});
    check(waitGone("wold"), "stale: the new one stops");

    // A newer wrapper (the daemon not restarted yet) is not replaced by the older program: it restarts inside.
    {
        LineClient newer;
        newer.send({{"type", "register"}, {"claudePid", 4242}, {"version", "99.0.0"}, {"id", "wnew"}, {"cwd", project}, {"label", "newer"},
                    {"detached", true}, {"restart", true}, {"verify", true}});
        hook("wnew", {{"hook_event_name", "SessionStart"}, {"session_id", "c0ffee00-1111-2222-3333-555566667777"}, {"source", "startup"}});
        check(!waitSession(a, "wnew", [](const json &s) { return s.value("state", "") == "idle" && s.value("restartable", false); }).empty(),
              "a detached session under a newer pvai run");
        a.send({{"type", "restart"}, {"ref", 25}, {"session", "wnew"}});
        check(a.next("restarting").value("session", "") == "wnew", "newer: restarting");
        check(!newer.next("restart").empty(), "newer: the wrapper is asked to restart claude, not ended");
    }
    check(waitGone("wnew"), "newer: it goes with its wrapper");

    // ---- Versions and updates.
    a.send({{"type", "update"}, {"ref", 20}});
    json updated = a.next("updated", {}, 10000);
    check(updated.value("ref", 0) == 20, "update answers updated");
    check(updated.value("changed", json()) == json({{"claude", {"1.0.0", "2.0.0"}}}), "changed: " + updated.value("changed", json()).dump());
    check(updated.value("errors", json()) == json({{"codex", "npm ERR! needs root"}}), "errors: " + updated.value("errors", json()).dump());
    check(updated.value("installed", json()) == json({{"claude", "2.0.0"}, {"codex", "5.5.5"}, {"kimi", "2.4.1"}}),
          "installed after the update");
    a.send({{"type", "start"}, {"ref", 21}, {"assistant", "gemini"}, {"cwd", project}});
    check(a.next("rejected").value("reason", "") == "unknown-assistant", "an unknown assistant is refused");
    a.send({{"type", "conversations"}, {"assistant", "gemini"}, {"cwd", project}});
    check(a.next("conversations").value("conversations", json()) == json::array(), "and has no conversations");

    // ---- Hooks: pvai run puts them in place, once.
    auto shell = [](const std::string &command) { return runCommand(command + " </dev/null", false).out; };
    const std::string settings = home + "/.claude/settings.json";
    writeFile(settings, R"({"model": "opus", "statusLine": {"type": "command", "command": "my-line"}})");
    const std::string claudeJson = home + "/.claude.json";
    writeFile(claudeJson, R"({"theme": "light", "projects": {"/x": {}}})");
    std::string out = shell(g_pvai + " run -- claude --version");
    const json onboarded = json::parse(readFile(claudeJson), nullptr, false);
    check(onboarded.is_object() && onboarded.value("hasCompletedOnboarding", false) && onboarded.value("theme", "") == "light"
              && onboarded.contains("projects"),
          "pvai run marks onboarding done and keeps the existing keys: " + onboarded.dump());
    fs::remove(claudeJson);
    shell(g_pvai + " run -- claude --version");
    const json created = json::parse(readFile(claudeJson), nullptr, false);
    check(created.is_object() && created.value("hasCompletedOnboarding", false) && created.value("theme", "") == "dark",
          "a missing .claude.json is created with onboarding done and theme dark: " + created.dump());
    check(out.find("hooks and status line") != std::string::npos && out.find("(Claude Code)") != std::string::npos,
          "pvai run writes missing hooks, then runs claude: " + out);
    const json written = json::parse(readFile(settings), nullptr, false);
    check(written.is_object() && written.value("model", "") == "opus" && sub(written, "hooks").size() == 6 && sub(written, "hooks").contains("StopFailure")
              && sub(written, "statusLine").value("command", "") == "'" + g_pvai + "' statusline --chain 'my-line'",
          "the rest of the file stays, the own status line is chained: " + written.dump());
    out = shell(g_pvai + " run -- claude --version");
    check(out.find("hooks and status line") == std::string::npos, "a second run leaves the file alone: " + out);
    check(shell(g_pvai + " install-hooks").find("in place") != std::string::npos, "install-hooks says they are in place");
    out = shell(g_pvai + " uninstall-hooks");
    const json removed = json::parse(readFile(settings), nullptr, false);
    check(removed == json::parse(R"({"model": "opus", "statusLine": {"type": "command", "command": "my-line"}})"),
          "uninstall-hooks removes them and restores the chained status line: " + out + removed.dump());
    check(shell(g_pvai + " uninstall-hooks").find("no pvai hooks") != std::string::npos,
          "a second uninstall-hooks leaves the file alone");

#ifndef _WIN32
    // ---- One process per conversation: `start` with `resume` while it starts or runs.
    {
        const std::string conversation = "a1a1a1a1-1111-2222-3333-444455556666";
        writeFile(transcripts + "/" + conversation + ".jsonl", userLine("einmal nur"));
        auto start = [&](int ref, json args = json::array()) {
            a.send({{"type", "start"}, {"ref", ref}, {"assistant", "claude"}, {"cwd", project}, {"label", "dup"},
                    {"resume", conversation}, {"args", args}});
        };
        auto answer = [&](const char *type, int ref) {
            return a.next(type, [ref](const json &m) { return m.value("ref", 0) == ref; }, 10000);
        };
        auto refused = [&](int ref, const std::string &session, const std::string &what) {
            const json m = answer("rejected", ref);
            check(m.value("reason", "") == "already-running" && m.value("session", "") == session, what + ": " + m.dump());
        };
        auto launched = [&] {
            const std::string args = readFile(bin + "/claude.args");
            std::size_t n = 0;
            for (std::size_t at = args.find(conversation); at != std::string::npos; at = args.find(conversation, at + 1))
                ++n;
            return n;
        };
        // A session is registered before its claude has written its arguments (macOS starts it slower).
        auto waitArgs = [&](const std::string &text) {
            for (int i = 0; i < 100 && readFile(bin + "/claude.args").find(text) == std::string::npos; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        };
        auto stop = [&](int ref, const std::string &session) {
            a.send({{"type", "stop"}, {"ref", ref}, {"session", session}});
            check(waitGone(session), "ended: " + session);
        };
        // Both are in the daemon's buffer before it reads: no `pvai run` can register in between.
        ::kill(daemon.pid(), SIGSTOP);
        start(500);
        start(501);
        ::kill(daemon.pid(), SIGCONT);
        const std::string first = answer("started", 500).value("session", "");
        check(!first.empty(), "the first start of a conversation goes through");
        refused(501, first, "a second start directly after it is refused");
        check(!waitSession(a, first, [](const json &) { return true; }, 10000).empty(), "its pvai run registered");
        start(502);
        refused(502, first, "registered, no hook yet: still refused");
        hook(first, {{"hook_event_name", "SessionStart"}, {"session_id", conversation}, {"source", "resume"}});
        check(!waitSession(a, first, [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "the resumed session is idle");
        start(503);
        refused(503, first, "a live session on the conversation: refused");
        waitArgs(conversation);
        check(launched() == 1, "one claude on the conversation: " + readFile(bin + "/claude.args"));

        start(504, json::array({"--fork-session"}));
        const std::string fork = answer("started", 504).value("session", "");
        check(!fork.empty() && fork != first, "--fork-session makes a new conversation and is not refused");
        check(!waitSession(a, fork, [](const json &) { return true; }, 10000).empty(), "the fork registered");
        stop(505, fork);

        stop(506, first);
        start(507);
        const std::string next = answer("started", 507).value("session", "");
        check(!next.empty() && next != first, "after the session ended the conversation can be resumed");
        check(!waitSession(a, next, [](const json &) { return true; }, 10000).empty(), "and registers");
        // Ended without ever reporting its conversation: free at once too.
        stop(508, next);
        start(509);
        const std::string last = answer("started", 509).value("session", "");
        check(!last.empty(), "and again after one that ended without a hook");
        check(!waitSession(a, last, [](const json &) { return true; }, 10000).empty(), "registers");
        stop(510, last);

        // The conversation as an argument only, as `pvai start DIR -- --resume ID` sends it.
        const std::string named = "b2b2b2b2-1111-2222-3333-444455556666";
        auto startArgs = [&](int ref, json args) {
            a.send({{"type", "start"}, {"ref", ref}, {"cwd", project}, {"label", "argdup"}, {"args", args}});
        };
        ::kill(daemon.pid(), SIGSTOP);
        startArgs(511, json::array({"--resume", named}));
        startArgs(512, json::array({"--resume", named}));
        startArgs(513, json::array({"--resume=" + named}));
        startArgs(514, json::array({"-r", named}));
        ::kill(daemon.pid(), SIGCONT);
        const std::string byArgs = answer("started", 511).value("session", "");
        check(!byArgs.empty(), "a start with --resume in args goes through");
        refused(512, byArgs, "a second with --resume ID in args is refused");
        refused(513, byArgs, "also with --resume=ID");
        refused(514, byArgs, "also with -r ID");
        check(!waitSession(a, byArgs, [](const json &) { return true; }, 10000).empty(), "registers");
        a.send({{"type", "start"}, {"ref", 515}, {"cwd", project}, {"resume", named}});
        check(answer("rejected", 515).value("reason", "") != "", "and with the resume field it is refused too");
        waitArgs(named);
        const std::string calls = readFile(bin + "/claude.args");
        const std::size_t at = calls.find(named);
        check(at != std::string::npos && calls.find(named, at + 1) == std::string::npos, "one claude, the argument not doubled: " + calls);
        stop(516, byArgs);
        check(readFile(daemonLog).find("start: claude (argdup) in " + project + ", resume " + named + ": asked for by owner") != std::string::npos,
              "the log names the conversation from args");

        const std::string log = readFile(daemonLog);
        const std::string line = "start: claude (dup) in " + project + ", resume " + conversation;
        check(log.find(line + ": asked for by owner") != std::string::npos, "the log says who asked for a start");
        check(log.find("start: claude (dup): session " + first) != std::string::npos, "and which session it became");
        check(log.find(line + ": refused already-running, asked for by owner") != std::string::npos, "and a refusal");
        check(log.find("start: gemini in " + project + ": refused unknown-assistant, asked for by owner") != std::string::npos,
              "also one before the backend is asked");
    }
#endif

    daemon.stop();
    return finish();
}
