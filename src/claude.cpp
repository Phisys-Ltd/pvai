#include "claude.h"
#include "inbox.h"
#include "inbox_trust.h"
#include "backend_util.h"
#include "screen.h"

#include "sys.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <iomanip>
#include <sstream>

namespace pvai {

static json screenInfo(const std::string &text);

namespace {

// How long the screen must show a free prompt and no work before a pending
// slash command, shell command or limit without a reset time is given up.
// PVAI_QUIET_DIV (a test knob) divides the times.
std::chrono::milliseconds screenQuiet(std::chrono::seconds base)
{
    static const long divisor = [] {
        const char *text = std::getenv("PVAI_QUIET_DIV");
        const long n = text ? std::atol(text) : 1;
        return n >= 1 ? n : 1L;
    }();
    return std::chrono::duration_cast<std::chrono::milliseconds>(base) / divisor;
}

// A typed check that failed only because Claude Code was busy right now: the
// wrapper refused for `drawing` (a synchronized update is open), `typing`
// (keys still going) or `held` (another prompt waits). These retry until the
// condition passes; only after this bound (PVAI_TYPED_BOUND_MS, a test knob)
// does the prompt give up as undelivered.
std::chrono::milliseconds typedTransientBound()
{
    static const long ms = [] {
        const char *text = std::getenv("PVAI_TYPED_BOUND_MS");
        const long n = text ? std::atol(text) : 0;
        return n >= 1 ? n : 120000L;
    }();
    return std::chrono::milliseconds(ms);
}

bool transientTypedReason(const std::string &reason)
{
    return reason == "drawing" || reason == "typing" || reason == "held";
}

// What Claude Code writes into the transcript when the owner interrupts a
// turn with Esc; no hook fires for that.
const char *kInterruptMark = "[Request interrupted by user";
// Past the wrapper's own Return check (it gives up 14 s after the Return).
constexpr auto kSubmitTimeout = std::chrono::seconds(25);
// The wrapper may hold a prompt for up to 3 s while Claude Code draws (kHoldMax in
// run.cpp), then pastes and waits up to 5 s for the box to show it: 8 s at the
// worst. Wait well past that (a late `typed` after the daemon gave up would type
// the prompt twice).
constexpr auto kTypedTimeout = std::chrono::seconds(12);
constexpr auto kQuietRetryGrace = std::chrono::seconds(5); // a retried failure stays hidden this long after its pause
constexpr int kTypedTries = 3; // typed checks that may fail before the prompt waits for the owner
constexpr auto kModelTimeout = std::chrono::seconds(30); // a /model with no output by then has failed
// A slash or shell command still pending is logged, so that a long silence can
// be told from a standstill (through screenQuiet(): shorter in tests).
constexpr auto kSlashLogAfter = std::chrono::seconds(120);
constexpr auto kSlashLogEvery = std::chrono::seconds(60);
constexpr auto kSlashLogWait = std::chrono::seconds(20); // for the wrapper's snapshot, else without the screen
constexpr auto kRetryAfter = std::chrono::milliseconds(600);
constexpr auto kTypedRetryBase = std::chrono::seconds(2); // after a failed typed check: 2 s, 4 s, ... while the screen stays the same
constexpr auto kTailEvery = std::chrono::milliseconds(300);
constexpr auto kSubagentsEvery = std::chrono::seconds(1);
// An idle session with nothing queued polls slower; a hook (a turn
// starting) brings the fast rhythm back at once.
constexpr auto kTailIdleEvery = std::chrono::milliseconds(1500);
constexpr auto kSubagentsIdleEvery = std::chrono::seconds(3);
// An unfinished subagent from before this session object (a daemon restart,
// an earlier run of a resumed conversation) counts only while its
// transcript still moves: one Claude Code killed never gets `finished`.
constexpr auto kSubagentQuiet = std::chrono::minutes(10);
// A meta file that does not parse yet was just created and is read again:
// writing its content leaves the folder's mtime as it was. Only this long,
// so a file broken for good is not read on every scan.
constexpr auto kSubagentUnwritten = std::chrono::minutes(1);
// A folder's time is taken as its state only once it is this old: a file
// created in the clock tick of a scan that did not see it yet leaves the
// time as that scan read it (the kernel's file clock is coarse, some file
// systems keep whole seconds).
constexpr auto kSubagentsSettled = std::chrono::seconds(3);
// Where a conversation's title is looked for.
constexpr std::size_t kTitleScan = 2 * 1024 * 1024;
// A transcript line longer than this is no prompt worth a title (a huge
// paste or tool result): skipped without being read whole.
constexpr std::size_t kTitleLine = 1024 * 1024;
// Transcripts whose title is read per `conversations` call at most; the
// rest follow on the next calls (titles are cached).
constexpr std::size_t kTitleScansPerCall = 40;

// What a tool call would do, for the owner deciding on it: the command,
// the file, the URL... else its whole input.
std::string toolText(const json &input)
{
    if (!input.is_object())
        return {};
    if (auto text = firstString(input, {"command", "file_path", "notebook_path", "url", "pattern", "path", "query", "skill", "prompt"}))
        return *text;
    return input.dump();
}

// Claude Code ends the dialog with a review ("Submit answers" / "Cancel")
// after several questions, and also after a single multi-select question
// (Tab leads there); a single single-select question is done with its digit.
bool hasReview(const json &questions)
{
    if (!questions.is_array() || questions.empty())
        return false;
    return questions.size() > 1 || flag(questions[0], "multiSelect");
}

// True when any choice of the question carries a preview: Claude Code then
// draws it side by side, where a digit only moves the highlight.
bool hasPreview(const json &question)
{
    if (!question.is_object() || !question.contains("options") || !question["options"].is_array())
        return false;
    for (const auto &option : question["options"])
        if (option.is_object() && option.contains("preview"))
            return true;
    return false;
}

// AskUserQuestion's questions with their choices, as dialogInfo.questions.
json questionsOf(const json &input)
{
    json out = json::array();
    if (!input.is_object() || !input.contains("questions") || !input["questions"].is_array())
        return out;
    for (const auto &question : input["questions"]) {
        json options = json::array();
        if (question.is_object() && question.contains("options") && question["options"].is_array())
            for (const auto &option : question["options"])
            {
                json entry = {{"label", str(option, "label")}, {"description", str(option, "description")}};
                // A question with previews is drawn side by side; the app shows them.
                if (option.is_object() && option.contains("preview") && option["preview"].is_string() && !option["preview"].get<std::string>().empty())
                    entry["preview"] = option["preview"];
                options.push_back(std::move(entry));
            }
        const bool multi = question.is_object() && flag(question, "multiSelect");
        json entry = {{"question", str(question, "question")}, {"header", str(question, "header")},
                      {"multiSelect", multi}, {"options", options}};
        if (multi)
            entry["selected"] = json::array();
        out.push_back(std::move(entry));
    }
    return out;
}

// A rule in the wrapper's screen snapshot: "───".
constexpr const char *kSnapshotRule = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";

off_t fileSize(const std::string &path)
{
    struct stat st;
    return ::stat(path.c_str(), &st) == 0 ? st.st_size : -1;
}

// Whether `needle` is in the file past `offset`. Reads in chunks; `offset`
// moves up to what was read (less the length of a needle that may be cut),
// so that the next ask only reads what came since.
bool appearsAfter(const std::string &path, off_t &offset, const char *needle)
{
    std::ifstream in(path, std::ios::binary);
    if (!in || !in.seekg(offset))
        return false;
    const std::size_t keep = std::strlen(needle) - 1;
    std::string window;
    std::string chunk(64 * 1024, '\0');
    off_t scanned = offset;
    while (in.read(chunk.data(), static_cast<std::streamsize>(chunk.size())) || in.gcount() > 0) {
        window.append(chunk.data(), static_cast<std::size_t>(in.gcount()));
        scanned += static_cast<off_t>(in.gcount());
        if (window.find(needle) != std::string::npos)
            return true;
        if (window.size() > keep) {
            offset = scanned - static_cast<off_t>(keep);
            window.erase(0, window.size() - keep);
        }
    }
    return false;
}

// The first prompt the owner wrote in a transcript: no meta lines, no
// command tags or outputs. Empty when there is none.
std::string firstPrompt(const std::string &path)
{
    std::string title;
    forEachLine(path, kTitleScan, kTitleLine, [&](const std::string &line) {
        if (line.find("\"type\":\"user\"") == std::string::npos)
            return true;
        const json entry = json::parse(line, nullptr, false);
        if (!entry.is_object() || isBookkeeping(entry) || flag(entry, "isSidechain"))
            return true;
        const json content = member(member(entry, "message"), "content");
        std::string text;
        if (content.is_string())
            text = content.get<std::string>();
        else if (content.is_array())
            for (const auto &part : content)
                if (str(part, "type") == "text")
                    text += str(part, "text");
        text = trim(text);
        if (text.empty() || isMachinePrompt(text))
            return true;
        title = conversationTitle(std::move(text));
        return false;
    });
    return title;
}

bool goodConversationId(const std::string &id)
{
    return !id.empty() && id.size() <= 64
        && std::all_of(id.begin(), id.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-'; });
}

// A slash command as Claude Code's hook reports it or as we typed it (past
// a paste frame and the mic mark).
bool isSlash(const std::string &raw)
{
    const std::string t = plainPrompt(raw);
    return !t.empty() && t[0] == '/';
}

} // namespace

ClaudeSession::ClaudeSession(Host &host, Conn &wrapper, const json &registration)
    : Session(host, str(registration, "id"), str(registration, "cwd"), str(registration, "label"))
    , wrapper_(wrapper)
    , canRestart_(flag(registration, "restart"))
    , verify_(flag(registration, "verify"))
    , screenModes_(flag(registration, "modes"))
{
    canClear_ = flag(registration, "clear");
    terminal_ = cut(oneLine(str(registration, "terminal"), 64), 64);
    if (const json a = member(registration, "args"); a.is_array())
        for (const auto &arg : a)
            if (arg.is_string() && args_.size() < 64)
                args_.push_back(arg.get<std::string>());
    if (const json v = member(registration, "version"); v.is_string())
        wrapperVersion_ = cut(oneLine(v.get<std::string>(), 64), 32);
    // The wrapper's pid, kept only when it is a pvai wrapper (a client's word
    // for a pid is never trusted): `stop` with `force` ends it by this record.
    if (const json p = member(registration, "pid"); p.is_number_integer()) {
        proc_ = proc::make(static_cast<pid_t>(p.get<long long>()), proc::Kind::Wrapper, claudeBinary());
        if (!proc_)
            host_.log(id_ + ": registered pid " + std::to_string(p.get<long long>()) + " is no pvai wrapper here: not killable");
    }
    // The Claude Code the wrapper started. An older wrapper does not say: it
    // is then its only child that runs Claude Code, as far as it can be told.
    if (const json c = member(registration, "claudePid"); c.is_number_integer()) {
        claudePid_ = c.get<long long>();
    } else if (proc_) {
        const auto kids = proc::agentChildren(*proc_);
        if (kids.size() == 1)
            claudePid_ = kids.front();
    }
    canPace_ = flag(registration, "paced");
    submitCheck_ = flag(registration, "submitCheck");
    typedUnchecked_ = flag(registration, "typedUnchecked");
    clearIf_ = flag(registration, "clearIf");
    // A wrapper that registers again after a daemon restart has a running
    // Claude Code: idle, unless its transcript shows a turn going on.
    if (flag(registration, "running")) {
        state_ = "idle";
        std::ifstream in(runtimeDir() + "/" + id_ + ".claude");
        const json known = json::parse(in, nullptr, false);
        if (known.is_object()) {
            claudeSession_ = str(known, "claudeSession");
            transcript_ = str(known, "transcript");
            if (!transcript_.empty()) {
                tail_.follow(transcript_);
                tail_.poll();
                wakeMark_ = tail_.wakeTurns();
                // A daemon restarted during a turn: the turn goes on.
                const auto seen = tail_.turnRunningSeen();
                // Whether the owner's last own prompt was spoken: for the turn
                // in progress, and for a later one no prompt starts (a hand-back).
                spokenLast_ = lastPromptSpoken(transcript_);
                if (seen ? *seen : turnRunning(transcript_)) {
                    state_ = "busy";
                    voiceTurn_ = spokenLast_;
                }
                // A limit end is a turn end in the file, yet Claude Code
                // goes on at the reset: waiting, while that is ahead.
                syncMarks();
                if (tail_.limited().is_object()) {
                    if (tail_.limited().value("model", false)) {
                        // A model's quota: idle at once, the owner switches model.
                        state_ = "idle";
                    } else if (limitAhead(tail_.limited())) {
                        setLimited(tail_.limited(), unixTime(tail_.limitedAt()));
                        state_ = "busy";
                    } else {
                        state_ = "idle";
                    }
                }
            }
        }
        claimKept();
        if (wrapperOlder())
            host_.log(id_ + ": taken on, its pvai run is " + (wrapperVersion_.empty() ? std::string("older than 0.5.52") : wrapperVersion_)
                      + ", the daemon " + kVersion);
        host_.log(id_ + ": taken on while running, " + (transcript_.empty() ? "no transcript known" : transcript_ + ": " + state_));
    }
}

json ClaudeSession::describe() const
{
    json entry = Session::describe();
    entry["claudeSession"] = claudeSession_.empty() ? json() : json(claudeSession_);
    entry["wrapperVersion"] = wrapperVersion_.empty() ? json() : json(wrapperVersion_);
    if (wrapperOlder())
        entry["stale"] = true;
    json running = json::array();
    for (const auto &[id, agent] : subagents_)
        if (!agent.entry.is_null())
            running.push_back(agent.entry);
    sortByStart(running);
    entry["subagents"] = std::move(running);
    entry["limited"] = limited_;
    // A failed typed check that is retried by itself on a free screen is no
    // dialog: the prompt is on its way (internally the session waits).
    if (quietRetry_ && blocked_ && state_ == "waiting" && dialog_ == "screen") {
        entry["state"] = "busy";
        entry["dialog"] = nullptr;
        entry["dialogInfo"] = nullptr;
    }
    if (inFlight_) // typed, not confirmed yet
        entry["queued"] = entry.value("queued", 0) + 1;
    return entry;
}

bool ClaudeSession::wrapperTooOld() const
{
    // A wrapper that reports no version (before 0.5.52) is stale but served.
    return !wrapperVersion_.empty() && compareVersions(wrapperVersion_, kMinWrapperVersion) < 0;
}

std::vector<Prompt> ClaudeSession::unsent() const
{
    std::vector<Prompt> out;
    if (inFlight_ && !inFlight_->modelSwitch)
        out.push_back(*inFlight_);
    for (const auto &p : Session::unsent())
        out.push_back(p);
    return out;
}

std::vector<Prompt> ClaudeSession::pending() const
{
    std::vector<Prompt> out = unsent();
    if (loginPrompt_) // offered again once a login went through
        out.push_back(*loginPrompt_);
    return out;
}

// Prompts kept from an ended session of this conversation go in front of
// the queue, in their order, and are delivered as usual.
void ClaudeSession::claimKept()
{
    if (claudeSession_.empty())
        return;
    const std::vector<Prompt> back = host_.takeKept(claudeSession_, cwd_);
    if (back.empty())
        return;
    for (auto it = back.rbegin(); it != back.rend(); ++it)
        queue_.push_front(*it);
    host_.log(id_ + ": " + std::to_string(back.size()) + " kept prompt(s) of conversation " + claudeSession_ + " queued again");
    changed();
}

// "/model <something>" typed as a prompt (a bare /model opens the picker).
static bool typedModel(const std::string &text)
{
    if (text.rfind("/model", 0) != 0 || text.size() < 8 || !std::isspace(static_cast<unsigned char>(text[6])))
        return false;
    return text.find_first_not_of(" \t\n", 6) != std::string::npos;
}

// A slash or shell command went in: it ends with its output.
void ClaudeSession::markSlash(const Prompt &prompt)
{
    drain();
    slashPending_ = true;
    // A typed "/model <name>" ends like the app's switch: on Claude Code's output.
    const bool effort = prompt.modelSwitch && prompt.text.rfind("/effort ", 0) == 0;
    const bool model = (prompt.modelSwitch && !effort) || typedModel(prompt.text);
    slashModel_ = model;
    slashEffort_ = effort;
    if (model && !prompt.modelSwitch)
        host_.log(id_ + ": typed /model recognised: " + prompt.text.substr(0, 60));
    slashShell_ = prompt.text[0] == '!';
    slashWorked_ = false;
    // Claude Code writes a shell command's `<bash-input>` only when the
    // command ends: the app sees it now (the later line is not repeated).
    if (slashShell_ && !prompt.modelSwitch)
        if (auto entry = tail_.announceShell(prompt.text); !entry.is_null())
            sendEntries({std::move(entry)});
    slashMark_ = localDone();
    slashSince_ = Clock::now();
    slashText_ = prompt.text;
    slashLogWait_.reset();
    slashPrompt_ = prompt;
    slashCompact_ = prompt.text == "/compact" || prompt.text.rfind("/compact ", 0) == 0;
    compactMark_ = tail_.compactions();
    // A /model or /effort that goes in has 30 s to show its output (see the tick).
    modelAt_.reset();
    if (model || effort)
        modelAt_ = Clock::now() + kModelTimeout;
}

void ClaudeSession::submit(const Prompt &original)
{
    // Uploaded files go in as paths after the text (not into a slash or shell
    // command); the typed prompt is the whole text, a retry types it as it is.
    Prompt prompt = original;
    if (!prompt.files.empty()) {
        const bool command = !prompt.text.empty() && (prompt.text[0] == '/' || prompt.text[0] == '!');
        if (!command)
            prompt.text = withFiles(prompt.text, prompt.files);
        prompt.files.clear();
    }
    // A slash command or a shell command (!): no UserPromptSubmit, it ends
    // with its output in the transcript.
    const bool slash = prompt.text[0] == '/' || prompt.text[0] == '!';
    if (testArmed_) {
        const TestUndelivered armed = *testArmed_;
        testArmed_.reset();
        host_.log(id_ + ": test: next prompt ends undelivered (" + armed.reason + (armed.inBox ? ", in box" : "") + ")");
        sendUnchecked_ = false;
        typedAt_ = static_cast<long long>(std::time(nullptr));
        inFlight_ = prompt;
        if (armed.inBox) {
            // Pasted without the Return; the wrapper's `typed` gives it up.
            testPaste_ = armed.reason;
            wrapper_.send({{"type", "type"}, {"text", (prompt.voice && !slash ? kMicMark : "") + prompt.text}, {"verify", true}, {"noReturn", true}});
            typedDeadline_ = Clock::now() + kTypedTimeout;
            state_ = "busy";
            return;
        }
        notDeliveredForTest("", armed.reason);
        return;
    }
    const bool verify = verify_ && !sendUnchecked_;
    // Sent anyway (answer `send`): a wrapper of 0.5.71 or later still waits
    // for the paste to show in the box before the Return, and says how it went.
    const bool pasteChecked = verify_ && !verify && typedUnchecked_;
    sendUnchecked_ = false;
    {
        std::string shown = cut(prompt.text, 40);
        std::replace(shown.begin(), shown.end(), '\n', ' ');
        host_.log(id_ + ": types " + shown + (verify ? " (verify)" : " (unchecked)"));
    }
    typedAt_ = static_cast<long long>(std::time(nullptr));
    returnWent_ = false;
    queuedInClaude_ = false;
    queuedUntil_.reset();
    // What the box holds if the app interrupts it: a slash command comes back
    // into the box like a prompt (a shell command never: the wrapper refuses
    // while shell mode shows).
    typedText_ = prompt.text[0] == '!' ? std::string() : (prompt.voice && !slash ? kMicMark : "") + prompt.text;
    wrapper_.send({{"type", "type"}, {"text", (prompt.voice && !slash ? kMicMark : "") + prompt.text}, {"verify", verify}});
    if (verify_)
        inFlight_ = prompt;
    if (verify || pasteChecked) {
        // The wrapper says whether it went in; until then nothing else may.
        uncheckedInFlight_ = pasteChecked;
        typedDeadline_ = Clock::now() + kTypedTimeout;
        state_ = "busy";
        return;
    }
    if (verify_ && slash) { // sent without the check: taken as delivered
        markSlash(prompt);
        state_ = "busy";
        delivered();
        return;
    }
    if (slash) {
        markSlash(prompt);
    } else {
        submitDeadline_ = Clock::now() + kSubmitTimeout;
    }
    // UserPromptSubmit confirms it; until then nothing else may go in.
    state_ = "busy";
}

// An option's label as the log shows it.
static std::string logLabel(const json &option)
{
    return "\"" + cut(oneLine(str(option, "label"), 200), 60) + "\"";
}

// What the log says about a screen dialog: its first line (only when options
// were recognised) and the option labels. Never the rest: a dialog may show a
// command, a file or an account.
void ClaudeSession::logDialog(const std::string &text)
{
    const json info = screenInfo(text);
    std::string line = "screen dialog";
    if (const json &options = member(info, "options"); options.is_array()) {
        line += " \"" + cut(oneLine(text.substr(0, text.find('\n')), 200), 80) + "\", options:";
        for (std::size_t i = 0; i < options.size() && i < 8; ++i)
            line += (i ? ", " : " ") + str(options[i], "id") + "=" + logLabel(options[i]);
    } else {
        line += ", no options recognised";
    }
    if (line == dialogLogged_) // the pointer moved, a countdown ticked
        return;
    dialogLogged_ = line;
    host_.log(id_ + ": " + line);
}

// The label of the option `key:N` picks in a screen dialog, for the log.
std::string ClaudeSession::chosenLabel(const std::string &choice) const
{
    if (dialog_ != "screen" || screenText_.empty() || choice.rfind("key:", 0) != 0)
        return {};
    const json info = screenInfo(screenText_);
    if (const json &options = member(info, "options"); options.is_array())
        for (const auto &option : options)
            if (str(option, "id") == choice.substr(4))
                return " (" + logLabel(option) + ")";
    return {};
}

// The app answers the dialog the session waits on: allow is the first,
// highlighted choice of a permission or question (Return), or "Yes, I
// trust this folder" (the second, below "No, exit"); deny is Esc.
std::string ClaudeSession::answer(const std::string &choice)
{
    if (state_ != "waiting" || dialog_.empty())
        return "no-dialog";
    host_.log(id_ + ": answer " + cut(choice, 40) + chosenLabel(choice));
    if (dialog_ == "question" && dialogInfo_.is_object() && dialogInfo_.contains("questions")
        && (choice.rfind("option:", 0) == 0 || choice.rfind("text:", 0) == 0 || choice == "next"))
        return answerQuestion(choice);
    // Single keys move through a dialog; it stays open until the screen
    // or a hook says otherwise.
    if (choice.rfind("key:", 0) == 0 && dialog_ != "trust") {
        static const std::map<std::string, std::string> keys = {
            {"up", "\x1b[A"}, {"down", "\x1b[B"}, {"right", "\x1b[C"}, {"left", "\x1b[D"}, {"enter", "\r"},
            {"esc", "\x1b"},  {"tab", "\t"},      {"space", " "},
        };
        const std::string key = choice.substr(4);
        const auto it = keys.find(key);
        const bool number = key.size() == 2 && std::isdigit(static_cast<unsigned char>(key[0])) && std::isdigit(static_cast<unsigned char>(key[1]));
        if (it == keys.end() && !number && !(key.size() == 1 && ((key[0] >= '0' && key[0] <= '9') || (key[0] >= 'a' && key[0] <= 'z'))))
            return "bad-choice";
        // Unnumbered options (Claude Code 2.1.333+): digits do nothing there, the
        // cursor is moved to the position and Return pressed.
        const bool unnumbered = !number && key.size() == 1 && std::isdigit(static_cast<unsigned char>(key[0])) && dialog_ == "screen"
                                && canPace_ && screenUnnumbered(str(dialogInfo_, "text"));
        if (number || unnumbered) {
            // An option 10 and up: a digit would select option 1 at once, so
            // the cursor is moved there with the arrow keys and Return pressed.
            const auto moves = dialog_ == "screen" && canPace_ ? screenMoveTo(str(dialogInfo_, "text"), key) : std::nullopt;
            if (!moves)
                return "bad-choice";
            json sequence = json::array();
            for (const auto &move : *moves)
                sequence.push_back(move == "down" ? "\x1b[B" : move == "up" ? "\x1b[A" : "\r");
            wrapper_.send({{"type", "paced"}, {"gapMs", 60}, {"keys", sequence}});
            retryIfBlocked();
            return {};
        }
        wrapper_.send({{"type", "keys"}, {"data", it != keys.end() ? it->second : key}});
        retryIfBlocked();
        return {};
    }
    // The owner sees the screen and says the prompt is free: the next
    // prompt goes in without the check.
    if (choice == "send" && blocked_) {
        if (queue_.empty())
            return "no-dialog";
        if (dialog_ == "undelivered" && dialogInfo_.value("inBox", false))
            return "bad-choice"; // the prompt already stands in the box: a second paste would double it
        sendUnchecked_ = true;
        unblock();
        return {};
    }
    if (choice != "allow" && choice != "deny")
        return "bad-choice";
    // A question dialog stays open (and ours) until its last answer: allow
    // is Return on the highlighted choice, on the review "1" (Submit).
    if (choice == "allow" && dialog_ == "question" && dialogInfo_.is_object() && dialogInfo_.contains("questions")
        && dialogInfo_["questions"].is_array() && !dialogInfo_["questions"].empty()) {
        const int count = static_cast<int>(dialogInfo_["questions"].size());
        const bool review = hasReview(dialogInfo_["questions"]) && dialogInfo_.value("current", 0) >= count;
        if (review) {
            wrapper_.send({{"type", "keys"}, {"data", "1"}});
            dialog_.clear();
            state_ = "busy";
            changed();
        } else {
            wrapper_.send({{"type", "keys"}, {"data", "\r"}});
            questionAnswered(true);
        }
        return {};
    }
    // The prompt that did not go in: `allow` looks again with the check,
    // `deny` gives it up. No key goes to Claude Code, the screen has no
    // question of its own.
    if (dialog_ == "undelivered") {
        // Its own prompt stands in the box: the box is emptied first, else the
        // retry sees a draft (allow) or the text stays behind (deny).
        if (dialogInfo_.value("inBox", false)) {
            if (!canClear_)
                return "not-supported";
            if (choice == "allow")
                return clear(); // clearable() holds here: waiting and blocked
            wrapper_.send({{"type", "clear"}});
        }
        if (choice == "deny")
            dropUndelivered();
        else
            retryIfBlocked();
        return {};
    }
    if (dialog_ == "screen") {
        wrapper_.send({{"type", "keys"}, {"data", choice == "deny" ? "\x1b" : "\r"}});
        if (choice == "deny" && blockedByReturn_) { // the owner gives the stuck prompt up
            dropStuck("denied");
            return {};
        }
        retryIfBlocked();
        return {};
    }
    const bool trustDialog = dialog_ == "trust";
    wrapper_.send({{"type", "keys"}, {"data", choice == "deny" ? "\x1b" : trustDialog ? "\x1b[B\r" : "\r"}});
    dialog_.clear();
    if (trustDialog) {
        state_ = "starting";
    } else {
        state_ = "busy";
        if (choice == "deny")
            armEscapeCheck();
    }
    changed();
    return {};
}

// Claude Code's question dialog: a digit picks a choice (single select:
// on to the next question; multi select: toggles it), Tab goes on from a
// multi-select question, the choice after the last opens a field for
// typed words. With previews (single select) a digit only moves the
// highlight: the digit and Return go paced, and there is no typed answer.
// A review comes last after more than one question and also after a single
// multi-select question (Tab shows "Review your answers"; the dialog stays
// open until `allow` types 1 there); `allow` submits it and `deny` cancels.
// A single single-select question has no review: its answer ends the dialog.
std::string ClaudeSession::answerQuestion(const std::string &choice)
{
    json &questions = dialogInfo_["questions"];
    const int count = static_cast<int>(questions.size());
    const int current = dialogInfo_.value("current", 0);
    if (current < 0 || current >= count)
        return "bad-choice"; // the review: allow or deny
    json &question = questions[static_cast<std::size_t>(current)];
    const int options = static_cast<int>(question["options"].size());
    const bool multi = flag(question, "multiSelect");
    if (choice == "next") {
        if (!multi)
            return "bad-choice";
        wrapper_.send({{"type", "keys"}, {"data", "\t"}});
        questionAnswered(true);
        return {};
    }
    if (choice.rfind("option:", 0) == 0) {
        const std::string number = choice.substr(7);
        if (number.empty() || number.size() > 1 || number[0] < '1' || number[0] - '0' > options)
            return "bad-choice";
        if (!multi && hasPreview(question)) {
            // Side by side: the digit only moves the highlight, Return
            // picks it. Paced, so Claude Code sees two keys, not one chunk.
            if (!canPace_)
                return "not-supported";
            wrapper_.send({{"type", "paced"}, {"gapMs", 150}, {"keys", {number, "\r"}}});
            questionAnswered(true);
            return {};
        }
        wrapper_.send({{"type", "keys"}, {"data", number}});
        if (multi) {
            json &selected = question["selected"];
            const int n = number[0] - '0';
            auto it = std::find(selected.begin(), selected.end(), json(n));
            if (it != selected.end())
                selected.erase(it);
            else
                selected.push_back(n);
            changed();
            return {};
        }
        questionAnswered(true);
        return {};
    }
    // text:<words>: the field after the choices, the words, Return.
    const std::string words = choice.substr(5);
    if (multi || hasPreview(question) || words.empty() || words.size() > 2000 || words.find_first_of("\r\n\x1b") != std::string::npos)
        return "bad-choice";
    if (!canPace_)
        return "not-supported";
    wrapper_.send({{"type", "paced"}, {"gapMs", 300},
                   {"keys", {std::to_string(options + 1), "\x1b[200~" + words + "\x1b[201~", "\r"}}});
    questionAnswered(true);
    return {};
}

// One question done: the next one, the review after the last of several or
// after a single multi-select question; a single single-select question is
// done with its answer and the turn goes on.
void ClaudeSession::questionAnswered(bool advance)
{
    const int count = static_cast<int>(dialogInfo_["questions"].size());
    const int next = dialogInfo_.value("current", 0) + (advance ? 1 : 0);
    if (next >= count && !hasReview(dialogInfo_["questions"])) {
        dialog_.clear();
        state_ = "busy";
    } else {
        dialogInfo_["current"] = std::min(next, count);
    }
    changed();
}

// The app's stop button: Esc, as the owner would press it in the terminal.
// Into a dialog it is a deny. An idle prompt has no turn to stop; an Esc
// there would only touch the owner's draft.
void ClaudeSession::interrupt()
{
    testArmed_.reset();
    if (state_ != "busy" && !(state_ == "waiting" && dialog_ != "trust"))
        return;
    host_.log(id_ + ": interrupt from the app (state " + state_ + (inFlight_ ? ", a prompt in flight" : "") + ")");
    wrapper_.send({{"type", "keys"}, {"data", "\x1b"}});
    if (dialog_ == "screen" || dialog_ == "undelivered") { // Esc closes it; the screen says when
        if (blockedByReturn_) { // the stuck prompt is given up, not typed again
            dropStuck("interrupted");
            return;
        }
        retryIfBlocked();
        return;
    }
    if (state_ == "waiting") {
        state_ = "busy";
        dialog_.clear();
    }
    armEscapeCheck(true);
    changed();
}

// Only at a free prompt: a running turn or an open dialog would be cut
// off, a draft lost. The one dialog that may go is the screen of a Return
// Claude Code ignored because it installed an update and waits for a restart. The wrapper ends Claude Code and starts it again with
// `--resume`; SessionStart (source resume) makes the session idle again,
// and what was queued goes in then.
// The conversation a restart resumes: none when Claude Code has not written
// its transcript yet (no prompt went in), as `--resume` of it would fail.
std::string ClaudeSession::resumable() const
{
    if (claudeSession_.empty())
        return {};
    std::error_code ec;
    return std::filesystem::is_regular_file(ClaudeBackend::projectDir(cwd()) + "/" + claudeSession_ + ".jsonl", ec) ? claudeSession_ : std::string();
}

std::string ClaudeSession::restart()
{
    testArmed_.reset();
    testPaste_.reset();
    if (!restartable())
        return "not-restartable";
    if (!restartNow())
        return "busy";
    // The stuck prompt waits for the new process, with its tries counted anew.
    blocked_ = false;
    blockedByReturn_ = false;
    blockReason_.clear();
    quietRetry_ = false;
    retryAt_.reset();
    retryOnPrompt_ = false;
    dialog_.clear();
    dialogInfo_ = nullptr;
    held_ = false;
    for (auto &queued : queue_)
        queued.returnFailures = 0;
    wrapper_.send({{"type", "restart"}, {"resume", resumable()}});
    began_ = Clock::now();
    state_ = "starting";
    // The old process takes its subagents with it.
    created_ = std::filesystem::file_time_type::clock::now();
    for (auto &[id, agent] : subagents_)
        agent.entry = nullptr;
    slashPending_ = false;
    limited_ = nullptr;
    stopCheck_.reset();
    modelDone("failed", "ended");
    effortDone("failed", "ended");
    escapeChecks_.clear();
    submitDeadline_.reset();
    changed();
    return {};
}

// Claude Code's own /model, queued like a prompt: it goes in when the
// prompt is free. The answer waits for the command's output in the
// transcript ("Set model to" or "Kept model as"); a dialog Claude Code
// shows first (usage credits) is the app's to answer as a screen dialog.
std::string ClaudeSession::setModel(const std::string &model, const json &ref)
{
    if (!modelTarget_.empty())
        return "busy";
    modelTarget_ = model;
    modelRef_ = ref;
    host_.log(id_ + ": model switch requested: " + model.substr(0, 60));
    Prompt command;
    command.text = "/model " + model;
    command.modelSwitch = true;
    prompt(command);
    return {};
}

void ClaudeSession::modelDone(const std::string &state, const std::string &error)
{
    if (modelTarget_.empty())
        return;
    const std::string model = modelTarget_;
    const json ref = modelRef_;
    modelAt_.reset();
    modelTarget_.clear();
    modelRef_ = nullptr;
    slashModel_ = false;
    modelEvent(ref, model, state, error);
}

// Claude Code's own /effort, queued the same way; the answer waits for its
// output in the transcript ("Set effort level to ...").
std::string ClaudeSession::setEffort(const std::string &effort, const json &ref)
{
    if (!effortTarget_.empty())
        return "busy";
    effortTarget_ = effort;
    effortRef_ = ref;
    host_.log(id_ + ": effort switch requested: " + effort.substr(0, 60));
    Prompt command;
    command.text = "/effort " + effort;
    command.modelSwitch = true;
    prompt(command);
    return {};
}

void ClaudeSession::effortDone(const std::string &state, const std::string &error)
{
    if (effortTarget_.empty())
        return;
    const std::string effort = effortTarget_;
    const json ref = effortRef_;
    effortTarget_.clear();
    effortRef_ = nullptr;
    slashEffort_ = false;
    if (!slashModel_)
        modelAt_.reset();
    if (state == "done")
        noteEffort(effort);
    effortEvent(ref, effort, state, error);
}

bool ClaudeSession::restartNow() const
{
    if (state_ == "idle" && !draft_)
        return true;
    return state_ == "waiting" && (dialog_ == "screen" || dialog_ == "undelivered") && blocked_ && blockedByReturn_ && blockReason_ == "update-installed";
}

// The wrapper empties the box; its `draft` and `screen` say when it is
// free, and the queue goes on from there.
std::string ClaudeSession::clear()
{
    if (!canClear_)
        return "not-supported";
    if (!clearable())
        return "busy";
    held_ = false; // the owner acts: the queue may be typed again
    wrapper_.send({{"type", "clear"}});
    retryIfBlocked();
    return {};
}

// The test hook of `pvai test-undelivered`: one shot, in memory only.
std::string ClaudeSession::armUndelivered(const std::string &reason, bool inBox)
{
    static const std::set<std::string> known = {"drawing", "no-box", "draft", "typing", "held", "paste-not-shown", "return-ignored", "update-installed"};
    if (!known.count(reason))
        return "bad-reason";
    if (!verify_ || (inBox && !canClear_))
        return "not-supported";
    // An older wrapper ignores `noReturn` and would press Return: the prompt would go in.
    if (inBox && wrapperOlder())
        return "not-supported";
    testArmed_ = TestUndelivered{reason, inBox};
    host_.log(id_ + ": test: next prompt ends undelivered (" + reason + (inBox ? ", in box" : "") + ")");
    return {};
}

void ClaudeSession::terminate()
{
    modelDone("failed", "ended");
    effortDone("failed", "ended");
    wrapper_.send({{"type", "terminate"}});
}

bool ClaudeSession::terminateGracefully()
{
    stopping_ = true;
    terminate();
    return true;
}

// A wrapper of an older pvai only starts Claude Code again inside itself,
// and stays what it is: it ends instead, and the daemon starts a wrapper of
// the installed pvai with the same session id and conversation.
std::string DetachedClaudeSession::restart()
{
    // A newer one stays: it is not replaced by the older program.
    if (!wrapperOlder())
        return ClaudeSession::restart();
    if (!restartable())
        return "not-restartable";
    if (!restartNow())
        return "busy";
    replacement_ = StartRequest{cwd(), label(), {}, resumable(), id()};
    host_.log(id() + ": restart replaces its pvai run " + (wrapperVersion().empty() ? std::string("(unversioned)") : wrapperVersion()));
    stopping_ = true;
    terminate();
    state_ = "starting";
    changed();
    return {};
}

std::string DetachedClaudeSession::stop()
{
    stopping_ = true;
    terminate();
    return {};
}

json ClaudeSession::history(int limit)
{
    drain();
    const auto &recent = tail_.recent();
    const std::size_t n = std::min<std::size_t>(recent.size(), static_cast<std::size_t>(std::max(0, limit)));
    json entries = json::array();
    for (auto it = recent.end() - static_cast<long>(n); it != recent.end(); ++it)
        entries.push_back(*it);
    return entries;
}

void ClaudeSession::onClaudePid(long long pid)
{
    claudePid_ = pid;
    droppedPid_ = 0;
}

// Hooks and status lines count only when the Claude Code that ran them is
// the one this wrapper started: a second Claude Code started inside the
// session (by an agent, a script, a shell command) inherits PVAI_ID and
// would otherwise speak for it. The log line is rate-limited per pid.
bool ClaudeSession::ownProcess(long long claudePid, const std::string &what)
{
    if (claudePid > 0 && claudePid == claudePid_)
        return true;
    const auto now = Clock::now();
    if (claudePid != droppedPid_ || now - droppedAt_ > std::chrono::minutes(1)) {
        droppedPid_ = claudePid;
        droppedAt_ = now;
        host_.log(id_ + ": " + what + " from another Claude Code (pid " + std::to_string(claudePid) + "), dropped");
    }
    return false;
}

void ClaudeSession::onHook(const json &event, long long claudePid)
{
    const std::string name = str(event, "hook_event_name");
    if (!ownProcess(claudePid, name))
        return;
    // The same hook installed twice (user and project settings) reports
    // every event twice, a moment apart; an exact repeat later is a new one.
    const auto field = [&](const char *key) {
        const json value = event.contains(key) ? event[key] : json();
        return value.is_string() ? value.get<std::string>().substr(0, 200) : std::string();
    };
    const std::string fingerprint = name + '\n' + field("session_id") + '\n' + field("tool_use_id") + '\n' + field("tool_name")
                                  + '\n' + field("message") + '\n' + field("timestamp") + '\n' + field("source");
    const auto now = Clock::now();
    nextTail_ = std::min(nextTail_, now + kTailEvery);
    nextSubagents_ = std::min(nextSubagents_, now + kSubagentsEvery);
    const bool twice = fingerprint == lastEvent_ && now - lastEventAt_ < std::chrono::milliseconds(500);
    lastEvent_ = fingerprint;
    lastEventAt_ = now;
    if (twice)
        return;
    if (!ours(str(event, "session_id"), name == "SessionStart" ? str(event, "source") : "")) {
        host_.log(id_ + ": " + name + " of another Claude Code (" + str(event, "session_id") + "), dropped");
        return;
    }
    if (const std::string mode = str(event, "permission_mode"); !mode.empty())
        noteMode(mode);
    bool known = false;
    if (const std::string id = str(event, "session_id"); !id.empty() && id != claudeSession_) {
        claudeSession_ = id;
        known = true;
        claimKept();
    }
    if (const std::string path = str(event, "transcript_path"); !path.empty() && path != transcript_) {
        known = true;
        transcript_ = path;
        tail_.follow(path);
        tail_.poll();
        wakeMark_ = tail_.wakeTurns();
        syncMarks();
        limited_ = nullptr;
        subagents_.clear();
        subagentsDirTime_.reset();
        nextSubagents_ = Clock::now();
        historyReset();
    }
    if (known)
        remember();

    const bool trust = dialog_ == "trust"; // answered in the terminal: the next hook says so
    const bool screenDialog = dialog_ == "screen"; // a dialog before the start (add-dir) read off the screen
    if (name == "SessionStart" && screenDialog)
        host_.log(id_ + ": SessionStart hook arrived while in a screen dialog");
    const bool stopLike = name == "Stop" || name == "StopFailure"; // StopFailure: an API error ended the turn, instead of a Stop
    if (name == "UserPromptSubmit" || stopLike || name == "SessionStart") // only these end a dialog
        dialog_.clear();
    // A hook speaks for the turn now. Not SessionStart after a compaction: no
    // Stop follows it, so a busy taken from the screen ends with the screen.
    if (!(name == "SessionStart" && str(event, "source") == "compact"))
        screenBusy_ = false;
    restoredBusy_.reset();
    if (workingSince_)
        workingSince_ = Clock::now(); // the status line may outlive the hook by a moment
    if (name == "UserPromptSubmit" || stopLike || name == "SessionStart")
        held_ = false; // Claude Code works again: a queue held back after refused Returns may go on
    bool typingNow = false; // a Stop or SessionStart while our prompt is still being typed by the wrapper
    std::optional<Prompt> confirmed; // the prompt this hook confirms, when the daemon typed it
    const bool refused = blocked_; // a check said no to a typed prompt, and the retry is pending
    if (name == "UserPromptSubmit" || stopLike || name == "SessionStart") {
        blocked_ = false; // the prompt is Claude's again
        blockedByReturn_ = false;
        blockReason_.clear();
        quietRetry_ = false;
        retryAt_.reset();
        // A Stop of an earlier turn, or a SessionStart (a compaction, /clear),
        // while the wrapper is still typing our prompt says nothing about it:
        // the wrapper's answer decides.
        if (name == "StopFailure" && str(event, "error") == "authentication_failed")
            keepForLogin(); // the login ran out: the prompt of this turn is kept for after the login
        typingNow = (stopLike || name == "SessionStart") && inFlight_ && typedDeadline_;
        // A compaction Claude Code starts on the Return, before it takes the
        // prompt: it holds the prompt, as after a Stop of an earlier turn.
        const bool compacting = name == "SessionStart" && str(event, "source") == "compact";
        if (!typingNow)
            typedDeadline_.reset();
        if (name == "UserPromptSubmit") {
            // Claude Code took a slash command where our text was typed (an
            // offer in its prompt took the Return): ours is not delivered.
            if (inFlight_ && !isSlash(inFlight_->text) && isSlash(str(event, "prompt"))) {
                lost(*inFlight_, "Claude Code ran a command instead");
                inFlight_.reset();
            }
            if (!inFlight_ && refused) // else a prompt typed in the terminal is not ours
                dropQueued(str(event, "prompt"));
            confirmed = inFlight_;
            if (!confirmed)
                typedText_.clear(); // a prompt the owner typed started this turn
            loginPrompt_.reset(); // a new turn: what an earlier login failure kept is stale
            turnPrompt_ = confirmed ? confirmed : [&] { Prompt p; p.text = str(event, "prompt"); return std::optional<Prompt>(p); }();
            delivered();
        } else if (typingNow) {
            // kept in flight: pushed back and typed again it would run twice
        } else if (inFlight_ && (queuedInClaude_ || returnWent_) && (stopLike || compacting)) {
            // The wrapper pressed Return (`submitted`) while a turn was still
            // running: this Stop is that turn's, not proof that ours failed.
            // Claude Code holds it in its own queue even when the transcript
            // has not shown the enqueue yet.
            queuedInClaude_ = true;
            // Typed during the turn's last moments: Claude Code holds it in
            // its own queue and takes it up by itself. Typed again it would
            // arrive twice.
            queuedUntil_ = Clock::now() + kQueuedWait;
        } else if (inFlight_) { // a turn ended or started over without it
            queue_.push_front(*inFlight_);
            inFlight_.reset();
        }
        submitDeadline_.reset();
        stopCheck_.reset();
        catchUp();
    }
    if (name == "SessionStart") {
        limited_ = nullptr;
        const std::string source = str(event, "source");
        if (state_ == "starting" || (state_ == "waiting" && (trust || screenDialog)) || source == "clear" || source == "resume")
            state_ = "idle";
        if (typingNow)
            state_ = "busy"; // the wrapper still holds our prompt: nothing else may go in
        if (source == "clear") { // a new transcript: its output count starts at 0
            endSlash();
        } else if (source == "compact" && slashPending_ && slashCompact_) {
            // The compaction is over (no turn, so no Stop follows).
            host_.log(id_ + ": SessionStart (compact): " + cut(slashText_, 40) + " is done");
            endSlash();
            if (state_ == "busy") {
                state_ = "idle";
                turnOver();
                deliver();
            }
        }
    } else if (name == "UserPromptSubmit") {
        limited_ = nullptr;
        state_ = "busy";
        promptVoice(str(event, "prompt"), confirmed ? &*confirmed : nullptr);
    } else if (name == "Stop" && limited_.is_object() && limitAhead(limited_)) {
        // The limit ended the turn in the file, but Claude Code goes on by
        // itself at the reset: stay busy until it does.
    } else if (name == "StopFailure") {
        // An API error ended the turn (rate limit, overload, a login that
        // ran out): there is no Stop after it. The turn is over, nothing is said.
        const std::string error = str(event, "error");
        host_.log(id_ + ": StopFailure (" + (error.empty() ? "unknown" : error) + ")");
        if (error == "authentication_failed")
            loginAttention("Claude Code is not logged in, or its login has expired.");
        if (typingNow || (limited_.is_object() && limitAhead(limited_))) {
            // the wrapper still holds our prompt (this is an earlier turn's), or
            // the usage limit holds the turn until its reset: busy stays
        } else {
            apiErrorEnded(error);
        }
    } else if (name == "Stop") {
        // A Stop while idle ends a turn no prompt started (a background task
        // or agent came back) that the transcript read had not shown yet:
        // catchUp() above took its wake along, so it is spoken here.
        if (state_ == "idle")
            wakeVoice();
        limited_ = nullptr;
        state_ = "idle";
        forceIdle_ = false;
        turnPrompt_.reset();
        endSlash();
        say(str(event, "last_assistant_message"));
        if (typingNow)
            state_ = "busy"; // the wrapper still holds our prompt: nothing else may go in
    } else if (name == "PermissionRequest") {
        // Claude Code shows a permission dialog for this tool call; its
        // Notification may come before or after.
        const std::string tool = str(event, "tool_name");
        const json input = member(event, "tool_input");
        const bool asks = tool == "AskUserQuestion";
        std::string text = asks ? questionOf(input) : toolText(input);
        const std::string description = tool == "Bash" && input.is_object() ? str(input, "description") : "";
        const json message = dialogInfo_.is_object() && !dialog_.empty() ? member(dialogInfo_, "message") : json();
        dialogInfo_ = dialogInfo(asks ? "" : tool, text, message.is_string() ? message.get<std::string>() : "", description);
        if (asks) {
            dialogInfo_["questions"] = questionsOf(input);
            dialogInfo_["current"] = 0;
        }
        if (state_ == "waiting" && !dialog_.empty() && dialog_ != "screen" && dialog_ != "undelivered") {
            changed();
            return;
        }
        state_ = "waiting";
        dialog_ = asks ? "question" : "permission";
        attention(dialog_, asks ? text : tool + ": " + text);
    } else if (name == "Notification") {
        const std::string kind = str(event, "notification_type");
        const std::string text = str(event, "message");
        const bool idleNudge = kind == "idle_prompt" || (kind.empty() && text.find("waiting for your input") != std::string::npos);
        if (idleNudge || state_ == "idle")
            return;
        // A screen dialog that opened at a free prompt (the limit dialog) has
        // no turn under it: as a "question" its answer would leave the
        // session busy for good.
        if (state_ == "waiting" && dialog_ == "screen" && screenFrom_ == "idle" && !blocked_)
            return;
        // PermissionRequest came first: only its words are new.
        if (state_ == "waiting" && !dialog_.empty() && dialog_ != "screen" && dialog_ != "undelivered" && dialogInfo_.is_object()) {
            dialogInfo_["message"] = text.empty() ? json() : json(cut(text, kDialogTextMax));
            changed();
            return;
        }
        state_ = "waiting";
        dialog_ = kind == "permission_prompt" || text.find("permission") != std::string::npos ? "permission" : "question";
        // Without PermissionRequest (an older Claude Code): the last tool
        // call in the transcript is the one that waits.
        dialogInfo_ = dialogInfo("", "", text);
        if (dialog_ == "permission") {
            drain();
            const auto &recent = tail_.recent();
            for (auto it = recent.rbegin(); it != recent.rend(); ++it)
                if (str(*it, "kind") == "tool") {
                    dialogInfo_ = dialogInfo(str(*it, "tool"), str(*it, "text"), text);
                    break;
                }
        }
        attention(dialog_, text);
    } else {
        return;
    }
    deliver();
    changed();
}

// Another session id (of this Claude Code process, which ownProcess has
// checked) is ours only before the first one is known, while starting (a
// restart), or when SessionStart says that this Claude Code moved to another
// conversation (/clear, /resume, a compaction).
bool ClaudeSession::ours(const std::string &claudeSession, const std::string &source) const
{
    if (claudeSession.empty() || claudeSession_.empty() || claudeSession == claudeSession_ || state_ == "starting")
        return true;
    return source == "clear" || source == "resume" || source == "compact";
}

// Claude Code's status line input: what /context and /usage would show, in
// short. Passed on when it changes.
void ClaudeSession::onStatus(const json &status, long long claudePid)
{
    if (!ownProcess(claudePid, "status line"))
        return;
    if (status.is_object() && !ours(str(status, "session_id"), ""))
        return;
    auto pick = [](const json &object, const char *key) {
        return object.is_object() && object.contains(key) ? object[key] : json();
    };
    const json context = pick(status, "context_window");
    const json current = pick(context, "current_usage");
    long long tokens = 0;
    for (const char *key : {"input_tokens", "cache_creation_input_tokens", "cache_read_input_tokens"})
        if (pick(current, key).is_number())
            tokens += pick(current, key).get<long long>();
    auto limit = [&](const char *key) -> json {
        const json window = pick(pick(status, "rate_limits"), key);
        if (!window.is_object())
            return nullptr;
        return {{"percent", pick(window, "used_percentage")}, {"resetsAt", pick(window, "resets_at")}};
    };
    const json usage = {
        {"model", pick(pick(status, "model"), "display_name")},
        {"context", {{"percent", pick(context, "used_percentage")}, {"tokens", tokens}, {"size", pick(context, "context_window_size")}}},
        {"fiveHour", limit("five_hour")},
        {"sevenDay", limit("seven_day")},
        {"costUsd", pick(pick(status, "cost"), "total_cost_usd")},
        {"version", pick(status, "version")},
        {"cache", tail_.cache()},
    };
    // Cost moves with every turn; a change of it alone is not news.
    json withoutCost = usage, oldWithoutCost = usage_;
    withoutCost.erase("costUsd");
    if (oldWithoutCost.is_object())
        oldWithoutCost.erase("costUsd");
    const bool news = withoutCost != oldWithoutCost;
    usage_ = usage;
    // The status line carries the level in force: also the owner's own /effort.
    if (const json level = pick(pick(status, "effort"), "level"); level.is_string())
        noteEffort(level);
    if (news)
        usageChanged();
}

// The owner typed into the session. Into a dialog Claude waited on: they
// answer it, the turn goes on. An Esc may end the turn without a hook; the
// transcript tells, a moment later.
// `key` is what the wrapper saw: return, escape, digit or other (arrow keys,
// terminal replies); an older wrapper says nothing and every key counts.
void ClaudeSession::onInput(bool escape, const std::string &key)
{
    if (escape && state_ != "idle")
        armEscapeCheck();
    if (key == "other")
        return;
    if (state_ == "waiting" && dialog_ != "trust" && dialog_ != "screen" && dialog_ != "undelivered") {
        state_ = "busy";
        dialog_.clear();
        changed();
    }
}

void ClaudeSession::onDraft(bool dirty)
{
    if (draft_ == dirty)
        return;
    draft_ = dirty;
    deliver();
    changed();
}

// Claude Code asks whether to trust the folder before anything else; the
// wrapper saw it on the screen.
void ClaudeSession::onDialog(const std::string &kind)
{
    if (kind != "trust" || state_ != "starting")
        return;
    state_ = "waiting";
    dialog_ = "trust";
    dialogInfo_ = dialogInfo("", cwd_, "");
    attention("trust", cwd_);
    changed();
}

// The permission mode as a hook or the screen says; a change under way
// goes on with the next press or is done.
void ClaudeSession::noteMode(const std::string &mode)
{
    if (mode_ != json(mode)) {
        mode_ = mode;
        changed();
    }
    if (modeTarget_.empty() || mode == modeSeen_) // no news (a hook saying it again)
        return;
    modeSeen_ = mode;
    if (mode == modeTarget_)
        return modeDone("done");
    if (modePresses_ > 0 && mode == modeFrom_)
        return modeDone("failed", "unavailable"); // once round: not in this session's cycle
    if (modeDeadline_ && modePresses_ > 0) // this press has shown its mode: the next one
        pressModeKey();
}

std::string ClaudeSession::setMode(const std::string &mode, const json &ref)
{
    bool known = false;
    for (const auto &m : ClaudeBackend::claudeModes())
        known = known || str(m, "id") == mode;
    if (!known)
        return "unknown-mode";
    if (!screenModes_)
        return "not-supported"; // a wrapper before 0.5.25 does not report the footer
    if (state_ == "starting" || state_ == "waiting")
        return "busy";
    if (!modeTarget_.empty())
        return "busy";
    modeRef_ = ref;
    if (mode_ == json(mode)) {
        modeEvent(ref, "done");
        return {};
    }
    modeTarget_ = mode;
    modeFrom_ = mode_.is_string() ? mode_.get<std::string>() : "";
    modeSeen_ = modeFrom_;
    modePresses_ = 0;
    pressModeKey();
    return {};
}

void ClaudeSession::pressModeKey()
{
    if (modePresses_ >= 6)
        return modeDone("failed", "unavailable");
    ++modePresses_;
    wrapper_.send({{"type", "keys"}, {"data", "\x1b[Z"}}); // Shift+Tab
    modeDeadline_ = Clock::now() + std::chrono::seconds(3);
}

void ClaudeSession::modeDone(const std::string &state, const std::string &error)
{
    modeTarget_.clear();
    modeFrom_.clear();
    modeSeen_.clear();
    modeDeadline_.reset();
    modePresses_ = 0;
    const json ref = modeRef_;
    modeRef_ = nullptr;
    modeEvent(ref, state, error);
}

// The dialog info of a screen dialog; a session survey also lists its keys.
static json screenInfo(const std::string &text)
{
    json info = dialogInfo("", text, "");
    if (const auto options = screenOptions(text); !options.empty()) {
        info["options"] = json::array();
        for (const auto &option : options) {
            json entry = {{"id", option.id}, {"label", option.label}};
            if (!option.description.empty())
                entry["description"] = option.description;
            if (option.selected)
                entry["selected"] = true;
            if (option.cursor)
                entry["cursor"] = true;
            info["options"].push_back(std::move(entry));
        }
        if (screenUnnumbered(text))
            info["unnumbered"] = true;
    }
    return info;
}

// What the owner is told about a screen: the last lines above the prompt box
// (the wrapper's snapshot shows rules as ───), or the dialog's own first
// lines when no box shows; at most 4 lines and 300 bytes.
static std::string screenGist(const std::string &screen)
{
    const std::vector<std::string> lines = splitLines(screen);
    const std::string rule = kSnapshotRule;
    int top = -1;
    for (int i = static_cast<int>(lines.size()) - 1; i > 0; --i) {
        if (lines[i - 1] == rule && (lines[i].compare(0, 3, "\xE2\x9D\xAF") == 0 || lines[i].compare(0, 2, "! ") == 0)) {
            top = i - 1;
            break;
        }
    }
    std::vector<std::string> shown;
    if (top >= 0) {
        for (int i = top - 1; i >= 0 && shown.size() < 4; --i)
            if (!trim(lines[i], " \t\r").empty() && lines[i] != rule)
                shown.insert(shown.begin(), trim(lines[i], " \t\r"));
    } else {
        for (std::size_t i = 0; i < lines.size() && shown.size() < 4; ++i)
            if (!trim(lines[i], " \t\r").empty())
                shown.push_back(trim(lines[i], " \t\r"));
    }
    std::string out;
    for (const auto &line : shown)
        out += (out.empty() ? "" : "\n") + line;
    if (out.size() > 300)
        out.resize(utf8Boundary(out, 300));
    return out;
}

// The prompt text when the snapshot's prompt box (the lines between the last
// rule pair, the first starting with the mark) holds its start: the prompt
// was pasted and its Return never took, the lines above the box are only the
// conversation. Empty when the box does not hold it.
static std::string promptInBox(const std::string &screen, const std::string &text)
{
    const std::vector<std::string> lines = splitLines(screen);
    const std::string rule = kSnapshotRule;
    std::string head = trim(text.substr(0, text.find('\n')), " \t\r");
    if (hasMicMark(head))
        head = trim(dropMicMark(head), " \t\r");
    if (head.size() > 40)
        head.resize(utf8Boundary(head, 40));
    if (head.empty())
        return "";
    std::size_t below = lines.size();
    for (int i = static_cast<int>(lines.size()) - 1; i > 0; --i) {
        if (lines[i].compare(0, rule.size(), rule) == 0) {
            below = static_cast<std::size_t>(i);
            continue;
        }
        if (lines[i - 1].compare(0, rule.size(), rule) == 0 && pointerLen(lines[i]) > 0) {
            std::string box;
            for (std::size_t k = i; k < below; ++k)
                box += lines[k] + "\n";
            return box.find(head) != std::string::npos ? trim(text, " \t\r\n") : "";
        }
    }
    return "";
}

// A dialog no hook reports, read off the screen by the wrapper (empty: it
// is gone). At a free prompt it counts at once; in a turn only after a
// moment, since a permission dialog's hook may still be on its way.
void ClaudeSession::onScreen(const std::string &text, bool prompt, const std::string &mode, bool login, std::optional<bool> working)
{
    if (prompt && text.empty() && working == false) {
        if (!idleScreenSince_)
            idleScreenSince_ = Clock::now();
    } else {
        idleScreenSince_.reset();
    }
    screenWorking_ = prompt && text.empty() && working == true;
    if (screenWorking_ && slashPending_ && slashShell_)
        slashWorked_ = true;
    if (!screenWorking_)
        workingSince_.reset();
    else if (!workingSince_)
        workingSince_ = Clock::now();
    if (!mode.empty())
        noteMode(mode);
    // The footer under the prompt box says there is no login (the wrapper
    // looks at that area only); gone again, a login went through.
    if (login && !loginSeen_)
        loginAttention("Claude Code is not logged in.");
    else if (!login && loginSeen_)
        rearmLogin();
    loginSeen_ = login;
    screenText_ = text;
    screenAt_.reset();
    promptFree_ = prompt;
    if (blocked_) {
        if (!text.empty())
            revealRetry(); // a real dialog stands: shown at once
        // A dialog that comes up over an undelivered prompt must be answered
        // first: it is the screen dialog again.
        if (!text.empty() && dialog_ == "undelivered") {
            dialog_ = "screen";
            dialogInfo_ = nullptr;
            attention("screen", screenGist(text));
        }
        if (!text.empty() && member(dialogInfo_, "text") != json(text)) {
            logDialog(text);
            dialogInfo_ = screenInfo(text);
            if (!blockReason_.empty())
                dialogInfo_["reason"] = blockReason_;
            changed();
        }
        // Never while a dialog (a session survey takes single keys) stands,
        // and not before the pause after a failed typed check is over.
        if (prompt && retryOnPrompt_ && text.empty() && !typedPause())
            unblock();
        return;
    }
    if (dialog_ == "screen") {
        if (text.empty()) {
            state_ = screenFrom_;
            dialog_.clear();
            // A slash command's picker closed onto a free prompt: the command
            // is done, even when no output reaches the transcript (one that
            // only has local commands is not written yet).
            if (state_ == "busy" && slashPending_ && prompt) {
                slashPending_ = false;
                if (slashModel_)
                    modelDone("done");
                if (slashEffort_)
                    effortDone("done");
                state_ = "idle";
            }
            // The turn the dialog stood in may be over without a word: tick()
            // watches for that.
            if (state_ == "busy")
                restoredBusy_ = tail_.replies();
            dialogLogged_.clear();
            deliver();
        } else {
            logDialog(text);
            dialogInfo_ = screenInfo(text);
        }
        changed();
    } else if (!text.empty() && dialog_.empty() && state_ == "starting") {
        // A dialog before the first SessionStart that no hook reports and the
        // wrapper does not answer (add-dir of an inbox inside a repository):
        // the owner decides. The session goes on to idle with its SessionStart.
        openScreenDialog();
    } else if (!text.empty() && dialog_.empty() && (state_ == "idle" || state_ == "busy")) {
        if (state_ == "idle")
            openScreenDialog();
        else
            screenAt_ = Clock::now() + std::chrono::seconds(1);
    }
}

// Claude Code ended. A session the app started that ends within 90 s, or
// with an error, and not because it was stopped: the app hears why, as far
// as the screen tells (the last lines it showed).
void ClaudeSession::onExited(int status, const std::string &screen, int signal)
{
    exitedSeen_ = true;
    exitSignal_ = signal;
    host_.log(id_ + ": claude exited with " + std::to_string(status) + (signal ? " (the wrapper got signal " + std::to_string(signal) + ")" : std::string()));
    modelDone("failed", "ended");
    effortDone("failed", "ended");
    if (!detached() || stopping_)
        return;
    if (status == 0 && Clock::now() - began_ > std::chrono::seconds(90))
        return;
    std::string tail = screen;
    for (int lines = 0, at = static_cast<int>(tail.size()) - 1; at >= 0; --at)
        if (tail[at] == '\n' && ++lines == 10) {
            tail = tail.substr(at + 1);
            break;
        }
    attention("ended", tail.empty() ? "Claude Code ended (exit status " + std::to_string(status) + ")." : tail);
}

// Text for the log: cut to `limit` bytes, bytes outside printable ASCII as \xNN.
static std::string escapeBytes(const std::string &text, std::size_t limit)
{
    static const char *digits = "0123456789abcdef";
    std::string out;
    for (std::size_t i = 0; i < text.size() && i < limit; ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') {
            out += static_cast<char>(c);
        } else {
            out += "\\x";
            out += digits[c >> 4];
            out += digits[c & 15];
        }
    }
    if (text.size() > limit)
        out += "...";
    return out;
}

static std::string boxAndFooter(const std::string &screen);

// The wrapper's answer to a prompt typed with `verify`.
void ClaudeSession::onTyped(bool ok, const std::string &screen, const std::string &how, const std::string &reason, const std::string &box, const std::string &expected, int wakes)
{
    if (!inFlight_ || !typedDeadline_)
        return;
    typedDeadline_.reset();
    if (testPaste_) {
        const std::string reason = *testPaste_;
        testPaste_.reset();
        if (ok) {
            notDeliveredForTest(screen, reason);
            // The box shows the prompt by the wrapper's word, whatever the screen read says.
            if (dialog_ == "undelivered" && dialogInfo_.is_object() && !dialogInfo_.value("inBox", false)) {
                dialogInfo_["inBox"] = true;
                dialogInfo_["message"] = undeliveredMessage(reason, true) + staleNote();
            }
            return;
        }
        host_.log(id_ + ": test: the paste did not show, no test dialog");
    }
    const bool unchecked = uncheckedInFlight_;
    uncheckedInFlight_ = false;
    const std::string why = (reason.empty() ? "" : " (" + reason + ")") + (wakes > 0 ? " after " + std::to_string(wakes) + " wake keys" : ""); // old wrappers send no reason
    // What the box held against what was pasted, escaped: an encoding,
    // emoji-width or timing mismatch shows here (spoken prompts start with a
    // microphone mark).
    if (!ok && reason == "paste-not-shown")
        host_.log(id_ + ": paste not shown, box \"" + escapeBytes(box, 80) + "\", expected \"" + escapeBytes(expected, 80) + "\"");
    if (ok) {
        failedScreen_.clear();
        sameFails_ = 0;
    }
    if (!ok && unchecked) {
        // Sent anyway, and the wrapper pressed no Return (a dialog stands, the
        // box never showed the paste): not typed again by itself, the owner
        // looks at the screen.
        host_.log(id_ + ": typed anyway, the box did not show the paste" + why + boxAndFooter(screen));
        const std::string text = cut(inFlight_->text, 40);
        if (!notDelivered(screen, false, false, "", reason))
            attention("stuck", text);
        return;
    }
    if (ok && !how.empty())
        host_.log(id_ + ": typed (" + how + ")" + (wakes > 0 ? " after " + std::to_string(wakes) + " wake keys" : ""));
    if (!ok) {
        // Retried by itself a few times (a screen read between two frames);
        // then it waits for the owner. Unbounded, a box that never shows the
        // paste (Claude Code busy compacting) typed the same /compact 146
        // times in 3 minutes.
        const bool transient = transientTypedReason(reason);
        const auto now = Clock::now();
        // Claude Code visibly works (a turn no hook announced, so the session
        // looked idle): no strikes and no bound, the prompt waits for the end
        // of the turn like behind any busy session.
        if (screenWorking_ && !blocked_) {
            host_.log(id_ + ": typed check failed" + why + ", the screen shows Claude Code working: the prompt waits for the turn" + boxAndFooter(screen));
            queue_.push_front(*inFlight_);
            queue_.front().typedFailures = 0;
            queue_.front().typedSince.reset();
            inFlight_.reset();
            returnWent_ = false;
            queuedInClaude_ = false;
            queuedUntil_.reset();
            submitDeadline_.reset();
            screenBusy_ = true;
            screenBusyAt_ = static_cast<long long>(std::time(nullptr));
            state_ = "busy";
            changed();
            return;
        }
        if (!inFlight_->typedSince)
            inFlight_->typedSince = now;
        // A transient reason does not count as a strike: it is retried until
        // the bound since the first failure; then it gives up with that reason.
        const bool giveUp = transient ? now - *inFlight_->typedSince >= typedTransientBound() : ++inFlight_->typedFailures >= kTypedTries;
        if (giveUp) {
            if (transient)
                host_.log(id_ + ": typed check failed for " + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(now - *inFlight_->typedSince).count()) + " s" + why + ", waits for the owner" + boxAndFooter(screen));
            else
                host_.log(id_ + ": typed check failed " + std::to_string(kTypedTries) + " times" + why + ", waits for the owner" + boxAndFooter(screen));
            const std::string text = cut(inFlight_->text, 40);
            inFlight_->typedFailures = 0;
            inFlight_->typedSince.reset();
            if (!notDelivered(screen, false, false, "", reason))
                attention("stuck", text);
            return;
        }
        // Typed again only after a pause that doubles while the screen is
        // the same (old wrappers send no snapshot with `screen`, so this
        // cannot wait for a change): 2 s, 4 s.
        sameFails_ = screen == failedScreen_ ? sameFails_ + 1 : 1;
        failedScreen_ = screen;
        host_.log(id_ + ": typed check failed" + why + boxAndFooter(screen));
        notDelivered(screen, true, screenText_.empty());
        typedPauseUntil_ = Clock::now() + kTypedRetryBase * (1 << std::min(sameFails_ - 1, transient ? 1 : 3)); // a busy screen is looked at again at least every 4 s
        retryAt_ = *typedPauseUntil_;
        // Hidden from the app only while the retry can still happen: a screen
        // that never shows a free prompt again must not leave it busy forever.
        quietUntil_ = *typedPauseUntil_ + kQuietRetryGrace;
        return;
    }
    if (inFlight_->text[0] == '/' || inFlight_->text[0] == '!') {
        // No hook for a slash or shell command: in is in. It ends with its output.
        markSlash(*inFlight_);
        delivered();
    } else {
        submitDeadline_ = Clock::now() + kSubmitTimeout;
    }
}

// The status line above the prompt box of a screen snapshot, for a log line;
// nothing else of the screen, the lines around it are the conversation.
static std::string statusRow(const std::string &screen)
{
    const std::vector<std::string> lines = splitLines(screen);
    int rules = 0, seen = 0;
    for (std::size_t i = lines.size(); i-- > 0;) {
        const std::string row = trim(lines[i], " ");
        if (row == kSnapshotRule)
            ++rules;
        else if (rules >= 2 && !row.empty()) { // above the box
            if (statusLine(lines[i]))
                return oneLine(cut(row, 120), 160);
            if (++seen == 6)
                break;
        }
    }
    return {};
}

// A command whose end is its output, not a timeout of its own, is logged.
bool ClaudeSession::slashLogged() const
{
    return slashPending_ && !slashModel_ && !slashEffort_ && state_ == "busy" && slashSince_;
}

Clock::time_point ClaudeSession::slashLogAt() const
{
    // A time from before this command went in is an earlier command's.
    return slashLogTime_ && *slashLogTime_ > *slashSince_ ? *slashLogTime_ + screenQuiet(kSlashLogEvery)
                                                         : *slashSince_ + screenQuiet(kSlashLogAfter);
}

// What is known now; the line is written with the wrapper's snapshot, or
// without it when none comes. Changes nothing about the session.
void ClaudeSession::beginSlashLog(Clock::time_point now)
{
    auto since = [now](Clock::time_point from) {
        return std::to_string(std::chrono::duration_cast<std::chrono::seconds>(now - from).count()) + " s";
    };
    const auto pending = std::chrono::duration_cast<std::chrono::seconds>(now - *slashSince_).count();
    slashLogLine_ = id_ + ": " + cut(slashText_, 40) + " pending for "
                    + (pending >= 60 ? std::to_string(pending / 60) + " min" : std::to_string(pending) + " s") + ", ";
    if (screenWorking_ && workingSince_)
        slashLogLine_ += "the screen shows Claude Code working for " + since(*workingSince_);
    else if (idleScreenSince_)
        slashLogLine_ += "the screen shows a free prompt and no work for " + since(*idleScreenSince_);
    else
        slashLogLine_ += "the screen shows neither work nor a free prompt";
    slashLogTime_ = now;
    slashLogWait_ = now + screenQuiet(kSlashLogWait);
    wrapper_.send({{"type", "snapshot"}});
}

void ClaudeSession::endSlashLog(const std::string &status)
{
    slashLogWait_.reset();
    if (slashLogged())
        host_.log(slashLogLine_ + (status.empty() ? std::string() : " [screen: " + status + "]"));
}

// The screen after a prompt that went in without becoming a turn, or for the
// log line of a pending command.
void ClaudeSession::onSnapshot(const std::string &screen)
{
    if (slashLogWait_) {
        const bool wanted = slashLogged();
        endSlashLog(statusRow(screen));
        if (wanted)
            return;
    }
    if (!snapshotPending_)
        return;
    snapshotPending_ = false;
    if (!inFlight_)
        return;
    // The paste may still stand in the box (its Return did not take): typed
    // again it would be added to it, and the owner's Return would send both.
    // The owner sees the screen as it was.
    if (canClear_)
        wrapper_.send({{"type", "clear"}});
    // Nothing on the screen is a dialog: the prompt was typed, the Return
    // went, and it vanished without a turn. That is an undelivered prompt the
    // owner can send again, not a dialog nobody can see.
    if (screenText_.empty())
        notDeliveredByReturn(screen, "");
    else
        notDelivered(screen, false);
}

// A prompt Claude Code took after the check had said no (a screen read
// between two frames): UserPromptSubmit names it, and it leaves the queue
// instead of going in a second time. Called only while such a refusal stands.
void ClaudeSession::dropQueued(const std::string &text)
{
    const std::string sent = plainPrompt(text);
    for (auto it = queue_.begin(); it != queue_.end(); ++it) {
        if (it->text[0] == '/' || it->text[0] == '!')
            continue;
        // A long one also inside a longer prompt: a copy left in the box
        // went out with it (a short one could be the owner's own words).
        const std::string queued = trim(it->text, " \t\r\n");
        if (queued != sent && (queued.size() < 40 || sent.find(queued) == std::string::npos))
            continue;
        inFlight_ = *it;
        queue_.erase(it);
        host_.log(id_ + ": a prompt the check had refused was taken: not sent again");
        return;
    }
}

void ClaudeSession::delivered()
{
    returnWent_ = false;
    queuedInClaude_ = false;
    queuedUntil_.reset();
    if (!inFlight_)
        return;
    host_.broadcast({{"type", "delivered"}, {"session", id_}, {"ref", inFlight_->ref}});
    inFlight_.reset();
}

// A prompt that is gone without a trace and will not be typed again: the
// owner hears it with its whole text (`dropped`), the app may offer to resend.
void ClaudeSession::lost(const Prompt &prompt, const std::string &why)
{
    host_.log(id_ + ": prompt lost (" + why + ")");
    if (!prompt.released.empty())
        host_.forgetReleased(prompt.released); // never delivered: the owner may release it again
    host_.broadcast({{"type", "dropped"},
                     {"prompts", json::array({json{{"session", id_}, {"ref", prompt.ref}, {"text", prompt.text}}})}});
}

// The prompt did not go in: in front of the queue again, and the session
// waits on the screen until the prompt box is free.
// `giveUp` (with the wrapper's reason, empty from an old one): the prompt will not be tried by itself again. Where no dialog
// stands on the screen the owner is told the prompt did not go in
// (`undelivered`, true is returned and the caller raises no attention); a
// real dialog is still the screen dialog, it needs its answer first.
bool ClaudeSession::notDelivered(const std::string &screen, bool retry, bool quiet, const std::string &reason, const std::optional<std::string> &giveUp)
{
    // Its own prompt stands unsent in the box: say that, the lines above the
    // box are only the conversation and read as if it had gone.
    std::string stands;
    if (inFlight_ && !screen.empty())
        stands = promptInBox(screen, inFlight_->text);
    if (inFlight_)
        queue_.push_front(*inFlight_);
    inFlight_.reset();
    returnWent_ = false;
    queuedInClaude_ = false;
    queuedUntil_.reset();
    typedDeadline_.reset();
    submitDeadline_.reset();
    turnOver();
    const bool returnFailed = returnFailed_;
    returnFailed_ = false;
    const bool asked = dialog_ == "screen" && !quietRetry_; // a hidden one was never shown
    quietRetry_ = quiet;
    quietGist_.clear();
    blocked_ = true;
    blockedByReturn_ = returnFailed;
    blockReason_ = reason;
    retryOnPrompt_ = retry;
    retryAt_.reset();
    if (retry) // the screen may not change: look again after a moment
        retryAt_ = Clock::now() + kRetryAfter;
    screenFrom_ = "idle";
    state_ = "waiting";
    dialog_ = "screen";
    dialogInfo_ = screenInfo(screen);
    if (!blockReason_.empty())
        dialogInfo_["reason"] = blockReason_;
    if (giveUp && !queue_.empty() && screenText_.empty() && *giveUp != "dialog") {
        const std::string &text = queue_.front().text;
        const json lower = dialogInfo_.contains("text") && dialogInfo_["text"].is_string() ? dialogInfo_["text"] : json("");
        dialog_ = "undelivered";
        dialogInfo_ = {{"text", cut(text, 300)},
                       {"reason", giveUp->empty() ? json() : json(*giveUp)},
                       {"message", undeliveredMessage(*giveUp, !stands.empty()) + staleNote()},
                       {"inBox", !stands.empty()},
                       {"screen", lower}};
        attention("undelivered", cut(text, 40));
        changed();
        return true;
    }
    restoredBusy_.reset();
    if (!screenText_.empty()) // a real dialog, not only a snapshot of the failed typing
        logDialog(screenText_);
    if (!asked) {
        std::string first = stands.substr(0, stands.find('\n'));
        if (first.size() > 60)
            first.resize(utf8Boundary(first, 60));
        const std::string gist = stands.empty() ? screenGist(screen) : "The prompt stands in the box, not sent: " + first;
        if (quiet)
            quietGist_ = gist; // said when the retry turns into a dialog
        else
            attention("screen", gist);
    }
    changed();
    return false;
}

// A newer one (the daemon was downgraded or not yet restarted) is not stale.
bool ClaudeSession::wrapperOlder() const
{
    return wrapperVersion_.empty() || compareVersions(wrapperVersion_, kVersion) < 0;
}

// A session whose `pvai run` is older than the daemon says so where the
// owner reads why a prompt did not go in (`Session.stale` says it in the list).
std::string ClaudeSession::staleNote() const
{
    return !wrapperOlder() ? std::string() : std::string(" This session's pvai run is ") + (wrapperVersion_.empty() ? std::string("older than 0.5.52") : wrapperVersion_) + ", the daemon " + kVersion + ": stop the session and start it again.";
}

// One plain sentence for the owner, for each reason the prompt did not go in.
// The prompt that stands in the box says so first: it only needs the Return.
std::string ClaudeSession::undeliveredMessage(const std::string &reason, bool stands)
{
    if (stands)
        return "The prompt stands in the box, not sent.";
    if (reason == "drawing")
        return "Claude Code kept redrawing its screen.";
    if (reason == "no-box")
        return "The prompt box was not visible.";
    if (reason == "dialog")
        return "A dialog was in the way.";
    if (reason == "draft")
        return "The prompt box holds other text.";
    if (reason == "typing")
        return "Another input was still being typed.";
    if (reason == "held")
        return "Another prompt was waiting to be typed.";
    if (reason == "paste-not-shown")
        return "The prompt did not show up in the box.";
    if (reason == "return-ignored")
        return "Claude Code did not take the Return.";
    if (reason == "update-installed")
        return "Claude Code installed an update and needs a restart.";
    if (reason == "login")
        return "Claude Code was not logged in; send it again?";
    return "The prompt could not be typed.";
}

// The owner gives the undelivered prompt up: `dropped`, the session is idle.
// The rest of the queue goes on; after a Return that did not take it is held
// back as with any stuck prompt (see dropStuck).
void ClaudeSession::dropUndelivered()
{
    const bool byReturn = blockedByReturn_;
    if (!queue_.empty()) {
        const Prompt prompt = queue_.front();
        queue_.pop_front();
        lost(prompt, "denied");
    }
    dropStuck("denied", false);
    held_ = byReturn;
    if (!held_)
        deliver();
}

// The keys went to a screen the daemon is waiting on: look at it again in a moment.
void ClaudeSession::retryIfBlocked()
{
    revealRetry(); // the owner is acting on it: show what it is
    if (blocked_) {
        typedPauseUntil_.reset(); // the owner acted
        retryOnPrompt_ = true;
        retryAt_ = Clock::now() + kRetryAfter;
    }
}

// A slash command is over (or never ran): a model change that waited for it fails.
void ClaudeSession::endSlash()
{
    slashPending_ = false;
    if (slashModel_)
        modelDone("failed", "interrupted");
    if (slashEffort_)
        effortDone("failed", "interrupted");
}

bool ClaudeSession::typedPause() const
{
    return typedPauseUntil_ && Clock::now() < *typedPauseUntil_;
}

// A retried failure that was kept from the app becomes a dialog.
void ClaudeSession::revealRetry()
{
    if (!quietRetry_)
        return;
    quietRetry_ = false;
    attention("screen", quietGist_.empty() ? screenGist(screenText_) : quietGist_);
    changed();
}

void ClaudeSession::unblock()
{
    quietRetry_ = false;
    blocked_ = false;
    blockedByReturn_ = false;
    blockReason_.clear();
    typedPauseUntil_.reset();
    retryAt_.reset();
    state_ = "idle";
    dialog_.clear();
    deliver();
    changed();
}

void ClaudeSession::openScreenDialog()
{
    screenFrom_ = state_;
    state_ = "waiting";
    dialog_ = "screen";
    dialogInfo_ = screenInfo(screenText_);
    attention("screen", screenGist(screenText_));
    restoredBusy_.reset();
    dialogLogged_.clear();
    logDialog(screenText_);
    changed();
}

void ClaudeSession::armEscapeCheck(bool forceIdle)
{
    forceIdle_ = forceIdle;
    if (transcript_.empty() && !forceIdle)
        return;
    escapeOffset_ = transcript_.empty() ? 0 : fileSize(transcript_);
    const auto now = Clock::now();
    escapeChecks_ = {now + std::chrono::milliseconds(500), now + std::chrono::milliseconds(1500), now + std::chrono::seconds(4)};
}

// The prompt box and the footer under it of a screen snapshot, flattened to
// about 300 characters, for a log line: only that area, since the lines
// above are the conversation. A rule is drawn as "───" in the snapshot.
static std::string boxAndFooter(const std::string &screen)
{
    const std::vector<std::string> lines = splitLines(screen);
    const std::string rule = kSnapshotRule;
    std::size_t from = lines.size() > 6 ? lines.size() - 6 : 0; // no box found: the last rows
    int rules = 0;
    for (std::size_t i = lines.size(); i-- > 0;)
        if (trim(lines[i], " ") == rule && ++rules == 2) {
            from = i;
            break;
        }
    std::string out;
    for (std::size_t i = from; i < lines.size(); ++i) {
        const std::string row = trim(lines[i], " ");
        if (!row.empty() && row != rule)
            out += (out.empty() ? "" : " | ") + row;
    }
    return out.empty() ? std::string() : " [screen: " + oneLine(cut(out, 300), 320) + "]";
}

// A prompt whose Return Claude Code ignored is given up: `dropped` (the app
// may offer a resend) and the session is idle again, the dialog closed. The
// rest of the queue is held back (`held_`): a session that refuses Returns is
// not typed into until the owner acts (clearInput, a prompt, restart) or a
// hook shows Claude Code working. Without `fromQueue` the caller has taken
// the prompt out and said it lost; else the queue's front is it.
void ClaudeSession::dropStuck(const std::string &why, bool fromQueue)
{
    if (fromQueue && !queue_.empty()) {
        const Prompt prompt = queue_.front();
        queue_.pop_front();
        lost(prompt, "the Return did not take, " + why);
    }
    blocked_ = false;
    blockedByReturn_ = false;
    blockReason_.clear();
    quietRetry_ = false;
    retryOnPrompt_ = false;
    retryAt_.reset();
    typedPauseUntil_.reset();
    state_ = "idle";
    dialog_.clear();
    dialogInfo_ = nullptr;
    held_ = true;
    changed();
}

// Whether a failed Return check shows the dialog the slash command itself
// opened: a select with the pointer on an option (a numbered list in the
// conversation has none) and no command left in the box. Not within a second
// of `typed`: the wrapper's check comes 1.75 s after it, an earlier ok:false
// is a Return that was never pressed (a dialog stood first).
bool ClaudeSession::slashOpenedDialog(const std::string &screen) const
{
    if (slashText_.rfind('/', 0) != 0 || !slashSince_ || Clock::now() - *slashSince_ < std::chrono::seconds(1))
        return false;
    const json info = screenInfo(screen);
    const json &options = member(info, "options");
    return options.is_array() && std::any_of(options.begin(), options.end(), [](const json &o) { return o.value("cursor", false); })
        && boxAndFooter(screen).find(cut(slashText_.substr(0, slashText_.find('\n')), 40)) == std::string::npos;
}

// The wrapper pressed Return three times and the box still held the text:
// Claude Code never took it, and the wrapper has emptied the box (its
// `draft` message, which came first, keeps the next prompt waiting for it).
void ClaudeSession::onSubmitted(bool ok, const std::string &why, const std::string &screen)
{
    if (ok && !why.empty())
        host_.log(id_ + ": submitted (" + why + ")");
    if (ok && inFlight_ && !slashPending_)
        returnWent_ = true;
    if (ok && slashPending_)
        slashSince_ = Clock::now();
    if (ok || !submitCheck_)
        return;
    if (slashPending_) {
        // An older wrapper says ok:false also when the command was taken and
        // opened a dialog of its own ("Switch model?").
        if (slashOpenedDialog(screen)) {
            host_.log(id_ + ": submitted (dialog)");
            slashSince_ = Clock::now();
            return;
        }
        host_.log(id_ + ": " + cut(slashText_, 40) + " stayed in the prompt box, cleared" + boxAndFooter(screen));
        slashPending_ = false;
        const bool retype = slashPrompt_ && !slashModel_ && !slashEffort_ && !slashPrompt_->modelSwitch;
        if (slashModel_)
            modelDone("failed", "did not run");
        if (slashEffort_)
            effortDone("failed", "did not run");
        // The Return did not take and the box is emptied: typed once more; the
        // second failure waits for the owner like any prompt that did not go in
        // (/model and /effort have their own outcome and are not retyped).
        if (retype) {
            Prompt prompt = *slashPrompt_;
            slashPrompt_.reset();
            if (state_ == "busy")
                state_ = "idle";
            turnOver();
            queue_.push_front(prompt);
            if (++queue_.front().returnFailures < 2) {
                host_.log(id_ + ": " + cut(prompt.text, 40) + " is typed once more");
                deliver();
            } else if (!notDeliveredByReturn("Claude Code did not take the Return for:\n" + cut(prompt.text, 40), "")) {
                attention("stuck", cut(prompt.text, 40));
            }
            changed();
            return;
        }
        slashPrompt_.reset();
        if (state_ == "busy") {
            state_ = "idle";
            turnOver();
            deliver();
        }
        attention("stuck", cut(slashText_, 40));
        changed();
        return;
    }
    if (!inFlight_ || state_ != "busy")
        return;
    const std::string text = inFlight_->text;
    std::string shown = cut(text, 40);
    std::replace(shown.begin(), shown.end(), '\n', ' ');
    // Never typed again by itself: Claude Code may have taken it after all
    // (a compaction it started first), and a second copy would be a second
    // turn. The owner sees the screen and decides.
    host_.log(id_ + ": the Return did not take for " + shown);
    std::string reason;
    if (screen.find("Restart to update") != std::string::npos) {
        host_.log(id_ + ": Claude Code installed an update and needs a restart");
        reason = "update-installed";
    }
    // One more try at most: a Claude Code that refuses Returns would be typed
    // into over and over by every action of the owner.
    if (++inFlight_->returnFailures >= 2) {
        const Prompt prompt = *inFlight_;
        inFlight_.reset();
        queuedInClaude_ = false;
        queuedUntil_.reset();
        typedDeadline_.reset();
        submitDeadline_.reset();
        turnOver();
        lost(prompt, "the Return did not take twice");
        dropStuck("", false);
        attention("stuck", cut(text, 40));
        return;
    }
    // The screen is the caller's own text here: the prompt's lines above
    // the box tell nothing, a dialog on the real screen does.
    if (!notDeliveredByReturn("Claude Code did not take the Return for:\n" + shown, reason))
        attention("stuck", cut(text, 40));
}

// The state a first failed Return leaves: restart (update-installed) and
// deny (the rest of the queue stays held) depend on it. `reason` is
// "update-installed" or empty (return-ignored).
bool ClaudeSession::notDeliveredByReturn(const std::string &screen, const std::string &reason)
{
    returnFailed_ = true;
    return notDelivered(screen, false, false, reason, reason.empty() ? "return-ignored" : reason);
}

// The test hook ends a prompt as the reason says; the two Return reasons
// leave exactly the state of a real failed Return.
bool ClaudeSession::notDeliveredForTest(const std::string &screen, const std::string &code)
{
    if (code == "return-ignored" || code == "update-installed")
        return notDeliveredByReturn(screen, code == "update-installed" ? code : "");
    return notDelivered(screen, false, false, "", code);
}

void ClaudeSession::tick(Clock::time_point now)
{
    runEscapeChecks(now);
    // A turn no hook announced: busy by what the screen shows (see screenBusy_).
    if (screenBusy_ && state_ != "busy")
        screenBusy_ = false;
    if (workingSince_ && state_ == "idle" && !blocked_ && dialog_.empty() && !inFlight_ && !slashPending_ && now - *workingSince_ >= kScreenBusy) {
        host_.log(id_ + ": the screen shows Claude Code working and no hook said so: busy");
        screenBusy_ = true;
        screenBusyAt_ = static_cast<long long>(std::time(nullptr));
        state_ = "busy";
        wakeVoice();
        changed();
    } else if (screenBusy_ && !inFlight_ && !slashPending_ && !limited_.is_object() && idleScreenSince_ && now - *idleScreenSince_ >= kScreenIdle && !turnHoldsScreenBusy()) {
        host_.log(id_ + ": the screen shows no work and no hook ended the turn: idle");
        screenBusy_ = false;
        state_ = "idle";
        turnOver();
        deliver();
        changed();
    }
    if (restoredBusy_) {
        drain();
        if (state_ != "busy" || !dialog_.empty() || tail_.replies() != *restoredBusy_) {
            restoredBusy_.reset();
        } else if (restoredIdle() && now - *idleScreenSince_ >= screenQuiet(kRestoredQuiet)) {
            host_.log(id_ + ": busy since a screen dialog closed, but no reply and no hook, and the prompt box stood idle for "
                      + std::to_string(kRestoredQuiet.count()) + " s: idle");
            restoredBusy_.reset();
            state_ = "idle";
            screenBusy_ = false;
            turnOver();
            submitDeadline_.reset();
            stopCheck_.reset();
            deliver();
            changed();
        }
    }
    if (stopCheck_ && now >= *stopCheck_) {
        // The turn ended in the transcript and no Stop came: Claude Code
        // writes no Stop for some ends. Still busy only when it went on.
        stopCheck_.reset();
        if (state_ == "busy" && !limited_.is_object() && !slashPending_ && !inFlight_ && !turnRunningNow()) {
            state_ = "idle";
            turnOver();
            submitDeadline_.reset();
            deliver();
            changed();
        }
    }
    if (limited_.is_object()) {
        // Gone on without a line we know, or the session ended some other way.
        if ((state_ != "busy" && state_ != "waiting") || limitExpired()) {
            if (state_ == "busy" || state_ == "waiting")
                host_.log(id_ + ": the usage limit has no end in sight, given up");
            limited_ = nullptr;
            if (state_ == "busy" && !slashPending_) {
                state_ = "idle";
                turnOver();
                deliver();
            }
            changed();
        }
    }
    if (queuedUntil_ && now >= *queuedUntil_) {
        queuedUntil_.reset();
        // The turn is over and Claude Code did not take its queue up: it
        // still holds the message and merges it into the next prompt. Not
        // dropped (the app would offer a resend and it would arrive twice),
        // not typed again: it counts as delivered, the owner is told.
        if (inFlight_ && queuedInClaude_ && state_ == "idle") {
            const std::string text = cut(inFlight_->text, 40);
            host_.log(id_ + ": the prompt is still in Claude Code's own queue, counted as delivered");
            delivered();
            attention("stuck", "In Claude Code's queue: " + text, true);
            deliver();
            changed();
        }
    }
    if (typedDeadline_ && now >= *typedDeadline_) // the wrapper never answered
        notDelivered("", true);
    if (quietRetry_ && now >= quietUntil_)
        revealRetry();
    if (retryAt_ && now >= *retryAt_) {
        retryAt_.reset();
        if (blocked_ && promptFree_ && screenText_.empty() && !typedPause())
            unblock();
    }
    if (modeDeadline_ && now >= *modeDeadline_)
        modeDone("failed", "no change on the screen");
    if (slashAbandoned(now)) {
        host_.log(id_ + ": " + cut(slashText_, 40) + " wrote no output and the screen shows no work: taken as done");
        slashPending_ = false;
        tail_.forgetShell();
        state_ = "idle";
        turnOver();
        deliver();
        changed();
    }
    if (modelAt_ && now >= *modelAt_ && state_ == "waiting" && !dialog_.empty())
        modelAt_ = now + kModelTimeout; // its own dialog waits for the owner
    if (modelAt_ && now >= *modelAt_) {
        // The /model shows no output and no dialog the daemon knows of (an
        // old wrapper cannot say): it has failed, and the session is free.
        modelAt_.reset();
        if (slashPending_ && (slashModel_ || slashEffort_)) {
            slashPending_ = false;
            host_.log(id_ + ": " + cut(slashText_, 40) + " output: no answer");
            if (slashModel_)
                modelDone("failed", "no answer");
            if (slashEffort_)
                effortDone("failed", "no answer");
            if (state_ == "busy") {
                state_ = "idle";
                turnOver();
                deliver();
            }
            changed();
        }
    }
    if (slashLogWait_ && now >= *slashLogWait_) // the wrapper never answered
        endSlashLog({});
    if (slashLogged() && !slashLogWait_ && now >= slashLogAt())
        beginSlashLog(now);
    if (screenAt_ && now >= *screenAt_) {
        screenAt_.reset();
        if (!screenText_.empty() && dialog_.empty() && state_ == "busy")
            openScreenDialog();
    }
    if (now >= nextTail_ || (!quiet() && now >= lastTail_ + kTailEvery)) {
        pollTranscript();
        lastTail_ = now;
        nextTail_ = now + (quiet() ? kTailIdleEvery : kTailEvery);
    }
    if (now >= nextSubagents_ || (!quiet() && now >= lastSubagents_ + kSubagentsEvery)) {
        scanSubagents(now);
        lastSubagents_ = now;
        nextSubagents_ = now + (quiet() && !hasRunningSubagent() ? kSubagentsIdleEvery : kSubagentsEvery);
    }
}

// The screen shows the idle prompt box and the daemon waits for nothing.
bool ClaudeSession::restoredIdle() const
{
    return idleScreenSince_ && !blocked_ && !inFlight_ && !slashPending_ && !limited_.is_object();
}

bool ClaudeSession::quiet() const
{
    return state_ == "idle" && queue_.empty() && !slashPending_ && !inFlight_;
}

bool ClaudeSession::hasRunningSubagent() const
{
    return std::any_of(subagents_.begin(), subagents_.end(), [](const auto &agent) { return !agent.second.entry.is_null(); });
}

std::optional<Clock::time_point> ClaudeSession::deadline() const
{
    Clock::time_point next = std::min(nextTail_, nextSubagents_);
    if (!quiet())
        next = std::min({next, lastTail_ + kTailEvery, lastSubagents_ + kSubagentsEvery});
    for (const auto &at : escapeChecks_)
        next = std::min(next, at);
    if (stopCheck_)
        next = std::min(next, *stopCheck_);
    if (submitDeadline_)
        next = std::min(next, *submitDeadline_);
    if (queuedUntil_)
        next = std::min(next, *queuedUntil_);
    if (screenAt_)
        next = std::min(next, *screenAt_);
    if (modeDeadline_)
        next = std::min(next, *modeDeadline_);
    if (modelAt_)
        next = std::min(next, *modelAt_);
    if (typedDeadline_)
        next = std::min(next, *typedDeadline_);
    if (retryAt_)
        next = std::min(next, *retryAt_);
    if (quietRetry_)
        next = std::min(next, quietUntil_);
    if (slashLogWait_)
        next = std::min(next, *slashLogWait_);
    else if (slashLogged())
        next = std::min(next, slashLogAt());
    // Each of these under the very condition tick() acts on: a time that passed
    // and is not acted on would make the daemon's loop spin.
    if (restoredBusy_ && state_ == "busy" && dialog_.empty() && restoredIdle())
        next = std::min(next, *idleScreenSince_ + screenQuiet(kRestoredQuiet));
    if (workingSince_ && state_ == "idle" && !blocked_ && dialog_.empty() && !inFlight_ && !slashPending_)
        next = std::min(next, *workingSince_ + kScreenBusy);
    if (screenBusy_ && state_ == "busy" && !inFlight_ && !slashPending_ && !limited_.is_object() && idleScreenSince_
        && !turnSaidRunning())
        next = std::min(next, *idleScreenSince_ + kScreenIdle);
    if (idleScreenSince_) {
        if (slashPending_ && !slashModel_ && !slashEffort_ && state_ == "busy" && !inFlight_)
            next = std::min(next, quietFrom() + screenQuiet(slashQuiet()));
        if (limited_.is_object() && !member(limited_, "resetsAt").is_number())
            next = std::min(next, *idleScreenSince_ + screenQuiet(kLimitQuiet));
    }
    return next;
}

void ClaudeSession::runEscapeChecks(Clock::time_point now)
{
    if (submitDeadline_ && *submitDeadline_ <= now) {
        drain();
        checkClaudeQueue();
    }
    if (submitDeadline_ && *submitDeadline_ <= now) {
        // The prompt never became a turn: free the session. Under a wrapper
        // that verifies, it goes back in the queue and the owner sees the
        // screen (a Claude Code without a login, a dialog not recognised).
        submitDeadline_.reset();
        // A dialog on the screen holds the prompt's turn up: look again
        // once it is gone, else the prompt would stay in flight unseen.
        if (inFlight_ && state_ == "waiting" && dialog_ == "screen") {
            submitDeadline_ = now + kSubmitTimeout;
            return;
        }
        // The transcript shows a turn that began after the prompt went in
        // (the session was idle): it went in, only UserPromptSubmit never
        // came (a slow or lost hook). Typed again it would arrive twice.
        // Only a line written since the typing counts: an old one that left
        // the state at running (a slash command writes no turn end) is not
        // this prompt.
        long long runAt = 0;
        if (state_ == "busy" && !slashPending_ && !transcript_.empty() && turnRunningNow(&runAt) && runAt >= typedAt_) {
            host_.log(id_ + ": no UserPromptSubmit in 15 s, but the transcript shows the turn: taken as delivered");
            if (inFlight_) {
                promptVoice(inFlight_->text, &*inFlight_);
                delivered();
            }
            changed();
        } else if (inFlight_ && state_ == "busy" && !slashPending_) {
            snapshotPending_ = true;
            wrapper_.send({{"type", "snapshot"}});
        } else if (state_ == "busy" && !slashPending_) {
            state_ = "idle";
            turnOver();
            deliver();
            changed();
        }
    }
    const auto due = std::erase_if(escapeChecks_, [&](auto at) { return at <= now; });
    if (!due || state_ == "idle" || escapeOffset_ < 0)
        return;
    const bool seen = !transcript_.empty() && appearsAfter(transcript_, escapeOffset_, kInterruptMark);
    if (!seen && !(forceIdle_ && escapeChecks_.empty()))
        return;
    escapeChecks_.clear();
    const bool fromApp = forceIdle_;
    host_.log(id_ + ": Esc ended the turn" + (seen ? " (the transcript says so)" : fromApp ? " (forced idle, no mark in the transcript)" : ""));
    state_ = "idle";
    screenBusy_ = false;
    if (workingSince_)
        workingSince_ = Clock::now(); // the status line outlives the Esc by a moment: not a new turn
    limited_ = nullptr;
    turnOver();
    submitDeadline_.reset();
    // Claude Code puts a prompt it has not answered back into the box, and the
    // next paste would be glued to it: the wrapper empties the box when it
    // holds the text the daemon typed (never the owner's own draft). Before
    // anything is delivered. The prompt counts as cancelled, never typed again.
    if (fromApp && clearIf_ && !typedText_.empty()) {
        host_.log(id_ + ": the box may hold the interrupted prompt, asking the wrapper to empty it if so");
        wrapper_.send({{"type", "clear"}, {"if", typedText_}});
        draft_ = true; // until the wrapper says (its `draft`)
        typedText_.clear();
    }
    if (fromApp && seen && inFlight_ && !isSlash(inFlight_->text)) {
        host_.log(id_ + ": the interrupted prompt is not typed again");
        delivered();
    }
    // Interrupted by the app and nothing in the transcript says so: the
    // session hung (a Claude Code without a login answers every prompt with
    // "Not logged in" and no hook); what waited for it goes, so it does not
    // land in the same hole.
    const bool cleared = !seen && !slashPending_;
    if (cleared) {
        if (inFlight_) {
            lost(*inFlight_, "the session hung");
            inFlight_.reset();
        }
        for (const auto &prompt : queue_)
            lost(prompt, "the session hung");
        queue_.clear();
    }
    forceIdle_ = false;
    slashPending_ = false;
    if (slashModel_ || cleared) // a kept queue still types the /model
        modelDone("failed", "interrupted");
    if (slashEffort_ || cleared)
        effortDone("failed", "interrupted");
    deliver();
    changed();
}

// What the transcript holds up to now belongs to the turn a hook reports
// on: an answer to a task notification in it started no turn of its own.
void ClaudeSession::catchUp()
{
    if (transcript_.empty())
        return;
    drain();
    tail_.settleWakes();
    wakeMark_ = tail_.wakeTurns();
    endMark_ = tail_.turnEndCount();
}

// A turn ended in an API error: the StopFailure hook says so, and the error
// line in the transcript before it (an older Claude Code has no such hook).
// Busy becomes idle at once and the turn is over; nothing is spoken.
void ClaudeSession::apiErrorEnded(const std::string &error)
{
    if (state_ == "busy" && !slashPending_) {
        host_.log(id_ + ": the turn ended in an API error" + (error.empty() ? "" : " (" + error + ")"));
        state_ = "idle";
        screenBusy_ = false;
        limited_ = nullptr;
        forceIdle_ = false;
        submitDeadline_.reset();
        stopCheck_.reset();
        turnOver();
    }
}

// A turn failed because the login ran out: its prompt is kept (in memory,
// never typed again by itself) and offered once a login went through.
void ClaudeSession::keepForLogin()
{
    std::optional<Prompt> prompt = inFlight_ ? inFlight_ : turnPrompt_;
    turnPrompt_.reset();
    if (inFlight_)
        delivered(); // it did go in; the app stops showing it as waiting
    typedDeadline_.reset();
    submitDeadline_.reset();
    if (prompt && !isSlash(prompt->text) && !prompt->modelSwitch) {
        host_.log(id_ + ": the prompt of the failed turn is kept until the login is done");
        loginPrompt_ = std::move(prompt);
    }
}

// A login went through (or a token was stored): the prompt a login failure
// kept is offered to the owner, behind the `undelivered` dialog, never sent by itself.
void ClaudeSession::loginDone()
{
    if (!loginPrompt_)
        return;
    Prompt prompt = std::move(*loginPrompt_);
    loginPrompt_.reset();
    if (state_ != "idle" || !dialog_.empty() || ended()) {
        lost(prompt, "Claude Code was not logged in"); // busy with something else: the app may offer to resend
        return;
    }
    host_.log(id_ + ": login done, the prompt of the failed turn is offered again");
    queue_.push_front(std::move(prompt));
    notDelivered("", false, false, "", std::string("login"));
}

void ClaudeSession::syncMarks()
{
    errorMark_ = tail_.apiErrors();
    hitMark_ = tail_.limitHits();
    clearMark_ = tail_.limitClears();
    endMark_ = tail_.turnEndCount();
    authMark_ = tail_.authFailures();
    replyMark_ = tail_.replies();
    retryMark_ = tail_.retryChanges();
}

// A line written just now. A fork copies the earlier conversation into its
// new transcript: such a line is old, and no news.
static bool freshLine(const std::string &iso)
{
    const long long at = unixTime(iso), now = std::time(nullptr);
    return at > 0 && at - now < 600 && now - at < 600;
}

void ClaudeSession::setLimited(const json &limited, long long since)
{
    limited_ = limited;
    limitedSince_ = since > 0 ? since : static_cast<long long>(std::time(nullptr));
}

// A limit with a reset time ends at it (and a grace); one without gives
// itself up when the screen has shown a free prompt with no work for a
// while, or at the longest a window of that kind lasts.
bool ClaudeSession::limitExpired() const
{
    const json &at = member(limited_, "resetsAt");
    const long long now = static_cast<long long>(std::time(nullptr));
    if (at.is_number())
        return at.get<long long>() + kLimitGrace.count() < now;
    if (idleScreenSince_ && Clock::now() - *idleScreenSince_ >= screenQuiet(kLimitQuiet))
        return true;
    const bool week = str(limited_, "type").find("seven_day") != std::string::npos;
    return now - limitedSince_ > (week ? 7 * 24 * 3600 : 5 * 3600) + kLimitGrace.count();
}

// The quiet time of a slash command counts from the later of the free screen
// and the command itself (the screen may have been idle long before it).
Clock::time_point ClaudeSession::quietFrom() const
{
    return slashSince_ ? std::max(*idleScreenSince_, *slashSince_) : *idleScreenSince_;
}

// A slash or shell command that wrote no output and fired no hook: the
// screen has shown a free prompt and no work for a while. A running
// compaction or command shows its status line and never counts. (/model
// has its own timeout.)
bool ClaudeSession::slashAbandoned(Clock::time_point now) const
{
    return slashPending_ && !slashModel_ && !slashEffort_ && state_ == "busy" && !inFlight_ && idleScreenSince_
        && now - quietFrom() >= screenQuiet(slashQuiet());
}

// A shell command has no output until it ends, however long it runs: while
// the screen never showed it working only a generous cap gives it up (it
// may never have run); once it showed work and the work is gone without
// output, it was interrupted (Esc writes nothing to the transcript).
std::chrono::seconds ClaudeSession::slashQuiet() const
{
    if (slashCompact_)
        return kCompactQuiet;
    if (!slashShell_)
        return kSlashQuiet;
    return slashWorked_ ? kShellQuiet : kShellNeverRan;
}

bool ClaudeSession::limitAhead(const json &limited)
{
    const json &at = member(limited, "resetsAt");
    return !at.is_number() || at.get<long long>() > static_cast<long long>(std::time(nullptr));
}

// Claude Code's session id and transcript, kept beside the wrapper's socket
// so that a daemon started again knows them before the next hook.
void ClaudeSession::remember() const
{
    const std::string path = runtimeDir() + "/" + id_ + ".claude";
    if (writeAtomically(path, json({{"claudeSession", claudeSession_}, {"transcript", transcript_}}).dump() + "\n") != Written::Ok)
        host_.log(id_ + ": cannot write " + path);
}

// Entries the transcript got since the last read go to the subscribers, so
// that a read for another purpose (history, a dialog's tool call) loses none.
// The cache, wake and slash bookkeeping stays in pollTranscript: it reacts
// to state changes and runs on the tick, and these reads only look.
void ClaudeSession::drain()
{
    sendEntries(tail_.poll());
}

// Whether the transcript still says a turn runs that the screen-made busy
// must wait for: one that announced itself by a task notification, or whose
// last line was written after the screen showed work. A running state left
// by older lines (a compaction or command writes no turn end) is stale.
bool ClaudeSession::turnHoldsScreenBusy()
{
    drain();
    return turnSaidRunning();
}

// The same by the lines read so far: deadline() only looks.
bool ClaudeSession::turnSaidRunning() const
{
    long long runAt = 0;
    if (!tail_.turnRunningNow(&runAt))
        return false;
    return runAt == 0 || runAt + 2 >= screenBusyAt_;
}

bool ClaudeSession::turnRunningNow(long long *runAt)
{
    drain();
    return tail_.turnRunningNow(runAt);
}

void ClaudeSession::pollTranscript()
{
    // The new entries go out first: what follows (a delivery, a slash
    // command's bookkeeping) may read the transcript again and send newer ones.
    sendEntries(tail_.poll());
    if (usage_.is_object() && member(usage_, "cache") != tail_.cache()) {
        usage_["cache"] = tail_.cache();
        usageChanged();
    }
    // The usage limit: hit (busy until the reset), gone on, or a turn end
    // the Stop hook should have followed.
    if (tail_.limitHits() < hitMark_ || tail_.limitClears() < clearMark_ || tail_.turnEndCount() < endMark_
        || tail_.authFailures() < authMark_ || tail_.replies() < replyMark_ || tail_.apiErrors() < errorMark_) { // another file
        syncMarks();
        limited_ = nullptr;
    }
    // Claude Code waits to retry a request (or went on): a line written just
    // now sets it, history that ends in one is no news.
    if (tail_.retryChanges() != retryMark_) {
        retryMark_ = tail_.retryChanges();
        if (tail_.retry().is_object()) {
            if (freshLine(tail_.retryAt()) && state_ == "busy")
                setRetry(tail_.retry());
        } else
            clearRetry();
    }
    // A reply works: the next login problem is news again. An authentication
    // failure Claude Code wrote just now is one (an expired or revoked token
    // reads as logged in to `claude auth status`; only the API says).
    if (tail_.replies() != replyMark_) {
        replyMark_ = tail_.replies();
        rearmLogin();
    }
    if (tail_.authFailures() != authMark_) {
        authMark_ = tail_.authFailures();
        if (freshLine(tail_.authFailedAt())) {
            loginAttention("Claude Code is not logged in, or its login has expired.");
            if (state_ == "busy" && !slashPending_)
                keepForLogin(); // the turn is over (below): its prompt waits for the login
        }
    }
    // An API error line written just now ends a running turn, as StopFailure
    // does (and before it: the line is written first).
    if (tail_.apiErrors() != errorMark_) {
        errorMark_ = tail_.apiErrors();
        if (freshLine(tail_.apiErrorAt()) && state_ == "busy" && !slashPending_) {
            apiErrorEnded("transcript");
            deliver();
            changed();
        }
    }
    if (tail_.limitHits() != hitMark_) {
        hitMark_ = tail_.limitHits();
        clearMark_ = tail_.limitClears();
        if (tail_.limited().is_object() && tail_.limited().value("model", false)) {
            // A model's quota (Fable's): Claude Code does not go on by itself
            // at a reset, so the session goes idle and the app is asked once
            // to offer a model switch. A line from copied history is no news.
            if (freshLine(tail_.limitedAt())) {
                if (state_ == "busy" && !slashPending_) {
                    state_ = "idle";
                    turnOver();
                }
                stopCheck_.reset();
                // The refused request was the answer to a notification: no turn
                // starts from it (below).
                wakeMark_ = tail_.wakeTurns();
                attention("limited", tail_.limited().value("text", ""));
                changed();
            }
        } else if (tail_.limited().is_object()) {
            setLimited(tail_.limited(), unixTime(tail_.limitedAt()));
            state_ = "busy";
            stopCheck_.reset();
            attention("limited", str(limited_, "text"));
            changed();
        }
    } else if (tail_.limitClears() != clearMark_) {
        clearMark_ = tail_.limitClears();
        if (limited_.is_object()) {
            limited_ = nullptr;
            changed();
        }
    }
    if (tail_.turnEndCount() != endMark_) {
        endMark_ = tail_.turnEndCount();
        if (state_ == "busy" && !limited_.is_object() && !tail_.limited().is_object() && !slashPending_)
            stopCheck_ = Clock::now() + kStopWait;
    }
    // A background task or agent finished and Claude Code took it up: a
    // turn without UserPromptSubmit, ended by Stop as usual.
    if (tail_.wakeTurns() != wakeMark_) {
        wakeMark_ = tail_.wakeTurns();
        if (state_ == "idle") {
            state_ = "busy";
            wakeVoice();
            changed();
        }
    }
    if (slashPending_ && (localDone() > slashMark_ || (slashCompact_ && tail_.compactions() > compactMark_))) {
        slashPending_ = false;
        if (slashModel_) {
            const std::string &out = tail_.lastLocalOutput();
            host_.log(id_ + ": /model output: " + out.substr(0, 120));
            if (out.empty() || out.rfind("Set model to", 0) == 0)
                modelDone("done");
            else
                modelDone("failed", out);
        }
        if (slashEffort_) {
            const std::string &out = tail_.lastLocalOutput();
            host_.log(id_ + ": /effort output: " + out.substr(0, 120));
            if (out.empty() || out.rfind("Set effort level to", 0) == 0)
                effortDone("done");
            else
                effortDone("failed", out);
        }
        if (state_ == "busy") {
            state_ = "idle";
            deliver();
            changed();
        } else if (dialog_ == "screen") { // its picker is still open: idle once it closes
            screenFrom_ = "idle";
        }
    }
    checkClaudeQueue();
}

// The prompt in flight against Claude Code's own queue (see queuedInClaude_).
void ClaudeSession::checkClaudeQueue()
{
    if (!inFlight_ || isSlash(inFlight_->text)) {
        queuedInClaude_ = false;
        queuedUntil_.reset();
        return;
    }
    const auto plain = [](const std::string &raw) { return plainPrompt(raw); };
    const std::string sent = plain(inFlight_->text);
    // Claude Code put it into the running turn itself: no UserPromptSubmit
    // comes, this is the delivery.
    if (submitDeadline_ || queuedInClaude_) {
        const auto absorbed = tail_.takeAbsorbed();
        if (std::any_of(absorbed.begin(), absorbed.end(), [&](const std::string &q) { return !sent.empty() && plain(q) == sent; })) {
            host_.log(id_ + ": the prompt was absorbed into the running turn: taken as delivered");
            submitDeadline_.reset();
            promptVoice(inFlight_->text, &*inFlight_);
            delivered();
            changed();
            return;
        }
    }
    const auto &held = tail_.queued();
    const bool standing = !sent.empty() && std::any_of(held.begin(), held.end(), [&](const std::string &q) { return plain(q) == sent; });
    if (standing && !queuedInClaude_ && submitDeadline_) { // typed, and the Return went in
        queuedInClaude_ = true;
        submitDeadline_.reset();
        host_.log(id_ + ": the prompt stands in Claude Code's own queue: kept in flight, nothing typed after it");
        if (state_ == "idle")
            queuedUntil_ = Clock::now() + kQueuedWait;
    } else if (!standing && queuedInClaude_) { // taken up: UserPromptSubmit is due
        queuedInClaude_ = false;
        queuedUntil_.reset();
        submitDeadline_ = Clock::now() + kSubmitTimeout;
    }
}

void ClaudeSession::scanSubagents(Clock::time_point)
{
    namespace fs = std::filesystem;
    const std::string suffix = ".jsonl";
    if (transcript_.size() <= suffix.size())
        return;
    const fs::path dir = transcript_.substr(0, transcript_.size() - suffix.size()) + "/subagents";
    const auto fileNow = fs::file_time_type::clock::now();
    bool news = false;
    std::error_code ec;
    // A folder that has not changed (no agent came or went) and holds no
    // agent that runs or could come back (an ended one writes its own
    // transcript again on a resume) has nothing new.
    const auto dirTime = fs::last_write_time(dir, ec);
    const bool dirKnown = !ec;
    ec.clear();
    if (dirKnown && subagentsDirTime_ && *subagentsDirTime_ == dirTime
        && std::none_of(subagents_.begin(), subagents_.end(), [](const auto &agent) { return !agent.second.base.is_null(); }))
        return;
    subagentsDirTime_ = dirKnown && fileNow - dirTime > kSubagentsSettled ? std::optional(dirTime) : std::nullopt;
    std::set<std::string> seen;
    bool unread = false;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::directory_entry file = *it;
        const std::string name = file.path().filename().string();
        const std::string prefix = "agent-", metaSuffix = ".meta.json";
        if (name.size() <= prefix.size() + metaSuffix.size() || name.rfind(prefix, 0) != 0
            || name.compare(name.size() - metaSuffix.size(), metaSuffix.size(), metaSuffix) != 0)
            continue;
        const std::string id = name.substr(prefix.size(), name.size() - prefix.size() - metaSuffix.size());
        seen.insert(id);
        std::error_code timeError;
        const auto mtime = fs::last_write_time(file.path(), timeError);
        if (timeError)
            continue;
        auto known = subagents_.find(id);
        json entry;
        auto readAt = mtime; // the mtime the record is good for
        if (known != subagents_.end() && known->second.mtime == mtime) {
            entry = known->second.base;
        } else {
            std::ifstream in(file.path());
            const json meta = json::parse(in, nullptr, false);
            if (!meta.is_object() && fileNow - mtime < kSubagentUnwritten) {
                unread = true;
                readAt = {}; // no file has it: read again on the next scan
            }
            if (meta.is_object() && !flag(meta, "finished")) {
                const auto started = std::chrono::system_clock::now()
                    - std::chrono::duration_cast<std::chrono::system_clock::duration>(fileNow - mtime);
                entry = {{"id", id},
                         {"type", str(meta, "agentType")},
                         {"description", str(meta, "description")},
                         {"background", str(meta, "requestShape") == "background"},
                         {"startedAt", std::chrono::duration_cast<std::chrono::seconds>(started.time_since_epoch()).count()}};
            }
        }
        const json base = entry;
        // When the agent's own transcript was written last (once per scan).
        std::optional<std::pair<std::error_code, fs::file_time_type>> written;
        const auto lastWritten = [&]() -> const std::pair<std::error_code, fs::file_time_type> & {
            if (!written) {
                std::error_code logError;
                const auto moved = fs::last_write_time(dir / (prefix + id + suffix), logError);
                written.emplace(logError, moved);
            }
            return *written;
        };
        // A task notification said it ended (Claude Code writes no `finished`
        // for TaskStop); its own transcript written since means a resume.
        if (!entry.is_null()) {
            if (const auto &ended = tail_.endedTasks(); ended.count(id)) {
                const auto &[logError, moved] = lastWritten();
                if (logError || moved <= ended.at(id) + std::chrono::seconds(2))
                    entry = nullptr;
            }
        }
        if (!entry.is_null() && mtime < created_) {
            const auto &[logError, moved] = lastWritten();
            if (logError || fileNow - moved > kSubagentQuiet)
                entry = nullptr;
        }
        if (known == subagents_.end() ? !entry.is_null() : known->second.entry != entry)
            news = true;
        subagents_[id] = {readAt, entry, base};
    }
    if (unread)
        subagentsDirTime_.reset(); // the next scan must not be skipped
    // Agents whose files are gone (and finished ones of a vanished folder)
    // are dropped; a running one that vanished ends. (A folder that is gone
    // leaves nothing behind either.)
    if (!ec || ec == std::errc::no_such_file_or_directory) {
        for (auto it = subagents_.begin(); it != subagents_.end();) {
            if (seen.count(it->first)) {
                ++it;
                continue;
            }
            news = news || !it->second.entry.is_null();
            it = subagents_.erase(it);
        }
    }
    if (news)
        changed();
}

// Claude Code's name for the folder of `cwd` (2.1.358), in JavaScript:
// cwd.replace(/[^a-zA-Z0-9]/g, "-"), one dash for each UTF-16 code unit; past
// 200 of them the first 200, "-" and a hash of the whole path in base 36.
std::string ClaudeBackend::projectDir(const std::string &cwd)
{
    constexpr std::size_t kMaxName = 200;
    std::string name;
    std::uint32_t hash = 0; // h * 31 + unit over the code units, wrapping
    const auto unit = [&](std::uint32_t u) {
#ifdef _WIN32
        // pvai keeps paths with '/'; Claude Code hashes process.cwd(), which has
        // '\'. The name is the same with either, the hash is not.
        if (u == '/')
            u = '\\';
#endif
        hash = hash * 31 + u;
        name += u < 0x80 && std::isalnum(static_cast<int>(u)) ? static_cast<char>(u) : '-';
    };
    for (std::size_t i = 0; i < cwd.size();) {
        const auto lead = static_cast<unsigned char>(cwd[i]);
        const std::size_t length = lead < 0x80 ? 1 : (lead & 0xe0) == 0xc0 ? 2 : (lead & 0xf0) == 0xe0 ? 3 : (lead & 0xf8) == 0xf0 ? 4 : 0;
        std::uint32_t code = length <= 1 ? lead : lead & (0x7f >> length);
        std::size_t used = 1;
        for (; used < length && i + used < cwd.size() && (static_cast<unsigned char>(cwd[i + used]) & 0xc0) == 0x80; ++used)
            code = (code << 6) | (static_cast<unsigned char>(cwd[i + used]) & 0x3f);
        i += used;
        if (length == 0 || used < length)
            unit(0xfffd); // not UTF-8: Node reads it as this
        else if (code >= 0x10000) {
            unit(0xd800 + ((code - 0x10000) >> 10));
            unit(0xdc00 + ((code - 0x10000) & 0x3ff));
        } else {
            unit(code);
        }
    }
    const std::string projects = homeDir() + "/.claude/projects/";
    if (name.size() <= kMaxName)
        return projects + name;
    long long value = static_cast<std::int32_t>(hash);
    value = value < 0 ? -value : value;
    std::string digits;
    do {
        digits.insert(digits.begin(), "0123456789abcdefghijklmnopqrstuvwxyz"[value % 36]);
        value /= 36;
    } while (value);
    const std::string start = name.substr(0, kMaxName) + "-";
    const std::string exact = projects + start + digits;
    std::error_code ec;
    if (std::filesystem::is_directory(exact, ec))
        return exact;
    // A Claude Code that hashes the rest differently: the one folder that
    // starts like this, as its own SDK looks it up.
    std::string other;
    int found = 0;
    for (std::filesystem::directory_iterator it(projects, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().filename().string().rfind(start, 0) == 0) {
            other = it->path().generic_string();
            ++found;
        }
    return found == 1 ? other : exact;
}

// The transcripts of `cwd`, newest first, without the sessions that run.
void ClaudeBackend::conversations(const std::string &cwd, std::function<void(std::vector<Conversation>)> done)
{
    std::set<std::string> running;
    for (Session *session : host_.sessions())
        if (const auto *claude = dynamic_cast<ClaudeSession *>(session); claude && !claude->claudeSession().empty())
            running.insert(claude->claudeSession());
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
    std::map<std::filesystem::path, std::uintmax_t> sizes;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(projectDir(cwd), ec), end; !ec && it != end; it.increment(ec)) {
        const std::filesystem::directory_entry file = *it;
        if (file.path().extension() == ".jsonl" && !running.count(file.path().stem().string())) {
            std::error_code gone;
            files.emplace_back(file.last_write_time(gone), file.path());
            sizes[file.path()] = file.file_size(gone);
        }
    }
    if (titles_.size() > 5000)
        titles_.clear();
    std::sort(files.begin(), files.end(), [](const auto &x, const auto &y) { return x.first > y.first; });
    std::vector<Conversation> out;
    std::size_t scanned = 0;
    for (const auto &[time, path] : files) {
        if (out.size() >= kMaxConversations)
            break;
        // A transcript without a prompt of the owner's (only a /model, say)
        // is no conversation to go back to.
        // A title is read once per (mtime, size) of the file.
        auto &cached = titles_[path.string()];
        if (cached.size != sizes[path] || cached.mtime != time || !cached.known) {
            // Only so many files are read per call; the rest come on a later
            // one (the owner's next listing), and are not listed until then.
            if (scanned++ >= kTitleScansPerCall)
                continue;
            cached = {time, sizes[path], firstPrompt(path.string()), true};
        }
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::file_clock::to_sys(time).time_since_epoch());
        addConversation(out, path.stem().string(), cached.title, seconds.count());
    }
    done(std::move(out));
}

// The transcript and what Claude Code keeps beside it under the same id
// (a folder with subagents' transcripts and tool results); a running
// session's conversation stays.
void ClaudeBackend::forget(const std::string &cwd, const std::string &id, std::function<void(const std::string &)> done)
{
    if (!goodConversationId(id))
        return done("unknown-conversation");
    for (Session *session : host_.sessions())
        if (const auto *claude = dynamic_cast<ClaudeSession *>(session); claude && claude->claudeSession() == id)
            return done("running");
    const std::filesystem::path dir = projectDir(cwd);
    const std::filesystem::path transcript = dir / (id + ".jsonl");
    std::error_code ec;
    if (!std::filesystem::is_regular_file(transcript, ec))
        return done("unknown-conversation");
    if (!std::filesystem::remove(transcript, ec) || ec)
        return done("failed");
    const std::filesystem::path beside = dir / id;
    if (std::filesystem::is_directory(std::filesystem::symlink_status(beside, ec)))
        std::filesystem::remove_all(beside, ec);
    host_.log("conversation " + id + " in " + cwd + " deleted");
    done({});
}

// `pvai run --detached`, which registers like any other wrapper.
json ClaudeBackend::claudeModes()
{
    return json::array({{{"id", "default"}, {"name", "Ask"}},
                        {{"id", "acceptEdits"}, {"name", "Accept edits"}},
                        {{"id", "plan"}, {"name", "Plan"}},
                        {{"id", "auto"}, {"name", "Auto"}},
                        {{"id", "bypassPermissions"}, {"name", "Bypass"}}});
}

json ClaudeBackend::modes() const
{
    return claudeModes();
}

namespace {

// {"loggedIn": true, ...} from `claude auth status --json`, or null.
json loggedInIn(const std::string &output)
{
    const json status = json::parse(output.substr(std::min(output.find('{'), output.size())), nullptr, false);
    return status.is_object() && status.contains("loggedIn") && status["loggedIn"].is_boolean() ? status["loggedIn"] : json();
}

// The account's name: the `email` of `claude auth status --json` (there only for
// an account login, not for a token in the environment), else null.
json accountIn(const std::string &output)
{
    const json status = json::parse(output.substr(std::min(output.find('{'), output.size())), nullptr, false);
    return status.is_object() && status.contains("email") && status["email"].is_string() && !status["email"].get<std::string>().empty()
        ? status["email"]
        : json();
}

} // namespace

// `claude auth status --json` WITHOUT the stored token decides whether the
// fallback token is used (on a Mac a broken Keychain makes exactly this call
// prompt, so it runs only where the daemon checks the login anyway: at its
// start, on a hello with old versions, after a login and a logout): logged in
// by the account, no token; not logged in and a token stored, the fallback is
// active (marker file for `pvai run`) and the status is read again with the
// token. A CLAUDE_CODE_OAUTH_TOKEN in the daemon's own environment is left
// alone and decides everything: no fallback. Claude Code does not check a
// token against the server: any value reads as logged in.
void ClaudeBackend::refreshLogin(std::function<void(bool changed)> done)
{
    const std::string bin = binary();
    if (bin.empty())
        return done(false);
    const std::string before = loginMethod();
    const json was = loggedIn_, wasName = accountName_;
    auto finish = [this, done, before, was, wasName] { done(loggedIn_ != was || loginMethod() != before || accountName_ != wasName); };
    host_.runProcess({bin, "auth", "status", "--json"}, std::chrono::seconds(30), [this, bin, finish](int, const std::string &output) {
        const json now = loggedInIn(output);
        loggedIn_ = now;
        // The name is the account's: none while a token is in effect. An unreadable answer leaves it.
        if (now.is_boolean())
            accountName_ = now == json(true) && !inheritedClaudeToken() ? accountIn(output) : json();
        account_ = now.is_boolean() ? std::optional<bool>(now.get<bool>()) : std::nullopt;
        if (inheritedClaudeToken() || now == json(true) || !account_) {
            // The environment's token or the account: no fallback. An unknown
            // answer leaves the decision as it was.
            if (now == json(true) || inheritedClaudeToken()) {
                fallback_ = false;
                setClaudeTokenMarker(false);
            }
            return finish();
        }
        if (readClaudeToken().empty()) {
            fallback_ = false;
            setClaudeTokenMarker(false);
            return finish();
        }
        fallback_ = true;
        setClaudeTokenMarker(true);
        statusWithToken(finish);
    });
}

void ClaudeBackend::statusWithToken(std::function<void()> done)
{
    const std::string bin = binary();
    const std::string token = readClaudeToken();
    if (bin.empty() || token.empty())
        return done();
    host_.runProcess({bin, "auth", "status", "--json"}, std::chrono::seconds(30), [this, done](int, const std::string &output) {
        loggedIn_ = loggedInIn(output);
        accountName_ = nullptr; // the token is in effect: no account name
        done();
    }, {{kEnvClaudeToken, token}});
}

// `set-token` stored a token. With the account logged in (or a token of the
// environment) it stays on standby and nothing runs. When the cached decision
// says the account login is missing the fallback becomes active and the
// status is read with the token only; no status without it runs here.
void ClaudeBackend::tokenStored(std::function<void()> done)
{
    if (inheritedClaudeToken() || account_ != std::optional<bool>(false))
        return done();
    fallback_ = true;
    setClaudeTokenMarker(true);
    statusWithToken(std::move(done));
}

// Logout: the token, the marker and the decision are gone.
void ClaudeBackend::dropToken()
{
    removeClaudeToken();
    setClaudeTokenMarker(false);
    fallback_ = false;
    account_.reset();
}

std::string ClaudeBackend::loginMethod() const
{
    if (inheritedClaudeToken() || fallback_)
        return "token";
    return account_ == std::optional<bool>(false) ? "none" : "account";
}

json ClaudeBackend::describe() const
{
    json entry = Backend::describe();
    entry["loginMethod"] = loginMethod();
    entry["tokenStored"] = !readClaudeToken().empty();
    return entry;
}

std::string ClaudeBackend::binary() const
{
    return claudeBinary();
}

std::string ClaudeBackend::startProblem(const StartRequest &request) const
{
    if (!request.resume.empty()) {
        struct stat st;
        if (!goodConversationId(request.resume)
            || ::stat((projectDir(request.cwd) + "/" + request.resume + ".jsonl").c_str(), &st) != 0)
            return "unknown-conversation";
    }
    if (binary().empty())
        return "not-installed";
    // Known not to be logged in (the decision cached from `auth status`), and
    // no token to fall back on: the session would only show "Not logged in".
    // Never a status run here (on a Mac with a damaged Keychain that call
    // prompts); unknown starts as before.
    if (loggedIn_ == json(false) && !fallback_ && !inheritedClaudeToken() && readClaudeToken().empty())
        return "not-logged-in";
    return {};
}

void ClaudeBackend::start(const StartRequest &request, Started done)
{
    if (const std::string problem = startProblem(request); !problem.empty())
        return done({}, problem);
    // The found program by its path: the daemon's PATH (started over ssh or
    // by a service) need not hold ~/.local/bin, where the app installs it.
    const std::string bin = binary();
    // Once per daemon run, before the first session: Claude Code trusts the
    // inbox folder (src/inbox_trust.h), so that no session asks "Adding a new
    // directory". A failure only means the sessions ask as before.
    if (!trustTried_ && !inboxTrustDisabled()) {
        trustTried_ = true;
        if (inboxTrusted()) {
            // Covered already (the folder or an ancestor): nothing to do.
        } else if (const std::string why = trustSkipReason(inboxRoot(), homeDir()); !why.empty()) {
            host_.log("inbox trust skipped: " + why);
        } else {
            host_.runProcess({selfExe(), "trust-inbox"}, std::chrono::seconds(40), [this, request, done, bin](int, const std::string &output) {
                host_.log("inbox trust: " + trim(output.substr(0, 300), " \r\n"));
                launch(bin, request, done);
            });
            return;
        }
    }
    launch(bin, request, std::move(done));
}

void ClaudeBackend::launch(const std::string &bin, const StartRequest &request, Started done)
{
    const std::string id = request.id.empty() ? host_.newSessionId() : request.id;
    std::vector<std::string> argv = {selfExe(), "run", "--detached", "--id", id};
    if (!request.label.empty()) {
        argv.push_back("--name");
        argv.push_back(request.label);
    }
    argv.push_back("--");
    argv.push_back(bin);
    if (!request.resume.empty()) {
        argv.push_back("--resume");
        argv.push_back(request.resume);
    }
    argv.insert(argv.end(), request.args.begin(), request.args.end());
    spawnDetached(request.cwd, argv);
    done(id, {});
}

std::unique_ptr<ClaudeSession> ClaudeBackend::attach(Conn &wrapper, const json &registration)
{
    if (flag(registration, "detached"))
        return std::make_unique<DetachedClaudeSession>(host_, wrapper, registration);
    return std::make_unique<TerminalClaudeSession>(host_, wrapper, registration);
}

} // namespace pvai
