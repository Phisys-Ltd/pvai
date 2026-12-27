// Turns in a Claude terminal session: queued prompts, questions, restart of the daemon, login problems,
// permission modes, ended sessions, subagents, spoken prompts, usage limits.
//
// usage: pvai-session-turns-test /path/to/pvai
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
    auto agents = [](const json &s) {
        return s.contains("subagents") && s["subagents"].is_array() ? s["subagents"] : json(nullptr);
    };

    // The terminal session the checks below work on.
    LineClient wrapper;
    json term = startTerm(wrapper, a, project);
    {
        LineClient status;
        status.send({{"type", "status"}, {"claudePid", 4242}, {"id", "wterm"}, {"status", {{"version", "1.0.0"}, {"model", {{"display_name", "Opus"}}}}}});
        a.next("usage", [](const json &m) { return m.value("session", "") == "wterm"; });
    }

    // A prompt typed in the last moments of a turn (right on its Stop hook):
    // Claude Code puts it in its own queue, the box empties, and no
    // UserPromptSubmit comes. It stays in flight, the next prompt is not
    // typed on top of it; Claude Code's UserPromptSubmit delivers it, and a
    // queue it never takes up is reported.
    {
        LineClient qw;
        qw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wqueue"}, {"cwd", project}, {"label", "queue"}, {"restart", true}, {"verify", true}, {"clear", true}, {"submitCheck", true}});
        const std::string queueTr = home + "/queue-tr/queue-1.jsonl";
        writeFile(queueTr, userLine("start"));
        hook("wqueue", {{"hook_event_name", "SessionStart"}, {"session_id", "queue-1"}, {"source", "startup"}, {"transcript_path", queueTr}});
        check(!waitSession(a, "wqueue", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "a queue test session");
        const auto enqueue = [](const std::string &text) {
            return json({{"type", "queue-operation"}, {"operation", "enqueue"}, {"content", text}}).dump() + "\n";
        };
        // (a) the prompt stands in Claude Code's queue when the Stop hook comes
        a.send({{"type", "prompt"}, {"ref", 200}, {"session", "wqueue"}, {"text", "Titel bei 16"}});
        check(qw.next("type").value("text", "") == "Titel bei 16", "the first prompt is typed");
        qw.send({{"type", "typed"}, {"ok", true}});
        qw.send({{"type", "submitted"}, {"ok", true}, {"why", "box"}});
        std::ofstream(queueTr, std::ios::app) << enqueue("Titel bei 16");
        std::this_thread::sleep_for(std::chrono::milliseconds(900)); // the transcript is read
        hook("wqueue", {{"hook_event_name", "Stop"}, {"session_id", "queue-1"}, {"last_assistant_message", "Fertig."}});
        a.send({{"type", "prompt"}, {"ref", 201}, {"session", "wqueue"}, {"text", "Brauchen wir 4 Gradients"}});
        const json held = waitSession(a, "wqueue", [](const json &s) { return s.value("queued", 0) == 2; });
        check(!held.empty() && held.value("dialog", json()).is_null() && held.value("state", "") == "idle", "both count as queued, idle, no screen dialog: " + held.dump());
        check(qw.next("type", {}, 2500).empty(), "the next prompt is not typed on top of the queued one");
        check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 200; }, 300).empty(), "and the queued one is not reported delivered yet");
        // A queued prompt is listed in `queue` and can be taken back; the one in flight is not listed.
        a.send({{"type", "prompt"}, {"ref", 210}, {"session", "wqueue"}, {"text", "doch nicht"}, {"voice", true}});
        const json three = waitSession(a, "wqueue", [](const json &s) { return s.value("queued", 0) == 3; });
        const json queue = three.value("queue", json::array());
        check(queue.size() == 2 && queue[0].value("ref", 0) == 201 && queue[1].value("ref", 0) == 210 && queue[1].value("text", "") == "doch nicht"
                  && queue[1].value("voice", false) && queue[1].value("id", "").rfind("q", 0) == 0 && queue[1].value("origin", json()) == "owner",
              "queue lists the waiting prompts, oldest first: " + three.dump());
        const std::string takeBack = queue.size() == 2 ? queue[1].value("id", "") : "";
        a.send({{"type", "unqueue"}, {"ref", 211}, {"session", "wqueue"}, {"prompt", takeBack}});
        const json back = a.next("unqueued", [](const json &m) { return m.value("ref", 0) == 211; });
        check(back.value("text", "") == "doch nicht" && back.value("prompt", "") == takeBack, "unqueue gives the whole text back: " + back.dump());
        check(!waitSession(a, "wqueue", [](const json &s) { return s.value("queued", 0) == 2 && s.value("queue", json::array()).size() == 1; }).empty(),
              "and the queue is one shorter");
        a.send({{"type", "unqueue"}, {"ref", 212}, {"session", "wqueue"}, {"prompt", takeBack}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 212; }).value("reason", "") == "not-queued",
              "a prompt no longer queued: not-queued");
        // Claude Code takes its queue up after the turn: the prompt is delivered, then the next goes in
        std::ofstream(queueTr, std::ios::app) << json({{"type", "queue-operation"}, {"operation", "dequeue"}}).dump() << "\n";
        hook("wqueue", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "queue-1"}, {"prompt", "Titel bei 16"}});
        check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 200; }, 2000).value("ref", 0) == 200, "the queued prompt is delivered by its UserPromptSubmit");
        hook("wqueue", {{"hook_event_name", "Stop"}, {"session_id", "queue-1"}, {"last_assistant_message", "Ok."}});
        check(qw.next("type").value("text", "") == "Brauchen wir 4 Gradients", "then the next prompt is typed");
        qw.send({{"type", "typed"}, {"ok", true}});
        hook("wqueue", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "queue-1"}, {"prompt", "Brauchen wir 4 Gradients"}});
        hook("wqueue", {{"hook_event_name", "Stop"}, {"session_id", "queue-1"}, {"last_assistant_message", "Ok."}});
        { // the turn of a prompt an app sent says so (a wrapper that verifies knows which prompt it was)
            const json said = a.next("say", [](const json &m) { return m.value("session", "") == "wqueue"; });
            check(said.value("origin", json("missing")) == "owner", "say of the turn an app prompt started: origin owner: " + said.dump());
        }
        check(!waitSession(a, "wqueue", [](const json &s) { return s.value("state", "") == "idle" && s.value("queued", -1) == 0; }, 5000).empty(), "idle, nothing queued");
        // (b) Claude Code never takes the queue up: reported, not typed again
        a.send({{"type", "prompt"}, {"ref", 202}, {"session", "wqueue"}, {"text", "drei Gradients"}});
        check(qw.next("type").value("text", "") == "drei Gradients", "another prompt is typed");
        qw.send({{"type", "typed"}, {"ok", true}});
        std::ofstream(queueTr, std::ios::app) << enqueue("drei Gradients");
        std::this_thread::sleep_for(std::chrono::milliseconds(900));
        hook("wqueue", {{"hook_event_name", "Stop"}, {"session_id", "queue-1"}, {"last_assistant_message", "Zu."}});
        a.send({{"type", "prompt"}, {"ref", 203}, {"session", "wqueue"}, {"text", "und vier"}});
        check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 202; }, 25000).value("ref", 0) == 202, "it counts as delivered, it goes in with the next one");
        const json gone = a.next("attention", [](const json &m) { return m.value("session", "") == "wqueue" && m.value("kind", "") == "stuck"; }, 25000);
        check(!gone.empty() && gone.value("text", "") == "In Claude Code's queue: drei Gradients", "a queue Claude Code never takes up is reported: " + gone.dump());
        check(gone.value("held", false), "and marked as held, not as a prompt that did not run");
        check(a.next("dropped", {}, 300).empty(), "and is not dropped (a resend would arrive twice)");
        check(qw.next("type", {}, 3000).value("text", "") == "und vier", "and the prompt behind it goes in then");
        qw.send({{"type", "typed"}, {"ok", true}});
        hook("wqueue", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "queue-1"}, {"prompt", "drei Gradients\nund vier"}});
        hook("wqueue", {{"hook_event_name", "Stop"}, {"session_id", "queue-1"}, {"last_assistant_message", "Ok."}});
        check(!waitSession(a, "wqueue", [](const json &s) { return s.value("state", "") == "idle" && s.value("queued", -1) == 0; }, 5000).empty(), "idle, nothing queued");
        // (c) Claude Code absorbs the queued prompt into the running turn: no UserPromptSubmit, delivered, not typed again
        a.send({{"type", "prompt"}, {"ref", 204}, {"session", "wqueue"}, {"text", "Bis jetzt auf 63."}, {"voice", true}});
        check(!qw.next("type").empty(), "the voice prompt is typed");
        qw.send({{"type", "typed"}, {"ok", true}});
        std::ofstream(queueTr, std::ios::app) << enqueue("\xF0\x9F\x8E\x99 Bis jetzt auf 63.")
            << json({{"type", "queue-operation"}, {"operation", "remove"}, {"content", "\xF0\x9F\x8E\x99 Bis jetzt auf 63."}, {"reason", "absorbed_mid_turn"}}).dump() << "\n";
        check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 204; }, 3000).value("ref", 0) == 204, "an absorbed prompt is delivered without UserPromptSubmit");
        check(qw.next("snapshot", {}, 600).empty() && qw.next("type", {}, 300).empty(), "no snapshot, not typed again");
        // (d) the Return went in while a turn ran and the transcript shows no enqueue: that turn's Stop must not type it again
        hook("wqueue", {{"hook_event_name", "Stop"}, {"session_id", "queue-1"}, {"last_assistant_message", "Ok."}});
        check(!waitSession(a, "wqueue", [](const json &s) { return s.value("state", "") == "idle"; }, 5000).empty(), "idle before the duplicate test");
        a.send({{"type", "prompt"}, {"ref", 205}, {"session", "wqueue"}, {"text", "Message p11147fa8 from M4"}});
        check(qw.next("type").value("text", "") == "Message p11147fa8 from M4", "the peer message is typed");
        qw.send({{"type", "typed"}, {"ok", true}});
        qw.send({{"type", "submitted"}, {"ok", true}, {"why", "box"}});
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        for (int i = 0; i < 3; ++i) {
            hook("wqueue", {{"hook_event_name", "Stop"}, {"session_id", "queue-1"}, {"last_assistant_message", "Ok."}});
            check(qw.next("type", {}, 1200).empty(), "a Stop after the Return went in does not type the prompt again");
        }
    }

    // AskUserQuestion (0.5.33): the questions with their choices; option,
    // next and text answer them, the review comes last.
    {
        LineClient qw;
        qw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wq"}, {"cwd", project}, {"label", "q"}, {"restart", true}, {"verify", true}, {"clear", true}, {"paced", true}});
        hook("wq", {{"hook_event_name", "SessionStart"}, {"session_id", "q-1"}, {"source", "startup"}});
        check(!waitSession(a, "wq", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "a question session");
        hook("wq", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "q-1"}, {"prompt", "frag"}});
        const json questions = json::array(
            {{{"question", "Welche Früchte?"}, {"header", "Früchte"}, {"multiSelect", true},
              {"options", json::array({{{"label", "Apfel"}, {"description", "rot"}}, {{"label", "Kiwi"}, {"description", "grün"}}})}},
             {{"question", "Welche Stadt?"}, {"header", "Stadt"}, {"multiSelect", false},
              {"options", json::array({{{"label", "Bern"}, {"description", ""}}, {{"label", "Zürich"}, {"description", ""}}})}}});
        hook("wq", {{"hook_event_name", "PermissionRequest"}, {"session_id", "q-1"}, {"tool_name", "AskUserQuestion"},
                    {"tool_input", {{"questions", questions}}}});
        json asked = waitSession(a, "wq", [](const json &s) { return s.value("dialog", json()) == "question"; });
        const json info = sub(asked, "dialogInfo");
        check(info.value("current", -1) == 0 && info["questions"].size() == 2 && info["questions"][0]["options"][1].value("label", "") == "Kiwi"
                  && info["questions"][0]["selected"] == json::array() && info["questions"][1].value("multiSelect", true) == false,
              "dialogInfo.questions with their choices: " + info.dump());
        auto answer = [&](int ref, const std::string &choice) {
            a.send({{"type", "answer"}, {"ref", ref}, {"session", "wq"}, {"choice", choice}});
            for (int i = 0; i < 50; ++i) {
                const json m = a.next(2000);
                if (m.empty())
                    break;
                if (m.is_object() && m.value("ref", json()) == json(ref))
                    return m.value("type", "") == "rejected" ? m.value("reason", "") : m.value("type", "");
            }
            return std::string("none");
        };
        auto wrapperKeys = [](LineClient &w) { return w.next("keys").value("data", ""); };
        check(answer(60, "option:2") == "answered" && wrapperKeys(qw) == "2", "option:2 is the digit");
        check(!waitSession(a, "wq", [](const json &s) { return sub(s, "dialogInfo")["questions"][0]["selected"] == json::array({2}); }).empty(),
              "a multi-select choice is toggled on");
        check(answer(61, "text:frei") == "bad-choice", "no typed answer to a multi-select question");
        check(answer(62, "option:3") == "bad-choice", "no third choice");
        check(answer(63, "next") == "answered" && wrapperKeys(qw) == "\t", "next is Tab");
        check(!waitSession(a, "wq", [](const json &s) { return sub(s, "dialogInfo").value("current", -1) == 1; }).empty(), "on to the second question");
        check(answer(64, "text:Luzern am See") == "answered", "a typed answer");
        const json paced = qw.next("paced");
        check(paced["keys"] == json::array({"3", "\x1b[200~Luzern am See\x1b[201~", "\r"}), "paced: the field, the words, Return: " + paced.dump());
        check(!waitSession(a, "wq", [](const json &s) { return sub(s, "dialogInfo").value("current", -1) == 2 && s.value("state", "") == "waiting"; }).empty(),
              "then the review");
        check(answer(65, "option:1") == "bad-choice", "the review takes allow or deny");
        check(answer(66, "allow") == "answered" && wrapperKeys(qw) == "1", "allow on the review types 1 (Submit)");
        hook("wq", {{"hook_event_name", "Stop"}, {"session_id", "q-1"}, {"last_assistant_message", "Ok."}});
        check(!waitSession(a, "wq", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "the turn ends");

        // Previews: side by side, a digit only moves the highlight, so the daemon adds Return.
        hook("wq", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "q-1"}, {"prompt", "frag2"}});
        const json pq = json::array(
            {{{"question", "Which layout?"}, {"header", "Layout"}, {"multiSelect", false},
              {"options", json::array({{{"label", "A"}, {"description", "a"}, {"preview", "+--+"}}, {{"label", "B"}, {"description", "b"}, {"preview", ""}}})}},
             {{"question", "Which city?"}, {"header", "City"}, {"multiSelect", false},
              {"options", json::array({{{"label", "Bern"}, {"description", ""}}, {{"label", "Zug"}, {"description", ""}}})}}});
        hook("wq", {{"hook_event_name", "PermissionRequest"}, {"session_id", "q-1"}, {"tool_name", "AskUserQuestion"},
                    {"tool_input", {{"questions", pq}}}});
        const json pinfo = sub(waitSession(a, "wq", [](const json &s) { return s.value("dialog", json()) == "question"; }), "dialogInfo");
        check(pinfo["questions"][0]["options"][0].value("preview", "") == "+--+" && !pinfo["questions"][0]["options"][1].contains("preview")
                  && !pinfo["questions"][1]["options"][0].contains("preview"),
              "preview kept only when non-empty: " + pinfo.dump());
        check(answer(70, "text:frei") == "bad-choice", "no typed answer on a preview question");
        check(answer(71, "option:2") == "answered", "option on a preview question");
        check(qw.next("paced")["keys"] == json::array({"2", "\r"}), "paced: digit, Return");
        check(!waitSession(a, "wq", [](const json &s) { return sub(s, "dialogInfo").value("current", -1) == 1; }).empty(), "on to the second question");
        check(answer(72, "option:2") == "answered" && wrapperKeys(qw) == "2", "a plain question: the digit alone");
        check(!waitSession(a, "wq", [](const json &s) { return sub(s, "dialogInfo").value("current", -1) == 2 && s.value("state", "") == "waiting"; }).empty(), "the review");
        // allow on an open question is Return and keeps the dialog ours (no busy while it stands)
        check(answer(73, "allow") == "answered" && wrapperKeys(qw) == "1", "review allow: 1");
        hook("wq", {{"hook_event_name", "Stop"}, {"session_id", "q-1"}, {"last_assistant_message", "Ok."}});
        check(!waitSession(a, "wq", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "the turn ends again");

        // One multi-select question still has a review: Tab shows it, the dialog stays open until allow types 1.
        hook("wq", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "q-1"}, {"prompt", "frag3"}});
        const json mq = json::array(
            {{{"question", "Which colors?"}, {"header", "Pick"}, {"multiSelect", true},
              {"options", json::array({{{"label", "Red"}, {"description", ""}}, {{"label", "Green"}, {"description", ""}}})}}});
        hook("wq", {{"hook_event_name", "PermissionRequest"}, {"session_id", "q-1"}, {"tool_name", "AskUserQuestion"},
                    {"tool_input", {{"questions", mq}}}});
        waitSession(a, "wq", [](const json &s) { return s.value("dialog", json()) == "question"; });
        check(answer(80, "option:1") == "answered" && wrapperKeys(qw) == "1", "single multi: a digit toggles");
        check(answer(81, "next") == "answered" && wrapperKeys(qw) == "\t", "single multi: next is Tab");
        const json mrev = waitSession(a, "wq", [](const json &s) { return sub(s, "dialogInfo").value("current", -1) == 1; });
        check(!mrev.empty() && mrev.value("dialog", json()) == "question" && mrev.value("state", "") == "waiting",
              "single multi: the review keeps the dialog open: " + mrev.dump());
        check(answer(82, "option:1") == "bad-choice", "single multi: no choice on the review");
        check(answer(83, "allow") == "answered" && wrapperKeys(qw) == "1", "single multi: allow on the review types 1");
        check(!waitSession(a, "wq", [](const json &s) { return s.value("state", "") == "busy" && s.value("dialog", json()).is_null(); }).empty(),
              "single multi: busy after Submit");
        hook("wq", {{"hook_event_name", "Stop"}, {"session_id", "q-1"}, {"last_assistant_message", "Ok."}});
        check(!waitSession(a, "wq", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "single multi: the turn ends");
    }

    // A wrapper that registers again after a daemon restart: busy when its
    // transcript has a turn going on, idle when the last turn ended.
    {
        const std::string runFile = home + "/elsewhere/mid-turn.jsonl", doneFile = home + "/elsewhere/done.jsonl";
        const std::string prompt = R"({"type":"user","message":{"role":"user","content":"do it"}})";
        const std::string answer = R"({"type":"assistant","message":{"content":[{"type":"text","text":"On it."}]}})";
        const std::string end = R"({"type":"system","subtype":"turn_duration","durationMs":5})";
        writeFile(runFile, end + "\n" + prompt + "\n" + answer + "\n");
        writeFile(doneFile, prompt + "\n" + answer + "\n" + end + "\n");
        writeFile(runtime + "/pvai/wmid.claude", json({{"claudeSession", "mid-1"}, {"transcript", runFile}}).dump() + "\n");
        writeFile(runtime + "/pvai/wdone.claude", json({{"claudeSession", "done-1"}, {"transcript", doneFile}}).dump() + "\n");
        LineClient mid, done;
        mid.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wmid"}, {"cwd", project}, {"label", "mid"}, {"running", true}, {"restart", true}});
        done.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wdone"}, {"cwd", project}, {"label", "done"}, {"running", true}, {"restart", true}});
        // One list that has both: a wait for the first could read past the
        // list that shows the second.
        const json both = a.next("sessions", [](const json &m) {
            return sessionIn(m, "wmid").value("state", "") == "busy" && sessionIn(m, "wdone").value("state", "") == "idle";
        }, 10000);
        check(!both.empty(), "after a daemon restart: busy in the middle of a turn, idle after its end");
        // A turn a task notification started, taken over while it runs.
        const std::string wakeFile = home + "/elsewhere/wake.jsonl";
        const std::string notice =
            R"({"type":"attachment","isSidechain":false,"attachment":{"type":"queued_command","prompt":"<task-notification>\n<status>completed</status>\n</task-notification>"}})";
        const std::string tool = R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"t1","name":"Bash","input":{}}]}})";
        writeFile(wakeFile, prompt + "\n" + answer + "\n" + end + "\n" + notice + "\n" + tool + "\n");
        writeFile(runtime + "/pvai/wwake.claude", json({{"claudeSession", "wake-1"}, {"transcript", wakeFile}}).dump() + "\n");
        char stamp[32];
        const std::time_t soon = std::time(nullptr) - 30;
        std::tm tm{};
        gmtime_r(&soon, &tm);
        std::strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%S.000Z", &tm);
        const std::string freshFile = home + "/elsewhere/fresh.jsonl";
        json freshNotice = json::parse(notice);
        freshNotice["timestamp"] = stamp;
        writeFile(freshFile, prompt + "\n" + answer + "\n" + end + "\n" + freshNotice.dump() + "\n");
        writeFile(runtime + "/pvai/wfresh.claude", json({{"claudeSession", "fresh-1"}, {"transcript", freshFile}}).dump() + "\n");
        LineClient fresh;
        fresh.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wfresh"}, {"cwd", project}, {"label", "fresh"}, {"running", true}, {"restart", true}});
        check(!waitSession(a, "wfresh", [](const json &s) { return s.value("state", "") == "busy"; }).empty(),
              "taken over with a fresh unanswered task notification: busy");
        {
            char stampMac[32];
            const std::time_t t = std::time(nullptr) - 30;
            std::tm tmMac{};
            gmtime_r(&t, &tmMac);
            std::strftime(stampMac, sizeof stampMac, "%Y-%m-%dT%H:%M:%S.000Z", &tmMac);
            const json meta = {{"type", "user"}, {"isMeta", true}, {"timestamp", stampMac},
                               {"message", {{"role", "user"}, {"content", "Another Claude session sent a message: <agent-message from=\"x\">hi</agent-message>"}}}};
            const std::string macFile = home + "/elsewhere/mac.jsonl";
            writeFile(macFile, meta.dump() + "\n" + tool + "\n" + R"({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"t1","content":"ok"}]}})" "\n");
            writeFile(runtime + "/pvai/wmac.claude", json({{"claudeSession", "mac-1"}, {"transcript", macFile}}).dump() + "\n");
            LineClient macClient;
            macClient.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wmac"}, {"cwd", project}, {"label", "mac"}, {"running", true}, {"restart", true}});
            check(!waitSession(a, "wmac", [](const json &s) { return s.value("state", "") == "busy"; }).empty(),
                  "taken over in a turn a meta hand-back started, no turn end in the file: busy");
        }
        LineClient wake;
        wake.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wwake"}, {"cwd", project}, {"label", "wake"}, {"running", true}, {"restart", true}});
        check(!waitSession(a, "wwake", [](const json &s) { return s.value("state", "") == "busy"; }).empty(),
              "taken over in a turn a task notification started: busy");
        // A spoken turn taken over while it runs is still spoken at its Stop.
        const std::string spokenFile = home + "/elsewhere/spoken.jsonl";
        const std::string spokenPrompt = json({{"type", "user"}, {"message", {{"role", "user"}, {"content", "\xF0\x9F\x8E\x99 wie spaet ist es"}}}}).dump();
        writeFile(spokenFile, end + "\n" + spokenPrompt + "\n" + answer + "\n");
        writeFile(runtime + "/pvai/wspoken.claude", json({{"claudeSession", "spoken-1"}, {"transcript", spokenFile}}).dump() + "\n");
        LineClient spoken;
        spoken.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wspoken"}, {"cwd", project}, {"label", "spoken"}, {"running", true}, {"restart", true}});
        check(!waitSession(a, "wspoken", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "a spoken turn taken over: busy");
        hook("wspoken", {{"hook_event_name", "Stop"}, {"session_id", "spoken-1"}, {"last_assistant_message", "Kurz vor drei."}});
        const json spokenSay = a.next("say", [](const json &m) { return m.value("session", "") == "wspoken"; });
        check(!spokenSay.empty() && spokenSay.value("voice", false), "its Stop says voice=true: " + spokenSay.dump());
    }

    // Claude Code's login problems: the footer under the prompt box ("Not logged in") and an authentication
    // failure the transcript records, each an attention of kind "login", once per incident. Words that only appear in
    // an answer are none.
    {
        const std::string authFile = home + "/elsewhere/auth.jsonl";
        const std::string endLine = R"({"type":"system","subtype":"turn_duration","isSidechain":false})";
        writeFile(authFile, endLine + "\n");
        writeFile(runtime + "/pvai/wauth.claude", json({{"claudeSession", "auth-1"}, {"transcript", authFile}}).dump() + "\n");
        LineClient wrapperAuth;
        wrapperAuth.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wauth"}, {"cwd", project}, {"label", "auth"}, {"running", true}, {"restart", true}});
        check(!waitSession(a, "wauth", [](const json &) { return true; }).empty(), "a session for the login checks");
        a.drain();
        auto loginAttention = [&](int ms = 4000) {
            return a.next("attention", [](const json &m) { return m.value("session", "") == "wauth" && m.value("kind", "") == "login"; }, ms);
        };
        auto screen = [&](bool login) {
            wrapperAuth.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}, {"mode", "default"}, {"login", login}});
        };
        auto nowIso = [](int secondsAgo = 0) {
            std::time_t t = std::time(nullptr) - secondsAgo;
            char buffer[40];
            std::strftime(buffer, sizeof buffer, "%Y-%m-%dT%H:%M:%S.000Z", std::gmtime(&t));
            return std::string(buffer);
        };
        auto line = [](const std::string &uuid, const std::string &at, const std::string &text, const std::string &extra = {}) {
            return std::string(R"({"type":"assistant","uuid":")") + uuid + R"(","timestamp":")" + at + R"(","message":{"content":[{"type":"text","text":")" + text + R"("}]})"
                + extra + "}\n";
        };
        const std::string authFields = R"(,"error":"authentication_failed","isApiErrorMessage":true,"apiErrorStatus":401)";
        auto appendAuth = [&](const std::string &text) { std::ofstream(authFile, std::ios::app) << text; };

        screen(false);
        check(loginAttention(500).empty(), "no login problem on the footer: no attention");
        screen(true);
        const json first = loginAttention();
        check(!first.empty() && first.value("text", "") == "Claude Code is not logged in.", "the footer says it: attention login: " + first.dump());
        screen(true);
        check(loginAttention(500).empty(), "still shown: once per incident");
        screen(false);
        screen(true);
        check(!loginAttention().empty(), "gone and back (a login, then lost again): news again");
        screen(false);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        a.drain();

        // The transcript: only the structured fields count, and only a line written now.
        appendAuth(line("x1", nowIso(), "If it says Please run /login, run it. Not logged in", ""));
        check(loginAttention(1500).empty(), "an answer that says Please run /login is no login problem");
        appendAuth(line("x2", nowIso(86400), "Failed to authenticate. API Error: 401", authFields));
        check(loginAttention(1500).empty(), "an old authentication failure (a copied history) is none");
        appendAuth(line("x3", nowIso(), "Failed to authenticate. API Error: 401 OAuth access token is invalid.", authFields));
        const json fromFile = loginAttention();
        check(!fromFile.empty() && fromFile.value("text", "") == "Claude Code is not logged in, or its login has expired.",
              "an authentication failure in the transcript: attention login: " + fromFile.dump());
        appendAuth(line("x4", nowIso(), "Failed to authenticate. API Error: 401 again", authFields));
        check(loginAttention(1500).empty(), "the same incident: not again");
        appendAuth(line("x5", nowIso(), "A working answer."));
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        appendAuth(line("x6", nowIso(), "Failed to authenticate. API Error: 401 once more", authFields));
        check(!loginAttention().empty(), "a reply in between re-arms it");
        a.drain();
        hook("wauth", {{"hook_event_name", "Stop"}, {"session_id", "auth-1"}, {"last_assistant_message", "x"}});
        a.drain();
    }

    // The permission mode: from the hooks and the footer; a change is
    // Shift+Tab until the footer shows it, once round the cycle at most.
    {
        LineClient mw;
        mw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wmode"}, {"cwd", project}, {"label", "mode"}, {"restart", true}, {"verify", true},
                 {"modes", true}});
        hook("wmode", {{"hook_event_name", "SessionStart"}, {"session_id", "m-1"}, {"source", "startup"}, {"permission_mode", "default"}});
        check(!waitSession(a, "wmode", [](const json &s) { return s.value("mode", json()) == "default"; }).empty(),
              "the mode from the hook");
        a.send({{"type", "mode"}, {"ref", 50}, {"session", "wmode"}, {"mode", "plan"}});
        check(mw.next("keys").value("data", "") == "\x1b[Z", "a change presses Shift+Tab");
        mw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}, {"mode", "acceptEdits"}});
        check(mw.next("keys").value("data", "") == "\x1b[Z", "not there yet: again");
        mw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}, {"mode", "plan"}});
        json event = a.next("mode", [](const json &m) { return m.value("ref", 0) == 50; });
        check(event.value("state", "") == "done" && event.value("mode", "") == "plan" && event.value("session", "") == "wmode",
              "then done: " + event.dump());
        a.send({{"type", "mode"}, {"ref", 51}, {"session", "wmode"}, {"mode", "bypassPermissions"}});
        for (const char *m : {"default", "acceptEdits", "plan"}) {
            check(mw.next("keys").value("data", "") == "\x1b[Z", std::string("pressing on towards bypass, at ") + m);
            mw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}, {"mode", m}});
        }
        event = a.next("mode", [](const json &m) { return m.value("ref", 0) == 51; });
        check(event.value("state", "") == "failed" && event.value("error", "") == "unavailable",
              "a mode not in the cycle: unavailable after one round: " + event.dump());
        a.send({{"type", "mode"}, {"ref", 52}, {"session", "wmode"}, {"mode", "fast"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 52; }).value("reason", "") == "unknown-mode",
              "an unknown mode is refused");
        LineClient old;
        old.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wold"}, {"cwd", project}, {"label", "old"}, {"restart", true}, {"verify", true}});
        hook("wold", {{"hook_event_name", "SessionStart"}, {"session_id", "o-1"}, {"source", "startup"}});
        check(!waitSession(a, "wold", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "an older wrapper");
        a.send({{"type", "mode"}, {"ref", 53}, {"session", "wold"}, {"mode", "plan"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 53; }).value("reason", "") == "not-supported",
              "a wrapper that does not report the footer: not-supported");
    }


    // A session the app started that ends at once: the app hears why.
    {
        LineClient early;
        early.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wearly"}, {"cwd", project}, {"label", "early"}, {"detached", true}, {"restart", true}});
        check(!waitSession(a, "wearly", [](const json &) { return true; }).empty(), "a detached session registers");
        early.send({{"type", "exited"}, {"status", 1}, {"screen", "line 1\nNot logged in \xC2\xB7 Please run /login"}});
        const json ended = a.next("attention", [](const json &m) { return m.value("session", "") == "wearly"; });
        check(ended.value("kind", "") == "ended" && ended.value("text", "") == "line 1\nNot logged in \xC2\xB7 Please run /login",
              "an early end is an attention with the last lines: " + ended.dump());
    }
    {
        LineClient stopped;
        stopped.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wstop"}, {"cwd", project}, {"label", "stop"}, {"detached", true}, {"restart", true}});
        check(!waitSession(a, "wstop", [](const json &) { return true; }).empty(), "another detached session");
        a.send({{"type", "stop"}, {"ref", 35}, {"session", "wstop"}});
        check(stopped.next("terminate").value("type", "") == "terminate", "stop terminates it");
        stopped.send({{"type", "exited"}, {"status", 129}, {"screen", "bye"}});
        check(a.next("attention", [](const json &m) { return m.value("session", "") == "wstop"; }, 600).empty(),
              "a stopped session's end says nothing");
    }

    // 0.5.52: a session that ends with a prompt not taken tells every app,
    // with the whole text.
    {
        const std::string longText = std::string(300, 'x') + " the end";
        {
            LineClient dying;
            dying.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wdrop"}, {"cwd", project}, {"label", "drop"}, {"restart", true}, {"verify", true}});
            check(!waitSession(a, "wdrop", [](const json &) { return true; }).empty(), "dropped: a session registers");
            a.send({{"type", "prompt"}, {"ref", 700}, {"session", "wdrop"}, {"text", longText}});
            check(!waitSession(a, "wdrop", [](const json &s) { return s.value("queued", 0) == 1; }).empty(), "dropped: one prompt waits");
        }
        const json dropped = a.next("dropped", [](const json &m) { return !m.value("prompts", json::array()).empty(); });
        const json first = dropped.value("prompts", json::array()).empty() ? json::object() : dropped["prompts"][0];
        check(first.value("session", "") == "wdrop" && first.value("ref", 0) == 700 && first.value("text", "") == longText
                  && !first.contains("kept"),
              "a session without a conversation id ends: dropped, full text, no kept: " + dropped.dump());
    }

    // 0.5.52: what a Claude session with a known conversation did not take is
    // kept; a session that goes on with that conversation queues it again.
    {
        auto droppedOf = [&](int ref) {
            return a.next("dropped", [&](const json &m) {
                for (const auto &p : m.value("prompts", json::array()))
                    if (p.value("ref", 0) == ref)
                        return true;
                return false;
            });
        };
        {
            LineClient first;
            first.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wkeep1"}, {"cwd", project}, {"label", "keep1"}, {"restart", true}, {"verify", true}});
            hook("wkeep1", {{"hook_event_name", "SessionStart"}, {"session_id", "k-1"}, {"source", "startup"}});
            hook("wkeep1", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "k-1"}, {"prompt", "busy now"}});
            check(!waitSession(a, "wkeep1", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "kept: the session is busy");
            a.send({{"type", "prompt"}, {"ref", 710}, {"session", "wkeep1"}, {"text", "first later"}});
            a.send({{"type", "prompt"}, {"ref", 711}, {"session", "wkeep1"}, {"text", "second later"}, {"voice", true}});
            check(!waitSession(a, "wkeep1", [](const json &s) { return s.value("queued", 0) == 2; }).empty(), "kept: two prompts wait");
        }
        const json dropped = droppedOf(710);
        const json list = dropped.value("prompts", json::array());
        check(list.size() == 2 && list[0].value("ref", 0) == 710 && list[0].value("text", "") == "first later" && list[0].value("kept", false)
                  && list[1].value("ref", 0) == 711 && list[1].value("kept", false),
              "a session with a conversation id ends: dropped with kept: " + dropped.dump());
        LineClient second;
        second.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wkeep2"}, {"cwd", project}, {"label", "keep2"}, {"restart", true}, {"verify", true}});
        check(!waitSession(a, "wkeep2", [](const json &) { return true; }).empty(), "kept: a new wrapper registers");
        hook("wkeep2", {{"hook_event_name", "SessionStart"}, {"session_id", "k-1"}, {"source", "resume"}});
        check(!waitSession(a, "wkeep2", [](const json &s) { return s.value("queued", 0) == 2; }).empty(),
              "resuming that conversation queues both again");
        json typing = second.next("type");
        check(typing.value("text", "") == "first later", "the first goes in first: " + typing.dump());
        second.send({{"type", "typed"}, {"ok", true}});
        hook("wkeep2", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "k-1"}, {"prompt", "first later"}});
        const json delivered = a.next("delivered", [](const json &m) { return m.value("session", "") == "wkeep2"; });
        check(delivered.value("ref", 0) == 710, "and is delivered with its old ref: " + delivered.dump());
        hook("wkeep2", {{"hook_event_name", "Stop"}, {"session_id", "k-1"}, {"last_assistant_message", "ok"}});
        typing = second.next("type");
        check(typing.value("text", "").find("second later") != std::string::npos, "then the second: " + typing.dump());
        second.send({{"type", "typed"}, {"ok", true}});
        hook("wkeep2", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "k-1"}, {"prompt", "second later"}});
        check(a.next("delivered", [](const json &m) { return m.value("session", "") == "wkeep2"; }).value("ref", 0) == 711, "the second too");

        // A forgotten conversation drops what was kept for it, for good.
        writeFile(transcripts + "/k-f.jsonl", userLine("x"));
        {
            LineClient third;
            third.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wkeep3"}, {"cwd", project}, {"label", "keep3"}, {"restart", true}, {"verify", true}});
            hook("wkeep3", {{"hook_event_name", "SessionStart"}, {"session_id", "k-f"}, {"source", "startup"}});
            hook("wkeep3", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "k-f"}, {"prompt", "busy"}});
            a.send({{"type", "prompt"}, {"ref", 720}, {"session", "wkeep3"}, {"text", "lost soon"}});
            check(!waitSession(a, "wkeep3", [](const json &s) { return s.value("queued", 0) == 1; }).empty(), "forget: a prompt waits");
        }
        check(droppedOf(720).value("prompts", json::array())[0].value("kept", false), "forget: it is kept");
        a.send({{"type", "forget"}, {"ref", 721}, {"assistant", "claude"}, {"cwd", project}, {"id", "k-f"}});
        const json gone = droppedOf(720);
        const json goneList = gone.value("prompts", json::array());
        check(goneList.size() == 1 && goneList[0].value("text", "") == "lost soon" && !goneList[0].contains("kept"),
              "forgetting the conversation drops it for good, without kept: " + gone.dump());
    }

    // At most 16 prompts are kept per conversation: the oldest go first.
    {
        {
            LineClient cap;
            cap.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wcap"}, {"cwd", project}, {"label", "cap"}, {"restart", true}, {"verify", true}});
            hook("wcap", {{"hook_event_name", "SessionStart"}, {"session_id", "k-cap"}, {"source", "startup"}});
            hook("wcap", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "k-cap"}, {"prompt", "busy"}});
            for (int i = 0; i < 17; ++i)
                a.send({{"type", "prompt"}, {"ref", 800 + i}, {"session", "wcap"}, {"text", "p" + std::to_string(i)}});
            check(!waitSession(a, "wcap", [](const json &s) { return s.value("queued", 0) == 17; }).empty(), "cap: 17 prompts wait");
        }
        const json dropped = a.next("dropped", [](const json &m) { return m.value("prompts", json::array()).size() == 17; });
        int kept = 0;
        for (const auto &p : dropped.value("prompts", json::array()))
            kept += p.value("kept", false) ? 1 : 0;
        check(kept == 16 && !dropped["prompts"][0].contains("kept") && dropped["prompts"][16].value("kept", false),
              "only 16 are kept, the oldest is not: " + std::to_string(kept));
    }

    // 0.5.52: the wrapper's version, and what an old wrapper cannot do.
    {
        LineClient none, old, now, ancient;
        none.send({{"type", "register"}, {"claudePid", 4242}, {"id", "wv-none"}, {"cwd", project}, {"label", "none"}, {"restart", true}, {"verify", true}});
        old.send({{"type", "register"}, {"claudePid", 4242}, {"version", "0.5.44"}, {"id", "wv-old"}, {"cwd", project}, {"label", "old"}, {"restart", true}, {"verify", true}});
        now.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wv-now"}, {"cwd", project}, {"label", "now"}, {"restart", true}});
        const json all = a.next("sessions", [](const json &m) {
            return !sessionIn(m, "wv-none").empty() && !sessionIn(m, "wv-old").empty() && !sessionIn(m, "wv-now").empty();
        });
        const json noVersion = sessionIn(all, "wv-none");
        check(noVersion.contains("wrapperVersion") && noVersion["wrapperVersion"].is_null() && noVersion.value("stale", false),
              "a wrapper without a version: wrapperVersion null, stale: " + noVersion.dump());
        const json oldOne = sessionIn(all, "wv-old");
        check(oldOne.value("wrapperVersion", "") == "0.5.44" && oldOne.value("stale", false),
              "an older version is shown and stale: " + oldOne.dump());
        const json current = sessionIn(all, "wv-now");
        check(current.value("wrapperVersion", "") == kVersion && !current.contains("stale"),
              "the daemon's own version is not stale: " + current.dump());
        // A wrapper that reports a version before kMinWrapperVersion is refused; a missing one is served.
        hook("wv-none", {{"hook_event_name", "SessionStart"}, {"session_id", "wv-1"}, {"source", "startup"}});
        hook("wv-none", {{"hook_event_name", "PermissionRequest"}, {"session_id", "wv-1"}, {"tool_name", "Bash"}, {"tool_input", {{"command", "ls"}}}});
        check(!waitSession(a, "wv-none", [](const json &s) { return s.value("state", "") == "waiting"; }).empty(), "stale: a dialog waits");
        a.send({{"type", "answer"}, {"ref", 900}, {"session", "wv-none"}, {"choice", "allow"}});
        check(a.next("answered", [](const json &m) { return m.value("ref", 0) == 900; }).value("session", "") == "wv-none",
              "an answer to a wrapper without a version is served");
        ancient.send({{"type", "register"}, {"claudePid", 4242}, {"version", "0.5.43"}, {"id", "wv-43"}, {"cwd", project}, {"label", "old43"}, {"restart", true}, {"verify", true}});
        check(!waitSession(a, "wv-43", [](const json &s) { return s.value("stale", false); }).empty(), "0.5.43 registers, stale");
        for (const char *type : {"answer", "mode", "model", "restart", "clearInput"}) {
            a.send({{"type", type}, {"ref", 901}, {"session", "wv-43"}, {"mode", "plan"}, {"model", "opus"}, {"choice", "allow"}});
            check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 901; }).value("reason", "") == "stale-wrapper",
                  std::string(type) + " to a wrapper of 0.5.43 is rejected stale-wrapper");
        }
        a.send({{"type", "answer"}, {"ref", 902}, {"session", "wv-old"}, {"choice", "allow"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 902; }).value("reason", "") == "no-dialog",
              "0.5.44 is new enough: the answer reaches the session");
        a.send({{"type", "prompt"}, {"ref", 903}, {"session", "wv-none"}, {"text", "still typed"}});
        check(a.next("accepted", [](const json &m) { return m.value("ref", 0) == 903; }).value("session", "") == "wv-none",
              "a prompt goes through to a stale wrapper");
    }

    // A wrapper newer than the daemon (a daemon not restarted after an update):
    // not stale, and a restart is done inside it instead of replacing it with
    // the older program.
    {
        LineClient newer;
        newer.send({{"type", "register"}, {"claudePid", 4242}, {"version", "999.0.0"}, {"id", "wv-newer"}, {"cwd", project}, {"label", "newer"}, {"detached", true}, {"restart", true}, {"verify", true}});
        const json listed = waitSession(a, "wv-newer", [](const json &) { return true; });
        check(listed.value("wrapperVersion", "") == "999.0.0" && !listed.contains("stale"), "a newer wrapper is not stale: " + listed.dump());
        hook("wv-newer", {{"hook_event_name", "SessionStart"}, {"session_id", "wv-newer-1"}, {"source", "startup"}});
        check(!waitSession(a, "wv-newer", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "newer wrapper: idle");
        a.send({{"type", "restart"}, {"ref", 910}, {"session", "wv-newer"}});
        std::string first;
        for (json m = newer.next(3000); m.is_object() && !m.empty() && first.empty(); m = newer.next(3000))
            if (const std::string type = m.value("type", ""); type == "restart" || type == "terminate")
                first = type;
        check(first == "restart", "restart goes to the newer wrapper, which is not replaced: " + first);
    }

    // Subagents: running while their meta file has no `finished`; a task
    // notification starts a turn without UserPromptSubmit.
    const std::string run2 = home + "/elsewhere/run-2.jsonl";
    writeFile(run2, "");
    hook("wterm", {{"hook_event_name", "Notification"}, {"notification_type", "idle_prompt"}, {"transcript_path", run2}});
    const std::string agentMeta = home + "/elsewhere/run-2/subagents/agent-a1b2.meta.json";
    writeFile(home + "/elsewhere/run-2/subagents/agent-a1b2.jsonl", "{}\n");
    writeFile(agentMeta, R"({"agentType":"build-runner","description":"Build it","requestShape":"background","spawnDepth":1})");
    term = waitSession(a, "wterm", [&](const json &s) { return agents(s).size() == 1; }, 4000);
    const json agent = term.empty() ? json::object() : agents(term)[0];
    check(agent.value("id", "") == "a1b2" && agent.value("type", "") == "build-runner" && agent.value("description", "") == "Build it"
              && agent.value("background", false) && agent.value("startedAt", 0LL) > 1700000000,
          "a running subagent is listed: " + term.dump());
    auto append = [&](const std::string &line) { std::ofstream(run2, std::ios::app) << line << "\n"; };
    const std::string notification =
        R"({"type":"attachment","isSidechain":false,"attachment":{"type":"queued_command","prompt":"<task-notification>\n<status>completed</status>\n</task-notification>"}})";
    const std::string answerLine =
        R"({"type":"assistant","uuid":"u-a1","timestamp":"2026-10-31T12:00:05.250Z","message":{"content":[{"type":"text","text":"Noted."}],)"
        R"("usage":{"cache_creation":{"ephemeral_1h_input_tokens":343,"ephemeral_5m_input_tokens":0}}}})";
    // A spoken prompt: what follows without the owner typing is spoken too.
    // (Each Stop with its own text: the same event twice counts once.)
    int turn = 0;
    // A Stop alone while idle: a turn the transcript read has not shown yet.
    // (Apart from the last Stop: the same hook twice within 500 ms is one.)
    auto saidUnseen = [&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        hook("wterm", {{"hook_event_name", "Stop"}, {"last_assistant_message", "ok " + std::to_string(++turn)}});
        const json voice = a.next("say", [](const json &m) { return m.value("session", "") == "wterm"; }).value("voice", json());
        a.drain();
        return voice;
    };
    json lastSay; // the `say` of the last saidAnswer
    auto saidAnswer = [&](const std::string &prompt, const std::string &answer) {
        if (!prompt.empty())
            hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", prompt}});
        hook("wterm", {{"hook_event_name", "Stop"}, {"last_assistant_message", answer}});
        lastSay = a.next("say", [](const json &m) { return m.value("session", "") == "wterm"; });
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "Stop ends the turn");
        a.drain(); // later checks read the states that follow, not these
        return lastSay.value("voice", json());
    };
    auto said = [&](const std::string &prompt) { return saidAnswer(prompt, "ok " + std::to_string(++turn)); };
    check(said("\xF0\x9F\x8E\x99 hör zu") == json(true), "a spoken turn is spoken");
    check(said("[Message p1 from M4/w1, released by the owner. Answer with: ...]\nhi") == json(true),
          "an agent message after it is spoken too");
    check(said("Another Claude session sent a message:\n<agent-message from=\"a1\">\ndone\n</agent-message>") == json(true),
          "a subagent's hand-back after it is spoken too");
    check(said("<task-notification>\n<status>completed</status>\n</task-notification>") == json(true),
          "a task notification through UserPromptSubmit is spoken too");
    check(said("<system-reminder>\nnote</system-reminder>") == json(true), "a machine tag through UserPromptSubmit leaves the voice state");
    check(saidUnseen() == json(true), "a turn whose Stop comes before the transcript shows it is spoken too");
    append(notification);
    check(waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "busy"; }, 1200).empty(),
          "a task notification alone starts no turn");
    append(answerLine);
    term = waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "busy"; }, 3000);
    check(!term.empty(), "Claude answering it does: the idle session is busy");
    check(sub(term, "usage").value("cache", json()) == json({{"ttl", 3600}, {"at", 1793448005}}),
          "usage.cache from the last answer: " + term.dump());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    writeFile(agentMeta, R"({"agentType":"build-runner","description":"Build it","requestShape":"background","finished":true})");
    check(!waitSession(a, "wterm", [&](const json &s) { return agents(s) == json::array(); }, 4000).empty(),
          "a finished subagent leaves the list");
    // TaskStop writes no `finished`: the killed notification in the parent
    // ends the agent, its own transcript written later resumes it.
    {
        const std::string killedMeta = home + "/elsewhere/run-2/subagents/agent-k9.meta.json";
        const std::string killedLog = home + "/elsewhere/run-2/subagents/agent-k9.jsonl";
        append(R"({"type":"queue-operation","operation":"enqueue","content":"<task-notification>\n<task-id>k9</task-id>\n<status>killed</status>\n</task-notification>"})");
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        writeFile(killedLog, "{}\n");
        writeFile(killedMeta, R"({"agentType":"build-runner","description":"Stopped","requestShape":"background"})");
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
        term = waitSession(a, "wterm", [](const json &) { return true; }, 1000);
        check(agents(term).empty(), "a subagent a killed notification ended is not listed: " + term.dump());
        std::this_thread::sleep_for(std::chrono::milliseconds(3000));
        writeFile(killedLog, "{}\n{}\n");
        check(!waitSession(a, "wterm", [&](const json &s) { return agents(s).size() == 1 && agents(s)[0].value("id", "") == "k9"; }, 5000).empty(),
              "written after the notification: running again");
        std::remove(killedMeta.c_str());
        std::remove(killedLog.c_str());
        check(!waitSession(a, "wterm", [&](const json &s) { return agents(s).empty(); }, 4000).empty(), "gone with its files");
    }
    // A meta file read between its creation and its content: writing the
    // content changes no folder, the file is read again all the same.
    {
        const std::string lateMeta = home + "/elsewhere/run-2/subagents/agent-e5.meta.json";
        const std::string otherMeta = home + "/elsewhere/run-2/subagents/agent-f6.meta.json";
        writeFile(lateMeta, "");
        writeFile(otherMeta, R"({"agentType":"build-runner","description":"Other","requestShape":"background"})");
        // A scan that lists the other agent has seen the empty file too, and
        // one that drops it leaves no running agent to force the next ones.
        check(!waitSession(a, "wterm", [&](const json &s) { return agents(s).size() == 1; }, 4000).empty(), "scanned with an empty meta file");
        std::remove(otherMeta.c_str());
        check(!waitSession(a, "wterm", [&](const json &s) { return agents(s).empty(); }, 4000).empty(), "an empty meta file lists nothing");
        writeFile(lateMeta, R"({"agentType":"build-runner","description":"Late","requestShape":"background"})");
        check(!waitSession(a, "wterm", [&](const json &s) { return agents(s).size() == 1 && agents(s)[0].value("id", "") == "e5"; }, 5000).empty(),
              "a meta file written after a scan saw it empty is listed");
        std::remove(lateMeta.c_str());
        check(!waitSession(a, "wterm", [&](const json &s) { return agents(s).empty(); }, 4000).empty(), "and gone with its file");
    }
    { const json v = said(""); check(v == json(true), "and so is the turn a task notification started: " + v.dump()); }
    check(said("typed") == json(false), "a typed prompt ends that");
    check(lastSay.contains("origin") && lastSay["origin"].is_null(), "a turn typed in the terminal has origin null: " + lastSay.dump());
    check(lastSay.value("text", "") == "ok " + std::to_string(turn), "a typed turn without a 🔊 line: voice=false, the first sentence as text");
    check(saidAnswer("typed again", "Done.\n\xF0\x9F\x94\x8A Fertig.") == json(true) && lastSay.value("text", "") == "Fertig.",
          "a typed turn with a 🔊 line: voice=true, the line as text");
    check(saidAnswer("\xF0\x9F\x8E\x99 spoken", "Done.\n\xF0\x9F\x94\x8A Fertig.") == json(true) && lastSay.value("text", "") == "Fertig.",
          "a spoken turn with a 🔊 line: voice=true as before");
    check(saidAnswer("typed once more", "Only an answer. Second sentence.") == json(false) && lastSay.value("text", "") == "Only an answer.",
          "a typed turn without one: voice=false, the first sentence");
    check(saidUnseen() == json(false), "also for a turn whose Stop comes before the transcript shows it");
    check(said("[Message p2 from M4/w1, released by the owner. Answer with: ...]\nhi") == json(false),
          "and an agent message after a typed prompt is not spoken");
    check(said("Another Claude session sent a message:\n<agent-message from=\"a2\">\ndone\n</agent-message>") == json(false),
          "nor a subagent's hand-back after a typed prompt");
    // Claude Code stores a long delivered message as a paste.
    const std::string frame = "\n\n<pasted_content id=\"8916\">\n[Message p690cecbc from M4/w3c, released by the owner. Answer with: ...]\nhi\n</pasted_content id=\"8916\">";
    check(said("\xF0\x9F\x8E\x99 voice again") == json(true), "a spoken prompt");
    a.send({{"type", "prompt"}, {"ref", 20}, {"session", "wterm"}, {"text", "hi"}, {"from", "M4/w3c"}, {"fromLabel", "x"}});
    check(wrapper.next("type").value("text", "").rfind("[Message ", 0) == 0, "a daemon-typed agent message goes in");
    hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", frame}});
    check(said("") == json(true), "daemon-typed, confirmed as a paste: the voice state is unchanged");
    check(said(frame) == json(true), "terminal-typed paste frame around [Message: unchanged (text fallback)");
    check(said("\n\n<pasted_content id=\"1\">\nplain words\n</pasted_content id=\"1\">") == json(false),
          "terminal-typed plain text in a frame ends it");
    check(said("typed again") == json(false), "plain terminal text is not spoken");
    // A subagent's hand-back written as a meta line, no UserPromptSubmit: it
    // starts a turn the daemon sees only in the transcript.
    const std::string handBack =
        R"({"type":"user","isMeta":true,"message":{"role":"user","content":"Another Claude session sent a message:\n<agent-message from=\"a3\">\ndone\n</agent-message>"}})";
    auto handBackTurn = [&](const std::string &uuid) {
        append(handBack);
        std::string line = answerLine;
        line.replace(line.find("u-a1"), 4, uuid);
        append(line);
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "busy"; }, 3000).empty(),
              "a meta hand-back and its answer make the idle session busy");
    };
    auto stopSaid = [&]() {
        // Claude Code writes the turn's end into the file before the Stop hook runs.
        append(R"({"type":"system","subtype":"turn_duration","isSidechain":false})");
        std::this_thread::sleep_for(std::chrono::milliseconds(600)); // apart from the last Stop
        hook("wterm", {{"hook_event_name", "Stop"}, {"last_assistant_message", "ok " + std::to_string(++turn)}});
        const json voice = a.next("say", [](const json &m) { return m.value("session", "") == "wterm"; }).value("voice", json());
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "Stop ends the turn");
        a.drain();
        return voice;
    };
    auto unpromptedPermission = [&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        hook("wterm", {{"hook_event_name", "PermissionRequest"}, {"tool_name", "Bash"}, {"tool_input", {{"command", "ls"}}}});
        a.next("attention");
        hook("wterm", {{"hook_event_name", "Notification"}, {"notification_type", "permission_prompt"}, {"message", "Claude needs your permission"}});
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        a.drain();
    };
    check(said("typed") == json(false), "a typed prompt");
    handBackTurn("u-h0");
    { const json v = stopSaid(); check(v == json(false), "a meta hand-back turn after a typed prompt is not spoken: " + v.dump()); }
    unpromptedPermission();
    check(stopSaid() == json(false), "nor a turn that waited for a permission after a typed prompt");
    check(said("\xF0\x9F\x8E\x99 spoken") == json(true), "a spoken prompt");
    handBackTurn("u-h1");
    check(stopSaid() == json(true), "a meta hand-back turn after a spoken prompt is spoken");
    check(said("\xF0\x9F\x8E\x99 spoken again") == json(true), "a spoken prompt");
    unpromptedPermission();
    check(stopSaid() == json(true), "a turn that waited for a permission after a spoken prompt is spoken");
    // A notification and its answer inside a turn, read only after its Stop:
    // no turn of its own.
    hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "go"}});
    append(notification);
    append(answerLine);
    hook("wterm", {{"hook_event_name", "Stop"}, {"last_assistant_message", "ok"}});
    check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "idle after Stop");
    check(waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "busy"; }, 1200).empty(),
          "and stays idle: the notification belonged to the turn");
    // The same with Claude's answer written only after the Stop arrived.
    hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "again"}});
    append(notification);
    hook("wterm", {{"hook_event_name", "Stop"}, {"last_assistant_message", "ok"}});
    append(answerLine);
    check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "idle after that Stop");
    check(waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "busy"; }, 1200).empty(),
          "an answer that lands after the Stop starts no turn either");
    // An older Claude Code without PermissionRequest: the last tool call in
    // the transcript is what the permission is about.
    {
        std::ofstream(run2, std::ios::app)
            << R"({"type":"assistant","uuid":"u-t1","message":{"content":[{"type":"tool_use","id":"tu1","name":"Bash","input":{"command":"make"}}]}})" << "\n";
    }
    hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "build"}});
    hook("wterm", {{"hook_event_name", "Notification"}, {"notification_type", "permission_prompt"}, {"message", "Claude needs your permission to use Bash"}});
    check(!waitSession(a, "wterm", [](const json &s) {
              return s.value("dialogInfo", json()) == json({{"tool", "Bash"}, {"text", "make"}, {"message", "Claude needs your permission to use Bash"}});
          }).empty(), "without PermissionRequest, dialogInfo comes from the transcript");
    hook("wterm", {{"hook_event_name", "Stop"}, {"last_assistant_message", "ok"}});
    check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle" && s.value("dialogInfo", json()).is_null(); }).empty(),
          "dialogInfo goes with the dialog");

    // Claude Code retries a throttled request on its own and writes an api_error
    // system line each time; the next assistant line ends the wait.
    {
        char stamp[40];
        const std::time_t now = std::time(nullptr);
        std::tm utc{};
        gmtime_r(&now, &utc);
        std::strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%S.000Z", &utc);
        const json retryLine = {{"type", "system"}, {"subtype", "api_error"}, {"level", "error"}, {"uuid", "u-retry"}, {"timestamp", stamp},
                                {"retryInMs", 180000}, {"retryAttempt", 1}, {"maxRetries", 5},
                                {"error", {{"status", 429}, {"message", "Rate limited, try again later"}}}};
        a.drain();
        hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "throttled job"}});
        append(retryLine.dump());
        json term2 = waitSession(a, "wterm", [](const json &s) { return sub(s, "retry").value("attempt", 0) == 1; });
        check(!term2.empty() && term2["retry"].value("of", 0) == 5 && term2["retry"].value("status", 0) == 429
                  && term2["retry"].value("at", 0LL) == static_cast<long long>(now) + 180
                  && term2["retry"].value("text", "") == "Rate limited, try again later" && term2.value("state", "") == "busy",
              "an api_error line sets retry: " + term2.dump());
        append(R"({"type":"assistant","uuid":"u-after-retry","message":{"content":[{"type":"text","text":"back"}]}})");
        check(!waitSession(a, "wterm", [](const json &s) { return s["retry"].is_null(); }).empty(), "the next assistant line clears retry");
        hook("wterm", {{"hook_event_name", "Stop"}, {"last_assistant_message", "back"}});
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "idle after the retry turn");
    }

    // The usage limit: Claude Code writes the 429 as an assistant line and a
    // turn end, then goes on by itself at the reset (a dequeue line, no hook).
    {
        const long long resetsAt = static_cast<long long>(std::time(nullptr)) + 3600;
        const json limitLine = {{"type", "assistant"}, {"uuid", "u-lim"}, {"timestamp", "2026-11-02T19:21:52.424Z"},
                                {"message", {{"model", "<synthetic>"}, {"role", "assistant"},
                                             {"content", json::array({{{"type", "text"}, {"text", "You've hit your 5-hour limit \xC2\xB7 resets 11:20pm (Europe/Zurich)"}}})}}},
                                {"apiError", "usage_limit_reached"}, {"error", "rate_limit"}, {"isApiErrorMessage", true}, {"apiErrorStatus", 429},
                                {"quotaLimits", {{"status", "rejected"}, {"resetsAt", resetsAt}, {"rateLimitType", "five_hour"}}}};
        const std::string info = R"({"type":"system","subtype":"informational","content":"Usage limit reached"})";
        const std::string end = R"({"type":"system","subtype":"turn_duration","durationMs":1165})";
        const std::string dequeue = R"({"type":"queue-operation","operation":"dequeue","timestamp":"2026-11-02T22:21:22.796Z"})";
        auto isLimited = [](const json &s) { return sub(s, "limited").value("type", "") == "five_hour"; };
        a.drain();
        hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "long job"}});
        append(limitLine.dump());
        append(info);
        append(end);
        const json attention = a.next("attention", [](const json &m) { return m.value("kind", "") == "limited"; }, 3000);
        check(attention.value("session", "") == "wterm" && attention.value("text", "").find("5-hour limit") != std::string::npos,
              "attention limited: " + attention.dump());
        term = waitSession(a, "wterm", isLimited);
        check(!term.empty() && term.value("state", "") == "busy" && term["limited"].value("resetsAt", 0LL) == resetsAt
                  && term["limited"].value("text", "").find("resets 11:20pm") != std::string::npos,
              "the limit line: limited set, still busy: " + term.dump());
        check(waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }, 4500).empty(),
              "a turn end while limited does not end the busy state");
        append(dequeue);
        append(R"({"type":"user","message":{"role":"user","content":"continue"}})");
        term = waitSession(a, "wterm", [](const json &s) { return s["limited"].is_null(); });
        check(!term.empty() && term.value("state", "") == "busy", "the dequeue: limited null, still busy: " + term.dump());
        hook("wterm", {{"hook_event_name", "Stop"}, {"last_assistant_message", "done"}});
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle" && s["limited"].is_null(); }).empty(),
              "then Stop ends the turn");
        // A Stop that arrives while the limit waits changes nothing.
        hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "again"}});
        append(limitLine.dump());
        check(!waitSession(a, "wterm", isLimited).empty(), "limited again");
        hook("wterm", {{"hook_event_name", "Stop"}, {"last_assistant_message", "x"}});
        check(waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }, 1200).empty(), "a Stop during the limit: still busy");
        hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "typed again"}});
        term = waitSession(a, "wterm", [](const json &s) { return s["limited"].is_null() && s.value("state", "") == "busy"; });
        check(!term.empty(), "a prompt of the owner's ends the wait");
        // A turn end and no Stop: idle after a moment.
        append(answerLine);
        append(end);
        check(waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }, 1200).empty(), "a turn end: not idle at once");
        check(!waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }, 5000).empty(),
              "but idle after 3 s without a Stop");
    }

    // A model's own quota (Fable's) in the running turn: idle at once, one
    // attention, and nothing held busy until the reset.
    {
        const long long resetsAt = static_cast<long long>(std::time(nullptr)) + 3600;
        char nowIso[32];
        const std::time_t nowT = std::time(nullptr);
        std::strftime(nowIso, sizeof nowIso, "%Y-%m-%dT%H:%M:%S.000Z", std::gmtime(&nowT));
        auto fableAt = [&](const std::string &uuid, const std::string &stamp) {
            return json{{"type", "assistant"}, {"uuid", uuid}, {"timestamp", stamp},
                                {"message", {{"model", "<synthetic>"}, {"role", "assistant"},
                                             {"content", json::array({{{"type", "text"}, {"text", "You've reached your Fable limit. Run /usage-credits to continue or switch models with /model."}}})}}},
                                {"apiError", "model_requires_usage_credits"}, {"error", "rate_limit"}, {"isApiErrorMessage", true}, {"apiErrorStatus", 429},
                                {"quotaLimits", nullptr},
                                {"apiErrorParams", {{"rate_limit_info", {{"status", "rejected"}, {"resetsAt", resetsAt}, {"rateLimitType", "seven_day_overage_included"}}}}}};
            };
        const json fableLine = fableAt("u-fable", nowIso);
        a.drain();
        hook("wterm", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "fable job"}});
        // A copied history line from a fork is no news: no attention for it.
        append(fableAt("u-fable-old", "2020-01-01T00:00:00.000Z").dump());
        check(a.next("attention", [](const json &m) { return m.value("kind", "") == "limited"; }, 1500).empty(), "a copied old limit line is no attention");
        append(fableLine.dump());
        const json fable = a.next("attention", [](const json &m) { return m.value("kind", "") == "limited"; }, 3000);
        check(fable.value("session", "") == "wterm" && fable.value("text", "").find("Fable limit") != std::string::npos,
              "a Fable limit line in the running turn: attention limited: " + fable.dump());
        term = waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; }, 3000);
        check(!term.empty() && term["limited"].is_null(), "the session is idle at once, limited null: " + term.dump());
        check(a.next("attention", [](const json &m) { return m.value("kind", "") == "limited"; }, 2500).empty(), "attention limited comes once");
        check(waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "busy"; }, 1500).empty(),
              "nothing holds the session busy until the reset");
    }


    daemon.stop();
    return finish();
}
