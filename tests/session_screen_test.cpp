// Renaming, malformed input, and the screen: free prompts, shell commands, compaction, work no hook announced,
// retries, slash commands that are interrupted.
//
// usage: pvai-session-screen-test /path/to/pvai
#include "session_support.h"

#include <sstream>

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
    auto agents = [](const json &s) {
        return s.contains("subagents") && s["subagents"].is_array() ? s["subagents"] : json(nullptr);
    };

    // The terminal session the checks below work on.
    LineClient wrapper;
    json term = startTerm(wrapper, a, project);

    // ---- Renaming a Claude session: the wrapper learns the label and registers with it again.
    {
        const std::string longLabel(65, 'x');
        auto w1 = std::make_unique<LineClient>();
        auto w2p = std::make_unique<LineClient>();
        LineClient &w2 = *w2p;
        w1->send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wren"}, {"cwd", project}, {"label", "alpha"}});
        w2.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wren2"}, {"cwd", project}, {"label", "beta"}});
        check(!waitSession(a, "wren2", [](const json &) { return true; }).empty(), "rename: two sessions");
        auto reason = [&](int ref, const std::string &session, const json &label) {
            a.send({{"type", "rename"}, {"ref", ref}, {"session", session}, {"label", label}});
            return a.next("rejected", [&](const json &m) { return m.value("ref", 0) == ref; }, 1000).value("reason", "");
        };
        check(reason(100, "nope", "x") == "unknown-session", "rename: unknown-session");
        check(reason(101, "wren", "") == "bad-label", "rename: empty is bad-label");
        check(reason(102, "wren", " \t\n ") == "bad-label", "rename: blank is bad-label");
        check(reason(103, "wren", longLabel) == "bad-label", "rename: 65 bytes is bad-label");
        check(reason(104, "wren", "a\nb") == "bad-label", "rename: a newline inside is bad-label");
        check(reason(105, "wren", "a\x01" "b") == "bad-label", "rename: a control char is bad-label");
        check(reason(106, "wren", "beta") == "taken", "rename: another session's label is taken");
        check(reason(107, "wren", json(7)) == "bad-label", "rename: a non-string label is bad-label");
        a.send({{"type", "rename"}, {"ref", 108}, {"session", "wren"}, {"label", "alpha"}});
        check(a.next("renamed", [](const json &m) { return m.value("ref", 0) == 108; }).value("label", "") == "alpha", "rename: its own label is a no-op success");
        a.send({{"type", "rename"}, {"ref", 109}, {"session", "wren"}, {"label", std::string(64, 'y')}});
        check(!a.next("renamed", [](const json &m) { return m.value("ref", 0) == 109; }).empty(), "rename: 64 bytes are fine");
        a.send({{"type", "rename"}, {"ref", 110}, {"session", "wren"}, {"label", " gamma "}});
        const json ok = a.next("renamed", [](const json &m) { return m.value("ref", 0) == 110; });
        check(ok.value("session", "") == "wren" && ok.value("label", "") == "gamma", "rename: renamed, trimmed: " + ok.dump());
        check(!waitSession(a, "wren", [](const json &s) { return s.value("label", "") == "gamma"; }).empty(), "rename: the sessions list has it");
        const json pushed = w1->next("label", [](const json &m) { return m.value("label", "") == "gamma"; });
        check(!pushed.empty(), "rename: the wrapper is told the new label");
        // The wrapper registers again after a daemon restart with what it was told.
        // The old connection closes first and the daemon has dropped the session before the new
        // one registers: the id is refused while the old wrapper is still connected, and the order
        // in which the daemon reads the two sockets is not the test's to decide.
        w1.reset();
        check(!a.next("sessions", [&](const json &m) { return sessionIn(m, "wren").empty(); }, 10000).empty(), "rename: the closed wrapper leaves the list");
        w1 = std::make_unique<LineClient>();
        w1->send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wren"}, {"cwd", project}, {"label", "gamma"}, {"running", true}});
        check(!waitSession(a, "wren", [](const json &s) { return s.value("label", "") == "gamma"; }).empty(), "rename: a re-registered wrapper keeps it");
        {
            LineClient b;
            b.send(app());
            check(sessionIn(b.next("sessions"), "wren2").value("label", "") == "beta", "rename: the other session is untouched");
        }
        const json labels = json::parse(readFile(configHome + "/pvai/labels.json"), nullptr, false);
        check(!labels.is_object() || !labels.contains("claude/wren"), "rename: Claude sessions are not in labels.json");
        LineClient fresh;
        fresh.send(app());
        check(fresh.next("welcome").value("rename", false), "welcome.rename");
    }

    // Null or wrongly typed fields in a hook, a transcript and a subagent's
    // meta file (written by other programs) end nothing: the state change
    // always happens and the daemon keeps running.
    {
        const std::string nullRun = home + "/elsewhere/nul-run.jsonl";
        writeFile(nullRun,
                  R"({"type":null,"isSidechain":null,"isMeta":null,"message":null})" "\n"
                  R"({"type":"user","isSidechain":"no","timestamp":null,"message":{"content":[{"type":"text","text":null}]}})" "\n");
        LineClient nw;
        nw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wnull"}, {"cwd", project}, {"label", "nulls"}});
        check(!waitSession(a, "wnull", [](const json &s) { return s.value("state", "") == "starting"; }).empty(), "null fields: registered");
        hook("wnull", {{"hook_event_name", "SessionStart"}, {"session_id", "nul-1"}, {"source", "startup"}, {"transcript_path", nullRun}});
        check(!waitSession(a, "wnull", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "null fields: SessionStart");
        hook("wnull", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "nul-1"}, {"prompt", nullptr}, {"permission_mode", 4},
                       {"transcript_path", nullptr}, {"source", nullptr}});
        check(!waitSession(a, "wnull", [](const json &s) { return s.value("state", "") == "busy"; }).empty(),
              "null fields: UserPromptSubmit still makes it busy");
        hook("wnull", {{"hook_event_name", "PermissionRequest"}, {"session_id", nullptr}, {"tool_name", nullptr}, {"tool_input", nullptr}});
        check(!waitSession(a, "wnull", [](const json &s) { return s.value("state", "") == "waiting"; }).empty(),
              "null fields: PermissionRequest still waits");
        hook("wnull", {{"hook_event_name", "Notification"}, {"notification_type", 3}, {"message", nullptr}});
        hook("wnull", {{"hook_event_name", "Stop"}, {"session_id", "nul-1"}, {"last_assistant_message", nullptr}});
        check(!waitSession(a, "wnull", [](const json &s) { return s.value("state", "") == "idle"; }).empty(),
              "null fields: Stop still ends the turn");
        writeFile(home + "/elsewhere/nul-run/subagents/agent-n1.jsonl", "{}\n");
        writeFile(home + "/elsewhere/nul-run/subagents/agent-n1.meta.json",
                  R"({"agentType":null,"description":5,"requestShape":null,"finished":null})");
        const json listed = waitSession(a, "wnull", [&](const json &s) { return agents(s).size() == 1; }, 4000);
        check(!listed.empty() && agents(listed)[0].value("id", "") == "n1" && agents(listed)[0].value("type", "x").empty(),
              "null fields in a subagent's meta: listed with empty fields: " + listed.dump());
        hook("wnull", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "nul-1"}, {"prompt", "still working"}});
        check(!waitSession(a, "wnull", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "the session works after all of it");
        LineClient after;
        after.send(app());
        check(after.next("welcome").value("type", "") == "welcome", "and the daemon answers");
    }

    // A slash or shell command that writes no output and fires no hook ends
    // when the screen shows a free prompt and no work for a while (the
    // times are divided by PVAI_QUIET_DIV); work on the screen keeps it
    // pending. A limit without a reset time ends the same way.
    {
        LineClient qw;
        qw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wquiet"}, {"cwd", project}, {"label", "quiet"}, {"restart", true}, {"verify", true},
                 {"clear", true}, {"submitCheck", true}});
        const std::string quietTr = home + "/quiet-tr/quiet-1.jsonl";
        writeFile(quietTr, userLine("start"));
        hook("wquiet", {{"hook_event_name", "SessionStart"}, {"session_id", "quiet-1"}, {"source", "startup"}, {"transcript_path", quietTr}});
        check(!waitSession(a, "wquiet", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "silent command: a session");
        auto screen = [&](bool working) { qw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}, {"working", working}}); };
        a.send({{"type", "prompt"}, {"ref", 150}, {"session", "wquiet"}, {"text", "/foo"}});
        check(qw.next("type").value("text", "") == "/foo", "silent command: typed");
        qw.send({{"type", "typed"}, {"ok", true}});
        check(!waitSession(a, "wquiet", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "silent command: busy");
        screen(true);
        check(waitSession(a, "wquiet", [](const json &s) { return s.value("state", "") != "busy"; }, 1500).empty(),
              "a screen that shows work keeps the command pending");
        screen(false);
        check(!waitSession(a, "wquiet", [](const json &s) { return s.value("state", "") == "idle"; }, 3000).empty(),
              "a free prompt with no work ends a command that wrote nothing");
        // A shell command likewise; a wrapper that does not say `working` never ends it.
        a.send({{"type", "prompt"}, {"ref", 151}, {"session", "wquiet"}, {"text", "! true"}});
        check(qw.next("type").value("text", "") == "! true", "silent shell command: typed");
        qw.send({{"type", "typed"}, {"ok", true}});
        qw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        check(waitSession(a, "wquiet", [](const json &s) { return s.value("state", "") != "busy"; }, 1500).empty(),
              "a screen message without `working` does not end it");
        screen(true);
        screen(false);
        check(!waitSession(a, "wquiet", [](const json &s) { return s.value("state", "") == "idle"; }, 3000).empty(), "a shell command that worked and went without output (interrupted) ends too");
        // A limit without a reset time.
        std::ofstream(quietTr, std::ios::app)
            << json({{"type", "assistant"}, {"uuid", "lim1"}, {"isApiErrorMessage", true}, {"apiError", "usage_limit_reached"},
                     {"message", {{"content", {{{"type", "text"}, {"text", "Limit"}}}}}}}).dump() << "\n";
        check(!waitSession(a, "wquiet", [](const json &s) { return s.value("state", "") == "busy" && s.value("limited", json()).is_object(); }, 3000).empty(),
              "a limit with no reset time holds the session busy");
        screen(true);
        check(waitSession(a, "wquiet", [](const json &s) { return !s.value("limited", json()).is_object(); }, 4000).empty(),
              "work on the screen keeps the limit");
        screen(false);
        check(!waitSession(a, "wquiet", [](const json &s) { return s.value("state", "") == "idle" && !s.value("limited", json()).is_object(); }, 6000).empty(),
              "a free prompt with no work gives the limit up");
    }

    // A long shell command (!): Claude Code writes its `<bash-input>` and
    // `<bash-stdout>` only when the command ends. It stays busy however long
    // it runs (the times are divided by PVAI_QUIET_DIV: a shell command's
    // 20 s is 0.5 s here), also when the screen never showed it working; the
    // app gets the command entry at once, once; the output ends it. Work that
    // showed and went without output (Esc) ends it.
    {
        LineClient lw;
        lw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wlong"}, {"cwd", project}, {"label", "long"}, {"restart", true}, {"verify", true},
                 {"clear", true}, {"submitCheck", true}});
        const std::string longTr = home + "/long-tr/long-1.jsonl";
        writeFile(longTr, userLine("start") + json({{"type", "system"}, {"subtype", "turn_duration"}}).dump() + "\n");
        hook("wlong", {{"hook_event_name", "SessionStart"}, {"session_id", "long-1"}, {"source", "startup"}, {"transcript_path", longTr}});
        check(!waitSession(a, "wlong", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "long shell command: a session");
        a.send({{"type", "subscribe"}, {"session", "wlong"}});
        a.next("history");
        auto screen = [&](bool working) { lw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}, {"working", working}}); };
        auto isCommand = [](const json &m) { return sub(m, "entry").value("kind", "") == "command"; };
        a.send({{"type", "prompt"}, {"ref", 160}, {"session", "wlong"}, {"text", "! sleep 70"}});
        check(lw.next("type").value("text", "") == "! sleep 70", "long shell command: typed");
        lw.send({{"type", "typed"}, {"ok", true}});
        const json announced = a.next("entry", isCommand, 3000);
        check(!announced.empty() && sub(announced, "entry").value("text", "") == "! sleep 70",
              "long shell command: the app has the command entry at submit: " + announced.dump());
        screen(true);
        check(waitSession(a, "wlong", [](const json &s) { return s.value("state", "") != "busy"; }, 2500).empty(),
              "long shell command: still busy, far past the quiet time");
        std::ofstream(longTr, std::ios::app)
            << userLine("<bash-input> sleep 70</bash-input>") << userLine("<bash-stdout>done</bash-stdout><bash-stderr></bash-stderr>");
        const json out = a.next("entry", [](const json &m) { return sub(m, "entry").value("kind", "") == "output" || sub(m, "entry").value("kind", "") == "command"; }, 4000);
        check(sub(out, "entry").value("kind", "") == "output" && sub(out, "entry").value("text", "") == "done",
              "long shell command: the output entry comes next, no second command entry: " + out.dump());
        check(!waitSession(a, "wlong", [](const json &s) { return s.value("state", "") == "idle"; }, 4000).empty(),
              "long shell command: the output ends it");
        screen(false);
        // Never seen working: a free screen alone does not end it (cap 15 s here).
        a.send({{"type", "prompt"}, {"ref", 161}, {"session", "wlong"}, {"text", "! sleep 71"}});
        check(lw.next("type", {}, 9000).value("text", "") == "! sleep 71", "long shell command: second typed");
        lw.send({{"type", "typed"}, {"ok", true}});
        screen(false);
        check(waitSession(a, "wlong", [](const json &s) { return s.value("state", "") != "busy"; }, 3500).empty(),
              "long shell command: a free screen that never showed work does not end it");
        // Esc: work showed, then went, no output: ended.
        screen(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        screen(false);
        check(!waitSession(a, "wlong", [](const json &s) { return s.value("state", "") == "idle"; }, 3000).empty(),
              "long shell command: work that went without output (interrupted) ends it");
    }

    // /compact in the field (0.10.2): the compaction runs long, no Stop ever
    // follows (it is no turn), only SessionStart (source compact). It ends the
    // pending /compact; the hook spinner that outlives it makes the session
    // busy by the screen, and that busy must end with the work even though the
    // transcript's last turn line (an answer before it) has no turn end.
    {
        LineClient cw;
        cw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wcompact"}, {"cwd", project}, {"label", "compact"}, {"restart", true}, {"verify", true}});
        const std::string cTr = home + "/compact-tr/compact-1.jsonl";
        auto lineAt = [](json line, std::time_t at) {
            char buf[32];
            std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S.000Z", std::gmtime(&at));
            line["timestamp"] = buf;
            return line.dump() + "\n";
        };
        const std::time_t before = std::time(nullptr) - 3600;
        writeFile(cTr, lineAt(json::parse(userLine("work")), before)
                           + lineAt({{"type", "assistant"}, {"message", {{"role", "assistant"}, {"content", json::array({{{"type", "text"}, {"text", "done"}}})}}}}, before + 5));
        hook("wcompact", {{"hook_event_name", "SessionStart"}, {"session_id", "compact-1"}, {"source", "startup"}, {"transcript_path", cTr}});
        check(!waitSession(a, "wcompact", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "compact: a session");
        auto screen = [&](bool working) { cw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}, {"working", working}}); };
        screen(false);
        a.send({{"type", "prompt"}, {"ref", 310}, {"session", "wcompact"}, {"text", "/compact"}});
        check(cw.next("type").value("text", "") == "/compact", "compact: typed");
        cw.send({{"type", "typed"}, {"ok", true}});
        check(!waitSession(a, "wcompact", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "compact: busy");
        // the screen shows no work for longer than an ordinary command's quiet time: still busy
        std::this_thread::sleep_for(std::chrono::milliseconds(900));
        check(waitSession(a, "wcompact", [](const json &s) { return s.value("state", "") != "busy"; }, 300).empty(),
              "compact: a quiet screen does not end it within a plain command's quiet time");
        screen(true);
        hook("wcompact", {{"hook_event_name", "SessionStart"}, {"session_id", "compact-1"}, {"source", "compact"}, {"transcript_path", cTr}});
        check(!waitSession(a, "wcompact", [](const json &s) { return s.value("state", "") == "idle"; }, 1500).empty(), "compact: SessionStart (compact) ends it");
        // the SessionStart hook's spinner still shows: busy by the screen, idle again with the work
        check(!waitSession(a, "wcompact", [](const json &s) { return s.value("state", "") == "busy"; }, 5000).empty(), "compact: the hook spinner shows as work");
        screen(false);
        check(!waitSession(a, "wcompact", [](const json &s) { return s.value("state", "") == "idle"; }, 9000).empty(),
              "compact: idle again once the screen shows no work, a stale turn line in the transcript notwithstanding");
    }

    // A command that stays pending is logged at 2 min and then every minute
    // (here through PVAI_QUIET_DIV: 3 s, 1.5 s), with the status line of the
    // wrapper's snapshot; nothing else changes. One that ends early is not.
    {
        LineClient sw;
        sw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wslow"}, {"cwd", project}, {"label", "slow"}, {"restart", true}, {"verify", true}});
        hook("wslow", {{"hook_event_name", "SessionStart"}, {"session_id", "slow-1"}, {"source", "startup"}});
        check(!waitSession(a, "wslow", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "pending log: a session");
        auto screen = [&](bool working) { sw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}, {"working", working}}); };
        auto compact = [&](int ref) {
            a.send({{"type", "prompt"}, {"ref", ref}, {"session", "wslow"}, {"text", "/compact"}});
            check(sw.next("type", {}, 8000).value("text", "") == "/compact", "pending log: typed");
            sw.send({{"type", "typed"}, {"ok", true}});
            check(!waitSession(a, "wslow", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "pending log: busy");
        };
        auto compacted = [&] {
            hook("wslow", {{"hook_event_name", "SessionStart"}, {"session_id", "slow-1"}, {"source", "compact"}});
            check(!waitSession(a, "wslow", [](const json &s) { return s.value("state", "") == "idle"; }, 3000).empty(), "pending log: done");
        };
        auto lines = [&] {
            const std::string log = readFile(fixture.daemonLog), mark = "wslow: /compact pending for ";
            std::vector<std::string> found;
            for (auto at = log.find(mark); at != std::string::npos; at = log.find(mark, at + 1))
                found.push_back(log.substr(at, log.find('\n', at) - at));
            return found;
        };
        screen(false);
        compact(320);
        compacted();
        std::this_thread::sleep_for(std::chrono::milliseconds(3600));
        check(lines().empty(), "pending log: a command that ended before the mark logs nothing");
        check(sw.next("snapshot", {}, 100).empty(), "pending log: and asks for no screen");
        compact(321);
        screen(true);
        check(sw.next("snapshot", {}, 1500).empty() && lines().empty(), "pending log: nothing before the mark");
        check(!sw.next("snapshot", {}, 5000).empty(), "pending log: at the mark the screen is asked for");
        const std::string rule = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";
        sw.send({{"type", "snapshot"}, {"screen", "\xE2\x8F\xBA the conversation\n\n\xE2\x9C\xBB Compacting conversation\xE2\x80\xA6 (2m 31s)\n" + rule
                                                       + "\n\xE2\x9D\xAF \n" + rule + "\n  ? for shortcuts"}});
        check(waitUntil([&] { return lines().size() >= 1; }, 3000), "pending log: a line at the mark");
        std::string line = lines().empty() ? std::string() : lines()[0];
        check(line.find("the screen shows Claude Code working for ") != std::string::npos
                  && line.find("[screen: \xE2\x9C\xBB Compacting conversation\xE2\x80\xA6 (2m 31s)]") != std::string::npos
                  && line.find("the conversation") == std::string::npos,
              "pending log: says what the screen shows: " + line);
        // A period later, the wrapper silent: a line without the screen.
        check(!sw.next("snapshot", {}, 4000).empty(), "pending log: again a period later");
        check(waitUntil([&] { return lines().size() >= 2; }, 3000), "pending log: a second line without an answer");
        line = lines().size() < 2 ? std::string() : lines()[1];
        check(!line.empty() && line.find("[screen:") == std::string::npos, "pending log: without the screen text: " + line);
        check(waitSession(a, "wslow", [](const json &s) { return s.value("state", "") != "busy"; }, 300).empty(), "pending log: the session stays busy");
        screen(false);
        compacted();
        const std::size_t count = lines().size();
        std::this_thread::sleep_for(std::chrono::milliseconds(3600));
        check(lines().size() == count, "pending log: none after SessionStart (compact)");
    }

    // A turn no hook announced (a background agent or task started it): the
    // screen says Claude Code works, so the session is busy, a prompt waits
    // for the end and no strikes or bound count while the work shows.
    {
        LineClient hw;
        hw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "whookless"}, {"cwd", project}, {"label", "hookless"}, {"restart", true}, {"verify", true}});
        hook("whookless", {{"hook_event_name", "SessionStart"}, {"session_id", "hookless-1"}, {"source", "startup"}});
        check(!waitSession(a, "whookless", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "hook-less turn: a session");
        auto screen = [&](bool working) { hw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}, {"working", working}}); };
        // (a) work on the screen with no hook: busy after a moment, the prompt waits
        screen(true);
        check(!waitSession(a, "whookless", [](const json &s) { return s.value("state", "") == "busy"; }, 5000).empty(), "hook-less turn: busy once the screen shows work");
        a.send({{"type", "prompt"}, {"ref", 300}, {"session", "whookless"}, {"text", "waehrenddessen"}});
        check(hw.next("type", {}, 2500).empty(), "hook-less turn: the prompt is not typed into it");
        screen(false);
        check(hw.next("type", {}, 8000).value("text", "") == "waehrenddessen", "hook-less turn: typed once the screen shows no work");
        hw.send({{"type", "typed"}, {"ok", true}});
        hook("whookless", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "hookless-1"}, {"prompt", "waehrenddessen"}});
        hook("whookless", {{"hook_event_name", "Stop"}, {"session_id", "hookless-1"}, {"last_assistant_message", "ok"}});
        check(!waitSession(a, "whookless", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "hook-less turn: idle after the hooks");
        // (b) a Stop hook ends a screen-busy session at once
        screen(true);
        check(!waitSession(a, "whookless", [](const json &s) { return s.value("state", "") == "busy"; }, 5000).empty(), "hook-less turn: busy again");
        hook("whookless", {{"hook_event_name", "Stop"}, {"session_id", "hookless-1"}, {"last_assistant_message", "fertig"}});
        check(!waitSession(a, "whookless", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "hook-less turn: a Stop ends it");
        screen(false);
        // (c) typed while the work just appeared: the failed check does not strike or give up, the prompt waits
        a.send({{"type", "prompt"}, {"ref", 301}, {"session", "whookless"}, {"text", "kurz davor"}});
        check(hw.next("type").value("text", "") == "kurz davor", "hook-less turn: typed on an idle screen");
        screen(true);
        hw.send({{"type", "typed"}, {"ok", false}, {"reason", "drawing"}, {"screen", "spinner"}});
        check(!waitSession(a, "whookless", [](const json &s) { return s.value("state", "") == "busy" && s.value("dialog", json()).is_null(); }).empty(),
              "hook-less turn: busy, no dialog");
        check(hw.next("type", {}, 7000).empty(), "hook-less turn: not typed again past the transient bound while the work shows");
        screen(false);
        check(hw.next("type", {}, 8000).value("text", "") == "kurz davor", "hook-less turn: typed once the work is gone");
        hw.send({{"type", "typed"}, {"ok", true}});
        hook("whookless", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "hookless-1"}, {"prompt", "kurz davor"}});
        hook("whookless", {{"hook_event_name", "Stop"}, {"session_id", "hookless-1"}, {"last_assistant_message", "ok"}});
        check(!waitSession(a, "whookless", [](const json &s) { return s.value("state", "") == "idle" && s.value("queued", -1) == 0; }).empty(), "hook-less turn: done");
    }

    // /compact typed by the owner in the terminal: no hook announces it, so
    // the busy state is the screen's. SessionStart (compact) does not end that
    // (no Stop follows it); the screen without work does.
    {
        LineClient ow;
        ow.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wowner"}, {"cwd", project}, {"label", "owner"}, {"restart", true}, {"verify", true}});
        hook("wowner", {{"hook_event_name", "SessionStart"}, {"session_id", "owner-1"}, {"source", "startup"}});
        check(!waitSession(a, "wowner", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "owner's /compact: a session");
        auto screen = [&](bool working) { ow.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}, {"working", working}}); };
        auto compacted = [&] { hook("wowner", {{"hook_event_name", "SessionStart"}, {"session_id", "owner-1"}, {"source", "compact"}}); };
        auto released = [&](int ref, const std::string &proposal, const std::string &text) {
            a.send({{"type", "prompt"}, {"ref", ref}, {"session", "wowner"}, {"text", text}, {"from", "otherhost/s1"}, {"proposal", proposal}});
        };
        auto answered = [&](const std::string &type, int ref) {
            return !a.next(type, [&](const json &m) { return m.value("ref", 0) == ref; }, 3000).empty();
        };
        screen(true);
        check(!waitSession(a, "wowner", [](const json &s) { return s.value("state", "") == "busy"; }, 5000).empty(), "owner's /compact: busy by the screen");
        released(400, "p00a1", "nach dem compact");
        check(answered("accepted", 400), "owner's /compact: a message is queued");
        compacted();
        check(ow.next("type", {}, 6000).empty(), "owner's /compact: busy while the screen still shows work after the hook");
        screen(false);
        const std::string typed = ow.next("type", {}, 8000).value("text", "");
        check(typed.find("nach dem compact") != std::string::npos, "owner's /compact: idle once the work is gone, the message is typed: " + typed);
        ow.send({{"type", "typed"}, {"ok", true}});
        hook("wowner", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "owner-1"}, {"prompt", typed}});
        hook("wowner", {{"hook_event_name", "Stop"}, {"session_id", "owner-1"}, {"last_assistant_message", "ok"}});
        check(!waitSession(a, "wowner", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "owner's /compact: done");
        released(401, "p00a1", "nach dem compact");
        check(answered("rejected", 401), "a delivered agent message is taken once");

        // A released message that is lost was never delivered: it can be released again.
        screen(true);
        check(!waitSession(a, "wowner", [](const json &s) { return s.value("state", "") == "busy"; }, 5000).empty(), "lost message: busy");
        released(402, "p00b2", "geht verloren");
        check(answered("accepted", 402), "lost message: queued");
        released(403, "p00b2", "geht verloren");
        check(answered("rejected", 403), "lost message: while it waits a second release is already-sent");
        a.send({{"type", "interrupt"}, {"ref", 404}, {"session", "wowner"}});
        check(!a.next("dropped", [](const json &m) { return m["prompts"][0].value("ref", 0) == 402; }, 10000).empty(), "lost message: the Esc drops it");
        screen(false);
        released(405, "p00b2", "geht verloren");
        check(answered("accepted", 405), "lost message: released again it is accepted");
    }

    // A failed typed check that pvai retries by itself on a free screen shows
    // the app no dialog and raises no attention; after three failures, or
    // with a real dialog on the screen, it does.
    {
        LineClient fw;
        fw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wflash"}, {"cwd", project}, {"label", "flash"}, {"restart", true}, {"verify", true}});
        hook("wflash", {{"hook_event_name", "SessionStart"}, {"session_id", "flash-1"}, {"source", "startup"}});
        check(!waitSession(a, "wflash", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "flash: a session");
        fw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        auto shownDialog = [&](const json &s) { return s.value("state", "") == "waiting" || !s.value("dialog", json()).is_null(); };
        // (c) free screen: no waiting/screen state, no attention, typed again
        a.send({{"type", "prompt"}, {"ref", 180}, {"session", "wflash"}, {"text", "eins"}});
        check(fw.next("type").value("text", "") == "eins", "flash (c): typed");
        fw.send({{"type", "typed"}, {"ok", false}, {"screen", "busy box"}});
        const Observed c = observe(a, "wflash", 1500);
        check(!c.shown && c.attention.empty(), "flash (c): no dialog and no attention during the retry");
        check(fw.next("type", {}, 5000).value("text", "") == "eins", "flash (c): typed again");
        fw.send({{"type", "typed"}, {"ok", true}});
        hook("wflash", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "flash-1"}, {"prompt", "eins"}});
        hook("wflash", {{"hook_event_name", "Stop"}, {"session_id", "flash-1"}, {"last_assistant_message", "ok"}});
        check(!waitSession(a, "wflash", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "flash (c): idle again");
        // (d) three failures: the dialog and the attention appear
        a.send({{"type", "prompt"}, {"ref", 181}, {"session", "wflash"}, {"text", "zwei"}});
        for (int i = 0; i < 3; ++i) {
            check(fw.next("type", {}, 6000).value("text", "") == "zwei", "flash (d): try " + std::to_string(i + 1));
            fw.send({{"type", "typed"}, {"ok", false}, {"screen", "busy box"}});
            if (i < 2) {
                fw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
                const Observed hidden = observe(a, "wflash", 400);
                check(!hidden.shown && hidden.attention.empty(), "flash (d): still hidden after failure " + std::to_string(i + 1));
            }
        }
        const Observed d = observe(a, "wflash", 1500);
        check(d.shown && d.has("undelivered") && !d.has("stuck") && !d.has("screen"), "flash (d): the dialog and the undelivered attention show after the last failure");
        a.send({{"type", "answer"}, {"ref", 182}, {"session", "wflash"}, {"choice", "send"}});
        check(fw.next("type", {}, 3000).value("text", "") == "zwei", "flash (d): the owner's send types it");
        fw.send({{"type", "typed"}, {"ok", true}});
        hook("wflash", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "flash-1"}, {"prompt", "zwei"}});
        hook("wflash", {{"hook_event_name", "Stop"}, {"session_id", "flash-1"}, {"last_assistant_message", "ok"}});
        check(!waitSession(a, "wflash", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "flash (d): idle again");
        // (e) a real dialog on the screen: shown at once
        a.send({{"type", "prompt"}, {"ref", 183}, {"session", "wflash"}, {"text", "drei"}});
        check(fw.next("type").value("text", "") == "drei", "flash (e): typed");
        const std::string q = "How is Claude doing this session? (optional)\n  1: Bad  2: Fine";
        fw.send({{"type", "screen"}, {"dialog", q}, {"prompt", false}});
        fw.send({{"type", "typed"}, {"ok", false}, {"screen", q}});
        const Observed e = observe(a, "wflash", 1500);
        check(e.shown && e.has("screen"), "flash (e): the dialog shows at once, with its attention");
        fw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        check(fw.next("type", {}, 4000).value("text", "") == "drei", "flash (e): typed once the dialog is gone");
        fw.send({{"type", "typed"}, {"ok", true}});
        hook("wflash", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "flash-1"}, {"prompt", "drei"}});
        hook("wflash", {{"hook_event_name", "Stop"}, {"session_id", "flash-1"}, {"last_assistant_message", "ok"}});
    }

    // The app interrupts a slash command (Claude Code puts it back into the
    // box): the wrapper is asked to empty the box if it holds that text, the
    // slash command is not typed again, and the next one goes in only after
    // the wrapper's draft report.
    {
        LineClient ew;
        ew.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wslashesc"}, {"cwd", project}, {"label", "slashesc"}, {"restart", true}, {"verify", true},
                 {"clear", true}, {"submitCheck", true}, {"clearIf", true}});
        const std::string escTr = home + "/slashesc-tr/slashesc-1.jsonl";
        writeFile(escTr, userLine("start"));
        hook("wslashesc", {{"hook_event_name", "SessionStart"}, {"session_id", "slashesc-1"}, {"source", "startup"}, {"transcript_path", escTr}});
        check(!waitSession(a, "wslashesc", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "slash Esc: a session");
        ew.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}, {"working", true}}); // a compaction shows work
        a.send({{"type", "prompt"}, {"ref", 170}, {"session", "wslashesc"}, {"text", "/compact"}});
        check(ew.next("type").value("text", "") == "/compact", "slash Esc: typed");
        ew.send({{"type", "typed"}, {"ok", true}});
        check(!waitSession(a, "wslashesc", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "slash Esc: busy");
        a.send({{"type", "interrupt"}, {"ref", 171}, {"session", "wslashesc"}});
        const json clear = ew.next("clear", {}, 8000);
        check(!clear.empty() && clear.value("if", "") == "/compact", "slash Esc: the box is emptied if it holds the command: " + clear.dump());
        a.send({{"type", "prompt"}, {"ref", 172}, {"session", "wslashesc"}, {"text", "/compact"}});
        check(ew.next("type", {}, 800).empty(), "slash Esc: nothing goes in before the wrapper's draft report");
        ew.send({{"type", "draft"}, {"dirty", false}});
        check(ew.next("type", {}, 3000).value("text", "") == "/compact", "slash Esc: the next command goes in alone after it");
        ew.send({{"type", "typed"}, {"ok", true}});
    }

    // A slash command typed after the screen has been free for longer than
    // the quiet time is not taken as done before the quiet time has passed
    // since it was typed.
    {
        LineClient qs;
        qs.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wquietslash"}, {"cwd", project}, {"label", "quietslash"}, {"restart", true}, {"verify", true},
                 {"clear", true}, {"submitCheck", true}});
        const std::string qsTr = home + "/quietslash-tr/quietslash-1.jsonl";
        writeFile(qsTr, userLine("start"));
        hook("wquietslash", {{"hook_event_name", "SessionStart"}, {"session_id", "quietslash-1"}, {"source", "startup"}, {"transcript_path", qsTr}});
        check(!waitSession(a, "wquietslash", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "late slash: a session");
        qs.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}, {"working", false}});
        std::this_thread::sleep_for(std::chrono::milliseconds(900)); // well over the 0.25 s quiet time
        a.send({{"type", "prompt"}, {"ref", 173}, {"session", "wquietslash"}, {"text", "/foo"}});
        check(qs.next("type").value("text", "") == "/foo", "late slash: typed");
        qs.send({{"type", "typed"}, {"ok", true}});
        check(!waitSession(a, "wquietslash", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "late slash: busy");
        check(waitSession(a, "wquietslash", [](const json &s) { return s.value("state", "") != "busy"; }, 150).empty(),
              "late slash: not done before the quiet time since it was typed");
        check(!waitSession(a, "wquietslash", [](const json &s) { return s.value("state", "") == "idle"; }, 3000).empty(),
              "late slash: done afterwards");
    }


#ifdef __linux__
    // The screen shows no work but the transcript says a turn runs: the daemon waits, it does not spin.
    {
        LineClient sw;
        sw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wspin"}, {"cwd", project}, {"label", "spin"}, {"restart", true}, {"verify", true}});
        const std::string tr = home + "/spin-tr/spin-1.jsonl";
        writeFile(tr, "");
        hook("wspin", {{"hook_event_name", "SessionStart"}, {"session_id", "spin-1"}, {"source", "startup"}, {"transcript_path", tr}});
        check(!waitSession(a, "wspin", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "no spin: a session");
        auto screen = [&](bool working) { sw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}, {"working", working}}); };
        screen(true);
        check(!waitSession(a, "wspin", [](const json &s) { return s.value("state", "") == "busy"; }, 5000).empty(), "no spin: busy by the screen");
        json line = json::parse(userLine("go"));
        char stamp[32];
        const std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%S.000Z", std::gmtime(&now));
        line["timestamp"] = stamp;
        writeFile(tr, line.dump() + "\n");
        screen(false);
        std::this_thread::sleep_for(std::chrono::milliseconds(5000)); // past the 4 s of screen idle
        auto ticks = [&] {
            const std::string stat = readFile("/proc/" + std::to_string(daemon.pid()) + "/stat");
            std::istringstream fields(stat.substr(stat.rfind(')') + 2));
            std::string skip;
            for (int i = 0; i < 11; ++i) // fields 3 to 13
                fields >> skip;
            long user = 0, system = 0;
            fields >> user >> system;
            return user + system;
        };
        const long before = ticks();
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const long used = ticks() - before;
        check(used < ::sysconf(_SC_CLK_TCK) / 2, "no spin: the daemon rests (" + std::to_string(used) + " ticks in a second)");
    }
#endif

    // A model's quota named by `limit_kind`, screen dialogs in the log, and the
    // busy state a closed dialog leaves behind (30 s of idle prompt, 0.75 s here).
    {
        LineClient mw;
        mw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wlim"}, {"cwd", project}, {"label", "lim"}, {"restart", true}, {"verify", true},
                 {"clear", true}, {"submitCheck", true}});
        const std::string tr = home + "/lim-tr/lim-1.jsonl";
        writeFile(tr, userLine("start") + json({{"type", "system"}, {"subtype", "turn_duration"}}).dump() + "\n");
        hook("wlim", {{"hook_event_name", "SessionStart"}, {"session_id", "lim-1"}, {"source", "startup"}, {"transcript_path", tr}});
        auto state = [&](const std::string &want, int ms) {
            return !waitSession(a, "wlim", [&](const json &s) { return s.value("state", "") == want; }, ms).empty();
        };
        check(state("idle", 5000), "limit_kind: a session");
        auto append = [&](const json &line) { std::ofstream(tr, std::ios::app) << line.dump() << "\n"; };
        char stamp[32];
        const std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%S.000Z", std::gmtime(&now));
        json limit = json::parse(
            R"json({"parentUuid":"p-limit","isSidechain":false,"type":"assistant","uuid":"u-limit","timestamp":"2026-12-25T02:32:05.782Z","message":{"id":"msg_fixture","model":"<synthetic>","role":"assistant","stop_reason":"stop_sequence","type":"message","content":[{"type":"text","text":"You've hit your Fable limit · resets Dec 29, 2pm (Europe/Zurich)"}]},"requestId":"req_fixture")json"
            R"json(,"apiError":"usage_limit_reached","apiErrorParams":{"rate_limit_info":{"status":"rejected","resetsAt":1798549200,"rateLimitType":"seven_day_overage_included","overageStatus":"rejected","overageDisabledReason":"org_level_disabled","isUsingOverage":false},"limit_kind":"model","limit_model":"Fable","plan_limit_line":"You've hit your Fable limit · resets Dec 29, 2pm (Europe/Zurich)"})json"
            R"json(,"quotaLimits":{"status":"rejected","resetsAt":1798549200,"unifiedRateLimitFallbackAvailable":true,"rateLimitType":"seven_day_overage_included","overageStatus":"rejected","overageDisabledReason":"org_level_disabled","upgradePaths":["upgrade_plan","overage"],"isUsingOverage":false})json"
            R"json(,"error":"rate_limit","isApiErrorMessage":true,"apiErrorStatus":429,"apiErrorType":"rate_limit_error","perTurnEffort":"high","failedResponseHadNoToolCall":true,"madeBy":"model","session_id":"fixture-session","userType":"external","entrypoint":"cli","cwd":"/tmp/project","sessionId":"fixture-session","version":"2.1.358","gitBranch":"main","slug":"fixture","dataFlowOn":true})json");
        limit["timestamp"] = stamp;
        // No StopFailure hook: the poll alone reads a notification and the refusal of its turn.
        hook("wlim", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "fable job"}});
        check(state("busy", 5000), "limit_kind: busy");
        json note = json::parse(userLine("<task-notification><task-id>t1</task-id><status>completed</status></task-notification>"));
        std::ofstream(tr, std::ios::app) << note.dump() << "\n" << limit.dump() << "\n";
        const json attention = a.next("attention", [](const json &m) { return m.value("kind", "") == "limited" && m.value("session", "") == "wlim"; }, 3000);
        check(attention.value("text", "").find("Fable limit") != std::string::npos, "limit_kind: attention limited: " + attention.dump());
        const json after = waitSession(a, "wlim", [](const json &s) { return s.value("state", "") == "idle"; }, 3000);
        check(!after.empty() && after["limited"].is_null(), "limit_kind: idle at once, limited null: " + after.dump());
        check(a.next("attention", [](const json &m) { return m.value("kind", "") == "limited" && m.value("session", "") == "wlim"; }, 2500).empty(),
              "limit_kind: the attention comes once");
        check(!state("busy", 500), "limit_kind: stays idle");

        auto screen = [&](const json &dialog, bool working) {
            mw.send({{"type", "screen"}, {"dialog", dialog}, {"prompt", dialog.is_null()}, {"working", working}});
        };
        const std::string label(70, 'l');
        const std::string body = "\n  secret-command --token\n\n";
        const std::string first = "Pick one" + body + "\xE2\x9D\xAF 1. Switch   secret-description\n  2. " + label;
        const std::string moved = "Pick one" + body + "  1. Switch   secret-description\n\xE2\x9D\xAF 2. " + label;
        auto openDialog = [&](const std::string &text) {
            hook("wlim", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "go " + std::to_string(text.size())}});
            check(state("busy", 5000), "dialog: busy");
            screen(text, false);
            check(state("waiting", 5000), "dialog: waiting");
        };
        auto count = [&](const std::string &what) {
            const std::string log = readFile(fixture.daemonLog);
            std::size_t n = 0;
            for (std::size_t p = 0; (p = log.find(what, p)) != std::string::npos; p += what.size())
                ++n;
            return n;
        };
        auto logs = [&](const std::string &what) { // the log line comes a moment after the message
            for (int i = 0; i < 100 && count(what) == 0; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            return count(what) == 1;
        };
        const std::string logged = "wlim: screen dialog \"Pick one\", options: 1=\"Switch\", 2=\"" + std::string(60, 'l') + "\xE2\x80\xA6\"";
        openDialog(first);
        screen(moved, false); // the pointer moved: nothing new to log
        screen("Other title\n\n\xE2\x9D\xAF 1. Wait\n  2. Stop", false);
        const std::string other = "wlim: screen dialog \"Other title\", options: 1=\"Wait\", 2=\"Stop\"";
        check(logs(other), "dialog: a changed text is logged"); // and is in before the answer (another socket)
        a.send({{"type", "answer"}, {"ref", 170}, {"session", "wlim"}, {"choice", "key:1"}});
        check(mw.next("keys").value("data", "") == "1", "dialog: the key goes to the screen");
        check(logs("wlim: answer key:1 (\"Wait\")"), "dialog: the chosen label is logged");
        check(count(logged) == 1 && count(other) == 1,
              "dialog: one line for each dialog text");
        check(count("secret-") == 0, "dialog: no other text of a dialog in the log");

        const std::string forced = "wlim: busy since a screen dialog closed";
        screen(nullptr, true);
        check(state("busy", 5000), "safety net: busy again");
        check(!state("idle", 2000) && count(forced) == 0, "safety net: work on the screen keeps it busy");
        screen(nullptr, false);
        check(state("idle", 4000) && count(forced) == 1, "safety net: an idle prompt ends it");
        // A reply, then a hook, speak for the turn: the net is off.
        openDialog(first + " ");
        screen(nullptr, true);
        check(state("busy", 5000), "safety net: busy (reply)");
        append({{"type", "assistant"}, {"uuid", "r1"}, {"message", {{"content", {{{"type", "text"}, {"text", "on it"}}}}}}});
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        screen(nullptr, false);
        check(!state("idle", 2500), "safety net: off after a reply");
        hook("wlim", {{"hook_event_name", "Stop"}, {"last_assistant_message", "on it"}});
        check(state("idle", 5000), "safety net: Stop ends it");
        openDialog(first + "  ");
        screen(nullptr, true);
        check(state("busy", 5000), "safety net: busy (hook)");
        hook("wlim", {{"hook_event_name", "PostToolUse"}, {"tool_name", "Bash"}, {"tool_use_id", "tu1"}});
        screen(nullptr, false);
        check(!state("idle", 2500) && count(forced) == 1, "safety net: off after a hook");
    }

    daemon.stop();
    return finish();
}
