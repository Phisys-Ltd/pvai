// What the transcript tail makes of the user lines Claude Code writes.
#include <algorithm>
#include "claude.h"
#include "support.h"
#include <filesystem>
#include "transcript.h"

#include <cstdio>
#include <ctime>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

using pvai::test::check;

std::string userLine(int n, const std::string &text)
{
    return pvai::json({{"type", "user"}, {"uuid", "u" + std::to_string(n)}, {"message", {{"role", "user"}, {"content", text}}}}).dump()
         + "\n";
}

} // namespace

int main()
{
    // ---- Claude Code's folder name for a working directory: per UTF-16 code unit, long ones cut and hashed.
    {
        const auto name = [](const std::string &cwd) { return std::filesystem::path(pvai::ClaudeBackend::projectDir(cwd)).filename().string(); };
        // The expected names come from Claude Code's own two functions run in Node.
        // On Windows the hash is that of the path with '\\', as Claude Code has it.
#ifdef _WIN32
        const char *const longHash = "-ydcdup", *const deepHash = "-4f8hcr";
#else
        const char *const longHash = "-bl1rws", *const deepHash = "-af0nko";
#endif
        check(name("/home/x/B\xC3\xBCro") == "-home-x-B-ro", "projects: one dash for an umlaut: " + name("/home/x/B\xC3\xBCro"));
        check(name("/tmp/a \xF0\x9F\x98\x80" "b/\xE4\xB8\xAD_x.y") == "-tmp-a---b---x-y", "projects: two for an emoji, one for a CJK character");
        check(name("/home/x/" + std::string(192, 'd')) == "-home-x-" + std::string(192, 'd'), "projects: 200 stay whole");
        check(name("/home/x/" + std::string(193, 'd')) == "-home-x-" + std::string(192, 'd') + longHash, "projects: longer is cut and hashed");
        std::string deep = "/home/x/", cut = "-home-x-";
        for (int i = 0; i < 40; ++i)
            deep += "B\xC3\xBCro\xF0\x9F\x98\x80/";
        while (cut.size() < 200)
            cut += "B-ro---";
        cut.resize(200);
        check(name(deep) == cut + deepHash, "projects: the hash is over the code units: " + name(deep));
#ifdef _WIN32
        // Measured with Claude Code on Windows, in a folder of 215 characters.
        const std::string measured = "D:/Projekte/pvai-f6d1264/priv/pd/long-" + std::string(177, 'a');
        const std::string folder = "D--Projekte-pvai-f6d1264-priv-pd-long-" + std::string(162, 'a') + "-cprahb";
        check(name(measured) == folder, "projects: a long Windows path, forward slashes: " + name(measured));
        std::string backslashes = measured;
        std::replace(backslashes.begin(), backslashes.end(), '/', '\\');
        check(name(backslashes) == folder, "projects: a long Windows path, backslashes: " + name(backslashes));
#endif
    }
    // The files a shell command shows, for the app's colours.
    using pvai::commandFiles;
    check(commandFiles("sed -n 1,40p src/a.cpp") == std::vector<std::string>{"src/a.cpp"}, "one file");
    check(commandFiles("sed -n 1,9p src/a.cpp; grep -n x src/b.h | head; cat src/a.cpp")
              == std::vector<std::string>{"src/a.cpp", "src/b.h"},
          "several files, each once, in order");
    check(commandFiles("ls -la *.cpp $HOME/x.txt --out=a.md 1.5 .bashrc v2.") .empty(), "patterns, variables, options, numbers");
    check(pvai::commandFile("sed -n 1,9p a.cpp; cat b.cpp").empty() && pvai::commandFile("cat 'notes.md'") == "notes.md",
          "commandFile only for exactly one");
    {
        pvai::json one, two;
        pvai::setCommandFiles(one, "nl -ba src/a.cpp");
        pvai::setCommandFiles(two, "sed -n 1,9p a.cpp; cat CMakeLists.txt");
        check(one.value("file", "") == "src/a.cpp" && !one.contains("files"), "one file goes in file");
        check(!two.contains("file") && two["files"] == pvai::json({"a.cpp", "CMakeLists.txt"}), "several go in files");
    }

    // What an edit changed, as a diff.
    {
        const pvai::json edit = {{"filePath", "/w/a.cpp"},
                                 {"structuredPatch", {{{"oldStart", 5}, {"oldLines", 2}, {"newStart", 5}, {"newLines", 2},
                                                       {"lines", {" keep", "-old", "+new"}}}}}};
        check(pvai::editDiff(edit) == "--- /w/a.cpp\n+++ /w/a.cpp\n@@ -5,2 +5,2 @@\n keep\n-old\n+new\n", "Edit's hunks");
        check(pvai::editDiff({{"type", "create"}, {"filePath", "/w/n.md"}, {"content", "# T\nx"}, {"structuredPatch", pvai::json::array()}})
                  == "--- /dev/null\n+++ /w/n.md\n@@ -0,0 +1,2 @@\n+# T\n+x\n",
              "Write of a new file");
        // unifiedDiff: a change with context, two far apart changes, a new file, a removed file, no change.
        check(pvai::unifiedDiff("/w/a.txt", "1\n2\n3\n4\n5\n6\n7\n8\n9\n", "1\n2\n3\n4\nFIVE\n6\n7\n8\n9\n")
                  == "--- /w/a.txt\n+++ /w/a.txt\n@@ -2,7 +2,7 @@\n 2\n 3\n 4\n-5\n+FIVE\n 6\n 7\n 8\n",
              "unifiedDiff: one change with 3 lines of context");
        std::string longOld, longNew;
        for (int i = 1; i <= 20; ++i) {
            longOld += std::to_string(i) + "\n";
            longNew += (i == 2 ? "two" : i == 19 ? "nineteen" : std::to_string(i)) + "\n";
        }
        const std::string twoHunks = pvai::unifiedDiff("f", longOld, longNew);
        check(twoHunks == "--- f\n+++ f\n@@ -1,5 +1,5 @@\n 1\n-2\n+two\n 3\n 4\n 5\n@@ -16,5 +16,5 @@\n 16\n 17\n 18\n-19\n+nineteen\n 20\n",
              "unifiedDiff: two hunks: " + twoHunks);
        check(pvai::unifiedDiff("/w/n", "", "a\nb\n") == "--- /w/n\n+++ /w/n\n@@ -0,0 +1,2 @@\n+a\n+b\n", "unifiedDiff: a new file");
        check(pvai::unifiedDiff("/w/n", "a\n", "") == "--- /w/n\n+++ /w/n\n@@ -1,1 +0,0 @@\n-a\n", "unifiedDiff: an emptied file");
        check(pvai::unifiedDiff("/w/n", "a\nb\n", "a\nb\n").empty(), "unifiedDiff: equal texts, no diff");
        std::string bigOld, bigNew;
        for (int i = 0; i < 3000; ++i) {
            bigOld += "o" + std::to_string(i) + "\n";
            bigNew += "n" + std::to_string(i) + "\n";
        }
        const std::string big = pvai::unifiedDiff("/w/b", bigOld, bigNew);
        check(big.find("@@ -1,3000 +1,3000 @@") != std::string::npos && big.find("-o0\n") != std::string::npos && big.find("+n2999\n") != std::string::npos,
              "unifiedDiff: a huge change falls back to removed then added");
        check(pvai::editDiff({{"stdout", "x"}}).empty() && pvai::editDiff(pvai::json()).empty(), "no edit, no diff");
        const pvai::json changes = {{{"path", "/w/a.cpp"}, {"kind", {{"type", "update"}, {"move_path", nullptr}}}, {"diff", "@@ -1 +1 @@\n-a\n+b"}},
                                    {{"path", "/w/n.txt"}, {"kind", {{"type", "add"}}}, {"diff", "hi\n"}},
                                    {{"path", "/w/old.txt"}, {"kind", {{"type", "delete"}}}, {"diff", "bye\n"}}};
        check(pvai::fileChangeDiff(changes)
                  == "--- /w/a.cpp\n+++ /w/a.cpp\n@@ -1 +1 @@\n-a\n+b\n"
                     "--- /dev/null\n+++ /w/n.txt\n@@ -0,0 +1,1 @@\n+hi\n"
                     "--- /w/old.txt\n+++ /dev/null\n@@ -1,1 +0,0 @@\n-bye\n",
              "Codex's update, add and delete");
    }

    // Codex's subagent answers, and the history's budget for long results.
    check(pvai::agentAnswers({{"a", {{"status", "completed"}, {"message", "one"}}}, {"b", {{"status", "running"}, {"message", nullptr}}},
                              {"c", {{"status", "errored"}, {"message", "two"}}}})
              == "one\n\ntwo",
          "the answers of finished subagents");
    check(pvai::agentAnswers(pvai::json::object()).empty() && pvai::agentAnswers(nullptr).empty(), "no answer, no text");
    {
        const std::string big(6000, 'x');
        pvai::json h = {{{"kind", "result"}, {"text", big}}, {{"kind", "text"}, {"text", big}}, {{"kind", "result"}, {"text", "small"}},
                        {{"kind", "result"}, {"text", big}}, {{"kind", "result"}, {"text", big}}};
        pvai::capHistoryResults(h, 13000);
        check(h[4]["text"] == big && h[3]["text"] == big && h[2]["text"] == "small" && h[1]["text"] == big
                  && h[0]["text"].get<std::string>().size() < 4100,
              "newest results stay whole, older ones beyond the budget are cut, other kinds untouched");
    }

    using pvai::isMachinePrompt;
    check(isMachinePrompt("<system-reminder>\nx</system-reminder>"), "a reminder is the machine's");
    check(isMachinePrompt("<task-notification>\n<task-id>a</task-id>"), "a task notification is the machine's");
    check(isMachinePrompt("<artifact-content-authored-by-others/>\nx"), "a self-closed tag is the machine's");
    check(isMachinePrompt("<bash-input>ls</bash-input>"), "! input is the machine's");
    check(!isMachinePrompt("<div>my own XML</div> what is wrong here?"), "an owner's prompt starting with a tag stays");
    check(!isMachinePrompt("<pasted_content id=\"x\">text</pasted_content>"), "a paste stays");
    check(!isMachinePrompt("<bash-inputs>x"), "only whole tag names");
    check(!isMachinePrompt("plain"), "plain text is the owner's");
    check(isMachinePrompt("[Message p1 from M4/w1, released by the owner]\nhi") && pvai::isAgentMessage("[Message p1 from M4/w1]"),
          "an agent message is the machine's");
    check(isMachinePrompt("Another Claude session sent a message:\n<agent-message>") && !pvai::isAgentMessage("<task-notification>\nx"),
          "a hand-back is, a task notification is the machine's but no agent message");
    check(!isMachinePrompt("what is [Message ] in C++?"), "the mark counts at the start only");
    check(pvai::stripPasteFrame("\n\n<pasted_content id=\"8916\">\n[Message p1 from x]\nhi\n</pasted_content id=\"8916\">") == "[Message p1 from x]\nhi",
          "a paste frame is stripped");
    check(pvai::stripPasteFrame("plain") == "plain", "no frame, no change");

    const pvai::test::TestHome home("/tmp/pvai-transcript-", false);
    const std::string path = home.path + "/t.jsonl";
    std::ofstream(path) << userLine(1, "<bash-input>ssh pi5 uptime</bash-input>")
                        << userLine(2, "<bash-stdout>\x1b[1mup\x1b[0m 3 days</bash-stdout><bash-stderr>warn\n</bash-stderr>")
                        << userLine(3, "<bash-stdout></bash-stdout><bash-stderr></bash-stderr>")
                        << userLine(4, "<div>mine</div>") << userLine(5, "<system-reminder>x</system-reminder>");
    pvai::TranscriptTail tail;
    tail.follow(path);
    const auto entries = tail.poll();
    std::string got;
    for (const auto &e : entries)
        got += e.value("kind", "") + ":" + e.value("text", "") + "|";
    check(got == "command:! ssh pi5 uptime|output:up 3 days\nwarn\n|prompt:<div>mine</div>|", "the entries: " + got);
    // A subagent's report and an edit's diff keep 32 KiB, other results 4 KiB.
    {
        const std::string report(10000, 'r');
        auto use = [](const std::string &id, const std::string &name) {
            const pvai::json block = {{"type", "tool_use"}, {"id", id}, {"name", name}, {"input", pvai::json::object()}};
            return pvai::json({{"type", "assistant"}, {"uuid", "a" + id}, {"message", {{"content", pvai::json::array({block})}}}}).dump() + "\n";
        };
        auto res = [&](const std::string &id, const pvai::json &extra = pvai::json::object()) {
            const pvai::json block = {{"type", "tool_result"}, {"tool_use_id", id}, {"content", report}};
            pvai::json line = {{"type", "user"}, {"uuid", "r" + id}, {"message", {{"role", "user"}, {"content", pvai::json::array({block})}}}};
            line.update(extra);
            return line.dump() + "\n";
        };
        const std::string diffLine = "+" + std::string(9000, 'd');
        const pvai::json patch = {{"toolUseResult", {{"filePath", "/w/a.cpp"},
                                                      {"structuredPatch", pvai::json::array({{{"oldStart", 1}, {"oldLines", 0}, {"newStart", 1}, {"newLines", 1}, {"lines", pvai::json::array({diffLine})}}})}}}};
        const std::string file = home.path + "/long.jsonl";
        std::ofstream(file) << use("k1", "Agent") << res("k1") << use("k2", "Bash") << res("k2") << use("k3", "Edit") << res("k3", patch);
        pvai::TranscriptTail t;
        t.follow(file);
        std::vector<std::size_t> sizes;
        for (const auto &e : t.poll())
            if (e.value("kind", "") == "result")
                sizes.push_back(e.value("text", "").size());
        check(sizes.size() == 3 && sizes[0] == report.size() && sizes[1] < 4100 && sizes[2] > 9000,
              "Agent report and Edit diff whole, Bash output cut");
    }

    // Parallel calls: `call` pairs each result with its tool entry.
    {
        const std::string longId(300, 'x');
        auto use = [](const std::string &id) { return pvai::json({{"type", "tool_use"}, {"id", id}, {"name", "Bash"}, {"input", pvai::json::object()}}); };
        auto res = [](const std::string &id) { return pvai::json({{"type", "tool_result"}, {"tool_use_id", id}, {"content", id.substr(0, 2)}}); };
        auto line = [](const std::string &type, const pvai::json &content) {
            return pvai::json({{"type", type}, {"uuid", "p" + type}, {"message", {{"role", type}, {"content", content}}}}).dump() + "\n";
        };
        const std::string file = home.path + "/parallel.jsonl";
        std::ofstream(file) << line("assistant", pvai::json::array({use("c1"), use("c2"), use(""), use(longId)}))
                            << line("user", pvai::json::array({res("c2"), res("c1"), res(""), res("unknown"), res(longId)}));
        pvai::TranscriptTail t;
        t.follow(file);
        std::vector<pvai::json> calls, results;
        for (const auto &e : t.poll())
            (e.value("kind", "") == "tool" ? calls : results).push_back(e);
        check(calls.size() == 4 && results.size() == 5, "parallel calls: all entries");
        if (calls.size() == 4 && results.size() == 5) {
            check(calls[0].value("call", "") == "c1" && calls[1].value("call", "") == "c2" && results[0].value("call", "") == "c2"
                      && results[1].value("call", "") == "c1",
                  "each result's call is its tool entry's");
            check(!calls[2].contains("call") && !results[2].contains("call"), "no id, no call");
            check(results[3].value("call", "") == "unknown" && results[3].value("tool", "?").empty(), "a result of an unknown call still comes");
            check(calls[3].value("call", "").size() == 128 && calls[3]["call"] == results[4].value("call", ""), "a long id is cut the same on both");
        }
    }

    // A prompt submitted while a turn runs: only a queued_command attachment.
    {
        auto queued = [](int n, const std::string &prompt, const std::string &mode = "prompt") {
            return pvai::json({{"type", "attachment"}, {"uuid", "q" + std::to_string(n)}, {"timestamp", "t" + std::to_string(n)},
                               {"attachment", {{"type", "queued_command"}, {"prompt", prompt}, {"commandMode", mode}}}}).dump() + "\n";
        };
        const std::string file = home.path + "/steered.jsonl";
        std::ofstream(file) << userLine(70, "first") << queued(71, "\xF0\x9F\x8E\x99 Bis jetzt auf 63.") << queued(72, "<task-notification>x</task-notification>")
                            << queued(73, "<system-reminder>y</system-reminder>") << queued(74, "ls", "bash");
        pvai::TranscriptTail t;
        t.follow(file);
        std::string seen;
        for (const auto &e : t.poll())
            seen += e.value("kind", "") + ":" + e.value("id", "") + ":" + e.value("time", "") + ":" + e.value("text", "") + "|";
        check(seen == "prompt:u70::first|prompt:q71:t71:\xF0\x9F\x8E\x99 Bis jetzt auf 63.|", "a queued prompt is a prompt entry: " + seen);
        check(pvai::lastPromptSpoken(file), "a queued 🎙 prompt counts as spoken");
    }
    // The history still shows what another session handed in; a title does not take it.
    const std::string agentFile = home.path + "/agent.jsonl";
    std::ofstream(agentFile) << userLine(60, "[Message p1 from M4/w1]\nhi there") << userLine(61, "<task-notification>x</task-notification>");
    pvai::TranscriptTail agentTail;
    agentTail.follow(agentFile);
    const auto agentEntries = agentTail.poll();
    check(agentEntries.size() == 1 && agentEntries[0].value("text", "") == "[Message p1 from M4/w1]\nhi there",
          "an agent message stays in the history, a task notification does not: " + std::to_string(agentEntries.size()));
    check(tail.localOutputs() == 0, "! output is no slash command's");
    check(tail.shellOutputs() == 2, "each ! output counts, also an empty one: " + std::to_string(tail.shellOutputs()));
    const std::string bangs = home.path + "/bangs.jsonl";
    std::ofstream(bangs) << userLine(1, "<bash-input>ssh pi5 uptime</bash-input>") << userLine(2, "<bash-stdout>up</bash-stdout><bash-stderr></bash-stderr>");
    check(!pvai::turnRunning(bangs), "! input starts no turn");
    check(pvai::turnRunning(path), "an owner prompt after them does, whether or not a turn ever ended");

    // The voice state of a transcript: the owner's last own prompt.
    {
        const std::string mic = "\xF0\x9F\x8E\x99 ";
        const std::string spoken = home.path + "/spoken.jsonl";
        std::ofstream(spoken) << userLine(1, "typed before") << userLine(2, mic + "what time is it") << userLine(3, "<system-reminder>x</system-reminder>")
                              << userLine(4, "[Message p1 from Mac]\nhello");
        check(pvai::lastPromptSpoken(spoken), "a 🎙 prompt, then an agent message: still spoken");
        const std::string typedAfter = home.path + "/typed.jsonl";
        std::ofstream(typedAfter) << userLine(1, mic + "spoken") << userLine(2, "<command-name>/model</command-name>") << userLine(3, "typed later");
        check(!pvai::lastPromptSpoken(typedAfter), "then a typed prompt: not spoken");
        // Ended tasks: the id from any line shape, only killed/failed/completed.
    {
        const std::string file = home.path + "/ended.jsonl";
        auto note = [](const std::string &id, const std::string &status) {
            return "<task-notification>\n<task-id>" + id + "</task-id>\n<status>" + status + "</status>\n</task-notification>";
        };
        std::ofstream(file)
            << pvai::json({{"type", "queue-operation"}, {"operation", "enqueue"}, {"content", note("k1", "killed")}}).dump() << "\n"
            << pvai::json({{"type", "attachment"}, {"attachment", {{"type", "queued_command"}, {"prompt", note("f1", "failed")}, {"commandMode", "prompt"}}}}).dump() << "\n"
            << userLine(80, note("c1", "completed")) << userLine(81, note("r1", "running"))
            << pvai::json({{"type", "queue-operation"}, {"operation", "enqueue"}, {"content", "<task-notification>\n<status>killed</status>"}}).dump() << "\n";
        pvai::TranscriptTail t;
        t.follow(file);
        const auto entries = t.poll();
        std::string ids;
        for (const auto &[id, at] : t.endedTasks())
            ids += id + ",";
        check(ids == "c1,f1,k1,", "ended task ids: " + ids);
        std::string seen;
        for (const auto &e : entries)
            seen += e.value("kind", "") + ":" + e.value("text", "").substr(0, 5) + "|";
        check(seen.find("<task") == std::string::npos && seen.find("prompt:\n<task") == std::string::npos, "a task notification attachment is no prompt: " + seen);
    }
    const std::string slash = home.path + "/slash.jsonl";
        std::ofstream(slash) << userLine(1, mic + "spoken") << userLine(2, "<command-name>/model</command-name>") << userLine(3, "/model sonnet");
        check(pvai::lastPromptSpoken(slash), "slash and local command lines are no prompt");
        check(!pvai::lastPromptSpoken(home.path + "/none.jsonl"), "no file: not spoken");
    }

    // An idle compaction after a finished turn (Claude Code 2.1.31x): the
    // summary is no prompt, and no turn runs.
    const std::string idle = home.path + "/idle.jsonl";
    pvai::json summary = pvai::json::parse(userLine(12, "This session is being continued from a previous conversation"));
    summary["isCompactSummary"] = true;
    summary["isVisibleInTranscriptOnly"] = true;
    std::ofstream(idle) << userLine(10, "hello")
                        << R"({"type":"assistant","uuid":"u11","message":{"content":[{"type":"text","text":"hi"}]}})" "\n"
                        << R"({"type":"system","subtype":"turn_duration","uuid":"s1"})" "\n"
                        << R"({"type":"system","subtype":"compact_boundary","uuid":"s2","compactMetadata":{"trigger":"auto"}})" "\n"
                        << summary.dump() << "\n"
                        << R"({"type":"system","subtype":"informational","uuid":"s3","content":"Compacted while idle"})" "\n";
    check(!pvai::turnRunning(idle), "an idle compaction starts no turn");

    // A /compact typed in the terminal (Claude Code 2.1.318): a plain
    // "/compact" line before the command lines; no turn end follows.
    const std::string slash = home.path + "/slash.jsonl";
    std::ofstream(slash) << userLine(30, "hello")
                         << R"({"type":"system","subtype":"turn_duration","uuid":"s4"})" "\n"
                         << userLine(31, "/compact") << userLine(32, "<command-name>/compact</command-name>")
                         << userLine(33, "<local-command-stdout>Compacted</local-command-stdout>");
    check(!pvai::turnRunning(slash), "a slash command typed in the terminal starts no turn");
    std::ofstream(slash, std::ios::app) << userLine(34, "/root/x is missing")
                                        << R"({"type":"assistant","uuid":"u35","message":{"content":[{"type":"text","text":"ok"}]}})" "\n";
    check(pvai::turnRunning(slash), "a prompt that starts with a slash runs once Claude answers");

    // A background task's notification (string content) after a finished
    // turn is no turn: without a Stop it would hold the session busy.
    const std::string notified = home.path + "/notified.jsonl";
    std::ofstream(notified) << userLine(20, "hello")
                            << R"({"type":"assistant","uuid":"u21","message":{"content":[{"type":"text","text":"hi"}]}})" "\n"
                            << R"({"type":"system","subtype":"turn_duration","uuid":"s20"})" "\n"
                            << userLine(22, "<task-notification><task-id>b1</task-id><status>completed</status></task-notification>");
    check(!pvai::turnRunning(notified), "an old task notification starts no turn");
    // A turn Claude Code starts on a task notification (a sub-agent's
    // hand-back) is a turn once it answers; before that it is not.
    const std::string asst = R"({"type":"assistant","uuid":"u31","message":{"content":[{"type":"tool_use","id":"t1","name":"Bash","input":{}}]}})" "\n";
    const std::string done = R"({"type":"system","subtype":"turn_duration","uuid":"s30"})" "\n";
    const std::string prev = userLine(30, "hello")
                           + R"({"type":"assistant","uuid":"u30","message":{"content":[{"type":"text","text":"hi"}]}})" "\n" + done;
    const std::string note = userLine(32, "<task-notification><task-id>b1</task-id><status>completed</status></task-notification>");
    const std::string noteAttachment =
        R"({"type":"attachment","isSidechain":false,"attachment":{"type":"queued_command","prompt":"<task-notification>\n<status>completed</status>\n</task-notification>"}})" "\n";
    const std::string toolResult =
        R"({"type":"user","uuid":"u33","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"t1","content":"ok"}]}})" "\n";
    auto turnOf = [&](const std::string &name, const std::string &body) {
        const std::string file = home.path + "/" + name + ".jsonl";
        std::ofstream(file) << body;
        pvai::TranscriptTail t;
        t.follow(file);
        t.poll();
        const auto seen = t.turnRunningSeen();
        check(seen && *seen == pvai::turnRunning(file), name + ": the file and the tail agree");
        return pvai::turnRunning(file);
    };
    check(turnOf("wake1", prev + note + asst), "a task notification answered by Claude is a running turn");
    check(turnOf("wake1b", prev + noteAttachment + asst + toolResult), "the same as an attachment, with a tool result after");
    check(!turnOf("wake2", prev + note), "a task notification alone is no turn");
    check(!turnOf("wake2b", prev + noteAttachment), "an attachment notification alone is no turn");
    check(!turnOf("wake3", prev + note + asst + done), "a notification turn that ended is no turn");
    auto stamped = [&](long long ago) {
        char buf[32];
        const std::time_t at = std::time(nullptr) - ago;
        std::tm tm{};
        gmtime_r(&at, &tm);
        std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S.000Z", &tm);
        pvai::json line = pvai::json::parse(noteAttachment);
        line["timestamp"] = buf;
        return line.dump() + "\n";
    };
    check(turnOf("wake5", prev + stamped(60)), "a notification 1 min old, not answered yet: running");
    check(!turnOf("wake6", prev + stamped(2 * 3600)), "a notification 2 h old, alone: not running");
    check(!turnOf("wake7", prev + stamped(60) + asst + done), "a fresh notification whose turn ended: not running");
    // The Mac sequence: a meta hand-back line starts the turn, no turn_duration
    // in the window, tool calls going on.
    auto at = [&](long long ago) {
        char buf[32];
        const std::time_t t = std::time(nullptr) - ago;
        std::tm tm{};
        gmtime_r(&t, &tm);
        std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S.000Z", &tm);
        return std::string(buf);
    };
    const std::string macStart = pvai::json({{"type", "user"}, {"isMeta", true}, {"timestamp", at(40)},
                                             {"message", {{"role", "user"}, {"content", "Another Claude session sent a message: <agent-message from=\"M4/w1\">hi</agent-message>"}}}}).dump() + "\n";
    const std::string macTool = pvai::json({{"type", "assistant"}, {"isSidechain", false}, {"timestamp", at(30)},
                                            {"message", {{"content", pvai::json::array({{{"type", "tool_use"}, {"id", "t9"}, {"name", "Bash"}, {"input", pvai::json::object()}}})}}}}).dump() + "\n";
    const std::string macRest = pvai::json({{"type", "user"}, {"timestamp", at(25)}, {"message", {{"role", "user"}, {"content", pvai::json::array({{{"type", "tool_result"}, {"tool_use_id", "t9"}, {"content", "ok"}}})}}}}).dump() + "\n"
                              + R"({"type":"attachment","isSidechain":false,"attachment":{"type":"hook_success"}})" "\n"
                              + R"({"type":"queue-operation","operation":"enqueue"})" "\n"
                              + R"({"type":"api-request","uuid":"r1"})" "\n" + R"({"type":"last-prompt"})" "\n";
    check(turnOf("mac1", macStart + macTool + macRest), "the Mac sequence, no turn end anywhere: running");
    check(turnOf("mac2", prev + macStart + macTool + macRest), "the Mac sequence after a finished turn: running");
    check(turnOf("mac3", prev + macStart), "a fresh meta hand-back alone: running");
    check(!turnOf("mac4", prev + macStart + macTool + done), "and ended by turn_duration: not running");
    check(turnOf("wake4", prev + userLine(34, "do it")), "an owner prompt starts a turn at once");
    {
        // Claude Code's own queue: a prompt typed during a turn is enqueued with
        // its text and stays until a dequeue (oldest first) or a remove.
        const std::string file = home.path + "/queue-list.jsonl";
        const auto op = [](const char *operation, const char *text = nullptr) {
            pvai::json j = {{"type", "queue-operation"}, {"operation", operation}};
            if (text)
                j["content"] = text;
            return j.dump() + "\n";
        };
        std::ofstream(file) << op("enqueue", "eins") << op("dequeue") << op("enqueue", "zwei") << op("enqueue", "drei");
        pvai::TranscriptTail t;
        t.follow(file);
        t.poll();
        check(t.queued().size() == 2 && t.queued()[0] == "zwei" && t.queued()[1] == "drei", "a taken-up prompt left the queue, two wait");
        std::ofstream(file, std::ios::app) << op("remove", "drei");
        t.poll();
        check(t.queued().size() == 1 && t.queued()[0] == "zwei", "a remove takes its text out");
        std::ofstream(file, std::ios::app) << op("dequeue");
        t.poll();
        check(t.queued().empty(), "and the queue is empty");
    }
    {
        // A meta hand-back followed by Claude's answer is a turn of its own, like a notification.
        const std::string file = home.path + "/handback-wake.jsonl";
        std::ofstream(file) << macStart << macTool;
        pvai::TranscriptTail t;
        t.follow(file);
        t.poll();
        check(t.wakeTurns() == 1, "a meta hand-back and an answer: one wake turn");
    }

    // Manual and auto compactions with Claude Code's wrapper around the summary.
    {
        const std::string wrapped = "This session is being continued from a previous conversation that ran out of context.\n\n"
                                    "<system-reminder>\n<tools-used-before-summary>Bash</tools-used-before-summary>\n</system-reminder>\n"
                                    "Summary:\n1. Request: x\n\nThe messages after this summary are kept.";
        auto summaryLine = [&](const std::string &uuid, const pvai::json &content) {
            return pvai::json({{"type", "user"}, {"uuid", uuid}, {"isCompactSummary", true}, {"timestamp", "2026-12-04T10:00:00Z"},
                               {"message", {{"role", "user"}, {"content", content}}}}).dump() + "\n";
        };
        const std::string file = home.path + "/compactions.jsonl";
        std::ofstream(file) << userLine(40, "hello")
                            << userLine(41, "<command-name>/compact</command-name>\n<command-args></command-args>")
                            << R"({"type":"system","subtype":"compact_boundary","uuid":"b1","compactMetadata":{"trigger":"manual"}})" "\n"
                            << summaryLine("c1", wrapped)
                            << R"({"type":"system","subtype":"compact_boundary","uuid":"b2","compactMetadata":{"trigger":"auto"}})" "\n"
                            << summaryLine("c2", pvai::json::array({{{"type", "text"}, {"text", wrapped}}}))
                            << summaryLine("c3", "Summary:\n" + std::string(70 * 1024, 'x'));
        pvai::TranscriptTail t;
        t.follow(file);
        const auto entries = t.poll();
        std::string order;
        for (const auto &e : entries)
            order += e.value("kind", "") + ":" + e.value("id", "") + "|";
        check(order == "prompt:u40|command:u41|output:c1|command:b2|output:c2|output:c3|",
              "command then output, ids from the lines, no prompt for a summary: " + order);
        check(t.compactions() == 2, "two compactions counted");
        std::string first, third;
        for (const auto &e : entries) {
            if (e.value("id", "") == "c1")
                first = e.value("text", "");
            if (e.value("id", "") == "c3")
                third = e.value("text", "");
        }
        check(first == "Summary:\n1. Request: x\n\nThe messages after this summary are kept.", "the wrapper is stripped: " + first);
        check(third.size() <= 64 * 1024 + 16 && third.size() > 60 * 1024, "a summary is cut at 64 KiB, not 4 KiB");
        pvai::TranscriptTail again;
        again.follow(file);
        check(again.poll() == entries, "a reload gives the same entries and ids");
    }

    tail.follow(idle);
    got.clear();
    for (const auto &e : tail.poll())
        got += e.value("kind", "") + ":" + e.value("text", "") + "|";
    check(got == "prompt:hello|text:hi|command:/compact|output:This session is being continued from a previous conversation|",
          "an auto compaction is a /compact entry, then its summary as output: " + got);
    // A pasted prompt shows without its frame, like the plain one.
    const std::string pasted = home.path + "/pasted.jsonl";
    std::ofstream(pasted) << userLine(30, "\n\n<pasted_content id=\"8916\">\n[Message p1 from x]\nhi\n</pasted_content id=\"8916\">")
                          << userLine(31, "[Message p1 from x]\nhi");
    tail.follow(pasted);
    got.clear();
    for (const auto &e : tail.poll())
        got += e.value("kind", "") + ":" + e.value("text", "") + "|";
    check(got == "prompt:[Message p1 from x]\nhi|prompt:[Message p1 from x]\nhi|", "a pasted prompt is the plain one: " + got);
    // The text of the last local command's output.
    const std::string local = home.path + "/local.jsonl";
    std::ofstream(local) << userLine(20, "<command-name>/model</command-name>")
                         << userLine(21, "<local-command-stdout>Kept model as \x1b[1mOpus 5.5\x1b[22m\n</local-command-stdout>");
    tail.follow(local);
    tail.poll();
    check(tail.localOutputs() == 1 && tail.lastLocalOutput() == "Kept model as Opus 5.5",
          "the last local output, stripped and trimmed: [" + tail.lastLocalOutput() + "]");
    std::ofstream(local, std::ios::app) << userLine(22, "<local-command-stdout></local-command-stdout>");
    tail.poll();
    check(tail.localOutputs() == 2 && tail.lastLocalOutput().empty(), "an empty output clears it");
    // A line of the wrong shape is skipped; the lines after it still parse.
    const std::string bad = home.path + "/bad.jsonl";
    std::ofstream(bad) << R"({"type":1})" "\n"
                       << R"({"type":"user","message":5})" "\n"
                       << R"({"type":"system","subtype":"local_command"})" "\n"
                       << userLine(30, "after the bad lines");
    tail.follow(bad);
    got.clear();
    for (const auto &e : tail.poll())
        got += e.value("kind", "") + ":" + e.value("text", "") + "|";
    check(got == "prompt:after the bad lines|", "malformed lines are skipped: " + got);
    // The usage limit and the resumption after it.
    const std::string limit = home.path + "/limit.jsonl";
    std::ofstream(limit) << userLine(40, "long job")
                         << R"({"type":"queue-operation","operation":"dequeue"})" "\n"
                         << R"({"type":"assistant","uuid":"u41","timestamp":"t1","message":{"content":[{"type":"text","text":"You've hit your session limit\nresets 7:30pm"}]},)"
                            R"("isApiErrorMessage":true,"apiError":"usage_limit_reached","apiErrorStatus":429,"error":"rate_limit",)"
                            R"("quotaLimits":{"status":"rejected","resetsAt":1791826200,"rateLimitType":"five_hour"}})" "\n"
                         << R"({"type":"system","subtype":"turn_duration","durationMs":5})" "\n";
    tail.follow(limit);
    auto kinds = [&]() {
        std::string out;
        for (const auto &e : tail.poll())
            out += e.value("kind", "") + "|";
        return out;
    };
    check(kinds() == "prompt|limited|", "a limit line is a limited entry, an ordinary dequeue none");
    check(tail.limited().is_object() && tail.limited().value("resetsAt", 0LL) == 1791826200 && tail.limited().value("type", "") == "five_hour"
              && tail.limited().value("text", "") == "You've hit your session limit resets 7:30pm" && tail.limitHits() == 1 && tail.turnEndCount() == 1,
          "limited(): " + tail.limited().dump());
    check(tail.recent().back().value("resetsAt", 0LL) == 1791826200, "the entry carries resetsAt");
    std::ofstream(limit, std::ios::app) << R"({"type":"queue-operation","operation":"dequeue","timestamp":"t2"})" "\n"
                                        << userLine(45, "<task-notification></task-notification>");
    check(kinds() == "resumed|" && tail.limited().is_null() && tail.limitClears() == 1, "a dequeue ends the limit with a resumed entry");
    std::ofstream(limit, std::ios::app) << R"({"type":"assistant","uuid":"u50","isApiErrorMessage":true,"apiError":"usage_limit_reached","message":{"content":[{"type":"text","text":"Limit"}]}})" "\n"
                                        << R"({"type":"assistant","uuid":"u51","message":{"content":[{"type":"text","text":"Back."}]}})" "\n";
    check(kinds() == "limited|text|" && tail.limited().is_null() && tail.limitHits() == 2,
          "a limit line without quotaLimits, ended by the next ordinary answer");
    // A model's own quota (Fable's): no quotaLimits, the reset is in apiErrorParams.
    const std::string fable = home.path + "/fable.jsonl";
    std::ofstream(fable) << userLine(60, "fable job")
                         << R"({"type":"assistant","uuid":"f61","timestamp":"t3","message":{"content":[{"type":"text","text":"You've reached your Fable limit. Run /usage-credits to continue or switch models with /model."}]},)"
                            R"("isApiErrorMessage":true,"apiError":"model_requires_usage_credits","error":"rate_limit","quotaLimits":null,)"
                            R"("apiErrorParams":{"rate_limit_info":{"status":"rejected","resetsAt":1791836400,"rateLimitType":"seven_day_overage_included"}}})" "\n"
                         << R"({"type":"system","subtype":"turn_duration","durationMs":5})" "\n";
    tail.follow(fable);
    check(kinds() == "prompt|limited|", "a Fable limit line is a limited entry");
    check(tail.limited().is_object() && tail.limited().value("resetsAt", 0LL) == 1791836400 && tail.limited().value("type", "") == "seven_day_overage_included"
              && tail.limited().value("model", false) && tail.limitHits() == 1,
          "a model's limit is read from apiErrorParams and flagged: " + tail.limited().dump());
    check(tail.recent().back().value("model", false) && tail.recent().back().value("resetsAt", 0LL) == 1791836400, "the entry carries the model flag");
    // A model's quota as `usage_limit_reached` with `limit_kind` "model" (Claude Code 2.1.357).
    const std::string kind = home.path + "/kind.jsonl";
    const std::string kindLine =
        R"json({"parentUuid":"p-limit","isSidechain":false,"type":"assistant","uuid":"u-limit","timestamp":"2026-12-25T02:32:05.782Z","message":{"id":"msg_fixture","model":"<synthetic>","role":"assistant","stop_reason":"stop_sequence","type":"message","content":[{"type":"text","text":"You've hit your Fable limit · resets Dec 29, 2pm (Europe/Zurich)"}]},"requestId":"req_fixture")json"
        R"json(,"apiError":"usage_limit_reached","apiErrorParams":{"rate_limit_info":{"status":"rejected","resetsAt":1798549200,"rateLimitType":"seven_day_overage_included","overageStatus":"rejected","overageDisabledReason":"org_level_disabled","isUsingOverage":false},"limit_kind":"model","limit_model":"Fable","plan_limit_line":"You've hit your Fable limit · resets Dec 29, 2pm (Europe/Zurich)"})json"
        R"json(,"quotaLimits":{"status":"rejected","resetsAt":1798549200,"unifiedRateLimitFallbackAvailable":true,"rateLimitType":"seven_day_overage_included","overageStatus":"rejected","overageDisabledReason":"org_level_disabled","upgradePaths":["upgrade_plan","overage"],"isUsingOverage":false})json"
        R"json(,"error":"rate_limit","isApiErrorMessage":true,"apiErrorStatus":429,"apiErrorType":"rate_limit_error","perTurnEffort":"high","failedResponseHadNoToolCall":true,"madeBy":"model","session_id":"fixture-session","userType":"external","entrypoint":"cli","cwd":"/tmp/project","sessionId":"fixture-session","version":"2.1.358","gitBranch":"main","slug":"fixture","dataFlowOn":true})json";
    std::ofstream(kind) << userLine(63, "fable job") << kindLine << "\n";
    tail.follow(kind);
    check(kinds() == "prompt|limited|", "a limit_kind model line is a limited entry");
    check(tail.limited().is_object() && tail.limited().value("model", false) && tail.limited().value("resetsAt", 0LL) == 1798549200
              && tail.limited().value("type", "") == "seven_day_overage_included" && tail.recent().back().value("model", false)
              && tail.recent().back().value("resetsAt", 0LL) == 1798549200 && tail.apiErrors() == 0,
          "usage_limit_reached with limit_kind model is a model's limit: " + tail.limited().dump());
    // A dequeue under an account limit resumes only once a turn shows.
    const std::string recorded = home.path + "/recorded.jsonl";
    const std::string enqueueLine = R"({"type":"queue-operation","operation":"enqueue","content":"<event kind=\"repl-eval\">made up</event>"})" "\n";
    const std::string dequeueLine = R"({"type":"queue-operation","operation":"dequeue","timestamp":"t4"})" "\n";
    const std::string recordedRow = R"({"type":"user","uuid":"u82","rowSource":"recorded","queueTranscriptOnly":true,"message":{"content":"<task-notification></task-notification>"}})" "\n";
    const std::string turnRow = R"({"type":"user","uuid":"u83","isMeta":true,"rowSource":"harness","message":{"content":"go on"}})" "\n";
    const std::string requestRow = R"({"type":"api-request","timestamp":"t5"})" "\n";
    const std::string otherRows = R"({"type":"attachment","attachment":{"type":"made_up"}})" "\n"
                                  R"({"type":"system","subtype":"informational","content":"x"})" "\n"
                                  R"({"type":"data-flow-records"})" "\n"
                                  R"({"type":"user","isSidechain":true,"message":{"content":"side"}})" "\n";
    const std::string accountLimit = R"({"type":"assistant","uuid":"u81","isApiErrorMessage":true,"apiError":"usage_limit_reached","message":{"content":[{"type":"text","text":"Limit"}]}})" "\n";
    auto put = [&](const std::string &text) { std::ofstream(recorded, std::ios::app) << text << std::flush; };
    auto waits = [&](const std::string &got) { return got.find("resumed") == std::string::npos && tail.limited().is_object(); };
    put(accountLimit);
    tail.follow(recorded);
    check(kinds() == "limited|", "an account limit");
    put(enqueueLine + dequeueLine + enqueueLine + dequeueLine + otherRows);
    check(waits(kinds()), "bare enqueue/dequeue pairs do not resume");
    put(enqueueLine + dequeueLine + recordedRow);
    check(waits(kinds()) && tail.limitClears() == 0, "a recorded-only dequeue does not resume");
    // Split across two polls, only recorded.
    put(dequeueLine);
    check(waits(kinds()), "a dequeue alone decides nothing");
    put(recordedRow);
    check(waits(kinds()), "then it was a recorded one");
    put(requestRow);
    check(waits(kinds()), "and it is cancelled: a later request resumes nothing by it");
    // Split across two polls, a turn.
    put(dequeueLine + turnRow.substr(0, 30));
    check(waits(kinds()), "a half written row decides nothing");
    put(turnRow.substr(30) + requestRow);
    check(kinds() == "resumed|" && tail.limited().is_null() && tail.limitClears() == 1, "a dequeue and its turn resume, once");
    // In one read: dequeue, user row, request.
    put(accountLimit);
    kinds();
    put(dequeueLine + userLine(84, "go on") + requestRow);
    check(kinds() == "resumed|prompt|" && tail.limited().is_null() && tail.limitClears() == 2, "a dequeue that starts a turn resumes");
    // A request alone confirms too.
    put(accountLimit);
    kinds();
    put(dequeueLine);
    check(waits(kinds()), "armed");
    put(requestRow);
    check(kinds() == "resumed|" && tail.limited().is_null(), "an api-request confirms the dequeue");
    // An authentication failure, from the structured fields Claude Code 2.1.319 writes for a dead token
    // (its text says "Please run /login" too, but the text is never what counts). A limit is no login problem.
    const std::string auth = home.path + "/auth.jsonl";
    std::ofstream(auth) << userLine(70, "hi")
                        << R"({"type":"assistant","uuid":"a71","timestamp":"2026-11-09T09:42:37.504Z","message":{"model":"<synthetic>","content":[{"type":"text","text":"Failed to authenticate. API Error: 401 OAuth access token is invalid."}]},)"
                           R"("error":"authentication_failed","isApiErrorMessage":true,"apiErrorStatus":401})" "\n";
    tail.follow(auth);
    const std::string k1 = kinds();
    check(tail.authFailures() == 1 && tail.authFailedAt() == "2026-11-09T09:42:37.504Z" && tail.replies() == 0,
          "an authentication failure line is counted, no reply: " + k1 + " " + std::to_string(tail.authFailures()) + " " + std::to_string(tail.replies()));
    std::ofstream(auth, std::ios::app)
        << R"({"type":"assistant","uuid":"a72","message":{"content":[{"type":"text","text":"Please run /login · API Error: 401, Not logged in"}]}})" "\n"
        << R"({"type":"assistant","uuid":"a73","isSidechain":true,"isApiErrorMessage":true,"apiErrorStatus":401,"message":{"content":[{"type":"text","text":"x"}]}})" "\n";
    check(kinds() == "text|" && tail.authFailures() == 1 && tail.replies() == 1,
          "an answer that merely says it, and a subagent's error, are no login problem; the answer is a reply");
    std::ofstream(auth, std::ios::app)
        << R"({"type":"assistant","uuid":"a74","isApiErrorMessage":true,"apiError":"usage_limit_reached","apiErrorStatus":429,"message":{"content":[{"type":"text","text":"Limit"}]}})" "\n"
        << R"({"type":"assistant","uuid":"a75","isApiErrorMessage":true,"apiErrorStatus":401,"message":{"content":[{"type":"text","text":"Unauthorized"}]}})" "\n";
    kinds();
    check(tail.authFailures() == 2 && tail.replies() == 1, "a limit is none; a 401 API error is one");
    std::ofstream(auth, std::ios::app)
        << R"({"type":"assistant","uuid":"a76","isApiErrorMessage":true,"error":"authentication_failed","apiErrorStatus":403,"message":{"content":[{"type":"text","text":"Please run /login · API Error: 403 Attention Required! | Cloudflare"}]}})" "\n";
    kinds();
    check(tail.authFailures() == 2, "a 403 Cloudflare block is no auth failure");
    std::ofstream(auth, std::ios::app)
        << R"({"type":"assistant","uuid":"a77","isApiErrorMessage":true,"error":"authentication_failed","apiErrorStatus":401,"message":{"content":[{"type":"text","text":"x"}]}})" "\n";
    kinds();
    check(tail.authFailures() == 3, "a 401 authentication_failed still counts");

    // A transcript is written by another program: null or wrongly typed
    // fields end a line's reading, never the daemon's.
    const std::string odd = home.path + "/odd.jsonl";
    std::ofstream(odd)
        << R"({"type":null,"isSidechain":null,"isMeta":null,"message":null})" "\n"
        << R"({"type":"user","isSidechain":"no","isMeta":3,"isCompactSummary":null,"timestamp":null,"message":{"content":null}})" "\n"
        << R"({"type":"user","uuid":null,"timestamp":5,"message":{"content":[{"type":"text","text":null},{"type":null}]}})" "\n"
        << R"({"type":"assistant","isSidechain":null,"isApiErrorMessage":null,"apiError":7,"error":null,"timestamp":null,"message":{"content":[{"type":"tool_use","id":null,"name":null,"input":null},{"type":"text","text":5}],"usage":{"cache_creation":{"ephemeral_1h_input_tokens":null}}}})" "\n"
        << R"({"type":"assistant","isApiErrorMessage":true,"apiError":"usage_limit_reached","timestamp":null,"quotaLimits":null,"message":{"content":[{"type":"text","text":null}]}})" "\n"
        << R"({"type":"system","subtype":null,"isSidechain":null,"compactMetadata":null})" "\n"
        << R"({"type":"system","subtype":"compact_boundary","compactMetadata":null})" "\n"
        << R"({"type":"queue-operation","operation":null,"content":null,"reason":null})" "\n"
        << R"({"type":"attachment","attachment":{"type":null,"prompt":null}})" "\n"
        << userLine(90, "after the odd ones") << "\n";
    bool threw = false;
    try {
        pvai::turnRunning(odd);
        pvai::lastPromptSpoken(odd);
        pvai::TranscriptTail oddTail;
        oddTail.follow(odd);
        const auto taken = oddTail.poll();
        std::string last;
        for (const auto &e : taken)
            last = e.value("kind", "") + ":" + e.value("text", "");
        check(last == "prompt:after the odd ones", "a line after the odd ones is still read: " + last);
        check(pvai::turnRunning(odd), "the turn state is still read from such a file");
        check(oddTail.compactions() == 1, "a compaction with null metadata still counts");
    } catch (const std::exception &e) {
        threw = true;
        std::printf("threw: %s\n", e.what());
    }
    check(!threw, "null fields in a transcript throw nothing");
    {
        // A file replaced by one at least as long is read from its start.
        const std::string file = home.path + "/replaced.jsonl", other = home.path + "/replacement.jsonl";
        std::ofstream(file) << userLine(90, "old one") << userLine(91, "old two");
        pvai::TranscriptTail t;
        t.follow(file);
        check(t.poll().size() == 2, "the old file");
        std::ofstream(other) << userLine(92, "new one") << userLine(93, "new two") << userLine(94, "new three");
        pvai::sys::rename(other.c_str(), file.c_str()); // replaces on Windows too
        std::string seen;
        for (const auto &e : t.poll())
            seen += e.value("text", "") + "|";
        check(seen == "new one|new two|new three|", "a replaced file starts over: " + seen);
    }
    {
        // The oldest tool id is the one forgotten, not the smallest.
        auto use = [](const std::string &id) {
            return pvai::json({{"type", "assistant"}, {"uuid", "a" + id}, {"message", {{"role", "assistant"}, {"content", {{{"type", "tool_use"}, {"id", id}, {"name", "Bash"}, {"input", {{"command", "ls"}}}}}}}}}).dump() + "\n";
        };
        auto result = [](const std::string &id) {
            return pvai::json({{"type", "user"}, {"uuid", "r" + id}, {"message", {{"role", "user"}, {"content", {{{"type", "tool_result"}, {"tool_use_id", id}, {"content", "x"}}}}}}}).dump() + "\n";
        };
        const std::string file = home.path + "/tools.jsonl";
        {
            std::ofstream out(file);
            out << use("zzz");
            for (int n = 1; n <= 2000; ++n)
                out << use("a" + std::to_string(100000 + n));
            out << result("a100001") << result("zzz");
        }
        pvai::TranscriptTail t;
        t.follow(file);
        std::string tools;
        for (const auto &e : t.poll())
            if (e.value("kind", "") == "result")
                tools += "[" + e.value("tool", "") + "]";
        check(tools == "[Bash][]", "the oldest id is evicted: " + tools);
    }
    {
        // The pre-filter goes by the `type` member, not by the words of a line.
        using pvai::skippableLine;
        for (const std::string type : {"user", "assistant", "system", "attachment", "queue-operation"}) {
            check(!skippableLine(R"({"uuid":"a","type":")" + type + R"("})"), "read: " + type);
            check(!skippableLine(R"({"uuid": "a", "type": ")" + type + R"("})"), "read with a space: " + type);
        }
        check(skippableLine(R"({"type":"api-request","request":{"role":"user","kinds":["system","attachment"]}})"), "another type");
        check(skippableLine(R"({"type":"file-history-snapshot","owner":"assistant"})"), "another type naming a read one");
        check(skippableLine(R"({"type":"last-prompt","text":"{\"type\":\"user\"}"})"), "a quoted line in a text");
        check(!skippableLine(R"({"type":"progress","data":{"type":"assistant"}})"), "a nested type: the parse decides");
        check(skippableLine(R"({"type":"user","isSidechain":true})"), "a sidechain line");

        const std::string file = home.path + "/spaced.jsonl";
        std::ofstream(file) << R"({"type": "user", "uuid": "s1", "message": {"role": "user", "content": "spaced"}})" << "\n"
                            << R"({"type":"api-request","message":{"role":"user","content":"not mine"}})" << "\n"
                            << userLine(2, "compact");
        pvai::TranscriptTail t;
        t.follow(file);
        std::string seen;
        for (const auto &e : t.poll())
            seen += e.value("text", "") + "|";
        check(seen == "spaced|compact|", "both forms are read: " + seen);
    }
    return pvai::test::finish();
}
