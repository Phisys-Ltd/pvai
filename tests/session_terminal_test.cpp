// Claude in a terminal (fake wrapper and hooks): prompts, permission dialogs, force-stop, screen dialogs,
// model and effort switches, nested Claude Code, a wrapper that verifies.
//
// usage: pvai-session-terminal-test /path/to/pvai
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
    Fixture fixture(argv[0], argv[1], {true, false});
    FIXTURE_NAMES
    FIXTURE_CODEX
    json say;

    // ---- Claude in a terminal: a fake wrapper and hooks.
    LineClient wrapper;
    wrapper.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wterm"}, {"cwd", project}, {"label", "term"}});
    // (An old wrapper: no `restart` in its registration.)
    check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "starting"; }).empty(), "a wrapper registers, starting");
    hook("wterm", {{"hook_event_name", "SessionStart"}, {"session_id", "running-1"}, {"source", "startup"}});
    json term = waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; });
    check(term.value("assistant", "") == "claude" && !term.value("detached", true) && term.value("claudeSession", "") == "running-1",
          "SessionStart makes it idle: " + term.dump());
    check(!term.value("restartable", true), "an old wrapper's session is not restartable");
    a.send({{"type", "prompt"}, {"ref", 10}, {"session", "wterm"}, {"text", "one"}});
    check(wrapper.next("type").value("text", "") == "one", "the first prompt is typed");
    a.send({{"type", "prompt"}, {"ref", 11}, {"session", "wterm"}, {"text", "two"}, {"voice", true}});
    check(a.next("accepted", [](const json &m) { return m.value("ref", 0) == 11; }).value("delivery", "") == "queued", "the second waits");
    hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "one"}});
    hook("wterm", {{"hook_event_name", "Stop"}, {"last_assistant_message", "Done.\n\xF0\x9F\x94\x8A Fertig."}});
    say = a.next("say", [](const json &m) { return m.value("session", "") == "wterm"; });
    check(say.value("text", "") == "Fertig." && say.value("voice", false), "a typed turn with a 🔊 line: it is said, voice=true");
    check(wrapper.next("type").value("text", "") == "\xF0\x9F\x8E\x99 two", "then the queued, spoken prompt goes in with 🎙");
    hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "\xF0\x9F\x8E\x99 two"}});
    hook("wterm", {{"hook_event_name", "PermissionRequest"}, {"tool_name", "Bash"},
                   {"tool_input", {{"command", "git push"}, {"description", "Push the branch"}}}});
    json asked = a.next("attention");
    check(asked.value("kind", "") == "permission" && asked.value("text", "") == "Bash: git push",
          "PermissionRequest asks the owner: " + asked.dump());
    hook("wterm", {{"hook_event_name", "Notification"}, {"notification_type", "permission_prompt"}, {"message", "Claude needs your permission"}});
    check(!waitSession(a, "wterm", [](const json &s) {
              return s.value("dialog", json()) == "permission"
                  && s.value("dialogInfo", json()) == json({{"tool", "Bash"}, {"text", "git push"}, {"description", "Push the branch"},
                                                             {"message", "Claude needs your permission"}});
          }).empty(), "the Notification after it adds its words to dialogInfo");
    check(a.next("attention", {}, 500).empty(), "and asks no second time");
    a.send({{"type", "answer"}, {"ref", 12}, {"session", "wterm"}, {"choice", "allow"}});
    check(wrapper.next("keys").value("data", "") == "\r", "allow is Return");
    a.send({{"type", "stop"}, {"ref", 13}, {"session", "wterm"}});
    check(a.next("rejected").value("reason", "") == "not-detached", "a terminal session is the owner's to end");

#ifndef _WIN32 // fork, /bin/sleep and /bin/sh; Windows: tests/procctl_win_test.cpp
    // ---- `stop` with `force`: only processes this test spawned, found by the daemon's own record.
    {
        const std::string tools = home + "/force-tools";
        copyProgram("/bin/sleep", tools + "/pvaiw");   // stands for a pvai wrapper
        copyProgram("/bin/sleep", tools + "/claude");  // stands for Claude Code
        copyProgram("/bin/sleep", tools + "/codex");   // stands for a codex TUI
        copyProgram("/bin/sleep", tools + "/stranger");
        #ifdef __APPLE__
        copyProgram("/bin/bash", tools + "/pvaish"); // macOS's /bin/sh execs /bin/bash, which would show as the program
#else
        copyProgram("/bin/sh", tools + "/pvaish");   // a wrapper with a child: renamed to pvaiw below
#endif
        fs::create_directories(tools + "/sh");
        fs::rename(tools + "/pvaish", tools + "/sh/pvaiw");
        std::vector<pid_t> spawned;
        auto track = [&](pid_t pid) {
            spawned.push_back(pid);
            return pid;
        };
        auto registerWrapper = [&](LineClient &w, const std::string &id, pid_t pid) {
            w.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", id}, {"cwd", project}, {"label", id}, {"pid", static_cast<long long>(pid)}});
            return waitSession(a, id, [](const json &) { return true; });
        };

        // 1. A wrapper that ends on terminate: the session shows pid, startedAt, killable.
        const pid_t p1 = track(spawnProgram(tools + "/pvaiw", {"1000"}, false));
        const auto start1 = proc::startOf(p1);
        auto w1p = std::make_unique<LineClient>();
        LineClient &w1 = *w1p;
        json f1 = registerWrapper(w1, "force-1", p1);
        check(f1.value("pid", 0) == p1 && f1.value("killable", false) && start1 && f1.value("startedAt", 0LL) == start1->startedAt && !f1.value("stoppable", true),
              "a terminal Claude session: pid, startedAt, killable (not stoppable): " + f1.dump());
        a.send({{"type", "stop"}, {"ref", 70}, {"session", "force-1"}, {"pid", 1}});
        check(a.next("rejected").value("reason", "") == "not-detached", "plain stop of a terminal session is still not-detached");
        a.send({{"type", "stop"}, {"ref", 71}, {"session", "force-1"}, {"force", true}, {"pid", 1}});
        const json stopping = a.next("stopping");
        check(stopping.value("force", false) && stopping.value("session", "") == "force-1" && stopping.value("ref", 0) == 71, "force: stopping with force: " + stopping.dump());
        check(!w1.next("terminate").empty(), "the wrapper is told to terminate first");
        check(!processGone(p1), "the process is not signalled at once");
        w1p.reset();
        check(!a.next("sessions", [](const json &m) { return sessionIn(m, "force-1").empty(); }).empty(), "the session ends with its wrapper");
        check(processGone(p1, 5000), "a wrapper that is still there after 3 s gets SIGTERM and ends");

        // 2. A wrapper that ignores terminate and SIGTERM, with its Claude child: SIGTERM, then SIGKILL for both.
        const pid_t p2 = track(spawnProgram(tools + "/sh/pvaiw", {"-c", "trap '' TERM; " + tools + "/claude 1000 & wait"}, true));
        pid_t kid = 0;
        for (int i = 0; i < 50 && !kid; ++i) {
            for (const pid_t c : proc::childrenOf(p2))
                kid = c;
            if (!kid)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        check(kid > 0, "the fake wrapper has a Claude child");
        auto w2p = std::make_unique<LineClient>();
        LineClient &w2 = *w2p;
        registerWrapper(w2, "force-2", p2);
        a.send({{"type", "stop"}, {"ref", 72}, {"session", "force-2"}, {"force", true}});
        check(!a.next("stopping").empty(), "force on a wrapper that ignores everything");
        check(!w2.next("terminate").empty(), "terminate first");
        check(!processGone(p2, 4200) && !processGone(kid), "after SIGTERM (ignored) both still live");
        check(processGone(p2, 6000), "SIGKILL ends the wrapper");
        check(processGone(kid, 2000), "and its Claude child");
        w2p.reset();

        // 3. Another start time (a reused pid): no signal, not-verified, the session stays.
        const pid_t p3 = track(spawnProgram(tools + "/pvaiw", {"1000"}, false));
        auto w3p = std::make_unique<LineClient>();
        LineClient &w3 = *w3p;
        registerWrapper(w3, "force-3", p3);
        a.send({{"type", "testSkewStart"}, {"ref", 73}, {"session", "force-3"}});
        a.next("testArmed");
        a.send({{"type", "stop"}, {"ref", 74}, {"session", "force-3"}, {"force", true}});
        const json skewed = a.next("rejected");
        check(skewed.value("reason", "") == "not-verified", "another start time: not-verified: " + skewed.dump());
        a.send({{"type", "stop"}, {"ref", 80}, {"session", "force-3"}, {"force", true}});
        check(a.next("rejected").value("reason", "") == "not-verified" && !processGone(p3, 500), "no signal, and the session stays (asked twice)");
        check(readFile(daemonLog).find("identity mismatch") != std::string::npos, "the mismatch is logged");

        // 4. A pid that is no wrapper is never recorded: not killable, not-supported.
        const pid_t p4 = track(spawnProgram(tools + "/stranger", {"1000"}, false));
        LineClient w4;
        json f4 = registerWrapper(w4, "force-4", p4);
        check(f4.value("pid", json()).is_null() && !f4.value("killable", true), "a pid that runs another program is no pid: " + f4.dump());
        a.send({{"type", "stop"}, {"ref", 75}, {"session", "force-4"}, {"force", true}});
        check(a.next("rejected").value("reason", "") == "not-supported", "so force is not-supported");
        check(!processGone(p4, 300), "and the stranger lives");

        // 5. The wrapper is gone: gone, and the session is dropped.
        const pid_t p5 = track(spawnProgram(tools + "/pvaiw", {"1000"}, false));
        LineClient w5;
        registerWrapper(w5, "force-5", p5);
        ::kill(p5, SIGKILL);
        check(processGone(p5, 3000), "the fake wrapper died");
        a.send({{"type", "stop"}, {"ref", 76}, {"session", "force-5"}, {"force", true}});
        const json vanished = a.next("rejected");
        check(vanished.value("reason", "") == "gone", "a pid that no longer exists: gone: " + vanished.dump());
        check(!a.next("sessions", [](const json &m) { return sessionIn(m, "force-5").empty(); }).empty(), "and the session is dropped");

        // 6. A Codex TUI: only that process, SIGTERM then SIGKILL; a detached thread is not-supported.
        const pid_t p6 = track(spawnProgram(tools + "/codex", {"1000"}, false));
        {
            LineClient tui;
            tui.send({{"type", "attach"}, {"assistant", "codex"}, {"cwd", "/tmp"}, {"resume", "t-force"}, {"pid", static_cast<long long>(p6)}});
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            codex.send({{"method", "thread/started"}, {"params", {{"thread", {{"id", "t-force"}, {"parentThreadId", nullptr}}}}}});
            json t = waitSession(a, "t-force", [](const json &s) { return s.value("killable", false); });
            check(t.value("pid", 0) == p6 && !t.value("detached", true) && t.value("startedAt", json()).is_number(), "a Codex TUI thread: pid, startedAt, killable: " + t.dump());
            a.send({{"type", "stop"}, {"ref", 77}, {"session", "t-force"}, {"force", true}});
            check(!a.next("stopping").empty(), "force on a Codex TUI");
            check(processGone(p6, 2000), "the TUI gets SIGTERM at once");
        }
        a.next("sessions", [](const json &m) { return sessionIn(m, "t-force").empty(); });
        a.send({{"type", "stop"}, {"ref", 79}, {"session", "no-such"}, {"force", true}});
        check(a.next("rejected").value("reason", "") == "unknown-session", "force on an unknown session");

        for (const pid_t pid : spawned) // only what this test started
            ::kill(pid, SIGKILL);
        for (const pid_t pid : spawned)
            processGone(pid, 1000);
    }
#endif
    {
        LineClient status;
        status.send({{"type", "status"}, {"claudePid", 4242}, {"id", "wterm"}, {"status", {{"version", "1.0.0"}, {"model", {{"display_name", "Opus"}}}}}});
        json usage = a.next("usage", [](const json &m) { return m.value("session", "") == "wterm"; });
        check(sub(usage, "usage").value("version", "") == "1.0.0", "usage.version from the status line");
    }
    a.send({{"type", "interrupt"}, {"ref", 14}, {"session", "wterm"}});
    check(wrapper.next("keys").value("data", "") == "\x1b", "interrupt is Esc");
    check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }, 6000).empty(),
          "without an interrupt in the transcript it is idle after about 4 s");

    // A dialog no hook reports, read off the screen by the wrapper.
    const std::string teach = "Teach auto mode about your environment?\n\xE2\x9D\xAF 1. Yes\n  2. No\n\n"
                              "\xE2\x86\x90/\xE2\x86\x92 to change \xC2\xB7 Enter to continue \xC2\xB7 Esc to cancel";
    wrapper.send({{"type", "screen"}, {"dialog", teach}});
    const json asks = a.next("attention");
    check(asks.value("kind", "") == "screen" && asks.value("text", "").rfind("Teach auto mode about your environment?\n", 0) == 0,
          "a screen dialog asks the owner with its first lines: " + asks.dump());
    term = waitSession(a, "wterm", [](const json &s) { return s.value("dialog", json()) == "screen"; });
    check(term.value("state", "") == "waiting" && sub(term, "dialogInfo").value("text", "") == teach,
          "a screen dialog at the prompt: waiting, its text in dialogInfo: " + term.dump());
    a.send({{"type", "prompt"}, {"ref", 15}, {"session", "wterm"}, {"text", "three"}});
    check(a.next("accepted", [](const json &m) { return m.value("ref", 0) == 15; }).value("delivery", "") == "queued",
          "a prompt waits while it is open");
    a.send({{"type", "answer"}, {"ref", 16}, {"session", "wterm"}, {"choice", "key:down"}});
    check(wrapper.next("keys").value("data", "") == "\x1b[B", "key:down is the arrow");
    a.send({{"type", "answer"}, {"ref", 17}, {"session", "wterm"}, {"choice", "key:2"}});
    check(wrapper.next("keys").value("data", "") == "2", "key:2 the digit");
    a.send({{"type", "answer"}, {"ref", 18}, {"session", "wterm"}, {"choice", "key:f12"}});
    check(a.next("rejected").value("reason", "") == "bad-choice", "an unknown key is a bad choice");
    a.send({{"type", "answer"}, {"ref", 19}, {"session", "wterm"}, {"choice", "allow"}});
    check(wrapper.next("keys").value("data", "") == "\r", "allow is Return");
    check(waitSession(a, "wterm", [](const json &s) { return s.value("dialog", json()) != "screen"; }, 600).empty(),
          "and the dialog stays until the screen says it is gone");
    wrapper.send({{"type", "screen"}, {"dialog", nullptr}});
    check(wrapper.next("type").value("text", "") == "three", "then it is idle and the queued prompt goes in");
    hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "three"}});
    hook("wterm", {{"hook_event_name", "Stop"}, {"last_assistant_message", "Ok."}});
    check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "idle again");

    // A selection list above a box that stays visible (Claude Code 2.1.337,
    // Windows pointer ">"): the wrapper reports it as a screen dialog, a queued
    // prompt is not typed, the app gets three options with the cursor on 1.
    {
        const std::string offer = "Teach auto mode about your environment?\nAuto mode works better when it knows your environment. Takes about a minute.\n\n"
                                  "> 1. Yes\n  2. Not now\n  3. Don't show again\n\nEnter to confirm \xC2\xB7 Esc to cancel";
        wrapper.send({{"type", "screen"}, {"dialog", offer}, {"prompt", true}});
        json card = waitSession(a, "wterm", [](const json &s) { return s.value("dialog", json()) == "screen"; });
        const json opts = sub(card, "dialogInfo").value("options", json());
        check(opts.is_array() && opts.size() == 3 && opts[0].value("id", "") == "1" && opts[0].value("cursor", false)
                  && !opts[1].value("cursor", false) && opts[2].value("label", "") == "Don't show again",
              "above-box list: three options, cursor on 1: " + card.dump());
        a.send({{"type", "prompt"}, {"ref", 90}, {"session", "wterm"}, {"text", "must wait"}});
        check(wrapper.next("type", {}, 1500).empty(), "above-box list: the queued prompt is not typed");
        wrapper.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        check(wrapper.next("type").value("text", "") == "must wait", "above-box list: typed once it is gone");
        hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "must wait"}});
        hook("wterm", {{"hook_event_name", "Stop"}, {"last_assistant_message", "Ok."}});
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "above-box list: idle again");
    }

    // A model switch waits for what Claude Code answers to /model.
    {
        const std::string running = transcripts + "/running-1.jsonl";
        auto append = [&](const std::string &text) { std::ofstream(running, std::ios::app) << text; };
        hook("wterm", {{"hook_event_name", "SessionStart"}, {"session_id", "running-1"}, {"source", "resume"}, {"transcript_path", running}});
        { // (the hook changes nothing the list shows, so none is sent: a new client reads it)
            LineClient fresh;
            fresh.send(app());
            check(sessionIn(fresh.next("sessions"), "wterm").value("state", "") == "idle", "idle with a transcript");
        }
        a.send({{"type", "model"}, {"ref", 70}, {"session", "wterm"}, {"model", "fable"}});
        check(wrapper.next("type").value("text", "") == "/model fable", "a Claude Code model switch types /model");
        a.send({{"type", "model"}, {"ref", 71}, {"session", "wterm"}, {"model", "opus"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 71; }).value("reason", "") == "busy",
              "a second switch while one is pending is busy");
        check(a.next("model", [](const json &m) { return m.value("ref", 0) == 70; }, 700).empty(), "no answer before Claude Code answers");
        append(userLine("<command-name>/model</command-name>") + userLine("<local-command-stdout>Kept model as \x1b[1mOpus 5.5\x1b[22m</local-command-stdout>"));
        const json kept = a.next("model", [](const json &m) { return m.value("ref", 0) == 70; }, 3000);
        check(kept.value("state", "") == "failed" && kept.value("error", "") == "Kept model as Opus 5.5" && kept.value("model", "") == "fable",
              "Kept model as ... is failed with Claude Code's words: " + kept.dump());
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "idle after the command");
        a.send({{"type", "model"}, {"ref", 72}, {"session", "wterm"}, {"model", "opus"}});
        check(wrapper.next("type").value("text", "") == "/model opus", "the next switch goes in");
        append(userLine("<command-name>/model</command-name>") + userLine("<local-command-stdout>Set model to Opus 5.5</local-command-stdout>"));
        const json set = a.next("model", [](const json &m) { return m.value("ref", 0) == 72; }, 3000);
        check(set.value("state", "") == "done" && set.value("model", "") == "opus", "Set model to ... is done: " + set.dump());
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "idle again after the switch");
        // Queued behind a running turn: that turn's Stop does not end the request.
        a.send({{"type", "prompt"}, {"ref", 73}, {"session", "wterm"}, {"text", "long"}});
        check(wrapper.next("type").value("text", "") == "long", "a prompt is typed");
        hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "long"}});
        a.send({{"type", "model"}, {"ref", 74}, {"session", "wterm"}, {"model", "sonnet"}});
        check(a.next("model", [](const json &m) { return m.value("ref", 0) == 74; }, 500).empty(), "no answer while it waits in the queue");
        hook("wterm", {{"hook_event_name", "Stop"}, {"last_assistant_message", "Ok."}});
        check(wrapper.next("type").value("text", "") == "/model sonnet", "after the Stop the /model goes in");
        check(a.next("model", [](const json &m) { return m.value("ref", 0) == 74; }, 500).empty(), "and the Stop did not fail it");
        append(userLine("<command-name>/model</command-name>") + userLine("<local-command-stdout>Set model to Sonnet</local-command-stdout>"));
        const json later = a.next("model", [](const json &m) { return m.value("ref", 0) == 74; }, 3000);
        check(later.value("state", "") == "done" && later.value("model", "") == "sonnet", "a queued switch is done by its output: " + later.dump());
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "idle after the queued switch");
    }

    // An effort switch waits for what Claude Code answers to /effort, like the model switch.
    {
        {
            LineClient status;
            status.send({{"type", "status"}, {"claudePid", 4242}, {"id", "wterm"}, {"status", {{"version", "1.0.0"}, {"model", {{"display_name", "Opus"}}}, {"effort", {{"level", "medium"}}}}}});
        }
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("effort", json()) == "medium"; }).empty(), "Session.effort from the status line");
        a.send({{"type", "effort"}, {"ref", 90}, {"session", "wterm"}, {"effort", "bogus"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 90; }).value("reason", "") == "bad-effort", "an unknown level is bad-effort");
        a.send({{"type", "effort"}, {"ref", 91}, {"session", "wterm"}, {"effort", "high"}});
        check(wrapper.next("type").value("text", "") == "/effort high", "a Claude Code effort switch types /effort");
        a.send({{"type", "effort"}, {"ref", 92}, {"session", "wterm"}, {"effort", "low"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 92; }).value("reason", "") == "busy", "a second effort switch is busy");
        check(a.next("effort", [](const json &m) { return m.value("ref", 0) == 91; }, 700).empty(), "no answer before Claude Code answers");
        const std::string running = transcripts + "/running-1.jsonl";
        auto append = [&](const std::string &text) { std::ofstream(running, std::ios::app) << text; };
        append(userLine("<command-name>/effort</command-name>")
               + userLine("<local-command-stdout>Set effort level to high (saved as your default for new sessions): Comprehensive implementation</local-command-stdout>"));
        const json set = a.next("effort", [](const json &m) { return m.value("ref", 0) == 91; }, 3000);
        check(set.value("state", "") == "done" && set.value("effort", "") == "high", "Set effort level to ... is done: " + set.dump());
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("effort", json()) == "high" && s.value("state", "") == "idle"; }).empty(),
              "Session.effort is the new level and the session idle");
        a.send({{"type", "effort"}, {"ref", 93}, {"session", "wterm"}, {"effort", "max"}});
        check(wrapper.next("type").value("text", "") == "/effort max", "the next effort switch goes in");
        append(userLine("<command-name>/effort</command-name>") + userLine("<local-command-stdout>Invalid argument: max. Valid options are: low, medium</local-command-stdout>"));
        const json failed = a.next("effort", [](const json &m) { return m.value("ref", 0) == 93; }, 3000);
        check(failed.value("state", "") == "failed" && failed.value("error", "").rfind("Invalid argument", 0) == 0, "Claude Code's refusal is failed: " + failed.dump());
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("effort", json()) == "high" && s.value("state", "") == "idle"; }).empty(),
              "a failed switch keeps the level");
        // The owner's own /effort moves it through the status line.
        {
            LineClient status;
            status.send({{"type", "status"}, {"claudePid", 4242}, {"id", "wterm"}, {"status", {{"version", "1.0.0"}, {"model", {{"display_name", "Opus"}}}, {"effort", {{"level", "xhigh"}}}}}});
        }
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("effort", json()) == "xhigh"; }).empty(), "the status line moves Session.effort");
        a.send({{"type", "effort"}, {"ref", 94}, {"session", "wterm"}, {"effort", "low"}});
        check(wrapper.next("type").value("text", "") == "/effort low", "an effort switch for the timeout goes in");
        const json timedOut = a.next("effort", [](const json &m) { return m.value("ref", 0) == 94; }, 33000);
        check(timedOut.value("state", "") == "failed" && timedOut.value("error", "") == "no answer", "an /effort with no output fails after 30 s: " + timedOut.dump());
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "idle after the timeout");
    }

    // A /model that shows no output and no dialog fails after 30 s, and the session is free.
    {
        a.send({{"type", "model"}, {"ref", 75}, {"session", "wterm"}, {"model", "opus"}});
        check(wrapper.next("type").value("text", "") == "/model opus", "a /model goes in for the timeout test");
        const json timedOut = a.next("model", [](const json &m) { return m.value("ref", 0) == 75; }, 33000);
        check(timedOut.value("state", "") == "failed" && timedOut.value("error", "") == "no answer",
              "a /model with no output fails after 30 s: " + timedOut.dump());
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "idle after the timeout");
    }

    // A typed "/model <name>" ends like the app's switch: on Claude Code's output.
    {
        a.send({{"type", "prompt"}, {"ref", 77}, {"session", "wterm"}, {"text", "/model nonesuch"}});
        check(wrapper.next("type").value("text", "") == "/model nonesuch", "a typed /model goes in");
        std::ofstream(transcripts + "/running-1.jsonl", std::ios::app)
            << userLine("<command-name>/model</command-name>") + userLine("<local-command-stdout>Model 'nonesuch' not found</local-command-stdout>");
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }, 3000).empty(),
              "idle after a typed /model's output");
    }

    // A wrapper that reports no version (before 0.5.52) takes no model switch: it is stale.
    {
        LineClient old;
        old.send({{"type", "register"}, {"claudePid", 4242}, {"id", "wold"}, {"cwd", project}, {"label", "old"}});
        check(!waitSession(a, "wold", [](const json &) { return true; }).empty(), "an unversioned wrapper is a session");
        a.send({{"type", "model"}, {"ref", 76}, {"session", "wold"}, {"model", "opus"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 76; }).value("reason", "") == "stale-wrapper",
              "a model switch through an unversioned wrapper is stale-wrapper");
        a.send({{"type", "effort"}, {"ref", 77}, {"session", "wold"}, {"effort", "high"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 77; }).value("reason", "") == "stale-wrapper",
              "an effort switch through an unversioned wrapper is stale-wrapper");
    }

    // A Claude Code started from a shell command of this one inherits pvai's
    // environment: its hooks and status line are not this session's.
    hook("wterm", {{"hook_event_name", "SessionStart"}, {"session_id", "nested-9"}, {"source", "startup"}});
    hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "nested-9"}, {"prompt", "x"}});
    {
        LineClient status;
        status.send({{"type", "status"}, {"claudePid", 4242}, {"id", "wterm"}, {"status", {{"session_id", "nested-9"}, {"version", "9.9.9"}}}});
    }
    check(waitSession(a, "wterm", [](const json &s) {
              return s.value("state", "") != "idle" || s.value("claudeSession", "") != "running-1"
                  || sub(s, "usage").value("version", "") == "9.9.9";
          }, 800).empty(), "a nested Claude Code's hooks and status line change nothing");

    // A second Claude Code (another process) inside the session: even a
    // SessionStart compact with its own conversation is dropped, hook and
    // status line alike; the session's own Claude Code still counts.
    {
        auto foreign = [&](json message) {
            LineClient c;
            message["claudePid"] = 9999;
            message["id"] = "wterm";
            c.send(message);
            c.next(300);
        };
        foreign({{"type", "hook"}, {"event", {{"hook_event_name", "SessionStart"}, {"session_id", "child-1"}, {"source", "compact"}}}});
        foreign({{"type", "status"}, {"status", {{"session_id", "running-1"}, {"version", "8.8.8"}}}});
        check(waitSession(a, "wterm", [](const json &s) {
                  return s.value("claudeSession", "") != "running-1" || sub(s, "usage").value("version", "") == "8.8.8";
              }, 800).empty(), "a hook and a status line from another Claude Code process are dropped");
        LineClient own;
        own.send({{"type", "hook"}, {"claudePid", 4242}, {"id", "wterm"}, {"event", {{"hook_event_name", "SessionStart"}, {"session_id", "running-2"}, {"source", "compact"}}}});
        own.next(300);
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("claudeSession", "") == "running-2"; }, 3000).empty(),
              "the session's own Claude Code can still compact into a new conversation");
        LineClient back;
        back.send({{"type", "hook"}, {"claudePid", 4242}, {"id", "wterm"}, {"event", {{"hook_event_name", "SessionStart"}, {"session_id", "running-1"}, {"source", "resume"}}}});
        back.next(300);
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("claudeSession", "") == "running-1"; }, 3000).empty(),
              "and back (the later tests go on with running-1)");
    }

    // A wrapper that verifies (0.5.15): a prompt counts once Claude Code
    // confirms it; one that did not go in waits in front of the queue.
    {
        LineClient ver;
        ver.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wver"}, {"cwd", project}, {"label", "ver"}, {"restart", true}, {"verify", true}});
        hook("wver", {{"hook_event_name", "SessionStart"}, {"session_id", "v-1"}, {"source", "startup"}});
        check(!waitSession(a, "wver", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "a verifying wrapper's session");
        a.send({{"type", "prompt"}, {"ref", 30}, {"session", "wver"}, {"text", "eins"}});
        check(a.next("accepted", [](const json &m) { return m.value("ref", 0) == 30; }).value("delivery", "") == "queued",
              "accepted says queued until Claude Code confirms");
        json typing = ver.next("type");
        check(typing.value("text", "") == "eins" && typing.value("verify", false), "it is typed with verify");
        ver.send({{"type", "screen"}, {"dialog", "Something new\n\xE2\x9D\xAF 1. Yes"}, {"prompt", false}}); // a real dialog stands
        ver.send({{"type", "typed"}, {"ok", false}, {"screen", "Something new\n\xE2\x9D\xAF 1. Yes"}});
        check(a.next("attention").value("text", "") == "Something new\n\xE2\x9D\xAF 1. Yes", "the owner is asked with the screen's lines");
        json blocked = waitSession(a, "wver", [](const json &s) { return s.value("dialog", json()) == "screen"; });
        check(blocked.value("state", "") == "waiting" && sub(blocked, "dialogInfo").value("text", "") == "Something new\n\xE2\x9D\xAF 1. Yes"
                  && blocked.value("queued", 0) == 1,
              "not typed: waiting on the screen, the prompt queued: " + blocked.dump());
        ver.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        typing = ver.next("type");
        check(typing.value("text", "") == "eins" && typing.value("verify", false), "a free prompt box: it is typed again");
        ver.send({{"type", "typed"}, {"ok", true}});
        check(a.next("delivered", {}, 500).empty(), "typed is not delivered yet");
        hook("wver", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "v-1"}, {"prompt", "eins"}});
        const json delivered = a.next("delivered");
        check(delivered.value("session", "") == "wver" && delivered.value("ref", 0) == 30, "UserPromptSubmit delivers it: " + delivered.dump());
        hook("wver", {{"hook_event_name", "Stop"}, {"session_id", "v-1"}, {"last_assistant_message", "Eins."}});
        check(!waitSession(a, "wver", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "the turn ends");

        // Typed, but no turn (no login, an unknown dialog took the Return).
        a.send({{"type", "prompt"}, {"ref", 31}, {"session", "wver"}, {"text", "zwei"}});
        check(ver.next("type").value("text", "") == "zwei", "the next prompt is typed");
        ver.send({{"type", "typed"}, {"ok", true}});
        check(!ver.next("snapshot", {}, 27000).empty(), "no UserPromptSubmit in time: the daemon asks for the screen");
        ver.send({{"type", "snapshot"}, {"screen", "zwei\nNot logged in"}});
        // No dialog on the screen (the footer is no dialog): the vanished prompt
        // is undelivered, the owner can send it again.
        blocked = waitSession(a, "wver", [](const json &s) { return s.value("dialog", json()) == "undelivered"; });
        check(sub(blocked, "dialogInfo").value("reason", "") == "return-ignored" && blocked.value("queued", 0) == 1,
              "undelivered, the prompt waits: " + blocked.dump());
        ver.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        check(ver.next("type", {}, 800).empty(), "a free prompt alone does not type it again");
        a.send({{"type", "answer"}, {"ref", 32}, {"session", "wver"}, {"choice", "allow"}});
        typing = ver.next("type");
        check(typing.value("text", "") == "zwei" && typing.value("verify", false), "then it goes in again");
        ver.send({{"type", "screen"}, {"dialog", "?"}, {"prompt", false}});
        ver.send({{"type", "typed"}, {"ok", false}, {"screen", "?"}});
        check(!waitSession(a, "wver", [](const json &s) { return s.value("dialog", json()) == "screen"; }).empty(), "blocked once more");
        a.send({{"type", "answer"}, {"ref", 33}, {"session", "wver"}, {"choice", "send"}});
        typing = ver.next("type");
        check(typing.value("text", "") == "zwei" && !typing.value("verify", true), "answer send types it without the check");
        hook("wver", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "v-1"}, {"prompt", "zwei"}});
        check(a.next("delivered").value("ref", 0) == 31, "and UserPromptSubmit delivers it");
        hook("wver", {{"hook_event_name", "Stop"}, {"session_id", "v-1"}, {"last_assistant_message", "Zwei."}});
        // While its wrapper is still there: closing `ver` ends the session.
        a.send({{"type", "clearInput"}, {"ref", 40}, {"session", "wver"}});
        const json noClear = a.next("rejected", [](const json &m) { return m.value("ref", 0) == 40; });
        check(noClear.value("reason", "") == "not-supported", "an older wrapper cannot clear: " + noClear.dump());
    }

#ifdef __linux__
    // ---- A `pvai run` that is killed leaves its files; the next daemon removes them (PVAI_STALE_SWEEP: after 2 s).
    {
        const std::string id = "w0000dead", base = runtimeDir() + "/" + id;
        const pid_t killed = spawnProgram(g_pvai, {"run", "--detached", "--id", id, "--", "claude"}, false);
        check(!waitSession(a, id, [](const json &) { return true; }, 10000).empty(), "stale files: a detached session registers");
        for (int i = 0; i < 100 && claudePidOf(id) == 4242; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        hook(id, {{"hook_event_name", "SessionStart"}, {"session_id", "stale-1"}, {"source", "startup"}});
        for (int i = 0; i < 100 && !fs::exists(base + ".claude"); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        ::kill(killed, SIGKILL);
        check(processGone(killed, 3000), "stale files: its pvai run is killed");
        check(fs::exists(base + ".sock") && fs::exists(base + ".claude"), "stale files: and leaves its socket and .claude file");
        daemon.stop();
        const int saved = ::dup(STDERR_FILENO);
        const int logFd = ::open(daemonLog.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (logFd >= 0)
            ::dup2(logFd, STDERR_FILENO);
        sys::close(logFd);
        daemon.start(g_pvai, fixture.appPort, 500, true, {{"PVAI_STALE_SWEEP", "2"}});
        ::dup2(saved, STDERR_FILENO);
        sys::close(saved);
        for (int i = 0; i < 100 && (fs::exists(base + ".sock") || fs::exists(base + ".claude")); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        check(!fs::exists(base + ".sock") && !fs::exists(base + ".claude"), "stale files: the next daemon removes them");
        check(readFile(daemonLog).find("removed the files of 1 dead session(s): " + id) != std::string::npos, "stale files: and logs it");
        check(fs::exists(daemonSocket()) && fs::exists(appSocket()), "stale files: its own sockets stay");
    }
#endif

    daemon.stop();
    return finish();
}
