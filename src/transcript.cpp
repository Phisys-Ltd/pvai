#include "transcript.h"
#include "text.h"
#include "session.h"

#include "sys.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <fstream>
#include <string_view>

namespace pvai {

namespace {

constexpr std::size_t kMaxSummary = 300;

// One line that says what a tool call does.
std::string toolSummary(const json &input)
{
    if (!input.is_object())
        return {};
    if (const auto text = firstString(input, {"description", "command", "file_path", "pattern", "url", "query", "skill", "prompt"}))
        return cut(*text, kMaxSummary);
    return cut(input.dump(), kMaxSummary);
}

std::string resultText(const json &content)
{
    if (content.is_string())
        return content.get<std::string>();
    std::string text;
    if (content.is_array())
        for (const auto &block : content)
            if (block.is_object() && str(block, "type") == "text")
                text += str(block, "text");
    return text;
}

std::string stripAnsi(const std::string &text)
{
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '[') {
            i += 2;
            while (i < text.size() && !(text[i] >= 0x40 && text[i] <= 0x7e))
                ++i;
            continue;
        }
        out += text[i];
    }
    return out;
}

// The text between <tag> and </tag>, if `text` holds that element.
bool element(const std::string &text, const std::string &tag, std::string &inner)
{
    const std::string open = "<" + tag + ">", close = "</" + tag + ">";
    const auto a = text.find(open);
    if (a == std::string::npos)
        return false;
    const auto b = text.find(close, a + open.size());
    inner = text.substr(a + open.size(), b == std::string::npos ? std::string::npos : b - a - open.size());
    return true;
}

// The summary a compaction leaves as a user line: the text of its content
// (a string, or an array of text blocks) without Claude Code's wrapper, the
// "This session is being continued..." paragraph and the system-reminder
// block that lists the tools used. What stays starts with "Summary:".
std::string compactSummary(const json &content)
{
    std::string text;
    if (content.is_string()) {
        text = content.get<std::string>();
    } else if (content.is_array()) {
        for (const json &block : content)
            if (block.is_object() && str(block, "type") == "text") {
                if (!text.empty())
                    text += "\n";
                text += str(block, "text");
            }
    }
    const std::string raw = text;
    if (text.rfind("This session is being continued", 0) == 0) {
        const auto end = text.find("\n\n");
        text.erase(0, end == std::string::npos ? text.size() : end + 2);
    }
    for (std::size_t a; (a = text.find("<system-reminder>")) != std::string::npos;) {
        const auto b = text.find("</system-reminder>", a);
        if (b == std::string::npos)
            break;
        text.erase(a, b + 18 - a);
    }
    auto trim = [](const std::string &s) {
        const auto from = s.find_first_not_of(" \n\r\t");
        return from == std::string::npos ? std::string() : s.substr(from, s.find_last_not_of(" \n\r\t") - from + 1);
    };
    const std::string kept = trim(text);
    return kept.empty() ? trim(raw) : kept;
}

} // namespace

bool isBookkeeping(const json &line)
{
    return flag(line, "isMeta") || flag(line, "isCompactSummary") || flag(line, "isVisibleInTranscriptOnly");
}

bool isAgentMessage(const std::string &text)
{
    for (const char *mark : {"[Message ", "Another Claude session sent a message"})
        if (text.rfind(mark, 0) == 0)
            return true;
    return false;
}

bool isMachinePrompt(const std::string &text)
{
    static const char *const kTags[] = {
        "system-reminder", "task-notification", "local-command-caveat", "local-command-stdout",
        "local-command-stderr", "command-name", "command-message", "command-args", "bash-input",
        "bash-stdout", "bash-stderr", "artifact-content-authored-by-others", "user-prompt-submit-hook",
    };
    if (isAgentMessage(text) || text.rfind("[pvai] ", 0) == 0)
        return true;
    if (text.empty() || text[0] != '<')
        return false;
    for (const char *tag : kTags) {
        const std::size_t n = std::strlen(tag);
        if (text.compare(1, n, tag) == 0 && text.size() > n + 1 && std::strchr("> /\n", text[n + 1]))
            return true;
    }
    return false;
}

std::string stripPasteFrame(const std::string &text)
{
    if (text.find("<pasted_content") == std::string::npos && text.find("</pasted_content") == std::string::npos)
        return text;
    std::string out;
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t open = text.find("<pasted_content", at);
        const std::size_t close = text.find("</pasted_content", at);
        const std::size_t tag = std::min(open, close);
        if (tag == std::string::npos) {
            out += text.substr(at);
            break;
        }
        const std::size_t end = text.find('>', tag);
        if (end == std::string::npos) {
            out += text.substr(at);
            break;
        }
        out += text.substr(at, tag - at);
        at = end + 1;
        if (tag == open && at < text.size() && text[at] == '\n')
            ++at;
    }
    const std::size_t first = out.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    return out.substr(first, out.find_last_not_of(" \t\r\n") - first + 1);
}

bool hasMicMark(const std::string &text)
{
    return text.rfind(kMicMark, 0) == 0;
}

std::string dropMicMark(const std::string &text)
{
    return hasMicMark(text) ? text.substr(std::strlen(kMicMark)) : text;
}

std::string plainPrompt(const std::string &text)
{
    const std::string trimmed = trim(stripPasteFrame(text), " \t\r\n");
    return hasMicMark(trimmed) ? trim(trimmed.substr(std::strlen(kMicMark)), " \t\r\n") : trimmed;
}

std::string readTailWindow(const std::string &path, std::size_t maxBytes, bool dropPartial, bool *truncated)
{
    if (truncated)
        *truncated = false;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size <= 0)
        return {};
    const std::streamoff from = std::max<std::streamoff>(0, size - static_cast<std::streamoff>(maxBytes));
    in.seekg(from);
    std::string data(static_cast<std::size_t>(size - from), '\0');
    in.read(data.data(), static_cast<std::streamsize>(data.size()));
    data.resize(static_cast<std::size_t>(in.gcount()));
    if (from > 0) {
        if (truncated)
            *truncated = true;
        if (dropPartial) {
            const auto nl = data.find('\n');
            data.erase(0, nl == std::string::npos ? data.size() : nl + 1);
        }
    }
    return data;
}

void forEachLine(const std::string &path, std::size_t maxBytes, std::size_t maxLine, const std::function<bool(const std::string &)> &line)
{
    std::ifstream in(path, std::ios::binary);
    std::string chunk(64 * 1024, '\0'), current;
    bool skipping = false; // inside a line that is too long
    std::size_t read = 0;
    while (in && read < maxBytes) {
        in.read(chunk.data(), static_cast<std::streamsize>(std::min(chunk.size(), maxBytes - read)));
        const auto got = static_cast<std::size_t>(in.gcount());
        if (got == 0)
            break;
        read += got;
        std::size_t start = 0;
        while (start < got) {
            const auto nl = static_cast<const char *>(std::memchr(chunk.data() + start, '\n', got - start));
            const std::size_t end = nl ? static_cast<std::size_t>(nl - chunk.data()) : got;
            if (!skipping) {
                current.append(chunk.data() + start, end - start);
                if (current.size() > maxLine) {
                    skipping = true;
                    current.clear();
                }
            }
            if (!nl)
                break;
            if (!skipping && !line(current))
                return;
            skipping = false;
            current.clear();
            start = end + 1;
        }
    }
    if (!skipping && !current.empty())
        line(current);
}

std::vector<std::string> commandFiles(const std::string &command)
{
    std::vector<std::string> found;
    std::size_t at = 0;
    while (at < command.size() && found.size() < kMaxCommandFiles) {
        const std::size_t end = std::min(command.find_first_of(" \t\n|;&<>()", at), command.size());
        std::string word = command.substr(at, end - at);
        at = end + 1;
        if (word.size() >= 2 && (word.front() == '\'' || word.front() == '"') && word.back() == word.front())
            word = word.substr(1, word.size() - 2);
        if (word.empty() || word.front() == '-' || word.find_first_of("*?$=:") != std::string::npos)
            continue;
        const std::size_t slash = word.rfind('/');
        const std::size_t dot = word.rfind('.');
        if (dot == std::string::npos || (slash != std::string::npos && dot < slash) || dot == 0 || dot + 1 == word.size()
            || dot + 11 < word.size())
            continue;
        const std::string ext = word.substr(dot + 1);
        if (!std::all_of(ext.begin(), ext.end(), [](unsigned char c) { return std::isalnum(c); })
            || std::all_of(ext.begin(), ext.end(), [](unsigned char c) { return std::isdigit(c); }))
            continue;
        if (std::find(found.begin(), found.end(), word) == found.end())
            found.push_back(std::move(word));
    }
    return found;
}

std::string commandFile(const std::string &command)
{
    const std::vector<std::string> files = commandFiles(command);
    return files.size() == 1 ? files.front() : std::string();
}

namespace {

// Every line of `text` with `mark` in front, for a file added or deleted whole.
std::string marked(const std::string &text, char mark)
{
    std::string out;
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t nl = std::min(text.find('\n', at), text.size());
        out += mark;
        out.append(text, at, nl - at);
        out += '\n';
        at = nl + 1;
    }
    return out;
}

std::string header(const std::string &from, const std::string &to)
{
    return "--- " + from + "\n+++ " + to + "\n";
}

std::size_t lineCount(const std::string &text)
{
    return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n')) + (!text.empty() && text.back() != '\n' ? 1 : 0);
}

// The hunk header of a file added whole (`+1,N`) or deleted whole (`-1,N`);
// N is always written, also for one line.
std::string wholeHunk(const std::string &text, bool added)
{
    const std::string n = std::to_string(lineCount(text));
    return added ? "@@ -0,0 +1," + n + " @@\n" : "@@ -1," + n + " +0,0 @@\n";
}

std::vector<std::string> splitLines(const std::string &text)
{
    std::vector<std::string> lines;
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t nl = std::min(text.find('\n', at), text.size());
        lines.push_back(text.substr(at, nl - at));
        at = nl + 1;
    }
    return lines;
}

// One line of a diff: ' ' kept, '-' only in the old text, '+' only in the new.
struct DiffLine {
    char mark;
    const std::string *text;
};

// The lines of `a` and `b` as one sequence of marked lines: the common head
// and tail are kept, the middle follows the longest common subsequence. A
// middle too big for the table is shown as all removed, then all added.
std::vector<DiffLine> diffLines(const std::vector<std::string> &a, const std::vector<std::string> &b)
{
    std::size_t head = 0;
    while (head < a.size() && head < b.size() && a[head] == b[head])
        ++head;
    std::size_t tail = 0;
    while (tail < a.size() - head && tail < b.size() - head && a[a.size() - 1 - tail] == b[b.size() - 1 - tail])
        ++tail;
    const std::size_t n = a.size() - head - tail, m = b.size() - head - tail;
    std::vector<DiffLine> out;
    for (std::size_t i = 0; i < head; ++i)
        out.push_back({' ', &a[i]});
    constexpr std::size_t kMaxCells = 4u * 1024 * 1024;
    if ((n + 1) * (m + 1) > kMaxCells) {
        for (std::size_t i = 0; i < n; ++i)
            out.push_back({'-', &a[head + i]});
        for (std::size_t j = 0; j < m; ++j)
            out.push_back({'+', &b[head + j]});
    } else {
        // lcs[i][j]: the common subsequence length of a[head+i..] and b[head+j..]
        std::vector<std::uint32_t> lcs((n + 1) * (m + 1), 0);
        auto at = [&](std::size_t i, std::size_t j) -> std::uint32_t & { return lcs[i * (m + 1) + j]; };
        for (std::size_t i = n; i-- > 0;)
            for (std::size_t j = m; j-- > 0;)
                at(i, j) = a[head + i] == b[head + j] ? at(i + 1, j + 1) + 1 : std::max(at(i + 1, j), at(i, j + 1));
        std::size_t i = 0, j = 0;
        while (i < n || j < m) {
            if (i < n && j < m && a[head + i] == b[head + j]) {
                out.push_back({' ', &a[head + i]});
                ++i;
                ++j;
            } else if (i < n && (j == m || at(i + 1, j) >= at(i, j + 1))) {
                out.push_back({'-', &a[head + i++]});
            } else {
                out.push_back({'+', &b[head + j++]});
            }
        }
    }
    for (std::size_t k = 0; k < tail; ++k)
        out.push_back({' ', &a[a.size() - tail + k]});
    return out;
}

} // namespace

std::string unifiedDiff(const std::string &path, const std::string &oldText, const std::string &newText)
{
    constexpr std::size_t kContext = 3;
    const std::vector<std::string> a = splitLines(oldText), b = splitLines(newText);
    const std::vector<DiffLine> lines = diffLines(a, b);
    std::string out;
    std::size_t oldNo = 1, newNo = 1; // the line numbers of lines[i]
    std::size_t i = 0;
    while (i < lines.size()) {
        if (lines[i].mark == ' ') {
            ++oldNo;
            ++newNo;
            ++i;
            continue;
        }
        // A hunk: from up to kContext lines before the change to kContext after the last one
        // (changes closer than twice that share a hunk).
        std::size_t begin = i;
        std::size_t back = 0;
        while (back < kContext && begin > 0 && lines[begin - 1].mark == ' ') {
            --begin;
            ++back;
        }
        std::size_t end = i, quiet = 0;
        while (end < lines.size() && quiet <= 2 * kContext) {
            quiet = lines[end].mark == ' ' ? quiet + 1 : 0;
            ++end;
        }
        end -= quiet > kContext ? quiet - kContext : 0; // keeps the context after the last change
        std::size_t oldCount = 0, newCount = 0;
        std::string body;
        for (std::size_t k = begin; k < end; ++k) {
            body += lines[k].mark + *lines[k].text + "\n";
            oldCount += lines[k].mark != '+';
            newCount += lines[k].mark != '-';
        }
        const std::size_t oldStart = oldNo - back, newStart = newNo - back;
        out += "@@ -" + std::to_string(oldCount ? oldStart : oldStart - 1) + "," + std::to_string(oldCount) + " +"
             + std::to_string(newCount ? newStart : newStart - 1) + "," + std::to_string(newCount) + " @@\n" + body;
        for (std::size_t k = i; k < end; ++k) { // advance the numbers over what the hunk took
            oldNo += lines[k].mark != '+';
            newNo += lines[k].mark != '-';
        }
        i = end;
    }
    return out.empty() ? out : header(path, path) + out;
}

std::string editDiff(const json &result)
{
    if (!result.is_object())
        return {};
    const std::string path = str(result, "filePath");
    std::string out;
    if (const json patch = member(result, "structuredPatch"); patch.is_array())
        for (const auto &hunk : patch) {
            if (!hunk.is_object() || !hunk.contains("lines") || !hunk["lines"].is_array())
                continue;
            out += "@@ -" + std::to_string(hunk.value("oldStart", 0)) + "," + std::to_string(hunk.value("oldLines", 0)) + " +"
                 + std::to_string(hunk.value("newStart", 0)) + "," + std::to_string(hunk.value("newLines", 0)) + " @@\n";
            for (const auto &l : hunk["lines"])
                if (l.is_string())
                    out += l.get<std::string>() + "\n";
        }
    if (out.empty() && str(result, "type") == "create" && !str(result, "content").empty())
        return header("/dev/null", path) + wholeHunk(str(result, "content"), true) + marked(str(result, "content"), '+');
    return out.empty() ? out : header(path, path) + out;
}

std::string fileChangeDiff(const json &changes)
{
    std::string out;
    if (!changes.is_array())
        return out;
    for (const auto &change : changes) {
        if (!change.is_object())
            continue;
        const std::string path = str(change, "path"), diff = str(change, "diff");
        if (diff.empty())
            continue;
        const std::string kind = str(member(change, "kind"), "type");
        if (kind == "add")
            out += header("/dev/null", path) + wholeHunk(diff, true) + marked(diff, '+');
        else if (kind == "delete")
            out += header(path, "/dev/null") + wholeHunk(diff, false) + marked(diff, '-');
        else {
            const std::string movedTo = str(member(change, "kind"), "move_path");
            out += (diff.rfind("--- ", 0) == 0 ? "" : header(path, movedTo.empty() ? path : movedTo)) + diff;
            if (out.back() != '\n')
                out += '\n';
        }
    }
    return out;
}

std::string agentAnswers(const json &agentsStates)
{
    std::string out;
    if (!agentsStates.is_object())
        return out;
    for (const auto &[thread, state] : agentsStates.items()) {
        const std::string status = str(state, "status"), message = str(state, "message");
        if (message.empty() || (status != "completed" && status != "errored"))
            continue;
        out += (out.empty() ? "" : "\n\n") + message;
    }
    return out;
}

void capHistoryResults(json &entries, std::size_t budget)
{
    if (!entries.is_array())
        return;
    std::size_t used = 0;
    bool spent = false;
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        if (!it->is_object() || str(*it, "kind") != "result")
            continue;
        const std::string text = str(*it, "text");
        // Newest first: results fit whole until the budget is spent once,
        // every older one is cut to the normal size from then on.
        if (!spent && used + text.size() <= budget) {
            used += text.size();
            continue;
        }
        spent = true;
        if (text.size() > kMaxResult)
            (*it)["text"] = cut(text, kMaxResult);
    }
}

void setCommandFiles(json &entry, const std::string &command)
{
    const std::vector<std::string> files = commandFiles(command);
    if (files.size() == 1)
        entry["file"] = files.front();
    else if (files.size() > 1)
        entry["files"] = files;
}

void setCall(json &entry, const std::string &id)
{
    if (const std::string call = oneLine(id, 128); !call.empty())
        entry["call"] = call;
}

namespace {

bool isWake(const json &line);

// A message from another Claude session or from pvai itself: Claude Code
// writes it as a meta user line and takes it up like a task notification.
bool isHandBack(const json &line)
{
    if (str(line, "type") != "user" || !flag(line, "isMeta") || !line.contains("message") || !line["message"].is_object())
        return false;
    const json content = member(line["message"], "content");
    if (!content.is_string())
        return false;
    const std::string text = content.get<std::string>();
    return text.rfind("Another Claude session sent a message", 0) == 0 || text.rfind("[Message p", 0) == 0;
}

// A task notification younger than this, not answered yet, is a turn Claude
// Code is about to run (or runs: the answer is written when it is complete).
constexpr long long kNotificationFresh = 10 * 60;

bool freshNote(long long noteAt)
{
    return noteAt > 0 && static_cast<long long>(std::time(nullptr)) - noteAt < kNotificationFresh;
}

// The turn state machine of turnRunning, one transcript line at a time.
// noteAt: when the task notification nobody answered yet was written.
// runAt: when the last line that said running was written.
void turnStep(const json &entry, bool &running, bool &ends, long long &noteAt, long long *runAt = nullptr)
{
    if (!entry.is_object() || flag(entry, "isSidechain"))
        return;
    const std::string type = str(entry, "type");
    if (isWake(entry) || isHandBack(entry)) {
        noteAt = unixTime(str(entry, "timestamp"));
        return;
    }
    if (type == "system" && (str(entry, "subtype") == "turn_duration" || str(entry, "subtype") == "stop_hook_summary")) {
        running = false;
        ends = true;
        noteAt = 0;
    } else if (type == "user" && !isBookkeeping(entry) && entry.contains("message") && entry["message"].is_object()) {
        const json content = member(entry["message"], "content");
        const std::string text = content.is_string() ? content.get<std::string>()
                               : content.is_array() && !content.empty() && content[0].is_object() ? str(content[0], "text") : "";
        if (text.rfind("[Request interrupted by user", 0) == 0) {
            running = false;
            noteAt = 0;
        } else if (content.is_string() && text.rfind("<command-name>", 0) != 0 && text.rfind("<local-command", 0) != 0
                   && text.rfind("<bash-", 0) != 0 && text.rfind("<task-notification", 0) != 0
                   // Claude Code 2.1.318 writes a typed slash command once more
                   // as a plain line, and that writes no turn end. A prompt
                   // that only looks like one runs once Claude answers.
                   && text.rfind("/", 0) != 0) {
            running = true;
            noteAt = 0;
            if (runAt)
                *runAt = unixTime(str(entry, "timestamp"));
        }
    } else if (type == "assistant") {
        running = true;
        noteAt = 0;
        if (runAt)
            *runAt = unixTime(str(entry, "timestamp"));
    }
}

} // namespace

// A line that cannot produce an entry or move the turn state: a sidechain
// line, or one of a type nothing reads. Cheap, before the JSON parse.
bool skippableLine(std::string_view view)
{
    if (view.find("\"isSidechain\":true") != std::string_view::npos || view.find("\"isSidechain\": true") != std::string_view::npos)
        return true;
    // The `type` member as written, compact (Claude Code) or with a space.
    for (std::size_t at = 0; (at = view.find("\"type\":", at)) != std::string_view::npos;) {
        at += 7;
        if (at < view.size() && view[at] == ' ')
            ++at;
        const std::string_view value = view.substr(at);
        for (const std::string_view type : {"\"user\"", "\"assistant\"", "\"system\"", "\"attachment\"", "\"queue-operation\""})
            if (value.starts_with(type))
                return false;
    }
    return true;
}

bool turnRunning(const std::string &path, long long *runAt)
{
    const std::string data = readTailWindow(path, 4 * 1024 * 1024);
    bool running = false, ends = false;
    long long noteAt = 0;
    std::size_t start = 0;
    for (std::size_t end; (end = data.find('\n', start)) != std::string::npos || start < data.size(); start = end + 1) {
        if (end == std::string::npos)
            end = data.size();
        if (skippableLine(std::string_view(data).substr(start, end - start)))
            continue;
        turnStep(json::parse(data.begin() + static_cast<long>(start), data.begin() + static_cast<long>(end), nullptr, false),
                 running, ends, noteAt, runAt);
    }
    // A turn end is not needed: an answer after the last one (or none at
    // all, in a window that holds no end) is a turn that goes on.
    (void)ends;
    return running || freshNote(noteAt);
}

// The prompt the owner submitted while a turn ran: Claude Code 2.1.x writes
// no user line for it (and none later), only a queued_command attachment. A
// task notification is the same attachment and no prompt.
static bool queuedPrompt(const json &line, std::string &text)
{
    if (str(line, "type") != "attachment" || flag(line, "isSidechain") || isBookkeeping(line) || !line.contains("attachment")
        || !line["attachment"].is_object())
        return false;
    const json &attachment = line["attachment"];
    if (str(attachment, "type") != "queued_command" || str(attachment, "commandMode") != "prompt" || !attachment.contains("prompt")
        || !attachment["prompt"].is_string())
        return false;
    text = stripPasteFrame(attachment["prompt"].get<std::string>());
    return !text.empty() && (!isMachinePrompt(text) || isAgentMessage(text));
}

bool lastPromptSpoken(const std::string &path)
{
    const std::string data = readTailWindow(path, 4 * 1024 * 1024);
    bool spoken = false;
    std::size_t start = 0;
    for (std::size_t end; (end = data.find('\n', start)) != std::string::npos || start < data.size(); start = end + 1) {
        if (end == std::string::npos)
            end = data.size();
        const std::string line = data.substr(start, end - start);
        if (skippableLine(line)
            || (line.find("\"user\"") == std::string::npos && line.find("queued_command") == std::string::npos))
            continue;
        const json entry = json::parse(line, nullptr, false);
        if (std::string queued; entry.is_object() && queuedPrompt(entry, queued)) {
            if (queued[0] != '/')
                spoken = hasMicMark(queued);
            continue;
        }
        if (!entry.is_object() || str(entry, "type") != "user" || flag(entry, "isSidechain") || isBookkeeping(entry)
            || !entry.contains("message") || !entry["message"].is_object())
            continue;
        const json content = member(entry["message"], "content");
        if (!content.is_string())
            continue;
        const std::string text = stripPasteFrame(content.get<std::string>());
        if (isMachinePrompt(text) || text.empty() || text[0] == '/')
            continue;
        spoken = hasMicMark(text);
    }
    return spoken;
}

bool TranscriptTail::turnRunningNow(long long *runAt) const
{
    if (runAt && runAt_ > 0)
        *runAt = runAt_;
    return turnRunning_ || freshNote(noteAt_);
}

std::optional<bool> TranscriptTail::turnRunningSeen() const
{
    if (turnRunning_ || freshNote(noteAt_))
        return true;
    if (turnEnds_)
        return false;
    if (windowed_)
        return std::nullopt; // no turn end in the window: the file may have one further back
    return false;
}

void TranscriptTail::follow(const std::string &path)
{
    path_ = path;
    offset_ = 0;
    dev_ = 0;
    ino_ = 0;
    if (!path_.empty() && !sys::fileIdentity(path_, dev_, ino_))
        dev_ = ino_ = 0;
    first_ = true;
    partial_.clear();
    recent_.clear();
    toolNames_.clear();
    cache_ = nullptr;
    resetState();
}

void TranscriptTail::resetState()
{
    toolNames_.clear();
    toolOrder_.clear();
    localOutputs_ = shellOutputs_ = wakeTurns_ = compactions_ = 0;
    announcedShell_.clear();
    lastLocalOutput_.clear();
    wakePending_ = false;
    cache_ = nullptr;
    limited_ = nullptr;
    resume_ = nullptr;
    retry_ = nullptr;
    retryStamp_.clear();
    retryChanges_ = 0;
    limitedAt_.clear();
    limitHits_ = limitClears_ = turnEndCount_ = 0;
    authFailures_ = replies_ = apiErrors_ = 0;
    authFailedAt_.clear();
    apiErrorAt_.clear();
    turnRunning_ = turnEnds_ = windowed_ = false;
    noteAt_ = runAt_ = 0;
    queued_.clear();
    absorbed_.clear();
    endedTasks_.clear();
    recent_.clear();
}

json TranscriptTail::announceShell(const std::string &text)
{
    const std::string command = trim(text.substr(text.empty() ? 0 : 1), " \n\r\t");
    if (command.empty() || (!announcedShell_.empty() && announcedShell_.back() == command))
        return nullptr;
    announcedShell_.push_back(command);
    std::time_t now = std::time(nullptr);
    char stamp[32];
    std::tm utc{};
    gmtime_r(&now, &utc);
    std::strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%S.000Z", &utc);
    json entry = {{"kind", "command"}, {"text", text}, {"id", "shell-" + std::to_string(++announced_)}, {"time", stamp}};
    recent_.push_back(entry);
    if (recent_.size() > kKeep)
        recent_.pop_front();
    return entry;
}

std::vector<json> TranscriptTail::poll()
{
    std::vector<json> out;
    if (path_.empty())
        return out;
    struct stat st;
    if (::stat(path_.c_str(), &st) != 0)
        return out;
    std::uint64_t dev = 0, ino = 0;
    sys::fileIdentity(path_, dev, ino);
    if (ino_ == 0) { // not seen at follow(): this is the file
        dev_ = dev;
        ino_ = ino;
    }
    if (st.st_size < offset_ || ino != ino_ || dev != dev_) // rewritten or replaced: start over
        follow(std::string(path_));
    if (st.st_size == offset_)
        return out;
    std::ifstream in(path_, std::ios::binary);
    bool skipFirstLine = false;
    if (first_ && st.st_size > kFirstRead) {
        offset_ = st.st_size - kFirstRead;
        skipFirstLine = true;
        windowed_ = true;
    }
    first_ = false;
    if (!in.seekg(offset_))
        return out;
    std::string data(static_cast<std::size_t>(st.st_size - offset_), '\0');
    in.read(data.data(), static_cast<std::streamsize>(data.size()));
    data.resize(static_cast<std::size_t>(in.gcount()));
    offset_ += static_cast<off_t>(data.size());
    partial_ += data;

    std::size_t start = 0;
    if (skipFirstLine) {
        const auto nl = partial_.find('\n');
        start = nl == std::string::npos ? partial_.size() : nl + 1;
    }
    for (std::size_t end; (end = partial_.find('\n', start)) != std::string::npos; start = end + 1) {
        // An api-request row is read only while a dequeue waits for its turn.
        const std::string_view raw = std::string_view(partial_).substr(start, end - start);
        if (skippableLine(raw) && !(resume_.is_object() && raw.find("\"type\":\"api-request\"") != std::string_view::npos))
            continue;
        const json line = json::parse(partial_.begin() + static_cast<long>(start), partial_.begin() + static_cast<long>(end), nullptr, false);
        if (!line.is_object())
            continue;
        try {
            turnStep(line, turnRunning_, turnEnds_, noteAt_, &runAt_);
            take(line, out);
        } catch (const json::exception &) {
            // A line of the wrong shape: skipped.
        }
    }
    partial_.erase(0, start);
    for (const auto &entry : out) {
        recent_.push_back(entry);
        if (recent_.size() > kKeep)
            recent_.pop_front();
    }
    return out;
}

namespace {

// A task notification Claude Code queues for itself: an attachment in
// newer versions, a user message in older ones.
bool isWake(const json &line)
{
    if (flag(line, "isSidechain"))
        return false;
    const std::string mark = "<task-notification>";
    const std::string type = str(line, "type");
    if (type == "attachment" && line.contains("attachment") && line["attachment"].is_object()) {
        const json &attachment = line["attachment"];
        return str(attachment, "type") == "queued_command" && attachment.contains("prompt")
            && attachment["prompt"].is_string() && attachment["prompt"].get<std::string>().rfind(mark, 0) == 0;
    }
    if (type == "user" && line.contains("message") && line["message"].is_object()) {
        const json &content = member(line["message"], "content");
        return content.is_string() && content.get<std::string>().rfind(mark, 0) == 0;
    }
    return false;
}

// The text of a line that may hold a task notification, whatever its shape:
// a queue-operation's content, a queued_command's prompt, a user message.
std::string notificationText(const json &line)
{
    const json content = member(line, "content");
    if (str(line, "type") == "queue-operation")
        return content.is_string() ? content.get<std::string>() : "";
    if (const json attachment = member(line, "attachment"); attachment.is_object())
        return str(attachment, "type") == "queued_command" ? str(attachment, "prompt") : "";
    if (const json message = member(line, "message"); message.is_object()) {
        const json body = member(message, "content");
        if (body.is_string())
            return body.get<std::string>();
        if (body.is_array() && !body.empty() && body[0].is_object())
            return str(body[0], "text");
    }
    return "";
}

std::string tagValue(const std::string &text, const std::string &tag)
{
    const std::string open = "<" + tag + ">";
    const auto from = text.find(open);
    if (from == std::string::npos)
        return "";
    const auto to = text.find("</" + tag + ">", from);
    return to == std::string::npos ? "" : text.substr(from + open.size(), to - from - open.size());
}

} // namespace

void TranscriptTail::clearLimited()
{
    limited_ = nullptr;
    resume_ = nullptr;
    ++limitClears_;
}

// The dequeue under a limit led to a turn.
void TranscriptTail::resume(std::vector<json> &out)
{
    if (resume_.is_object() && limited_.is_object()) {
        out.push_back(std::move(resume_));
        clearLimited();
    }
}

void TranscriptTail::take(const json &line, std::vector<json> &out)
{
    const std::string type = str(line, "type");
    // What a dequeue under a limit led to: a user row, a request or an answer
    // is a turn. A row that is only recorded (a notification written down) is
    // none, and nothing else says either way.
    if (!flag(line, "isSidechain") && (type == "user" || type == "api-request" || type == "assistant")) {
        if (type == "user" && flag(line, "queueTranscriptOnly"))
            resume_ = nullptr;
        else
            resume(out);
    }
    if (!flag(line, "isSidechain")) {
        if (const std::string text = notificationText(line); text.find("<task-notification>") != std::string::npos) {
            const std::string id = tagValue(text, "task-id"), status = tagValue(text, "status");
            if (!id.empty() && (status == "killed" || status == "failed" || status == "completed")) {
                endedTasks_[id] = std::filesystem::file_time_type::clock::now();
                if (endedTasks_.size() > kMaxEndedTasks) { // the oldest go
                    const auto oldest = std::min_element(endedTasks_.begin(), endedTasks_.end(),
                                                         [](const auto &x, const auto &y) { return x.second < y.second; });
                    endedTasks_.erase(oldest);
                }
            }
        }
    }
    // A hand-back is taken up like a task notification, with no hook.
    if (isWake(line) || (!flag(line, "isSidechain") && isHandBack(line))) {
        wakePending_ = true;
    } else if (!flag(line, "isSidechain") && !flag(line, "isMeta")) {
        if (type == "assistant" && wakePending_) {
            ++wakeTurns_;
            wakePending_ = false;
        } else if (type == "user" && line.contains("message") && line["message"].is_object()
                   && member(line["message"], "content").is_string()) {
            wakePending_ = false; // the owner's prompt takes the notification along
        }
    }
    if (type == "system" && str(line, "subtype") == "turn_duration" && !flag(line, "isSidechain"))
        ++turnEndCount_;
    // Claude Code retries a throttled or broken request on its own and says so.
    if (type == "system" && str(line, "subtype") == "api_error" && !flag(line, "isSidechain")) {
        json retry = json::object();
        if (const json n = member(line, "retryAttempt"); n.is_number_integer())
            retry["attempt"] = n;
        if (const json n = member(line, "maxRetries"); n.is_number_integer())
            retry["of"] = n;
        const json error = member(line, "error");
        if (error.is_object()) {
            if (const json st = member(error, "status"); st.is_number_integer())
                retry["status"] = st;
            std::string text = str(error, "message");
            if (text.empty()) {
                const json inner = member(error, "error");
                if (inner.is_object()) {
                    text = str(inner, "message");
                    if (text.empty())
                        if (const json deep = member(inner, "error"); deep.is_object())
                            text = str(deep, "message");
                }
            }
            if (!text.empty()) {
                std::replace(text.begin(), text.end(), '\n', ' ');
                retry["text"] = cut(text, 200);
            }
        }
        if (const json ms = member(line, "retryInMs"); ms.is_number()) {
            const long long base = unixTime(str(line, "timestamp"));
            if (base > 0)
                retry["at"] = base + static_cast<long long>(ms.get<double>() / 1000.0 + 0.5);
        }
        retry_ = std::move(retry);
        retryStamp_ = str(line, "timestamp");
        ++retryChanges_;
        return;
    }
    if (retry_.is_object() && !flag(line, "isSidechain")
        && (type == "assistant" || (type == "system" && str(line, "subtype") == "turn_duration"))) {
        retry_ = nullptr;
        ++retryChanges_;
    }
    // The usage limit: Claude Code writes the 429 as an assistant line and
    // goes on by itself at the reset, after a dequeue of its own prompt.
    if (type == "queue-operation") {
        const std::string operation = str(line, "operation");
        const json content = member(line, "content");
        if (operation == "enqueue" && content.is_string()) {
            queued_.push_back(content.get<std::string>());
            if (queued_.size() > 64)
                queued_.pop_front();
        } else if (operation == "dequeue" && !queued_.empty()) {
            queued_.pop_front();
        } else if (operation == "remove" && content.is_string()) {
            if (str(line, "reason") == "absorbed_mid_turn") {
                absorbed_.push_back(content.get<std::string>());
                if (absorbed_.size() > 64)
                    absorbed_.erase(absorbed_.begin());
            }
            if (const auto it = std::find(queued_.begin(), queued_.end(), content.get<std::string>()); it != queued_.end())
                queued_.erase(it);
        }
        // Not yet: what follows says whether a turn starts (see take()).
        if (operation == "dequeue" && limited_.is_object())
            resume_ = json{{"kind", "resumed"}, {"id", str(line, "uuid")}, {"time", str(line, "timestamp")}};
        return;
    }
    if (type == "assistant" && !flag(line, "isSidechain")) {
        // The error text Claude Code writes when the API (or its login) ended
        // the turn; `error` alone (without the flag) is the same line.
        if (flag(line, "isApiErrorMessage") || str(line, "error") == "authentication_failed") {
            const json status = member(line, "apiErrorStatus");
            const std::string error = str(line, "error"), apiError = str(line, "apiError");
            if (apiError != "usage_limit_reached" && apiError != "model_requires_usage_credits") { // those wait for a reset
                ++apiErrors_;
                apiErrorAt_ = str(line, "timestamp");
            }
            // A numeric status other than 401 (a Cloudflare 403 page is written
            // with error "authentication_failed" too) is no login problem.
            const bool otherStatus = status.is_number() && status != 401;
            if (!otherStatus
                && (error == "authentication_failed" || apiError == "authentication_failed" || apiError == "authentication_error"
                    || (status.is_number() && status == 401))) {
                ++authFailures_;
                authFailedAt_ = str(line, "timestamp");
            }
        } else if (!flag(line, "isMeta")) {
            ++replies_;
        }
        // A model's own quota (Fable's): `model_requires_usage_credits`, or
        // `usage_limit_reached` with `limit_kind` "model". The first has no
        // quotaLimits: its reset is in apiErrorParams.rate_limit_info.
        const std::string apiError = str(line, "apiError");
        const json params = member(line, "apiErrorParams");
        const bool model = apiError == "model_requires_usage_credits"
            || (apiError == "usage_limit_reached" && params.is_object() && str(params, "limit_kind") == "model");
        if (flag(line, "isApiErrorMessage") && (apiError == "usage_limit_reached" || model)) {
            std::string text;
            const json content = line.contains("message") && line["message"].is_object() ? member(line["message"], "content") : json();
            if (content.is_array())
                for (const auto &block : content)
                    if (block.is_object() && str(block, "type") == "text") {
                        text = str(block, "text");
                        break;
                    }
            text = cut(text, kMaxText);
            std::replace(text.begin(), text.end(), '\n', ' ');
            json quota = member(line, "quotaLimits");
            if (model && !quota.is_object())
                quota = params.is_object() ? member(params, "rate_limit_info") : json();
            json at = nullptr, kind = nullptr;
            if (quota.is_object()) {
                if (quota.contains("resetsAt") && quota["resetsAt"].is_number())
                    at = quota["resetsAt"].get<long long>();
                if (quota.contains("rateLimitType") && quota["rateLimitType"].is_string())
                    kind = quota["rateLimitType"];
            }
            limited_ = {{"resetsAt", at}, {"type", kind}, {"text", text}, {"model", model}};
            limitedAt_ = str(line, "timestamp");
            ++limitHits_;
            json entry = {{"kind", "limited"}, {"text", text}, {"resetsAt", at}, {"type", kind}, {"model", model}};
            entry.update(json{{"id", str(line, "uuid")}, {"time", str(line, "timestamp")}});
            out.push_back(std::move(entry));
            return;
        }
        if (limited_.is_object())
            clearLimited();
    }
    // A compaction Claude Code started itself (the context ran full, or idle
    // before the prompt cache expired); /compact typed by the owner shows as
    // its command line already.
    if (type == "system" && str(line, "subtype") == "compact_boundary" && !flag(line, "isSidechain")) {
        ++compactions_;
        const json meta = member(line, "compactMetadata");
        if (!meta.is_object() || str(meta, "trigger") != "manual") {
            json entry = {{"kind", "command"}, {"text", "/compact"}};
            entry.update(json{{"id", str(line, "uuid")}, {"time", str(line, "timestamp")}});
            out.push_back(std::move(entry));
        }
        return;
    }
    // Local slash commands and their output: a system line of their own in
    // newer Claude Code versions, a user message in older ones. The summary
    // a compaction leaves is no prompt of the owner's.
    const bool localCommand = type == "system" && str(line, "subtype") == "local_command";
    // The summary itself follows the /compact command entry as its output,
    // cut at the text limit. It is no prompt and starts no turn.
    if (type == "user" && flag(line, "isCompactSummary") && !flag(line, "isSidechain")) {
        if (line.contains("message") && line["message"].is_object())
            if (const std::string summary = compactSummary(member(line["message"], "content")); !summary.empty()) {
                json entry = {{"kind", "output"}, {"text", cut(summary, kMaxText)}};
                entry.update(json{{"id", str(line, "uuid")}, {"time", str(line, "timestamp")}});
                out.push_back(std::move(entry));
            }
        return;
    }
    if (std::string queued; queuedPrompt(line, queued)) {
        json entry = {{"kind", "prompt"}, {"text", cut(queued, kMaxText)}};
        entry.update(json{{"id", str(line, "uuid")}, {"time", str(line, "timestamp")}});
        out.push_back(std::move(entry));
        return;
    }
    if ((type != "user" && type != "assistant" && !localCommand) || flag(line, "isSidechain") || isBookkeeping(line))
        return;
    if (!localCommand && (!line.contains("message") || !line["message"].is_object()))
        return;
    if (type == "assistant") {
        const json usage = member(line["message"], "usage");
        const json created = usage.is_object() ? member(usage, "cache_creation") : json();
        long long ttl = cache_.is_object() ? integer(cache_, "ttl") : 0;
        if (created.is_object() && integer(created, "ephemeral_1h_input_tokens") > 0)
            ttl = 3600;
        else if (created.is_object() && integer(created, "ephemeral_5m_input_tokens") > 0)
            ttl = 300;
        if (const long long at = unixTime(str(line, "timestamp")); usage.is_object() && ttl > 0 && at > 0)
            cache_ = {{"ttl", ttl}, {"at", at}};
    }
    const json &content = localCommand ? member(line, "content") : member(line["message"], "content");
    const json base = {{"id", str(line, "uuid")}, {"time", str(line, "timestamp")}};
    auto emit = [&](json entry) {
        entry.update(base);
        out.push_back(std::move(entry));
    };
    auto prompt = [&](const std::string &raw) {
        const std::string text = stripPasteFrame(raw);
        std::string inner, args;
        if (text.rfind("[Request interrupted by user", 0) == 0) {
            emit({{"kind", "interrupted"}});
        } else if (text.rfind("<command-name>", 0) == 0 && element(text, "command-name", inner)) {
            element(text, "command-args", args);
            emit({{"kind", "command"}, {"text", args.empty() ? inner : inner + " " + args}});
        } else if (element(text, "local-command-stdout", inner) || element(text, "local-command-stderr", inner)) {
            ++localOutputs_;
            inner = stripAnsi(inner);
            lastLocalOutput_.clear();
            if (const auto from = inner.find_first_not_of(" \n\r\t"); from != std::string::npos)
                lastLocalOutput_ = inner.substr(from, inner.find_last_not_of(" \n\r\t") - from + 1);
            if (inner.find_first_not_of(" \n") != std::string::npos)
                emit({{"kind", "output"}, {"text", cut(inner, kMaxResult)}});
        } else if (text.rfind("<bash-input>", 0) == 0 && element(text, "bash-input", inner)) {
            // A shell command the owner typed with ! in Claude Code (an
            // announced one is in the history already).
            // (Announced ones before it never got a line: they were interrupted.)
            const auto seen = std::find(announcedShell_.begin(), announcedShell_.end(), trim(inner, " \n\r\t"));
            if (seen != announcedShell_.end())
                announcedShell_.erase(announcedShell_.begin(), seen + 1);
            else
                emit({{"kind", "command"}, {"text", "! " + inner}});
        } else if (text.rfind("<bash-stdout>", 0) == 0 || text.rfind("<bash-stderr>", 0) == 0) {
            ++shellOutputs_; // a shell command's end, also without output
            std::string out, err;
            element(text, "bash-stdout", out);
            element(text, "bash-stderr", err);
            out = stripAnsi(out);
            err = stripAnsi(err);
            const bool hasOut = out.find_first_not_of(" \n") != std::string::npos;
            const bool hasErr = err.find_first_not_of(" \n") != std::string::npos;
            std::string both = hasOut ? out : "";
            if (hasErr)
                both += (hasOut && both.back() != '\n' ? "\n" : "") + err;
            if (hasOut || hasErr)
                emit({{"kind", "output"}, {"text", cut(both, kMaxResult)}});
        } else if (!isMachinePrompt(text) || isAgentMessage(text)) {
            emit({{"kind", "prompt"}, {"text", cut(text, kMaxText)}});
        }
    };

    if (content.is_string()) {
        if (type == "user" || localCommand)
            prompt(content.get<std::string>());
        return;
    }
    if (!content.is_array())
        return;
    for (const auto &block : content) {
        if (!block.is_object())
            continue;
        const std::string kind = str(block, "type");
        if (type == "user" && kind == "text") {
            prompt(str(block, "text"));
        } else if (type == "assistant" && kind == "text") {
            const std::string text = str(block, "text");
            if (!text.empty())
                emit({{"kind", "text"}, {"text", cut(text, kMaxText)}});
        } else if (type == "assistant" && kind == "tool_use") {
            const std::string name = str(block, "name");
            const std::string toolId = str(block, "id");
            if (toolNames_.insert_or_assign(toolId, name).second)
                toolOrder_.push_back(toolId);
            while (toolNames_.size() > 2000 && !toolOrder_.empty()) { // the oldest goes first
                toolNames_.erase(toolOrder_.front());
                toolOrder_.pop_front();
            }
            const json input = member(block, "input");
            json entry = {{"kind", "tool"}, {"tool", name}, {"text", toolSummary(input)}};
            // The file whose content the result shows.
            if (input.is_object() && name == "Read" && !str(input, "file_path").empty())
                entry["file"] = str(input, "file_path");
            else if (input.is_object() && name == "Bash")
                setCommandFiles(entry, str(input, "command"));
            setCall(entry, toolId);
            emit(std::move(entry));
        } else if (type == "user" && kind == "tool_result") {
            const std::string toolId = str(block, "tool_use_id");
            const auto it = toolNames_.find(toolId);
            const bool error = flag(block, "is_error");
            // An edit shows what it changed rather than "The file … has been updated".
            const std::string diff = error ? std::string() : editDiff(member(line, "toolUseResult"));
            const std::string tool = it == toolNames_.end() ? "" : it->second;
            const bool subagent = tool == "Agent" || tool == "Task";
            json entry = {{"kind", "result"}, {"tool", tool}, {"error", error},
                          {"text", cut(diff.empty() ? resultText(member(block, "content")) : diff,
                                       !diff.empty() || subagent ? kMaxLongResult : kMaxResult)}};
            setCall(entry, toolId);
            emit(std::move(entry));
        }
    }
}

} // namespace pvai
