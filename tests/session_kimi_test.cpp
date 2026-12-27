// Kimi Code over ACP and the welcome message: wrong-typed fields, the assistants list, then a fake agent
// (session/new, permissions, prompts, history, resume, rename, stop).
//
// usage: pvai-session-kimi-test /path/to/pvai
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
    Fixture fixture(argv[0], argv[1], {false, true});
    FIXTURE_NAMES
    FIXTURE_KIMI

    // A field of the wrong JSON type is one peer's error, not the daemon's end.
    {
        LineClient bad;
        bad.send({{"type", 1}});
        const json answer = bad.next("error");
        check(answer.value("code", "") == "bad-message", "a non-string type is answered with bad-message: " + answer.dump());
        LineClient typed;
        typed.send({{"type", "hello"}, {"client", 5}});
        check(typed.next("error").value("code", "") == "bad-message", "a wrong-typed field in a known message too");
        LineClient ok;
        ok.send(app());
        check(ok.next("welcome").value("type", "") == "welcome", "the daemon still answers after wrong-typed messages");
    }
    const json assistants = welcome.value("assistants", json());
    check(assistants.size() == 3 && assistants[0].value("name", "") == "claude" && assistants[0].value("title", "") == "Claude Code"
              && assistants[0].value("models", json()).size() == 4 && assistants[1].value("name", "") == "codex"
              && assistants[2].value("name", "") == "kimi" && assistants[2].value("title", "") == "Kimi Code"
              && assistants[2].contains("loggedIn") && assistants[2]["loggedIn"].is_null()
              && assistants[0].value("installed", false) && assistants[1].value("installed", false) && assistants[2].value("installed", false),
          "welcome lists the assistants as objects: " + assistants.dump());
    check(welcome.value("effort", false) && assistants[0].value("efforts", json()) == json({"low", "medium", "high", "xhigh", "max"})
              && assistants[1].value("efforts", json()) == json({"minimal", "low", "medium", "high", "xhigh"}) && !assistants[2].contains("efforts"),
          "welcome announces effort and lists the levels of Claude Code and Codex: " + welcome.dump());
    // A version the probe had not read by then comes with an `assistants` message.
    const json versions = {{"claude", "1.0.0"}, {"codex", "5.5.5"}, {"kimi", "2.4.1"}};
    json installed = welcome.value("installed", json::object());
    if (installed.size() < versions.size())
        installed = a.next("assistants", [&](const json &m) { return m.value("installed", json()) == versions; }, 15000)
                        .value("installed", installed);
    check(installed == versions, "welcome.installed: " + installed.dump());
    const json skill = welcome.value("skill", json());
    check(skill.value("name", "") == "pvai" && skill.value("summary", "").rfind("pvai skill: ", 0) == 0 && skill["targets"].size() == 2
              && skill["targets"][0].contains("path") && skill["targets"][0].value("status", "") != "",
          "welcome.skill: " + skill.dump());

    // ---- Kimi Code over ACP: the fake agent.
    {
        const json init = kimi.call("initialize");
        check(init.value("params", json()).value("protocolVersion", 0) == 1, "kimi acp is initialized: " + init.dump());
        kimi.respond(init, {{"protocolVersion", 1}, {"agentInfo", {{"name", "Kimi Code CLI"}, {"version", "2.4.1"}}},
                            {"agentCapabilities", {{"loadSession", true}}}});
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        a.send({{"type", "start"}, {"ref", 40}, {"assistant", "kimi"}, {"cwd", project}});
        json call = kimi.call("session/new");
        check(call.value("params", json()).value("cwd", "") == project, "start is session/new in the folder");
        kimi.send({{"jsonrpc", "2.0"}, {"id", call["id"]}, {"error", {{"code", -32000}, {"message", "Authentication required"}}}});
        check(a.next("rejected").value("reason", "") == "not-logged-in", "without a login: rejected not-logged-in");
        {
            LineClient b;
            b.send(app());
            const json again = b.next("welcome").value("assistants", json());
            check(again.size() == 3 && again[2].value("loggedIn", true) == false, "and welcome says loggedIn false");
        }
        a.send({{"type", "start"}, {"ref", 41}, {"assistant", "kimi"}, {"cwd", project}, {"args", {"-m", "kimi-k3"}}});
        call = kimi.call("session/new");
        const json modelOption = {{"id", "model"}, {"currentValue", "kimi-k2"},
                                  {"options", {{{"value", "kimi-k2"}, {"name", "Kimi K2"}}, {{"value", "kimi-k3"}, {"name", "Kimi K3"}}}}};
        kimi.respond(call, {{"sessionId", "k-1"}, {"configOptions", {modelOption}},
                            {"modes", {{"currentModeId", "default"},
                                       {"availableModes", {{{"id", "default"}, {"name", "Default"}}, {{"id", "plan"}, {"name", "Plan"}}}}}}});
        check(a.next("started").value("session", "") == "k-1", "a new Kimi session");
        a.send({{"type", "mode"}, {"ref", 47}, {"session", "k-1"}, {"mode", "plan"}});
        json modeCall = kimi.call("session/set_mode");
        check(modeCall.value("params", json()).value("modeId", "") == "plan", "a mode change is session/set_mode");
        kimi.respond(modeCall, json::object());
        const json modeSet = a.next("mode", [](const json &m) { return m.value("ref", 0) == 47; });
        check(modeSet.value("state", "") == "done" && modeSet.value("mode", "") == "plan", "and done: " + modeSet.dump());
        json set = kimi.call("session/set_config_option");
        check(set.value("params", json()).value("value", "") == "kimi-k3", "-m sets the model option");
        json chosen = modelOption;
        chosen["currentValue"] = "kimi-k3";
        kimi.respond(set, {{"configOptions", {chosen}}});
        const json model = a.next("usage", [](const json &m) { return sub(m, "usage").value("model", json()) == "Kimi K3"; });
        check(!model.empty(), "usage.model by name, after -m");
        json k1;
        a.send({{"type", "subscribe"}, {"session", "k-1"}});
        a.next("history");

        a.send({{"type", "prompt"}, {"ref", 42}, {"session", "k-1"}, {"text", "Hallo"}, {"voice", true}});
        const json prompt = kimi.call("session/prompt");
        const json blocks = prompt.value("params", json()).value("prompt", json());
        check(blocks.size() == 2 && blocks[0].value("text", "") == "\xF0\x9F\x8E\x99 Hallo" && blocks[1].value("type", "") == "resource",
              "session/prompt with the voice context as a resource: " + blocks.dump());
        kimi.update("k-1", {{"sessionUpdate", "tool_call"}, {"toolCallId", "t1"}, {"title", "Run ls"}, {"kind", "execute"},
                            {"status", "pending"}, {"rawInput", {{"command", "ls -la"}}}});
        kimi.send({{"jsonrpc", "2.0"}, {"id", "perm-1"}, {"method", "session/request_permission"},
                   {"params", {{"sessionId", "k-1"},
                               {"toolCall", {{"toolCallId", "t1"}, {"title", "Run ls"}, {"kind", "execute"}, {"rawInput", {{"command", "ls -la"}}}}},
                               {"options", {{{"optionId", "approve_once"}, {"name", "Approve"}, {"kind", "allow_once"}},
                                            {{"optionId", "approve_always"}, {"name", "Approve for this session"}, {"kind", "allow_always"}},
                                            {{"optionId", "reject"}, {"name", "Reject"}, {"kind", "reject_once"}}}}}}});
        const json asked = a.next("attention");
        check(asked.value("kind", "") == "permission" && asked.value("text", "") == "shell: ls -la", "a permission request asks: " + asked.dump());
        k1 = waitSession(a, "k-1", [](const json &s) { return s.value("state", "") == "waiting"; });
        const json info = sub(k1, "dialogInfo");
        check(k1.value("assistant", "") == "kimi" && k1.value("detached", false) && k1.value("stoppable", false)
                  && k1.value("dialog", json()) == "permission" && info.value("tool", "") == "shell" && info.value("text", "") == "ls -la"
                  && info.value("options", json()).size() == 3 && info["options"][1].value("id", "") == "approve_always",
              "dialog permission with the options: " + k1.dump());
        a.send({{"type", "answer"}, {"ref", 43}, {"session", "k-1"}, {"choice", "always"}});
        const json answered = kimi.answerTo("perm-1");
        check(answered.value("result", json()).value("outcome", json()) == json({{"outcome", "selected"}, {"optionId", "approve_always"}}),
              "answer always picks approve_always: " + answered.dump());
        kimi.update("k-1", {{"sessionUpdate", "tool_call_update"}, {"toolCallId", "t1"}, {"status", "completed"},
                            {"content", {{{"type", "content"}, {"content", {{"type", "text"}, {"text", "a.txt"}}}}}}});
        kimi.update("k-1", {{"sessionUpdate", "agent_message_chunk"}, {"content", {{"type", "text"}, {"text", "Da ist a.txt.\n"}}}});
        kimi.update("k-1", {{"sessionUpdate", "agent_message_chunk"}, {"content", {{"type", "text"}, {"text", "\xF0\x9F\x94\x8A Eine Datei."}}}});
        kimi.update("k-1", {{"sessionUpdate", "usage_update"}, {"used", 5000}, {"size", 200000}});
        kimi.respond(prompt, {{"stopReason", "end_turn"}});
        const json said = a.next("say", [](const json &m) { return m.value("session", "") == "k-1"; });
        check(said.value("text", "") == "Eine Datei." && said.value("voice", false), "the turn ends and says the 🔊 line: " + said.dump());
        check(said.value("origin", json("missing")) == "owner", "an app socket prompt's turn says origin owner: " + said.dump());
        k1 = waitSession(a, "k-1", [](const json &s) { return s.value("state", "") == "idle"; });
        check(sub(sub(k1, "usage"), "context") == json({{"percent", 3}, {"tokens", 5000}, {"size", 200000}}),
              "usage.context from usage_update: " + k1.dump());
        a.send({{"type", "subscribe"}, {"session", "k-1"}});
        const json hist = a.next("history", [](const json &m) { return m.value("session", "") == "k-1"; });
        std::string kinds;
        for (const auto &e : hist.value("entries", json::array()))
            kinds += e.value("kind", "") + ",";
        // The owner's answer to the permission dialog earlier is the daemon's own `answer` entry (since 0.7.0).
        check(kinds == "prompt,tool,answer,result,text,", "the history: prompt, tool, answer, result, text: " + hist.dump());
        check(hist["entries"].size() == 5 && hist["entries"][1].value("call", "") == "t1" && hist["entries"][3].value("call", "") == "t1",
              "kimi: tool and result share call: " + hist.dump());

        // An error with a null code and message still ends the turn.
        a.send({{"type", "prompt"}, {"ref", 48}, {"session", "k-1"}, {"text", "Nochmal"}});
        const json again = kimi.call("session/prompt");
        check(!again.is_null(), "a second Kimi prompt");
        kimi.send({{"jsonrpc", "2.0"}, {"id", again["id"]}, {"error", {{"code", nullptr}, {"message", nullptr}}}});
        const json failedSay = a.next("say", [](const json &m) { return m.value("session", "") == "k-1"; });
        check(failedSay.value("text", "") == "Kimi Code: the turn failed", "null code and message: the failure is said as for Codex: " + failedSay.dump());
        check(!waitSession(a, "k-1", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "and the session is idle again");
        // A cancelled turn: the interrupted entry's id is stable (named after the prompt's).
        a.send({{"type", "prompt"}, {"ref", 49}, {"session", "k-1"}, {"text", "Abbrechen"}});
        kimi.respond(kimi.call("session/prompt"), {{"stopReason", "cancelled"}});
        check(!waitSession(a, "k-1", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "kimi: idle after a cancelled turn");
        for (int i = 0; i < 2; ++i) { // twice: the same ids both times
            a.send({{"type", "subscribe"}, {"session", "k-1"}});
            const json again2 = a.next("history", [](const json &m) { return m.value("session", "") == "k-1"; });
            std::string promptId, interruptedId;
            for (const auto &e : again2.value("entries", json::array())) {
                if (e.value("kind", "") == "prompt" && e.value("text", "") == "Abbrechen")
                    promptId = e.value("id", "");
                if (e.value("kind", "") == "interrupted")
                    interruptedId = e.value("id", "");
            }
            check(!promptId.empty() && interruptedId == promptId + ":interrupted", "kimi: the interrupted entry's id is the prompt's: " + interruptedId);
        }
        // A completed edit shows its diff, a queued prompt its origin.
        a.send({{"type", "prompt"}, {"ref", 60}, {"session", "k-1"}, {"text", "Aendern"}});
        const json editTurn = kimi.call("session/prompt");
        a.send({{"type", "prompt"}, {"ref", 61}, {"session", "k-1"}, {"text", "Danach"}});
        const json queuedK = waitSession(a, "k-1", [](const json &s) { return s.value("queue", json::array()).size() == 1; });
        check(!queuedK.empty() && queuedK["queue"][0].value("origin", json()) == "owner", "a queued prompt has origin owner: " + queuedK.dump());
        kimi.update("k-1", {{"sessionUpdate", "tool_call"}, {"toolCallId", "e1"}, {"title", "Edit a.txt"}, {"kind", "edit"}, {"status", "completed"},
                            {"content", {{{"type", "diff"}, {"path", "/p/a.txt"}, {"oldText", "x\ny\n"}, {"newText", "x\nz\n"}},
                                         {{"type", "diff"}, {"path", "/p/n.txt"}, {"oldText", nullptr}, {"newText", "new\n"}}}}});
        kimi.respond(editTurn, {{"stopReason", "end_turn"}});
        const json next = kimi.call("session/prompt"); // the queued one goes now
        kimi.respond(next, {{"stopReason", "end_turn"}});
        check(!waitSession(a, "k-1", [](const json &s) { return s.value("state", "") == "idle" && s.value("queue", json::array()).empty(); }).empty(),
              "kimi: idle after the edit turn");
        a.send({{"type", "subscribe"}, {"session", "k-1"}});
        const json editHist = a.next("history", [](const json &m) { return m.value("session", "") == "k-1"; });
        std::string editResult;
        for (const auto &e : editHist.value("entries", json::array()))
            if (e.value("kind", "") == "result" && e.value("id", "") == "e1:result")
                editResult = e.value("text", "");
        check(editResult == "--- /p/a.txt\n+++ /p/a.txt\n@@ -1,2 +1,2 @@\n x\n-y\n+z\n--- /p/n.txt\n+++ /p/n.txt\n@@ -0,0 +1,1 @@\n+new\n",
              "kimi: an edit's diff content becomes a unified diff: " + editResult);
        a.drain();

        // Earlier sessions, and one played back.
        a.send({{"type", "conversations"}, {"assistant", "kimi"}, {"cwd", project}});
        call = kimi.call("session/list");
        kimi.respond(call, {{"sessions", {{{"sessionId", "k-old"}, {"cwd", project}, {"title", "Alte Frage <resource uri=\"pvai://voice-context\">This session runs"}, {"updatedAt", "2026-10-30T10:00:00Z"}},
                                          {{"sessionId", "k-1"}, {"cwd", project}, {"title", "Hallo"}, {"updatedAt", "2026-10-31T10:00:00Z"}}}}});
        const json list = a.next("conversations").value("conversations", json());
        check(list.size() == 1 && list[0].value("id", "") == "k-old" && list[0].value("title", "") == "Alte Frage"
                  && list[0].value("at", 0LL) == 1793354400,
              "conversations from session/list, without the running one: " + list.dump());
        a.send({{"type", "start"}, {"ref", 44}, {"assistant", "kimi"}, {"cwd", project}, {"resume", "k-old"}});
        call = kimi.call("session/load");
        check(call.value("params", json()).value("sessionId", "") == "k-old", "resume is session/load");
        kimi.update("k-old", {{"sessionUpdate", "user_message_chunk"}, {"content", {{"type", "text"}, {"text", "Alte Frage"}}}});
        kimi.update("k-old", {{"sessionUpdate", "agent_message_chunk"}, {"content", {{"type", "text"}, {"text", "Alte Antwort"}}}});
        kimi.respond(call, {{"configOptions", {modelOption}}});
        check(a.next("started").value("session", "") == "k-old", "the earlier session runs again");
        a.send({{"type", "subscribe"}, {"session", "k-old"}});
        const json old = a.next("history", [](const json &m) { return m.value("session", "") == "k-old"; });
        const json entries = old.value("entries", json::array());
        check(entries.size() == 2 && entries[0].value("kind", "") == "prompt" && entries[0].value("text", "") == "Alte Frage"
                  && entries[1].value("kind", "") == "text" && entries[1].value("text", "") == "Alte Antwort",
              "with its history played back: " + old.dump());
        check(a.next("say", [](const json &m) { return m.value("session", "") == "k-old"; }, 300).empty(), "the playback says nothing");

        // A rename is kept for the assistant's own sessions and wins when one is rebuilt.
        a.send({{"type", "rename"}, {"ref", 90}, {"session", "k-old"}, {"label", "  Mein Name  "}});
        const json kimiRenamed = a.next("renamed", [](const json &m) { return m.value("ref", 0) == 90; });
        check(kimiRenamed.value("session", "") == "k-old" && kimiRenamed.value("label", "") == "Mein Name", "kimi: renamed, trimmed: " + kimiRenamed.dump());
        check(json::parse(readFile(configHome + "/pvai/labels.json"), nullptr, false).value("kimi/k-old", "") == "Mein Name",
              "kimi: the rename is in labels.json");
        a.send({{"type", "stop"}, {"ref", 91}, {"session", "k-old"}});
        check(kimi.call("session/close").value("params", json()).value("sessionId", "") == "k-old", "kimi: closed");
        a.send({{"type", "start"}, {"ref", 92}, {"assistant", "kimi"}, {"cwd", project}, {"resume", "k-old"}, {"label", "Anders"}});
        call = kimi.call("session/load");
        kimi.respond(call, {{"configOptions", {modelOption}}});
        check(a.next("started").value("session", "") == "k-old", "kimi: played back again");
        check(!waitSession(a, "k-old", [](const json &s) { return s.value("label", "") == "Mein Name"; }).empty(),
              "kimi: the kept rename wins over the start request's label");
        a.send({{"type", "stop"}, {"ref", 45}, {"session", "k-old"}});
        check(kimi.call("session/close").value("params", json()).value("sessionId", "") == "k-old", "stop is session/close");
        a.send({{"type", "stop"}, {"ref", 46}, {"session", "k-1"}});
        check(!kimi.call("session/close").is_null(), "for both");

        // A first prompt that fails does not use up the voice context: the next one takes it.
        a.send({{"type", "start"}, {"ref", 93}, {"assistant", "kimi"}, {"cwd", project}});
        kimi.respond(kimi.call("session/new"), {{"sessionId", "k-voice"}});
        check(a.next("started", [](const json &m) { return m.value("ref", 0) == 93; }).value("session", "") == "k-voice", "a session for the voice context");
        const auto blocksOf = [](const json &m) { return m.value("params", json()).value("prompt", json()).size(); };
        a.send({{"type", "prompt"}, {"ref", 94}, {"session", "k-voice"}, {"text", "eins"}});
        const json first = kimi.call("session/prompt");
        check(blocksOf(first) == 2, "the first prompt carries the context");
        kimi.send({{"jsonrpc", "2.0"}, {"id", first["id"]}, {"error", {{"code", 1}, {"message", "no"}}}});
        check(!waitSession(a, "k-voice", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "it failed");
        a.send({{"type", "prompt"}, {"ref", 95}, {"session", "k-voice"}, {"text", "zwei"}});
        const json second = kimi.call("session/prompt");
        check(blocksOf(second) == 2, "after a failed prompt the context goes again: " + second.dump());
        kimi.respond(second, {{"stopReason", "end_turn"}});
        check(!waitSession(a, "k-voice", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "idle");
        a.send({{"type", "prompt"}, {"ref", 96}, {"session", "k-voice"}, {"text", "drei"}});
        const json third = kimi.call("session/prompt");
        check(blocksOf(third) == 1, "once it went in, not again: " + third.dump());
        kimi.respond(third, {{"stopReason", "end_turn"}});
        a.send({{"type", "stop"}, {"ref", 97}, {"session", "k-voice"}});
        kimi.call("session/close");
    }
    check(welcome.value("conversations", false), "welcome.conversations");

#ifdef __linux__
    // ---- A daemon that is killed takes its Kimi with it; a `pvai run` stays.
    {
        daemon.stop();
        const std::string pidFile = home + "/kimi.pid";
        // An agent that does not notice its input ending.
        writeFile(bin + "/kimi", "#!/bin/sh\ncase \"$1\" in\n--version) echo 2.4.1;;\nacp) echo $$ > '" + pidFile + "'; exec sleep 60;;\nesac\n",
                  true);
        daemon.start(g_pvai, appPort, 500, true);
        LineClient b;
        b.send(app());
        b.next("welcome");
        const std::string wrapper = "w0000beef";
        const pid_t run = spawnProgram(g_pvai, {"run", "--detached", "--id", wrapper, "--", "claude"}, false);
        check(!waitSession(b, wrapper, [](const json &) { return true; }, 10000).empty(), "a detached Claude session beside it");
        pid_t agent = 0;
        for (int i = 0; i < 100 && agent <= 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            agent = static_cast<pid_t>(std::atol(readFile(pidFile).c_str()));
        }
        check(agent > 0 && !processGone(agent), "the daemon runs kimi acp");
        ::kill(daemon.pid(), SIGKILL);
        daemon.wait();
        check(agent > 0 && processGone(agent, 1500), "kill -9 of the daemon ends it");
        if (agent > 0)
            ::kill(agent, SIGKILL); // (when it did not)
        daemon.start(g_pvai, appPort, 500, true);
        LineClient c;
        c.send(app());
        c.next("welcome");
        check(!processGone(run) && !waitSession(c, wrapper, [](const json &) { return true; }, 10000).empty(),
              "while the pvai run stays and comes back to the next daemon");
        c.send({{"type", "stop"}, {"ref", 301}, {"session", wrapper}});
        c.next("stopping");
        check(processGone(run, 10000), "and ends when stopped");
    }
#endif

    daemon.stop();
    return finish();
}
