// Prompts and commands that do not go in or do not end: send anyway, lost commands, Returns not acted on,
// compaction, prompts at the end of a turn.
//
// usage: pvai-session-stuck-test /path/to/pvai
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
    // The fake Claude Code screens of this program are Python scripts (a test PATH: /usr/bin, /bin).
    if (runCommand("PATH=/usr/bin:/bin python3 -c ''").status != 0) {
        std::printf("skip all checks: they need python3 in /usr/bin or /bin\n");
        return 77; // CMakeLists.txt: SKIP_RETURN_CODE
    }
    Fixture fixture(argv[0], argv[1], {false, false});
    FIXTURE_NAMES

    // The terminal session the checks below work on.
    LineClient wrapper;
    json term = startTerm(wrapper, a, project);

    // 0.5.71: "send anyway" never presses Return into something that is not
    // our text. A fake Claude Code logs every paste (P:) and every Return (R)
    // it gets; "offer" draws Claude Code's auto mode offer under the box,
    // "plain" a plain box that never shows a paste.
    {
        const std::string tui = bin + "/fake-tui-offer.py";
        writeFile(tui,
                  "import os, sys, tty\n"
                  "tty.setraw(0)\n"
                  "log, mode = sys.argv[1], sys.argv[2]\n"
                  "rule = '\\u2500' * 60\n"
                  "def note(s):\n"
                  "    with open(log, 'a') as f: f.write(s + '\\n')\n"
                  "text = '\\x1b[2J\\x1b[20;1H' + rule + '\\r\\n\\u276f \\r\\n' + rule + '\\r\\n'\n"
                  "if mode == 'offer':\n"
                  "    text += (rule + '\\r\\n Teach auto mode about your environment?\\r\\n Auto mode works better when it knows your environment.\\r\\n\\r\\n"
                  " \\u276f 1. Yes\\r\\n   2. Not now\\r\\n   3. Don\\'t show again\\r\\n\\r\\n Enter to confirm \\u00b7 Esc to cancel')\n"
                  "elif mode == 'above':\n"
                  "    text = '\\x1b[2J\\x1b[3;1H' + rule + '\\r\\n Teach auto mode about your environment?\\r\\n Auto mode works better when it knows your environment.\\r\\n\\r\\n"
                  " > 1. Yes\\r\\n   2. Not now\\r\\n   3. Don\\'t show again\\r\\n\\r\\n Enter to confirm \\u00b7 Esc to cancel\\r\\n' + rule + '\\r\\n>\\u00a0\\r\\n' + rule + '\\r\\n  ? for shortcuts'\n"
                  "else:\n"
                  "    text += '  ? for shortcuts'\n"
                  "os.write(1, b'\\x1b[?2004h' + text.encode())\n"
                  "while True:\n"
                  "    data = os.read(0, 4096)\n"
                  "    if not data: break\n"
                  "    if b'\\x1b[200~' in data: note('P:' + data.decode(errors='replace'))\n"
                  "    if b'\\r' in data: note('R')\n"
                  "    if b'\\x0b' in data or b'\\x15' in data or b'\\x7f' in data: note('K')\n",
                  false);
        auto launch = [&](const std::string &id, const std::string &logFile, const std::string &mode) {
            const std::string pidFile = home + "/" + id + ".pid";
            (void)!std::system(("cd '" + project + "' && " + g_pvai + " run --detached --id " + id + " -- python3 '" + tui + "' '" + logFile + "' " + mode
                               + " >/dev/null 2>&1 & echo $! > '" + pidFile + "'").c_str());
            check(!waitSession(a, id, [](const json &) { return true; }, 15000).empty(), id + ": the wrapper registers");
            hook(id, {{"hook_event_name", "SessionStart"}, {"session_id", id + "-1"}, {"source", "startup"}});
            check(!waitSession(a, id, [](const json &s) { return s.value("state", "") == "idle"; }, 15000).empty(), id + ": idle");
            return pidFile;
        };
        {
            const std::string log = home + "/offer.log";
            const std::string pidFile = launch("woffer", log, "offer");
            const json shown = waitSession(a, "woffer", [](const json &s) { return s.value("dialog", json()) == "screen"; }, 5000);
            check(!shown.empty() && shown["dialogInfo"].value("options", json::array()).size() == 3,
                  "the offer is a screen dialog with its three keys: " + shown.dump());
            a.send({{"type", "prompt"}, {"ref", 120}, {"session", "woffer"}, {"text", "diktat"}});
            a.send({{"type", "answer"}, {"ref", 121}, {"session", "woffer"}, {"choice", "send"}});
            std::this_thread::sleep_for(std::chrono::milliseconds(2500));
            check(readFile(log).empty(), "the offer stands: no paste, no Return: [" + readFile(log) + "]");
            (void)!std::system(("kill $(cat '" + pidFile + "') 2>/dev/null").c_str());
        }
        {
            // The list stands above a box that stays visible (Windows pointer):
            // no paste, no Return, no clearBox keys, even after "send anyway".
            const std::string log = home + "/above.log";
            const std::string pidFile = launch("wabove", log, "above");
            const json shown = waitSession(a, "wabove", [](const json &s) { return s.value("dialog", json()) == "screen"; }, 5000);
            check(!shown.empty() && shown["dialogInfo"].value("options", json::array()).size() == 3 && shown["dialogInfo"]["options"][0].value("cursor", false),
                  "above the box: a screen dialog with its three keys, cursor on 1: " + shown.dump());
            a.send({{"type", "prompt"}, {"ref", 124}, {"session", "wabove"}, {"text", "diktat"}});
            a.send({{"type", "answer"}, {"ref", 125}, {"session", "wabove"}, {"choice", "send"}});
            std::this_thread::sleep_for(std::chrono::milliseconds(3000));
            check(readFile(log).empty(), "above the box: no paste, no Return, no clear keys: [" + readFile(log) + "]");
            (void)!std::system(("kill $(cat '" + pidFile + "') 2>/dev/null").c_str());
        }
        {
            const std::string log = home + "/plain.log";
            const std::string pidFile = launch("wplain", log, "plain");
            a.send({{"type", "prompt"}, {"ref", 122}, {"session", "wplain"}, {"text", "diktat"}});
            check(!a.next("attention", [](const json &m) { return m.value("session", "") == "wplain" && m.value("kind", "") == "undelivered"; }, 30000).empty(),
                  "the box never shows the paste: the owner hears the prompt did not go in once the retries are over");
            std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // the wrapper has emptied the box
            a.send({{"type", "answer"}, {"ref", 123}, {"session", "wplain"}, {"choice", "send"}});
            check(!a.next("attention", [](const json &m) { return m.value("session", "") == "wplain" && m.value("kind", "") == "undelivered"; }, 40000).empty(),
                  "sent anyway, still not in the box: undelivered again");
            check(readFile(log).find('R') == std::string::npos && readFile(log).find("P:") != std::string::npos,
                  "pasted, but no Return was pressed: [" + readFile(log) + "]");
            (void)!std::system(("kill $(cat '" + pidFile + "') 2>/dev/null").c_str());
        }
    }

    // A fake wrapper: a prompt sent anyway that is not reported as typed
    // gives the screen back; a command Claude Code ran in its place is lost,
    // told to the owner with the whole text, and never typed again.
    {
        LineClient lw;
        lw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wlost"}, {"cwd", project}, {"label", "lost"}, {"restart", true}, {"verify", true},
                 {"clear", true}, {"submitCheck", true}, {"typedUnchecked", true}});
        hook("wlost", {{"hook_event_name", "SessionStart"}, {"session_id", "lost-1"}, {"source", "startup"}});
        check(!waitSession(a, "wlost", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "a lost-prompt test session");
        a.send({{"type", "prompt"}, {"ref", 130}, {"session", "wlost"}, {"text", "ein langer diktierter Satz"}});
        check(lw.next("type").value("verify", false), "typed with the check");
        lw.send({{"type", "screen"}, {"dialog", "busy"}, {"prompt", false}});
        lw.send({{"type", "typed"}, {"ok", false}, {"screen", "busy"}});
        check(!waitSession(a, "wlost", [](const json &s) { return s.value("dialog", json()) == "screen"; }).empty(), "blocked");
        a.send({{"type", "answer"}, {"ref", 131}, {"session", "wlost"}, {"choice", "send"}});
        const json anyway = lw.next("type");
        check(anyway.value("text", "") == "ein langer diktierter Satz" && !anyway.value("verify", true), "answer send types it unchecked");
        lw.send({{"type", "typed"}, {"ok", false}, {"screen", "offer"}});
        const json stuck = a.next("attention", [](const json &m) { return m.value("session", "") == "wlost" && m.value("kind", "") == "stuck"; }, 3000);
        check(!stuck.empty(), "unchecked and not typed: the owner is told");
        check(lw.next("type", {}, 2500).empty(), "and it is not typed again by itself");
        a.send({{"type", "answer"}, {"ref", 132}, {"session", "wlost"}, {"choice", "send"}});
        check(lw.next("type").value("text", "") == "ein langer diktierter Satz", "sent anyway once more");
        lw.send({{"type", "typed"}, {"ok", true}});
        hook("wlost", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "lost-1"}, {"prompt", "/auto-mode-setup"}});
        const json dropped = a.next(
            "dropped",
            [](const json &m) {
                const json prompts = m.value("prompts", json::array());
                return !prompts.empty() && prompts[0].value("session", "") == "wlost"; // wplain/woffer ending may report late
            },
            3000);
        check(!dropped.empty() && dropped["prompts"][0].value("text", "") == "ein langer diktierter Satz" && dropped["prompts"][0].value("ref", 0) == 130
                  && dropped["prompts"][0].value("session", "") == "wlost",
              "the lost prompt comes back whole: " + dropped.dump());
        check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 130; }, 500).empty(), "it is not reported delivered");
    }

    // A Return Claude Code did not act on (the wrapper says `submitted`
    // ok:false): a slash command ends as stuck, a prompt is typed once more
    // and then shown to the owner. Any compaction ends a pending /compact.
    {
        LineClient sw;
        sw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wstuck"}, {"cwd", project}, {"label", "stuck"}, {"restart", true}, {"verify", true}, {"clear", true}, {"submitCheck", true}});
        const std::string stuckTr = home + "/stuck-tr/stuck-1.jsonl"; // outside the conversations list
        writeFile(stuckTr, userLine("start"));
        hook("wstuck", {{"hook_event_name", "SessionStart"}, {"session_id", "stuck-1"}, {"source", "startup"}, {"transcript_path", stuckTr}});
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "a slash test session");
        // (a) a slash command whose Return did not take
        a.send({{"type", "prompt"}, {"ref", 80}, {"session", "wstuck"}, {"text", "/context"}});
        check(sw.next("type").value("text", "") == "/context", "the slash command is typed");
        sw.send({{"type", "typed"}, {"ok", true}});
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "busy while the command is pending");
        sw.send({{"type", "submitted"}, {"ok", false}, {"screen", "SECRET talk above\n\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\n\xE2\x9D\xAF /context\n\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\n  ? for shortcuts"}});
        // The first failure types it once more; the second waits for the owner.
        check(sw.next("type").value("text", "") == "/context", "the slash command is typed once more");
        {
            const std::string log = readFile(daemonLog);
            check(log.find("[screen: \xE2\x9D\xAF /context | ? for shortcuts]") != std::string::npos && log.find("SECRET talk") == std::string::npos,
                  "the log shows the box and footer of the stuck command, not the conversation above");
        }
        sw.send({{"type", "typed"}, {"ok", true}});
        sw.send({{"type", "submitted"}, {"ok", false}});
        const json stuck = a.next("attention", [](const json &m) { return m.value("kind", "") == "undelivered"; }, 2000);
        check(stuck.value("text", "") == "/context", "the second failure tells the app: " + stuck.dump());
        json waits = waitSession(a, "wstuck", [](const json &s) { return s.value("dialog", json()) == "undelivered"; });
        check(!waits.empty() && sub(waits, "dialogInfo").value("text", "") == "/context" && waits.value("queued", 0) == 1,
              "the command waits as an undelivered prompt: " + waits.dump());
        check(sw.next("type", {}, 1500).empty(), "it is not typed a third time by itself");
        a.send({{"type", "interrupt"}, {"ref", 79}, {"session", "wstuck"}});
        check(!a.next("dropped", [](const json &m) { return m["prompts"][0].value("ref", 0) == 80; }, 3000).empty(), "the owner can give it up");
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "idle" && s.value("dialog", json()).is_null(); }).empty(), "idle after the stuck command");
        hook("wstuck", {{"hook_event_name", "Stop"}, {"session_id", "stuck-1"}, {"last_assistant_message", "x"}}); // the hold after a refused Return ends
        // (b) a prompt whose Return did not take: never typed again by
        // itself (Claude Code may have taken it after all); the owner sees it
        a.send({{"type", "prompt"}, {"ref", 81}, {"session", "wstuck"}, {"text", "eins"}});
        check(sw.next("type").value("text", "") == "eins", "the prompt is typed");
        sw.send({{"type", "typed"}, {"ok", true}});
        sw.send({{"type", "submitted"}, {"ok", true}}); // ignored
        sw.send({{"type", "submitted"}, {"ok", false}});
        const json stuck2 = a.next("attention", [](const json &m) { return m.value("kind", "") == "undelivered"; }, 2000);
        check(stuck2.value("text", "") == "eins", "the failure tells the app: " + stuck2.dump());
        json shown = waitSession(a, "wstuck", [](const json &s) { return s.value("dialog", json()) == "undelivered"; });
        check(!shown.empty() && shown.value("queued", 0) == 1 && sub(shown, "dialogInfo").value("reason", "") == "return-ignored"
                  && sub(shown, "dialogInfo").value("text", "") == "eins",
              "and the owner sees an undelivered dialog, the prompt waits: " + shown.dump());
        check(sw.next("type", {}, 3000).empty(), "it is not typed again by itself");
        a.send({{"type", "answer"}, {"ref", 84}, {"session", "wstuck"}, {"choice", "send"}});
        check(sw.next("type").value("text", "") == "eins", "answer send types it");
        hook("wstuck", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "stuck-1"}, {"prompt", "eins"}});
        hook("wstuck", {{"hook_event_name", "Stop"}, {"session_id", "stuck-1"}, {"last_assistant_message", "Eins."}});
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "idle again");
        // (b2) the same prompt fails twice: dropped, not typed a third time;
        // the prompt behind it is held back until Claude Code works again
        a.send({{"type", "prompt"}, {"ref", 90}, {"session", "wstuck"}, {"text", "zwei"}});
        check(sw.next("type").value("text", "") == "zwei", "a prompt is typed");
        sw.send({{"type", "typed"}, {"ok", true}});
        sw.send({{"type", "submitted"}, {"ok", false}});
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("dialog", json()) == "undelivered"; }).empty(), "first failure: an undelivered dialog");
        a.send({{"type", "prompt"}, {"ref", 91}, {"session", "wstuck"}, {"text", "danach"}});
        a.send({{"type", "answer"}, {"ref", 92}, {"session", "wstuck"}, {"choice", "send"}});
        check(sw.next("type").value("text", "") == "zwei", "answer send types it once more");
        sw.send({{"type", "typed"}, {"ok", true}});
        sw.send({{"type", "submitted"}, {"ok", false}});
        const json dropped2 = a.next("dropped", [](const json &m) { return m["prompts"][0].value("ref", 0) == 90; }, 3000);
        check(!dropped2.empty() && dropped2["prompts"][0].value("text", "") == "zwei", "the second failure drops it: " + dropped2.dump());
        json idle2 = waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "idle" && s.value("dialog", json()).is_null(); });
        check(!idle2.empty() && idle2.value("queued", -1) == 1, "idle, no dialog, the next prompt waits: " + idle2.dump());
        check(sw.next("type", {}, 2000).empty(), "nothing is typed: not zwei again, and danach is held back");
        hook("wstuck", {{"hook_event_name", "Stop"}, {"session_id", "stuck-1"}, {"last_assistant_message", "x"}});
        check(sw.next("type").value("text", "") == "danach", "a hook that shows Claude Code working releases the queue");
        sw.send({{"type", "typed"}, {"ok", true}});
        hook("wstuck", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "stuck-1"}, {"prompt", "danach"}});
        hook("wstuck", {{"hook_event_name", "Stop"}, {"session_id", "stuck-1"}, {"last_assistant_message", "Danach."}});
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "idle" && s.value("queued", -1) == 0; }).empty(), "idle, queue empty");
        // (b3) interrupt on the failed-Return dialog drops the prompt
        a.send({{"type", "prompt"}, {"ref", 93}, {"session", "wstuck"}, {"text", "vier"}});
        check(sw.next("type").value("text", "") == "vier", "a prompt is typed");
        sw.send({{"type", "typed"}, {"ok", true}});
        sw.send({{"type", "submitted"}, {"ok", false}});
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("dialog", json()) == "undelivered"; }).empty(), "an undelivered dialog");
        a.send({{"type", "interrupt"}, {"ref", 94}, {"session", "wstuck"}});
        check(!a.next("dropped", [](const json &m) { return m["prompts"][0].value("ref", 0) == 93; }, 3000).empty(), "interrupt drops the stuck prompt");
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "idle" && s.value("dialog", json()).is_null() && s.value("queued", -1) == 0; }).empty(),
              "idle, dialog closed");
        check(sw.next("type", {}, 1500).empty(), "and it is not typed again");
        // (b4) the update notice: a reason in the dialog, restart accepted
        a.send({{"type", "prompt"}, {"ref", 95}, {"session", "wstuck"}, {"text", "fuenf"}});
        check(sw.next("type").value("text", "") == "fuenf", "a prompt is typed");
        sw.send({{"type", "typed"}, {"ok", true}});
        sw.send({{"type", "submitted"}, {"ok", false}, {"screen", "\xE2\x9C\x94 Update installed \xC2\xB7 Restart to update\n\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\n\xE2\x9D\xAF fuenf\n\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80"}});
        json upd = waitSession(a, "wstuck", [](const json &s) { return s.value("dialog", json()) == "undelivered"; });
        check(!upd.empty() && upd["dialogInfo"].value("reason", "") == "update-installed"
                  && upd["dialogInfo"].value("message", "") == "Claude Code installed an update and needs a restart.",
              "the dialog says why: " + upd.dump());
        check(readFile(daemonLog).find("installed an update and needs a restart") != std::string::npos, "the log says so");
        a.send({{"type", "restart"}, {"ref", 96}, {"session", "wstuck"}});
        check(!a.next("restarting", {}, 2000).empty(), "restart is accepted from that state");
        check(!sw.next("restart", {}, 2000).empty(), "the wrapper restarts");
        hook("wstuck", {{"hook_event_name", "SessionStart"}, {"session_id", "stuck-1"}, {"source", "resume"}, {"transcript_path", stuckTr}});
        check(sw.next("type").value("text", "") == "fuenf", "the queued prompt goes in after the restart");
        sw.send({{"type", "typed"}, {"ok", true}});
        hook("wstuck", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "stuck-1"}, {"prompt", "fuenf"}});
        hook("wstuck", {{"hook_event_name", "Stop"}, {"session_id", "stuck-1"}, {"last_assistant_message", "Fuenf."}});
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "idle again");
        a.send({{"type", "prompt"}, {"ref", 85}, {"session", "wstuck"}, {"text", "/context"}});
        check(sw.next("type").value("text", "") == "/context", "a command is typed");
        sw.send({{"type", "typed"}, {"ok", true}});
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "busy while it is pending");
        check(waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") != "busy"; }, 500).empty(), "a free box without output does not end it");
        // (c) an auto compact_boundary ends a pending /compact
        std::ofstream(stuckTr, std::ios::app) << userLine("<command-name>/context</command-name>") + userLine("<local-command-stdout>ctx</local-command-stdout>");
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "the output ends the /context");
        a.send({{"type", "prompt"}, {"ref", 82}, {"session", "wstuck"}, {"text", "/compact"}});
        check(sw.next("type").value("text", "") == "/compact", "/compact is typed");
        sw.send({{"type", "typed"}, {"ok", true}});
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "busy while /compact is pending");
        // Busy comes before the daemon has read `typed`; a boundary written
        // by then counts as older than the command. `delivered` follows it.
        check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 82; }).value("ref", 0) == 82, "and it is delivered");
        std::ofstream(stuckTr, std::ios::app) << R"({"type":"system","subtype":"compact_boundary","uuid":"cb1","compactMetadata":{"trigger":"auto"}})" "\n";
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "idle"; }, 5000).empty(), "an auto compaction ends a pending /compact");
        const std::string turnEnd = R"({"type":"system","subtype":"turn_duration","durationMs":5})" "\n";
        auto stamped = [](json line, std::time_t at) {
            char buf[32];
            std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S.000Z", std::gmtime(&at));
            line["timestamp"] = buf;
            return line.dump() + "\n";
        };
        // (d0) an old line left the transcript at running (a slash command
        // as a plain user line writes no turn end): a prompt typed after it
        // that never came is not taken as delivered, the screen is asked for
        std::ofstream(stuckTr, std::ios::app) << turnEnd
            << stamped(json::parse(userLine("/compact")), std::time(nullptr) - 7200);
        const std::string vierText = "[Message p0000vier from M4/wx (x), released by the owner.]\nVier, lang genug.";
        a.send({{"type", "prompt"}, {"ref", 86}, {"session", "wstuck"}, {"text", vierText}});
        check(sw.next("type").value("text", "") == vierText, "a prompt is typed after an old running line");
        sw.send({{"type", "typed"}, {"ok", true}});
        check(!sw.next("snapshot", {}, 27000).empty(), "an old running line is not this prompt: the daemon asks for the screen");
        check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 86; }, 300).empty(), "and it is not taken as delivered");
        sw.send({{"type", "snapshot"}, {"screen", "vier"}});
        check(!sw.next("clear", {}, 2000).empty(), "the box is emptied: typed again, the prompt is not added to its copy");
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("dialog", json()) == "undelivered"; }).empty(),
              "no dialog on the screen: the vanished prompt is undelivered, not a screen dialog");
        // The owner presses Return in the terminal on a box that held the
        // copy twice (before the clear above): it went out, not typed again
        hook("wstuck", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "stuck-1"}, {"prompt", vierText + vierText}});
        check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 86; }).value("ref", 0) == 86,
              "a prompt that holds the queued one twice delivers it");
        hook("wstuck", {{"hook_event_name", "Stop"}, {"session_id", "stuck-1"}, {"last_assistant_message", "Vier."}});
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "idle" && s.value("queued", -1) == 0; }).empty(),
              "idle after it, nothing queued");
        check(sw.next("type", {}, 1500).empty(), "and it is not typed a third time");
        // (d) typed, the turn runs in the transcript, but UserPromptSubmit
        // never comes: delivered, not typed a second time, no screen dialog
        std::ofstream(stuckTr, std::ios::app) << turnEnd;
        a.send({{"type", "prompt"}, {"ref", 83}, {"session", "wstuck"}, {"text", "drei"}});
        check(sw.next("type").value("text", "") == "drei", "a prompt is typed");
        sw.send({{"type", "typed"}, {"ok", true}});
        std::ofstream(stuckTr, std::ios::app) << stamped(json::parse(userLine("drei")), std::time(nullptr))
            << stamped(json::parse(R"({"type":"assistant","message":{"content":[{"type":"text","text":"Drei."}]}})"), std::time(nullptr));
        check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 83; }, 28000).value("ref", 0) == 83,
              "no UserPromptSubmit, but the turn runs: delivered");
        check(sw.next("snapshot", {}, 300).empty() && sw.next("type", {}, 300).empty(), "no snapshot, not typed again");
        json running = waitSession(a, "wstuck", [](const json &s) { return true; });
        check(running.value("state", "") == "busy" && running.value("dialog", json()).is_null() && running.value("queued", -1) == 0,
              "busy, no dialog, nothing queued: " + running.dump());
        std::ofstream(stuckTr, std::ios::app) << turnEnd;
        check(!waitSession(a, "wstuck", [](const json &s) { return s.value("state", "") == "idle"; }, 8000).empty(), "the turn end in the transcript ends it");
    }


    // A slash command that opens a dialog of its own ("Switch model?") was
    // taken: it is no failed Return, whether the wrapper says so or not.
    {
        LineClient dw;
        dw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wdlg"}, {"cwd", project}, {"label", "dlg"}, {"restart", true}, {"verify", true}, {"clear", true}, {"submitCheck", true}});
        const std::string tr = home + "/dlg-tr/dlg-1.jsonl";
        writeFile(tr, userLine("start"));
        hook("wdlg", {{"hook_event_name", "SessionStart"}, {"session_id", "dlg-1"}, {"source", "startup"}, {"transcript_path", tr}});
        const auto idle = [&] { return !waitSession(a, "wdlg", [](const json &s) { return s.value("state", "") == "idle" && s.value("dialog", json()).is_null(); }).empty(); };
        check(idle(), "a dialog test session");
        const std::string dialog = "Switch model?\n\nThis conversation is cached for the current model.\n\n"
                                   "\xE2\x9D\xAF 1. Yes, switch to Opus 5.6\n  2. No, go back\n\nEnter to confirm \xC2\xB7 Esc to cancel";
        const std::string snapshot = "\xE2\x9D\xAF /model opus\n\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\n" + dialog;
        const auto twoOptions = [&](const std::string &what) {
            json w = waitSession(a, "wdlg", [](const json &s) { return s.value("state", "") == "waiting" && s.value("dialog", json()) == "screen"; });
            check(!w.empty() && sub(w, "dialogInfo").value("options", json::array()).size() == 2, what + ": waiting on the dialog: " + w.dump());
        };
        const auto confirm = [&](int ref) {
            a.send({{"type", "answer"}, {"ref", ref}, {"session", "wdlg"}, {"choice", "key:1"}});
            check(dw.next("keys").value("data", "") == "1", "key:1 goes to Claude Code");
            std::ofstream(tr, std::ios::app) << userLine("<command-name>/model</command-name>") + userLine("<local-command-stdout>Set model to Opus 5.6</local-command-stdout>");
        };
        // (1) the app's switch, this wrapper's word; the dialog waits longer than the 30 s of a silent /model
        a.send({{"type", "model"}, {"ref", 200}, {"session", "wdlg"}, {"model", "opus"}});
        check(dw.next("type").value("text", "") == "/model opus", "the switch is typed");
        dw.send({{"type", "typed"}, {"ok", true}});
        dw.send({{"type", "submitted"}, {"ok", true}, {"why", "dialog"}});
        dw.send({{"type", "screen"}, {"dialog", dialog}, {"prompt", false}});
        twoOptions("new wrapper");
        check(a.next("model", [](const json &m) { return m.value("ref", 0) == 200; }, 32000).empty(), "no answer while the dialog waits for the owner");
        confirm(201);
        const json done = a.next("model", [](const json &m) { return m.value("ref", 0) == 200; }, 3000);
        check(done.value("state", "") == "done", "the switch is done: " + done.dump());
        dw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        check(idle(), "idle after the switch");
        check(dw.next("type", {}, 1000).empty(), "typed once only");
        // (2) an older wrapper's ok:false with the dialog on the screen
        for (const bool typedPrompt : {false, true}) {
            const std::string what = typedPrompt ? "old wrapper, typed /model" : "old wrapper, app switch";
            const int ref = typedPrompt ? 220 : 210;
            if (typedPrompt)
                a.send({{"type", "prompt"}, {"ref", ref}, {"session", "wdlg"}, {"text", "/model opus"}});
            else
                a.send({{"type", "model"}, {"ref", ref}, {"session", "wdlg"}, {"model", "opus"}});
            check(dw.next("type").value("text", "") == "/model opus", what + ": typed");
            dw.send({{"type", "typed"}, {"ok", true}});
            std::this_thread::sleep_for(std::chrono::milliseconds(1700)); // the wrapper's check
            dw.send({{"type", "submitted"}, {"ok", false}, {"screen", snapshot}});
            dw.send({{"type", "screen"}, {"dialog", dialog}, {"prompt", false}});
            twoOptions(what);
            // (the log: the wait above reads past `model` and `attention` messages)
            check(readFile(daemonLog).find("wdlg: /model opus stayed in the prompt box") == std::string::npos, what + ": taken, not stuck");
            confirm(ref + 1);
            if (!typedPrompt) {
                const json set = a.next("model", [&](const json &m) { return m.value("ref", 0) == ref; }, 3000);
                check(set.value("state", "") == "done", what + ": done: " + set.dump());
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // the output is read
            dw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
            check(idle(), what + ": idle after it");
            check(dw.next("type", {}, 1000).empty(), what + ": not typed again");
        }
        // (3) ok:false right after `typed`: the Return was never pressed
        a.send({{"type", "model"}, {"ref", 230}, {"session", "wdlg"}, {"model", "opus"}});
        check(dw.next("type").value("text", "") == "/model opus", "typed again for the skipped Return");
        dw.send({{"type", "typed"}, {"ok", true}});
        dw.send({{"type", "submitted"}, {"ok", false}, {"screen", snapshot}});
        const json skipped = a.next("model", [](const json &m) { return m.value("ref", 0) == 230; }, 3000);
        check(skipped.value("state", "") == "failed" && skipped.value("error", "") == "did not run", "a Return never pressed: did not run: " + skipped.dump());
    }

    // A Notification over a screen dialog. One that opened at a free prompt
    // (the limit dialog) has no turn: it stays a screen dialog.
    {
        LineClient lw;
        lw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wlim"}, {"cwd", project}, {"label", "lim"}, {"restart", true}, {"verify", true}});
        hook("wlim", {{"hook_event_name", "SessionStart"}, {"session_id", "lim-1"}, {"source", "startup"}});
        const auto state = [&](const std::string &st, const json &dialog) {
            return waitSession(a, "wlim", [&](const json &s) { return s.value("state", "") == st && s.value("dialog", json()) == dialog; });
        };
        check(!state("idle", nullptr).empty(), "a limit test session");
        auto turn = [&](int ref, const std::string &text) {
            a.send({{"type", "prompt"}, {"ref", ref}, {"session", "wlim"}, {"text", text}});
            check(lw.next("type").value("text", "") == text, "a prompt is typed");
            lw.send({{"type", "typed"}, {"ok", true}});
            hook("wlim", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "lim-1"}, {"prompt", text}});
        };
        turn(240, "eins");
        hook("wlim", {{"hook_event_name", "StopFailure"}, {"session_id", "lim-1"}, {"error", "rate_limit"}, {"last_assistant_message", "limit"}});
        check(!state("idle", nullptr).empty(), "the turn ended in the limit");
        lw.send({{"type", "screen"}, {"dialog", "What do you want to do?\n\xE2\x9D\xAF 1. Stop and wait\n  2. Upgrade\n  3. Switch to usage credits\nEnter to confirm"}, {"prompt", false}});
        check(!state("waiting", "screen").empty(), "the limit dialog");
        a.send({{"type", "answer"}, {"ref", 241}, {"session", "wlim"}, {"choice", "key:3"}});
        check(lw.next("keys").value("data", "") == "3", "key:3");
        lw.send({{"type", "screen"}, {"dialog", "Browser opened to manage usage credits.\nEsc to close"}, {"prompt", false}});
        hook("wlim", {{"hook_event_name", "Notification"}, {"session_id", "lim-1"}, {"notification_type", "agent_needs_input"}, {"message", "Claude Code needs your attention"}});
        check(waitSession(a, "wlim", [](const json &s) { return s.value("dialog", json()) != "screen"; }, 1000).empty(), "a Notification leaves the screen dialog");
        a.send({{"type", "answer"}, {"ref", 242}, {"session", "wlim"}, {"choice", "deny"}});
        check(lw.next("keys").value("data", "") == "\x1b", "deny is Esc");
        lw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        check(!state("idle", nullptr).empty(), "idle after the dialog, no turn");
        // Out of a running turn it is the permission dialog whose hook came late.
        turn(243, "zwei");
        lw.send({{"type", "screen"}, {"dialog", "Do it?\n\xE2\x9D\xAF 1. Yes\n  2. No\nEnter to confirm"}, {"prompt", false}});
        check(!state("waiting", "screen").empty(), "a screen dialog in a turn");
        hook("wlim", {{"hook_event_name", "Notification"}, {"session_id", "lim-1"}, {"notification_type", "permission_prompt"}, {"message", "Claude needs your permission"}});
        check(!state("waiting", "permission").empty(), "it becomes the permission dialog");
    }

    daemon.stop();
    return finish();
}
