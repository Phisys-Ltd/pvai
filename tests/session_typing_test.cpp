// How the daemon types into Claude Code: late Stops, pastes, Returns Claude Code ignores, Esc, trust and start
// dialogs, clear, send anyway.
//
// usage: pvai-session-typing-test /path/to/pvai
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

    // A `!` line in the wrapper's hands (typed, the answer not here yet) when
    // a late Stop of an earlier turn arrives: it is not put back and typed a
    // second time (the wrapper answered the second type with a failed check,
    // the retry then ran the line twice).
    {
        LineClient bw;
        bw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wbang"}, {"cwd", project}, {"label", "bang"}, {"restart", true}, {"verify", true}});
        hook("wbang", {{"hook_event_name", "SessionStart"}, {"session_id", "b-1"}, {"source", "startup"}});
        check(!waitSession(a, "wbang", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "bang: the session is idle");
        a.send({{"type", "prompt"}, {"ref", 90}, {"session", "wbang"}, {"text", "! echo once"}});
        check(bw.next("type").value("text", "") == "! echo once", "bang: the line is typed");
        hook("wbang", {{"hook_event_name", "Stop"}, {"session_id", "b-1"}, {"last_assistant_message", "Late."}});
        check(bw.next("type", {}, 800).empty(), "bang: a Stop while it is typed does not type it again");
        bw.send({{"type", "typed"}, {"ok", true}, {"how", "shown"}});
        check(bw.next("type", {}, 800).empty(), "bang: delivered once, no second copy typed");
        check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 90; }, 2000).value("ref", 0) == 90, "bang: delivered");
        bw.send({{"type", "typed"}, {"ok", false}, {"screen", "x"}});
        check(bw.next("type", {}, 800).empty(), "bang: a stray failed answer types nothing");
    }

    // A SessionStart (a compaction, /clear or /resume in the terminal) while
    // the wrapper is still pasting the prompt says nothing about that prompt:
    // it is not typed a second time.
    for (const std::string source : {"compact", "clear", "resume"}) {
        LineClient sw;
        const std::string id = "wstart" + source;
        const int ref = 9100 + static_cast<int>(source.size());
        sw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", id}, {"cwd", project}, {"label", "start " + source}, {"restart", true}, {"verify", true}});
        hook(id, {{"hook_event_name", "SessionStart"}, {"session_id", id + "-1"}, {"source", "startup"}});
        check(!waitSession(a, id, [](const json &s) { return s.value("state", "") == "idle"; }).empty(), source + ": the session is idle");
        a.send({{"type", "prompt"}, {"ref", ref}, {"session", id}, {"text", "once"}});
        check(sw.next("type").value("text", "") == "once", source + ": the prompt is typed");
        hook(id, {{"hook_event_name", "SessionStart"}, {"session_id", source == "compact" ? id + "-1" : id + "-2"}, {"source", source}});
        check(sw.next("type", {}, 1200).empty(), source + ": a SessionStart while it is pasted does not type it again");
        sw.send({{"type", "typed"}, {"ok", true}, {"how", "shown"}});
        check(sw.next("type", {}, 800).empty(), source + ": and not after the paste is confirmed");
        if (source == "compact") {
            // A compaction Claude Code starts on the Return, before it takes the prompt.
            sw.send({{"type", "submitted"}, {"ok", true}});
            hook(id, {{"hook_event_name", "SessionStart"}, {"session_id", id + "-1"}, {"source", "compact"}, {"timestamp", "2"}});
            check(sw.next("type", {}, 800).empty(), "compact: nor when it follows the Return");
        }
        hook(id, {{"hook_event_name", "UserPromptSubmit"}, {"session_id", source == "compact" ? id + "-1" : id + "-2"}, {"prompt", "once"}});
        check(a.next("delivered", [&](const json &m) { return m.value("ref", 0) == ref; }, 2000).value("ref", 0) == ref, source + ": delivered");
        hook(id, {{"hook_event_name", "Stop"}, {"session_id", source == "compact" ? id + "-1" : id + "-2"}, {"last_assistant_message", "Done."}});
        check(sw.next("type", {}, 800).empty(), source + ": nothing is left in the queue to type after the turn");
    }

    // 0.5.60: a paste the check did not see in time stays in the box; the
    // wrapper empties it before the retry, else the prompt goes in twice.
    // A fake Claude Code draws the box, shows the first paste only after
    // 6 s (past the 5 s paste deadline) and writes what Return submits.
    {
        const std::string tui = bin + "/fake-tui.py";
        const std::string submitted = home + "/tui.submitted";
        writeFile(tui,
                  "import os, sys, time, tty\n"
                  "tty.setraw(0)\n"
                  "box = ''\n"
                  "pastes = 0\n"
                  "def draw():\n"
                  "    rule = '\\u2500' * 40\n"
                  "    os.write(1, ('\\x1b[2J\\x1b[30;1H' + rule + '\\r\\n\\u276f ' + box + '\\r\\n' + rule + '\\r\\n  ? for shortcuts').encode())\n"
                  "os.write(1, b'\\x1b[?2004h')\n"
                  "draw()\n"
                  "buf = b''\n"
                  "while True:\n"
                  "    data = os.read(0, 4096)\n"
                  "    if not data: break\n"
                  "    buf += data\n"
                  "    while buf:\n"
                  "        if buf.startswith(b'\\x1b[200~'):\n"
                  "            end = buf.find(b'\\x1b[201~')\n"
                  "            if end < 0: break\n"
                  "            box += buf[6:end].decode()\n"
                  "            buf = buf[end + 6:]\n"
                  "            pastes += 1\n"
                  "            if pastes == 1: time.sleep(6)\n"
                  "        elif buf[:1] == b'\\x1b':\n"
                  "            if len(buf) < 6: break\n"
                  "            buf = buf[6:]\n"
                  "        else:\n"
                  "            c = buf[:1]; buf = buf[1:]\n"
                  "            if c == b'\\r':\n"
                  "                with open('" + submitted + "', 'a') as f: f.write(box + '\\n')\n"
                  "                box = ''\n"
                  "            elif c == b'\\x15': box = ''\n"
                  "            elif c == b'\\x7f': box = box[:-1]\n"
                  "            elif c != b'\\x0b': box += c.decode()\n"
                  "        draw()\n",
                  false);
        const std::string pidFile = home + "/tui.pid";
        (void)!std::system(("cd '" + project + "' && " + g_pvai + " run --detached --id wpaste -- python3 '" + tui
                           + "' >/dev/null 2>&1 & echo $! > '" + pidFile + "'").c_str());
        check(!waitSession(a, "wpaste", [](const json &) { return true; }, 15000).empty(), "paste: the wrapper registers");
        hook("wpaste", {{"hook_event_name", "SessionStart"}, {"session_id", "p-1"}, {"source", "startup"}});
        check(!waitSession(a, "wpaste", [](const json &s) { return s.value("state", "") == "idle"; }, 15000).empty(), "paste: idle");
        a.send({{"type", "prompt"}, {"ref", 70}, {"session", "wpaste"}, {"text", "eins"}});
        std::string got;
        for (int i = 0; i < 150 && got.empty(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            got = readFile(submitted);
        }
        check(got == "eins\n", "paste: a slow first paste goes in once, not twice: [" + got + "]");
        hook("wpaste", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "p-1"}, {"prompt", "eins"}});
        check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 70; }).value("session", "") == "wpaste",
              "paste: delivered");
        (void)!std::system(("kill $(cat '" + pidFile + "') 2>/dev/null").c_str());
    }

    // 0.5.63: a Return Claude Code ignores is pressed again by the wrapper;
    // one it ignores for good empties the box and the daemon types the
    // prompt once more, then tells the owner. The fake Claude Code logs every
    // paste and every Return with the box it saw, and drops the first N Returns.
    {
        const std::string tui = bin + "/fake-tui-ignore.py";
        writeFile(tui,
                  "import os, sys, time, tty\n"
                  "tty.setraw(0)\n"
                  "log = sys.argv[1]\n"
                  "ignore = int(sys.argv[2])\n"
                  "newline = len(sys.argv) > 3\n"
                  "box = ''\n"
                  "def draw():\n"
                  "    rule = '\u2500' * 40\n"
                  "    rows = '\\r\\n  '.join(box.split('\\n'))\n"
                  "    os.write(1, ('\\x1b[2J\\x1b[28;1H' + rule + '\\r\\n\u276f ' + rows + '\\r\\n' + rule + '\\r\\n  ? for shortcuts').encode())\n"
                  "def note(s):\n"
                  "    with open(log, 'a') as f: f.write(s.replace('\\n', '|') + '\\n')\n"
                  "os.write(1, b'\\x1b[?2004h')\n"
                  "draw()\n"
                  "buf = b''\n"
                  "while True:\n"
                  "    data = os.read(0, 4096)\n"
                  "    if not data: break\n"
                  "    buf += data\n"
                  "    while buf:\n"
                  "        if buf.startswith(b'\\x1b[200~'):\n"
                  "            end = buf.find(b'\\x1b[201~')\n"
                  "            if end < 0: break\n"
                  "            box += buf[6:end].decode()\n"
                  "            buf = buf[end + 6:]\n"
                  "            note('P:' + box)\n"
                  "        elif buf[:1] == b'\\x1b':\n"
                  "            if len(buf) < 6: break\n"
                  "            buf = buf[6:]\n"
                  "        else:\n"
                  "            c = buf[:1]; buf = buf[1:]\n"
                  "            if c == b'\\r':\n"
                  "                if ignore > 0:\n"
                  "                    ignore -= 1; note('I:' + box)\n"
                  "                    if newline: box += '\\n'\n"
                  "                else:\n"
                  "                    note('S:' + box); box = ''\n"
                  "            elif c == b'\\x15': box = ''\n"
                  "            elif c == b'\\x7f': box = box[:-1]\n"
                  "            elif c != b'\\x0b': box += c.decode()\n"
                  "        draw()\n",
                  false);
        auto launch = [&](const std::string &id, const std::string &logFile, int ignore, bool newline = false) {
            const std::string pidFile = home + "/" + id + ".pid";
            (void)!std::system(("cd '" + project + "' && " + g_pvai + " run --detached --id " + id + " -- python3 '" + tui + "' '" + logFile + "' "
                               + std::to_string(ignore) + (newline ? " newline" : "") + " >/dev/null 2>&1 & echo $! > '" + pidFile + "'").c_str());
            check(!waitSession(a, id, [](const json &) { return true; }, 15000).empty(), id + ": the wrapper registers");
            hook(id, {{"hook_event_name", "SessionStart"}, {"session_id", id + "-1"}, {"source", "startup"}});
            check(!waitSession(a, id, [](const json &s) { return s.value("state", "") == "idle"; }, 15000).empty(), id + ": idle");
            return pidFile;
        };
        const auto lines = [](const std::string &file) {
            std::vector<std::string> out;
            std::istringstream in(readFile(file));
            for (std::string l; std::getline(in, l);)
                out.push_back(l);
            return out;
        };
        // (a) the first Return is ignored, the second submits: one submission
        {
            const std::string log = home + "/ign1.log";
            const std::string pidFile = launch("wign1", log, 1);
            a.send({{"type", "prompt"}, {"ref", 90}, {"session", "wign1"}, {"text", "zwei"}});
            for (int i = 0; i < 100 && lines(log).size() < 3; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            std::this_thread::sleep_for(std::chrono::milliseconds(4000)); // no third Return, no retype
            check(lines(log) == std::vector<std::string>({"P:zwei", "I:zwei", "S:zwei"}), "ignored Return: pressed again, submitted once: [" + readFile(log) + "]");
            check(a.next("attention", [](const json &m) { return m.value("kind", "") == "stuck"; }, 100).empty(), "ignored Return: no stuck attention");
            hook("wign1", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "wign1-1"}, {"prompt", "zwei"}});
            check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 90; }).value("session", "") == "wign1", "ignored Return: delivered");
            (void)!std::system(("kill $(cat '" + pidFile + "') 2>/dev/null").c_str());
        }
        // (a2) the first Return becomes a new line in the box (0.5.68): the
        // box changed but still holds the prompt, so it is pressed again
        {
            const std::string log = home + "/ign3.log";
            const std::string pidFile = launch("wign3", log, 1, true);
            a.send({{"type", "prompt"}, {"ref", 92}, {"session", "wign3"}, {"text", "vier"}});
            for (int i = 0; i < 100 && lines(log).size() < 3; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            std::this_thread::sleep_for(std::chrono::milliseconds(4000));
            check(lines(log) == std::vector<std::string>({"P:vier", "I:vier", "S:vier|"}), "Return as a new line: pressed again: [" + readFile(log) + "]");
            hook("wign3", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "wign3-1"}, {"prompt", "vier"}});
            check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 92; }).value("session", "") == "wign3", "Return as a new line: delivered");
            (void)!std::system(("kill $(cat '" + pidFile + "') 2>/dev/null").c_str());
        }
        // (b) every Return is ignored: three presses, the box is emptied, the
        // owner is told; the prompt is not typed again by itself
        {
            const std::string log = home + "/ign2.log";
            const std::string pidFile = launch("wign2", log, 1000);
            a.send({{"type", "prompt"}, {"ref", 91}, {"session", "wign2"}, {"text", "drei"}});
            const json stuck = a.next("attention", [](const json &m) { return m.value("kind", "") == "undelivered"; }, 40000);
            check(stuck.value("text", "") == "drei", "ignored Returns: the owner is told: " + stuck.dump());
            const auto got = lines(log);
            const std::vector<std::string> want = {"P:drei", "I:drei", "I:drei", "I:drei", "I:drei", "I:drei"};
            check(got == want, "ignored Returns: 5 presses, not typed again: [" + readFile(log) + "]");
            (void)!std::system(("kill $(cat '" + pidFile + "') 2>/dev/null").c_str());
        }
    }

    // A slash command that opens a select of its own on Return: the box is
    // gone, a dialog stands, and the wrapper says the Return took.
    {
        const std::string tui = bin + "/fake-tui-select.py";
        writeFile(tui,
                  "import os, tty\n"
                  "tty.setraw(0)\n"
                  "box = ''\n"
                  "open_ = False\n"
                  "def draw():\n"
                  "    rule = '\u2500' * 40\n"
                  "    if open_:\n"
                  "        rows = ['\u276f /model opus', '', rule, '  Switch model?', '', '  \u276f 1. Yes, switch', '    2. No, go back', '', '  Enter to confirm \u00b7 Esc to cancel']\n"
                  "        os.write(1, ('\\x1b[2J\\x1b[15;1H' + '\\r\\n'.join(rows)).encode())\n"
                  "    else:\n"
                  "        os.write(1, ('\\x1b[2J\\x1b[28;1H' + rule + '\\r\\n\u276f ' + box + '\\r\\n' + rule + '\\r\\n  ? for shortcuts').encode())\n"
                  "os.write(1, b'\\x1b[?2004h')\n"
                  "draw()\n"
                  "buf = b''\n"
                  "while True:\n"
                  "    data = os.read(0, 4096)\n"
                  "    if not data: break\n"
                  "    buf += data\n"
                  "    while buf:\n"
                  "        if buf.startswith(b'\\x1b[200~'):\n"
                  "            end = buf.find(b'\\x1b[201~')\n"
                  "            if end < 0: break\n"
                  "            box += buf[6:end].decode()\n"
                  "            buf = buf[end + 6:]\n"
                  "        elif buf[:1] == b'\\x1b':\n"
                  "            if len(buf) < 6: break\n"
                  "            buf = buf[6:]\n"
                  "        else:\n"
                  "            c = buf[:1]; buf = buf[1:]\n"
                  "            if c == b'\\r' and box: open_ = True; box = ''\n"
                  "        draw()\n",
                  false);
        const std::string pidFile = home + "/wsel.pid";
        (void)!std::system(("cd '" + project + "' && " + g_pvai + " run --detached --id wsel -- python3 '" + tui + "' >/dev/null 2>&1 & echo $! > '" + pidFile + "'").c_str());
        check(!waitSession(a, "wsel", [](const json &) { return true; }, 15000).empty(), "wsel: the wrapper registers");
        hook("wsel", {{"hook_event_name", "SessionStart"}, {"session_id", "wsel-1"}, {"source", "startup"}});
        check(!waitSession(a, "wsel", [](const json &s) { return s.value("state", "") == "idle"; }, 15000).empty(), "wsel: idle");
        a.send({{"type", "prompt"}, {"ref", 96}, {"session", "wsel"}, {"text", "/model opus"}});
        for (int i = 0; i < 100 && readFile(daemonLog).find("wsel: submitted (dialog)") == std::string::npos; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const std::string log = readFile(daemonLog);
        check(log.find("wsel: submitted (dialog)") != std::string::npos && log.find("wsel: /model opus stayed") == std::string::npos,
              "a slash command's own select: the Return took");
        check(!waitSession(a, "wsel", [](const json &s) { return s.value("dialog", json()) == "screen"; }).empty(), "wsel: the select waits");
        (void)!std::system(("kill $(cat '" + pidFile + "') 2>/dev/null").c_str());
    }

    // A start screen that moves above the box all the time: the first prompt goes in all the same.
    // While a turn's line moves there instead, it does not.
    {
        const std::string tui = bin + "/fake-tui-moving.py";
        writeFile(tui,
                  "import os, select, tty\n"
                  "tty.setraw(0)\n"
                  "box, sent, buf, n = '', '', b'', 0\n"
                  "os.write(1, b'\\x1b[?2004h\\x1b[2J')\n"
                  "def draw():\n"
                  "    rule = '\u2500' * 40\n"
                  "    busy = os.path.exists(os.environ['HOME'] + '/wmove.busy')\n"
                  "    top = '\\x1b[2;1H\\x1b[K' + ' ' * (n % 20) + '*'\n"
                  "    line = '\\x1b[26;1H\\x1b[K' + ('\u273b Working\u2026 (%ds)' % n if busy else '')\n"
                  "    os.write(1, ('\\x1b[?2026h' + top + '\\x1b[4;1H\\x1b[K' + sent + line + '\\x1b[28;1H' + rule + '\\r\\n\\x1b[K\u276f ' + box + '\\r\\n' + rule + '\\r\\n  ? for shortcuts\\x1b[?2026l').encode())\n"
                  "while True:\n"
                  "    n += 1\n"
                  "    draw()\n"
                  "    if not select.select([0], [], [], 0.1)[0]: continue\n"
                  "    data = os.read(0, 4096)\n"
                  "    if not data: break\n"
                  "    buf += data\n"
                  "    while buf:\n"
                  "        if buf.startswith(b'\\x1b[200~'):\n"
                  "            end = buf.find(b'\\x1b[201~')\n"
                  "            if end < 0: break\n"
                  "            box += buf[6:end].decode()\n"
                  "            buf = buf[end + 6:]\n"
                  "        elif buf[:1] == b'\\x1b':\n"
                  "            if len(buf) < 6: break\n"
                  "            buf = buf[6:]\n"
                  "        else:\n"
                  "            c = buf[:1]; buf = buf[1:]\n"
                  "            if c == b'\\r' and box: sent, box = '\u276f ' + box, ''\n",
                  false);
        const std::string pidFile = home + "/wmove.pid", busy = home + "/wmove.busy";
        (void)!std::system(("cd '" + project + "' && HOME='" + home + "' " + g_pvai + " run --detached --id wmove -- python3 '" + tui + "' >/dev/null 2>&1 & echo $! > '" + pidFile + "'").c_str());
        check(!waitSession(a, "wmove", [](const json &) { return true; }, 15000).empty(), "wmove: the wrapper registers");
        hook("wmove", {{"hook_event_name", "SessionStart"}, {"session_id", "wmove-1"}, {"source", "startup"}});
        check(!waitSession(a, "wmove", [](const json &s) { return s.value("state", "") == "idle"; }, 15000).empty(), "wmove: idle");
        const auto logged = [&](const std::string &what, int seconds) {
            for (int i = 0; i < seconds * 10 && readFile(daemonLog).find("wmove: " + what) == std::string::npos; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            return readFile(daemonLog).find("wmove: " + what) != std::string::npos;
        };
        a.send({{"type", "prompt"}, {"ref", 97}, {"session", "wmove"}, {"text", "Der erste Prompt"}});
        check(logged("submitted", 10), "a start screen that keeps moving: the first prompt is typed and submitted");
        check(!logged("typed check failed", 0), "and at the first try");
        hook("wmove", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "wmove-1"}, {"prompt", "Der erste Prompt"}});
        writeFile(busy, "", false);
        hook("wmove", {{"hook_event_name", "Stop"}, {"session_id", "wmove-1"}, {"last_assistant_message", "fertig"}});
        a.send({{"type", "prompt"}, {"ref", 98}, {"session", "wmove"}, {"text", "Der zweite Prompt"}});
        check(logged("typed check failed (drawing)", 8), "a turn's line that moves still holds the next prompt back");
        (void)!std::system(("kill $(cat '" + pidFile + "') 2>/dev/null").c_str());
    }

    // 0.5.76: an Esc before any reply makes Claude Code put the unanswered
    // prompt back into its box (a real 2.1.319 does); the next paste would be
    // glued to it. After the app's interrupt the wrapper empties the box when
    // it holds the text the daemon typed. The fake puts the text back on a
    // lone Esc (mode restore) or does not (mode none).
    {
        const std::string tui = bin + "/fake-tui-esc.py";
        writeFile(tui,
                  "import os, sys, tty\n"
                  "tty.setraw(0)\n"
                  "log, mode = sys.argv[1], sys.argv[2]\n"
                  "box = ''\n"
                  "last = ''\n"
                  "def draw():\n"
                  "    rule = '\u2500' * 40\n"
                  "    os.write(1, ('\\x1b[2J\\x1b[28;1H' + rule + '\\r\\n\u276f ' + box + '\\r\\n' + rule + '\\r\\n  ? for shortcuts').encode())\n"
                  "def note(s):\n"
                  "    with open(log, 'a') as f: f.write(s + '\\n')\n"
                  "os.write(1, b'\\x1b[?2004h')\n"
                  "draw()\n"
                  "buf = b''\n"
                  "while True:\n"
                  "    data = os.read(0, 4096)\n"
                  "    if not data: break\n"
                  "    buf += data\n"
                  "    while buf:\n"
                  "        if buf.startswith(b'\\x1b[200~'):\n"
                  "            end = buf.find(b'\\x1b[201~')\n"
                  "            if end < 0: break\n"
                  "            box += buf[6:end].decode()\n"
                  "            buf = buf[end + 6:]\n"
                  "            note('P:' + box)\n"
                  "        elif buf == b'\\x1b':\n"
                  "            buf = b''\n"
                  "            if mode == 'restore' and last: box = last\n"
                  "            note('E:' + box)\n"
                  "        elif buf[:1] == b'\\x1b':\n"
                  "            if len(buf) < 6: break\n"
                  "            buf = buf[6:]\n"
                  "        else:\n"
                  "            c = buf[:1]; buf = buf[1:]\n"
                  "            if c == b'\\r':\n"
                  "                note('S:' + box); last = box; box = ''\n"
                  "            elif c == b'\\x15': box = ''\n"
                  "            elif c == b'\\x7f': box = box[:-1]\n"
                  "            elif c != b'\\x0b': box += c.decode()\n"
                  "        draw()\n",
                  false);
        const auto lines = [](const std::string &file) {
            std::vector<std::string> out;
            std::istringstream in(readFile(file));
            for (std::string l; std::getline(in, l);)
                out.push_back(l);
            return out;
        };
        for (const std::string mode : {"restore", "none"}) {
            const std::string id = "wesc-" + mode;
            const std::string log = home + "/" + id + ".log";
            const std::string pidFile = home + "/" + id + ".pid";
            (void)!std::system(("cd '" + project + "' && " + g_pvai + " run --detached --id " + id + " -- python3 '" + tui + "' '" + log + "' " + mode
                               + " >/dev/null 2>&1 & echo $! > '" + pidFile + "'").c_str());
            check(!waitSession(a, id, [](const json &) { return true; }, 15000).empty(), id + ": the wrapper registers");
            hook(id, {{"hook_event_name", "SessionStart"}, {"session_id", id + "-1"}, {"source", "startup"}});
            check(!waitSession(a, id, [](const json &s) { return s.value("state", "") == "idle"; }, 15000).empty(), id + ": idle");
            a.send({{"type", "prompt"}, {"ref", 160}, {"session", id}, {"text", "write a story about a cat"}});
            for (int i = 0; i < 80 && lines(log).size() < 2; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            hook(id, {{"hook_event_name", "UserPromptSubmit"}, {"session_id", id + "-1"}, {"prompt", "write a story about a cat"}});
            // Quickly, within the wrapper's 1.5 s check that the Return took: the restored
            // prompt is no Return that did not take, no second Return for it.
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            a.send({{"type", "interrupt"}, {"ref", 161}, {"session", id}});
            check(!a.next("interrupting").empty(), id + ": interrupting");
            check(!waitSession(a, id, [](const json &s) { return s.value("state", "") == "idle"; }, 8000).empty(), id + ": idle after the interrupt");
            a.send({{"type", "prompt"}, {"ref", 162}, {"session", id}, {"text", "/compact"}});
            for (int i = 0; i < 80 && lines(log).size() < 5; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const std::string restored = mode == "restore" ? "E:write a story about a cat" : "E:";
            check(lines(log) == std::vector<std::string>({"P:write a story about a cat", "S:write a story about a cat", restored, "P:/compact", "S:/compact"}),
                  id + ": the restored prompt is emptied before the next paste: [" + readFile(log) + "]");
            (void)!std::system(("kill $(cat '" + pidFile + "') 2>/dev/null").c_str());
        }
    }

    // 0.5.44: a typed ok:false without a screen is retried; trust answered in
    // the terminal; dialog keys; big hook events.
    {
        LineClient rw;
        g_claudePids["wretry"] = ::getpid(); // the real hook below runs under this test
        rw.send({{"type", "register"}, {"claudePid", static_cast<long long>(::getpid())}, {"version", kVersion}, {"id", "wretry"}, {"cwd", project}, {"label", "retry"}, {"restart", true}, {"verify", true}});
        hook("wretry", {{"hook_event_name", "SessionStart"}, {"session_id", "r-1"}, {"source", "startup"}});
        check(!waitSession(a, "wretry", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "a retry wrapper's session");
        rw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        a.send({{"type", "prompt"}, {"ref", 60}, {"session", "wretry"}, {"text", "eins"}});
        check(rw.next("type").value("text", "") == "eins", "retry: typed");
        rw.send({{"type", "typed"}, {"ok", false}, {"screen", "busy box"}}); // no screen message after it
        const auto before = std::chrono::steady_clock::now();
        json again = rw.next("type", {}, 3000);
        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - before).count();
        check(again.value("text", "") == "eins" && again.value("verify", false) && waited >= 400,
              "retry: the prompt is typed again after a moment without a new screen (" + std::to_string(waited) + " ms)");
        rw.send({{"type", "typed"}, {"ok", true}});
        hook("wretry", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "r-1"}, {"prompt", "eins"}});
        check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 60; }).value("session", "") == "wretry", "retry: delivered");
        hook("wretry", {{"hook_event_name", "Stop"}, {"session_id", "r-1"}, {"last_assistant_message", "Eins."}});
        check(!waitSession(a, "wretry", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "retry: idle again");
        // A box that never shows the paste: three tries, then the owner decides
        // (unbounded, /compact went in 146 times in 3 minutes). The same
        // screen again waits 2 s, then 4 s, before the next try.
        a.send({{"type", "prompt"}, {"ref", 61}, {"session", "wretry"}, {"text", "/compact"}});
        for (int i = 0; i < 3; ++i) {
            check(rw.next("type", {}, 5000).value("text", "") == "/compact", "bounded retry: try " + std::to_string(i + 1));
            rw.send({{"type", "typed"}, {"ok", false}, {"screen", "busy box"}});
            if (i < 2) {
                rw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
                check(rw.next("type", {}, 1500).empty(), "same screen: not typed again within the pause (try " + std::to_string(i + 1) + ")");
            }
        }
        check(a.next("attention", [](const json &m) { return m.value("kind", "") == "undelivered"; }, 2000).value("text", "") == "/compact",
              "bounded retry: the owner is told after three tries");
        rw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        check(rw.next("type", {}, 2500).empty(), "bounded retry: not typed a fourth time by itself");
        a.send({{"type", "answer"}, {"ref", 62}, {"session", "wretry"}, {"choice", "send"}});
        check(rw.next("type").value("text", "") == "/compact", "bounded retry: the owner's send types it");
        rw.send({{"type", "output"}, {"data", ""}});
        hook("wretry", {{"hook_event_name", "Stop"}, {"session_id", "r-1"}, {"last_assistant_message", "ok"}});
        check(!waitSession(a, "wretry", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "bounded retry: idle again");

        // A session survey over a free prompt box: a dialog; nothing is typed
        // into it (it takes single keys), only the owner's key goes through.
        {
            a.send({{"type", "prompt"}, {"ref", 70}, {"session", "wretry"}, {"text", "umfrage"}});
            check(rw.next("type").value("text", "") == "umfrage", "survey: typed");
            rw.send({{"type", "typed"}, {"ok", false}, {"screen", "\xE2\x97\x8F How is Claude doing this session? (optional)\n  1: Bad  2: Fine"}});
            const std::string q = "\xE2\x97\x8F Can Anthropic look at your session transcript to help us improve Claude Code?\n  y: Yes     n: No      d: Don't ask again";
            rw.send({{"type", "screen"}, {"dialog", q}, {"prompt", false}});
            json s2 = waitSession(a, "wretry", [&](const json &s) { return s.value("dialog", json()) == "screen" && sub(s, "dialogInfo").value("text", "") == q; });
            check(!s2.empty(), "survey: shown as a screen dialog");
            const json opts = sub(s2, "dialogInfo").value("options", json());
            check(opts == json::parse(R"([{"id":"y","label":"Yes"},{"id":"n","label":"No"},{"id":"d","label":"Don't ask again"}])"),
                  "survey: options from the screen: " + opts.dump());
            rw.send({{"type", "screen"}, {"dialog", q}, {"prompt", true}});
            check(rw.next("type", {}, 3500).empty(), "survey: nothing typed while it stands");
            a.send({{"type", "answer"}, {"ref", 71}, {"session", "wretry"}, {"choice", "key:y"}});
            check(rw.next("keys").value("data", "") == "y", "survey: the owner's key goes through as the single key");
            rw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
            check(rw.next("type", {}, 3000).value("text", "") == "umfrage", "survey gone: the prompt goes in");
            rw.send({{"type", "typed"}, {"ok", true}});
            hook("wretry", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "r-1"}, {"prompt", "umfrage"}});
            hook("wretry", {{"hook_event_name", "Stop"}, {"session_id", "r-1"}, {"last_assistant_message", "ok"}});
            check(!waitSession(a, "wretry", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "survey: idle again");
        }

        // Dialog keys: arrows and terminal replies do not answer a dialog;
        // Return does; an older wrapper (no key) counts every key.
        hook("wretry", {{"hook_event_name", "PermissionRequest"}, {"session_id", "r-1"}, {"tool_name", "Bash"}, {"tool_input", {{"command", "ls"}}}});
        check(!waitSession(a, "wretry", [](const json &s) { return s.value("state", "") == "waiting"; }).empty(), "keys: a dialog waits");
        rw.send({{"type", "input"}, {"key", "other"}});
        check(waitSession(a, "wretry", [](const json &s) { return s.value("state", "") == "busy"; }, 800).empty(), "keys: an arrow key does not answer it");
        rw.send({{"type", "input"}, {"key", "return"}});
        check(!waitSession(a, "wretry", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "keys: Return answers it");
        hook("wretry", {{"hook_event_name", "PermissionRequest"}, {"session_id", "r-1"}, {"tool_name", "Bash"}, {"tool_input", {{"command", "ls"}}}});
        check(!waitSession(a, "wretry", [](const json &s) { return s.value("state", "") == "waiting"; }).empty(), "keys: waits again");
        rw.send({{"type", "input"}});
        check(!waitSession(a, "wretry", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "keys: no key field counts as before");

        // A Stop with a 1 MB answer is not lost; a PermissionRequest from the
        // real hook is cut to 64 KiB.
        const std::string big(1024 * 1024, 'x');
        hook("wretry", {{"hook_event_name", "Stop"}, {"session_id", "r-1"}, {"last_assistant_message", big}});
        check(!waitSession(a, "wretry", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "big: a 1 MB Stop reaches the session");
        hook("wretry", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "r-1"}, {"prompt", "zwei"}});
        const std::string eventFile = home + "/bigevent.json";
        writeFile(eventFile, json({{"hook_event_name", "PermissionRequest"}, {"session_id", "r-1"}, {"tool_name", "Bash"},
                                   {"tool_input", {{"command", big}}}, {"transcript_path", ""}}).dump());
        (void)!std::system(("cat " + eventFile + " | env PVAI_ID=wretry PVAI_SOCK=" + daemonSocket() + " " + g_pvai + " hook").c_str());
        check(!waitSession(a, "wretry", [](const json &s) { return s.value("state", "") == "waiting"; }).empty(),
              "big: the real hook's PermissionRequest reaches the session");
        json event = {{"hook_event_name", "Stop"}, {"last_assistant_message", std::string(100000, 'x') + "\xC3\xA4\xC3\xA4"},
                      {"tool_input", {{"command", big}, {"edits", json::array({{{"new_string", big}}})}, {"short", "ok"}}}};
        cutHookEvent(event);
        const std::string last = event["last_assistant_message"].get<std::string>();
        check(last.size() > kHookStringMax && last.size() < kHookStringMax + 100 && last.find("cut by pvai") != std::string::npos,
              "big: the last answer is cut to 64 KiB with a marker (" + std::to_string(last.size()) + ")");
        check(event["tool_input"]["command"].get<std::string>().size() < kHookStringMax + 100
                  && event["tool_input"]["edits"][0]["new_string"].get<std::string>().size() < kHookStringMax + 100
                  && event["tool_input"]["short"] == "ok",
              "big: tool input strings are cut, also nested, short ones stay");
        const std::string accent = std::string(kHookStringMax - 1, 'x') + "\xC3\xA4" + std::string(10, 'y');
        json umlaut = {{"last_assistant_message", accent}};
        cutHookEvent(umlaut);
        check(json::accept(umlaut.dump()) && umlaut["last_assistant_message"].get<std::string>().find("\xC3\xA4") == std::string::npos,
              "big: a cut never splits a UTF-8 character");

        LineClient tw;
        tw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wtrust"}, {"cwd", project}, {"label", "trust"}, {"restart", true}, {"verify", true}});
        tw.send({{"type", "dialog"}, {"kind", "trust"}});
        check(!waitSession(a, "wtrust", [](const json &s) { return s.value("dialog", json()) == "trust"; }).empty(), "trust: the dialog is shown");
        hook("wtrust", {{"hook_event_name", "SessionStart"}, {"session_id", "t-1"}, {"source", "startup"}});
        check(!waitSession(a, "wtrust", [](const json &s) { return s.value("state", "") == "idle" && s.value("dialog", json()).is_null(); }).empty(),
              "trust: answered in the terminal, the next SessionStart makes it idle");
    }

    // Start dialogs after the trust question (add-dir of an inbox inside a
    // repository, and a made-up future wording): the screen reaches the app
    // while the session is still starting, the owner's keys go through.
    {
        struct Case { const char *id; const char *sid; const char *text; };
        const Case cases[] = {
            {"wadd1", "ad-1", "Adding a new directory:\n/root/.cache/pvai/inbox\n\nThis directory is part of the repository at /root. Trusting it trusts that whole repository.\n\n"
                              "\xE2\x9D\xAF 1. No, exit\n  2. Yes, add it\n\nEnter to confirm \xC2\xB7 Esc to cancel"},
            {"wadd2", "ad-2", "Grant workspace access?\nA future note nobody wrote yet.\n\n\xE2\x9D\xAF 1. Deny\n  2. Grant\n\nPress Return to proceed"},
        };
        for (const Case &c : cases) {
            LineClient w;
            w.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", c.id}, {"cwd", project}, {"label", "add"}, {"restart", true}, {"verify", true}});
            w.send({{"type", "dialog"}, {"kind", "trust"}});
            check(!waitSession(a, c.id, [](const json &s) { return s.value("dialog", json()) == "trust"; }).empty(), std::string(c.id) + ": trust shown");
            a.send({{"type", "answer"}, {"ref", 90}, {"session", c.id}, {"choice", "allow"}});
            check(w.next("keys").value("data", "") == "\x1b[B\r", std::string(c.id) + ": the trust answer's keys");
            check(!waitSession(a, c.id, [](const json &s) { return s.value("state", "") == "starting"; }).empty(), std::string(c.id) + ": starting after trust");
            w.send({{"type", "screen"}, {"dialog", c.text}, {"prompt", false}});
            const json shown = waitSession(a, c.id, [](const json &s) { return s.value("dialog", json()) == "screen"; });
            check(!shown.empty() && shown.value("state", "") == "waiting" && sub(shown, "dialogInfo").value("text", "") == c.text
                      && sub(shown, "dialogInfo").contains("options") && sub(shown, "dialogInfo")["options"].size() == 2,
                  std::string(c.id) + ": the start dialog reaches the app with its options: " + shown.dump());
            check(w.next("keys", {}, 300).empty(), std::string(c.id) + ": nothing answered by itself");
            // Yes: arrow down, Return, through the owner's keys.
            a.send({{"type", "answer"}, {"ref", 91}, {"session", c.id}, {"choice", "key:down"}});
            check(w.next("keys").value("data", "") == "\x1b[B", std::string(c.id) + ": the owner's arrow goes through");
            a.send({{"type", "answer"}, {"ref", 92}, {"session", c.id}, {"choice", "key:enter"}});
            check(w.next("keys").value("data", "") == "\r", std::string(c.id) + ": the owner's Return goes through");
            w.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", false}});
            check(!waitSession(a, c.id, [](const json &s) { return s.value("state", "") == "starting" && s.value("dialog", json()).is_null(); }).empty(),
                  std::string(c.id) + ": dialog closed, still starting");
            hook(c.id, {{"hook_event_name", "SessionStart"}, {"session_id", c.sid}, {"source", "startup"}});
            check(!waitSession(a, c.id, [](const json &s) { return s.value("state", "") == "idle"; }).empty(), std::string(c.id) + ": ready");
        }
        // No, exit: Claude ends, the session ends and says why.
        LineClient w;
        w.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wadd3"}, {"cwd", project}, {"label", "add"}, {"detached", true}, {"restart", true}, {"verify", true}});
        w.send({{"type", "dialog"}, {"kind", "trust"}});
        waitSession(a, "wadd3", [](const json &s) { return s.value("dialog", json()) == "trust"; });
        a.send({{"type", "answer"}, {"ref", 93}, {"session", "wadd3"}, {"choice", "allow"}});
        w.next("keys"); // the trust answer
        waitSession(a, "wadd3", [](const json &s) { return s.value("state", "") == "starting"; });
        w.send({{"type", "screen"}, {"dialog", cases[0].text}, {"prompt", false}});
        waitSession(a, "wadd3", [](const json &s) { return s.value("dialog", json()) == "screen"; });
        a.send({{"type", "answer"}, {"ref", 94}, {"session", "wadd3"}, {"choice", "key:enter"}});
        check(w.next("keys").value("data", "") == "\r", "No, exit: Return on the preselected option, the owner's choice");
        w.send({{"type", "exited"}, {"status", 1}, {"screen", cases[0].text}});
        const json ended = a.next("attention", [](const json &m) { return m.value("session", "") == "wadd3" && m.value("kind", "") == "ended"; });
        check(ended.value("kind", "") == "ended", "No, exit: the session ends with an attention: " + ended.dump());
    }

    // Unnumbered start dialog (Claude Code 2.1.333+): options by position, and
    // choosing one moves the pointer there and presses Return (digits do nothing).
    {
        const std::string text = "Adding a new directory:\n/root/.cache/pvai/inbox\n\nThis directory is part of the repository at /root. Trusting it trusts that whole repository.\n\n"
                                 "\xE2\x9D\xAF No, start without it\n  Yes, add it\n\nEnter to confirm \xC2\xB7 Esc to exit";
        LineClient w;
        w.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wadd1u"}, {"cwd", project}, {"label", "add"}, {"restart", true}, {"verify", true}, {"paced", true}});
        w.send({{"type", "dialog"}, {"kind", "trust"}});
        check(!waitSession(a, "wadd1u", [](const json &s) { return s.value("dialog", json()) == "trust"; }).empty(), "wadd1u: trust shown");
        a.send({{"type", "answer"}, {"ref", 95}, {"session", "wadd1u"}, {"choice", "allow"}});
        w.next("keys");
        waitSession(a, "wadd1u", [](const json &s) { return s.value("state", "") == "starting"; });
        w.send({{"type", "screen"}, {"dialog", text}, {"prompt", false}});
        const json shown = waitSession(a, "wadd1u", [](const json &s) { return s.value("dialog", json()) == "screen"; });
        const json info = sub(shown, "dialogInfo");
        const json opts = info.value("options", json());
        check(info.value("unnumbered", false)
                  && opts == json::array({{{"id", "1"}, {"label", "No, start without it"}, {"cursor", true}}, {{"id", "2"}, {"label", "Yes, add it"}}}),
              "wadd1u: the unnumbered options reach the app: " + info.dump());
        a.send({{"type", "answer"}, {"ref", 96}, {"session", "wadd1u"}, {"choice", "key:2"}});
        check(w.next("paced")["keys"] == json::array({"\x1b[B", "\r"}), "wadd1u: Yes: Down, Return");
        a.send({{"type", "answer"}, {"ref", 97}, {"session", "wadd1u"}, {"choice", "key:1"}});
        check(w.next("paced")["keys"] == json::array({"\r"}), "wadd1u: No: Return");
    }

    // clear (0.5.30): empties the prompt box, a draft or a command left in
    // shell mode, and the queue goes on.
    {
        LineClient clr;
        clr.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wclr"}, {"cwd", project}, {"label", "clr"}, {"restart", true}, {"verify", true}, {"clear", true}});
        hook("wclr", {{"hook_event_name", "SessionStart"}, {"session_id", "c-1"}, {"source", "startup"}});
        json idle = waitSession(a, "wclr", [](const json &s) { return s.value("state", "") == "idle"; });
        check(idle.value("inputClearable", false), "an idle session under a new wrapper is clearable: " + idle.dump());
        clr.send({{"type", "draft"}, {"dirty", true}}); // the box in shell mode
        check(!waitSession(a, "wclr", [](const json &s) { return s.value("draft", false); }).empty(), "a shell box counts as a draft");
        a.send({{"type", "prompt"}, {"ref", 41}, {"session", "wclr"}, {"text", "drei"}});
        check(clr.next("type", {}, 800).empty(), "nothing is typed into it");
        a.send({{"type", "clearInput"}, {"ref", 42}, {"session", "wclr"}});
        check(!a.next("inputCleared", [](const json &m) { return m.value("ref", 0) == 42; }).empty(), "clear is acknowledged");
        check(!clr.next("clear").empty(), "the wrapper is asked to clear the box");
        clr.send({{"type", "draft"}, {"dirty", false}});
        json typing = clr.next("type");
        check(typing.value("text", "") == "drei", "an empty box: the prompt goes in");
        a.send({{"type", "clearInput"}, {"ref", 43}, {"session", "wclr"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 43; }).value("reason", "") == "busy",
              "not while a prompt is going in");
        clr.send({{"type", "screen"}, {"dialog", "!  echo old"}, {"prompt", false}});
        clr.send({{"type", "typed"}, {"ok", false}, {"screen", "!  echo old"}});
        json blocked = waitSession(a, "wclr", [](const json &s) { return s.value("dialog", json()) == "screen"; });
        check(blocked.value("inputClearable", false), "blocked by the box: clearable: " + blocked.dump());
        a.send({{"type", "clearInput"}, {"ref", 44}, {"session", "wclr"}});
        check(!clr.next("clear").empty(), "clear while blocked");
        clr.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        check(clr.next("type").value("text", "") == "drei", "the box is free again: it goes in");
        clr.send({{"type", "typed"}, {"ok", true}});
        hook("wclr", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "c-1"}, {"prompt", "drei"}});
        check(a.next("delivered").value("ref", 0) == 41, "and is delivered");
        hook("wclr", {{"hook_event_name", "Stop"}, {"session_id", "c-1"}, {"last_assistant_message", "Drei."}});
    }


    daemon.stop();
    return finish();
}
