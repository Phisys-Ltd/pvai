#include "codex_backend.h"

#include "backend_util.h"
#include "files.h"
#include "transcript.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "sys.h"

namespace pvai {

namespace {

constexpr auto kRescan = std::chrono::seconds(15);
// Approvals that may wait behind the one on screen.
constexpr std::size_t kMaxQueuedRequests = 16;

// The context of a thread the daemon did not see run: the last token count
// in its rollout file (Codex's own format, read from the end), or null.
json rolloutContext(const std::string &path)
{
    if (path.empty())
        return nullptr;
    // From the end, in growing steps: the last token count is usually near it.
    std::string found;
    for (std::size_t window = 256 * 1024; window <= 4 * 1024 * 1024 && found.empty(); window *= 4) {
        bool truncated = false;
        const std::string data = readTailWindow(path, window, false, &truncated);
        const auto hit = data.rfind("\"token_count\"");
        if (hit != std::string::npos) {
            const auto begin = data.rfind('\n', hit);
            // A line cut by the window's start is read from a longer one.
            if (begin != std::string::npos || !truncated) {
                const auto end = data.find('\n', hit);
                const auto lineStart = begin == std::string::npos ? 0 : begin + 1;
                found = data.substr(lineStart, end == std::string::npos ? std::string::npos : end - lineStart);
            }
        }
        if (!truncated)
            break;
    }
    const json event = json::parse(found, nullptr, false);
    if (!event.is_object())
        return nullptr;
    const json info = member(member(event, "payload"), "info");
    if (!info.is_object())
        return nullptr;
    return contextOf(integer(member(info, "last_token_usage"), "total_tokens"), member(info, "model_context_window"));
}

// A thread's status as a session state and dialog.
std::pair<std::string, std::string> stateOf(const json &status)
{
    const std::string type = str(status, "type");
    if (type != "active")
        return {"idle", ""};
    if (status.contains("activeFlags") && status["activeFlags"].is_array())
        for (const auto &flag : status["activeFlags"]) {
            if (flag == "waitingOnApproval")
                return {"waiting", "permission"};
            if (flag == "waitingOnUserInput")
                return {"waiting", "question"};
        }
    return {"busy", ""};
}

// The approvals a thread asks its client for: the session's dialog kind, or
// empty for requests that are not the owner's to answer.
std::string dialogOf(const std::string &method)
{
    if (method == "item/commandExecution/requestApproval" || method == "item/fileChange/requestApproval"
        || method == "item/permissions/requestApproval" || method == "applyPatchApproval" || method == "execCommandApproval")
        return "permission";
    if (method == "item/tool/requestUserInput" || method == "mcpServer/elicitation/request")
        return "question";
    return {};
}

// A blocking question's `questions` in the shape of Claude's: question,
// header, multiSelect (never), options [{label, description}]; plus Codex's
// own id (the key of its answer), isOther (free text allowed) and isSecret.
json questionsOfRequest(const json &params)
{
    json out = json::array();
    if (!params.contains("questions") || !params["questions"].is_array())
        return out;
    for (const auto &question : params["questions"]) {
        json options = json::array();
        const json given = member(question, "options");
        if (given.is_array())
            for (const auto &option : given)
                options.push_back({{"label", str(option, "label")}, {"description", str(option, "description")}});
        out.push_back({{"question", str(question, "question")}, {"header", str(question, "header")}, {"multiSelect", false},
                       {"options", options}, {"id", str(question, "id")}, {"isOther", flag(question, "isOther")},
                       {"isSecret", flag(question, "isSecret")}});
    }
    return out;
}

// An async question (an agentMessage's `questions`: title and plain option
// strings) in the same shape. Free text is always allowed: nobody waits.
json questionsOfAsync(const json &questions)
{
    json out = json::array();
    if (!questions.is_array())
        return out;
    for (const auto &question : questions) {
        json options = json::array();
        const json given = member(question, "options");
        if (given.is_array())
            for (const auto &option : given)
                if (option.is_string())
                    options.push_back({{"label", option.get<std::string>()}, {"description", ""}});
        out.push_back({{"question", str(question, "title")}, {"header", ""}, {"multiSelect", false}, {"options", options}, {"isOther", true}});
    }
    return out;
}

// `dialogInfo` for an approval or a question: the command, the files of a
// patch, the permissions asked for, the questions.
json infoOf(const std::string &method, const json &params)
{
    const std::string reason = str(params, "reason");
    if (method == "item/commandExecution/requestApproval")
        return dialogInfo("shell", str(params, "command"), reason);
    if (method == "execCommandApproval") {
        std::string command;
        if (params.contains("command") && params["command"].is_array())
            for (const auto &part : params["command"])
                if (part.is_string())
                    command += (command.empty() ? "" : " ") + part.get<std::string>();
        return dialogInfo("shell", command, reason);
    }
    if (method == "applyPatchApproval") {
        std::string paths;
        if (params.contains("fileChanges") && params["fileChanges"].is_object())
            for (const auto &[path, change] : params["fileChanges"].items())
                paths += (paths.empty() ? "" : "\n") + path;
        return dialogInfo("edit", paths, reason);
    }
    if (method == "item/permissions/requestApproval")
        return dialogInfo("permissions", member(params, "permissions").dump(), reason);
    if (method == "item/tool/requestUserInput") {
        json info = dialogInfo("", questionOf(params), "");
        info["questions"] = questionsOfRequest(params);
        info["current"] = 0;
        return info;
    }
    return dialogInfo("", "", str(params, "message"));
}

// What answers an approval: allow is its first choice, deny refuses it and
// ends the turn. Null when deny is an error reply instead.
json decision(const std::string &method, const json &params, bool allow, const json &have = json::object())
{
    if (method == "item/commandExecution/requestApproval" || method == "item/fileChange/requestApproval")
        return {{"decision", allow ? "accept" : "cancel"}};
    if (method == "applyPatchApproval" || method == "execCommandApproval")
        return {{"decision", allow ? "approved" : "abort"}};
    if (method == "mcpServer/elicitation/request")
        return {{"action", allow ? "accept" : "cancel"}};
    if (!allow)
        return nullptr;
    if (method == "item/permissions/requestApproval") {
        json granted = member(params, "permissions");
        return {{"permissions", granted.is_object() ? std::move(granted) : json::object()}, {"scope", "turn"}};
    }
    // A question: what the owner picked, else the first option of each.
    json answers = have.is_object() ? have : json::object();
    if (params.contains("questions") && params["questions"].is_array())
        for (const auto &question : params["questions"]) {
            if (answers.contains(str(question, "id")))
                continue;
            const json options = member(question, "options");
            json picked = json::array();
            if (options.is_array() && !options.empty())
                picked.push_back(str(options[0], "label"));
            answers[str(question, "id")] = {{"answers", picked}};
        }
    return {{"answers", answers}};
}

// What a `willRetry` error says about the retry. Codex sends the attempt only
// in the message ("Reconnecting... 2/5", parsed here), the status in
// codexErrorInfo (responseStreamDisconnected.httpStatusCode) and the provider's
// words in additionalDetails. The delay is in no field (only in Codex's log),
// so `at` stays out.
json retryOf(const json &error)
{
    json retry = json::object();
    const std::string message = str(error, "message");
    const auto dots = message.find("... ");
    if (dots != std::string::npos) {
        int attempt = 0, of = 0;
        if (std::sscanf(message.c_str() + dots + 4, "%d/%d", &attempt, &of) == 2 && attempt > 0 && of > 0) {
            retry["attempt"] = attempt;
            retry["of"] = of;
        }
    }
    const json info = member(error, "codexErrorInfo");
    if (info.is_object())
        for (const auto &[name, detail] : info.items())
            if (detail.is_object() && detail.contains("httpStatusCode") && detail["httpStatusCode"].is_number_integer())
                retry["status"] = detail["httpStatusCode"];
    std::string text = str(error, "additionalDetails");
    if (text.empty())
        text = message;
    if (text.size() > 200) {
        size_t cut = 200;
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80)
            --cut;
        text.resize(cut);
    }
    if (!text.empty())
        retry["text"] = text;
    return retry;
}

// A login problem in a failure Codex reports: its codexErrorInfo (`unauthorized`,
// or a connection variant such as {"httpConnectionFailed": {"httpStatusCode":
// 401}}), else a "401 Unauthorized" in the failure's own message. Anything else
// (a model the account may not use, a limit, a bad request) is an ordinary error.
bool authFailure(const json &info, const std::string &message)
{
    if (info.is_string() && info.get<std::string>() == "unauthorized")
        return true;
    if (info.is_object())
        for (const auto &[name, detail] : info.items())
            if (detail.is_object() && detail.contains("httpStatusCode") && detail["httpStatusCode"] == 401)
                return true;
    std::string lower = message;
    for (char &c : lower)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return lower.find("401 unauthorized") != std::string::npos;
}

// The app server's version from its user agent, "name/1.2.3 (...)".
std::string agentVersion(const std::string &userAgent)
{
    const auto slash = userAgent.find('/');
    if (slash == std::string::npos)
        return {};
    const auto end = userAgent.find_first_of(" ;()", slash + 1);
    return userAgent.substr(slash + 1, end == std::string::npos ? std::string::npos : end - slash - 1);
}

} // namespace

// ---- CodexSession ----

CodexSession::CodexSession(Host &host, CodexBackend &backend, const json &thread, bool detached)
    : BufferedSession(host, str(thread, "id"), str(thread, "cwd"), {})
    , backend_(backend)
    , detached_(detached)
{
    std::tie(state_, dialog_) = stateOf(member(thread, "status"));
    usage_ = {{"model", member(thread, "model")},
              {"context", nullptr},
              {"fiveHour", backend.limits()["fiveHour"]},
              {"sevenDay", backend.limits()["sevenDay"]},
              {"resets", backend.limits()["resets"]},
              {"costUsd", nullptr},
              {"version", backend.serverVersion().empty() ? json() : json(backend.serverVersion())}};
    if (const json context = rolloutContext(str(thread, "path")); !context.is_null())
        usage_["context"] = context;
    else
        usage_["context"] = contextOf(0, nullptr);
}

bool CodexSession::canSubmit() const
{
    return backend_.ready();
}

void CodexSession::submit(const Prompt &prompt)
{
    // Pictures go in as localImage items, other uploaded files as paths after the text.
    std::vector<std::string> pictures, others;
    for (const auto &path : prompt.files)
        (isImagePath(path) ? pictures : others).push_back(path);
    const std::string text = (prompt.voice ? kMicMark : "") + withFiles(prompt.text, others);
    if (prompt.text.rfind(kContinuationPrefix, 0) != 0)
        dropFinished(); // this turn gets the results
    state_ = "busy";
    turnPending_ = true;
    turnStartAnswered_ = false;
    promptVoice(text, &prompt);
    const std::string id = id_;
    Host &host = host_;
    // Codex's slash commands live in its TUI; /compact has a call of its own
    // and runs as a turn like a prompt.
    const bool compact = prompt.text == "/compact";
    json params = json{{"threadId", id}};
    if (!compact) {
        json input = json::array();
        if (!text.empty() || pictures.empty())
            input.push_back({{"type", "text"}, {"text", text}, {"text_elements", json::array()}});
        for (const auto &path : pictures)
            input.push_back({{"type", "localImage"}, {"path", path}});
        params["input"] = input;
    }
    // A mode or model set since the last turn: it holds for this one and
    // the ones after.
    if (!compact && !approval_.empty()) {
        params["approvalPolicy"] = approval_;
        approval_.clear();
    }
    if (!compact && !sandbox_.is_null()) {
        params["sandboxPolicy"] = sandbox_;
        sandbox_ = nullptr;
    }
    if (!compact && !model_.empty()) {
        params["model"] = model_;
        model_.clear();
    }
    if (!compact && !nextEffort_.empty()) {
        params["effort"] = nextEffort_;
        nextEffort_.clear();
    }
    backend_.call(compact ? "thread/compact/start" : "turn/start", params,
                  [&host, id, text](const json &result, const json &error) {
                      auto *self = sessionAs<CodexSession>(host, id);
                      if (!self)
                          return;
                      if (error.is_null()) {
                          self->turnStartAnswered(str(member(result, "turn"), "id"));
                          return;
                      }
                      // Refused: the prompt never became a turn. It goes into the
                      // history with the reason, so that it is not lost silently.
                      self->turnPending_ = false;
                      const std::string message = str(error, "message");
                      const json data = member(error, "data");
                      const json info = data.is_object() ? member(data, "codexErrorInfo") : json();
                      self->host_.log(id + ": codex rejected the turn: " + (message.empty() ? error.dump() : message));
                      self->pushEntries({{{"kind", "prompt"}, {"text", cut(text, kMaxText)}, {"id", "p" + randomHex(6)}, {"time", nowIso()}}});
                      self->failTurn("", message, authFailure(info, message));
                      if (self->turnId_.empty())
                          self->state_ = "idle";
                      self->deliver();
                      self->changed();
                  });
}

// turn/start (or thread/compact/start) was accepted. From here on an idle
// status of the thread is the truth, and the turn it made can be named.
void CodexSession::turnStartAnswered(const std::string &turn)
{
    if (!turnPending_)
        return; // turn/started came first and took over
    turnStartAnswered_ = true;
    if (turn.empty())
        return; // no id in the answer: turn/started or an idle status settles it
    if (turn == endedTurn_ || turn == failedTurn_) {
        // Codex appended the prompt to a turn that had ended already (an
        // `error` came before its turn/completed): no turn/started will follow.
        host_.log(id_ + ": the prompt went into the ended turn " + turn + ", not busy");
        turnPending_ = false;
        if (turnId_.empty()) {
            state_ = "idle";
            dialog_.clear();
            deliver();
        }
        changed();
        return;
    }
    // A turn of its own, turn/started is late: the stop button can reach it.
    turnPending_ = false;
    if (turnId_.empty())
        turnId_ = turn;
    changed();
}

void CodexSession::failTurn(const std::string &turn, const std::string &message, bool login)
{
    failedTurn_ = turn;
    failure("Codex", message, login);
}

void CodexSession::finishTurn()
{
    retry_ = nullptr; // changed() below tells the apps
    turnId_.clear();
    request_ = nullptr;
    queued_.clear();
    outputs_.clear();
    files_.clear();
    answer_.clear();
    if (!turnPending_) {
        state_ = "idle";
        dialog_.clear();
        deliver();
    }
    changed();
    backend_.turnEnded(id_);
    maybeContinue();
}

// Continuation of a thread whose subagents finished while it was idle.
//
// Codex puts a finished subagent's result into the parent's context and does
// not start a turn (trigger_turn=false), so pvai starts one. The rule:
//  - children_ holds the subagents this thread spawned that are not consumed
//    yet. A child gets in when its spawnAgent item (collabAgentToolCall)
//    names it, when its thread/started arrives, when it goes from idle to
//    working again, or when a rescan other than the first after (re)connect
//    finds it new (v2 children come in no thread/started; a child found
//    already finished counts as finished at once).
//  - A child that finishes (status leaves active, its turn completes, it
//    closes) while this thread has a turn running, is waiting for an owner
//    dialog, or has a prompt in flight, is consumed by that turn (Codex
//    hands the result to the running turn, e.g. one that called wait): it is
//    just dropped. Nothing is started later for it.
//  - A child that finishes while the thread is idle is `finished`. At once,
//    or as soon as the thread is idle with no dialog, no queued prompt and no
//    draft, all finished children are removed and ONE turn starts with a
//    fixed "[pvai] ..." input (several children share one turn).
//  - An owner prompt (any non-continuation turn/start) or any turn/started
//    clears the finished ones: that turn gets their results.
//  - A continuation's own end starts nothing: its children are gone from the
//    set; only children it spawned itself and that finish later count.
//  - A turn that ends interrupted or failed drops the finished ones.
//  - A reconnect or restart forgets everything (no triggers invented): the
//    first rescan after it finds children, but waits for none of them.
void CodexSession::dropFinished()
{
    for (auto it = children_.begin(); it != children_.end();)
        it = it->second.finished ? children_.erase(it) : std::next(it);
}

// The parent's turn spawned subagents: a collabAgentToolCall item of tool
// spawnAgent names them in receiverThreadIds (empty in item/started until the
// thread exists, set in item/completed). A v2 child never comes in a
// thread/started, so this is the signal that makes it waited for.
void CodexSession::spawnedBy(const json &item)
{
    if (str(item, "type") != "collabAgentToolCall" || str(item, "tool") != "spawnAgent")
        return;
    const json receivers = member(item, "receiverThreadIds");
    if (!receivers.is_array())
        return;
    for (const auto &receiver : receivers)
        if (receiver.is_string())
            backend_.spawned(id_, receiver.get<std::string>());
}

void CodexSession::childWorking(const std::string &child, const std::string &name)
{
    Child &entry = children_[child];
    entry.finished = false;
    if (!name.empty())
        entry.name = name;
}

void CodexSession::childDone(const std::string &child)
{
    const auto it = children_.find(child);
    if (it == children_.end())
        return;
    if (state_ != "idle" || turnPending_ || !turnId_.empty()) {
        children_.erase(it); // consumed by the turn that runs
        return;
    }
    it->second.finished = true;
    // The backend calls maybeContinue once per batch of messages, so children
    // that finish together share one turn.
}

void CodexSession::maybeContinue()
{
    if (ended() || state_ != "idle" || turnPending_ || !turnId_.empty() || !dialog_.empty() || !request_.is_null()
        || !async_.is_null() || draft_ || held_ || !queue_.empty() || !canSubmit())
        return;
    std::string names;
    int count = 0;
    for (auto it = children_.begin(); it != children_.end();) {
        if (!it->second.finished) {
            ++it;
            continue;
        }
        names += (count++ ? ", " : "") + (it->second.name.empty() ? it->first : it->second.name);
        it = children_.erase(it);
    }
    if (!count)
        return;
    Prompt prompt;
    prompt.agent = true; // not the owner acting
    prompt.text = std::string(kContinuationPrefix) + (count == 1 ? "Subagent " : "Subagents ") + names
        + (count == 1 ? " finished. Its result is" : " finished. Their results are") + " in your context; continue with "
        + (count == 1 ? "it." : "them.");
    host_.log(id_ + ": subagent(s) finished while idle, starting a turn: " + names);
    this->prompt(prompt);
}

std::string CodexSession::answer(const std::string &choice)
{
    if (request_.is_null() && !async_.is_null())
        return answerAsync(choice);
    if (request_.is_null())
        return "no-dialog";
    if (str(request_, "method") == "item/tool/requestUserInput" && (choice.rfind("option:", 0) == 0 || choice.rfind("text:", 0) == 0))
        return answerQuestion(choice);
    if (choice != "allow" && choice != "deny")
        return "bad-choice";
    reply(choice == "allow");
    changed();
    return {};
}

// What the owner picks or types for the current question of a blocking
// `requestUserInput`: kept by question id; after the last the reply goes out.
std::string CodexSession::answerQuestion(const std::string &choice)
{
    const json questions = member(dialogInfo_, "questions");
    const int current = dialogInfo_.value("current", 0);
    if (!questions.is_array() || current < 0 || current >= static_cast<int>(questions.size()))
        return "bad-choice";
    const json &question = questions[static_cast<std::size_t>(current)];
    std::string picked;
    if (choice.rfind("option:", 0) == 0) {
        const std::string number = choice.substr(7);
        const int options = static_cast<int>(question["options"].size());
        if (number.empty() || number.size() > 2 || number.find_first_not_of("0123456789") != std::string::npos)
            return "bad-choice";
        const int n = std::stoi(number);
        if (n < 1 || n > options)
            return "bad-choice";
        picked = question["options"][static_cast<std::size_t>(n - 1)].value("label", "");
    } else {
        picked = choice.substr(5);
        if (picked.empty() || picked.size() > 2000)
            return "bad-choice";
        if (!question.value("isOther", false) && !question["options"].empty())
            return "not-supported";
    }
    if (!collected_.is_object())
        collected_ = json::object();
    collected_[question.value("id", "")] = {{"answers", json::array({picked})}};
    if (current + 1 < static_cast<int>(questions.size())) {
        dialogInfo_["current"] = current + 1;
        changed();
        return {};
    }
    const json request = request_;
    request_ = nullptr;
    const json answers = collected_;
    collected_ = json::object();
    backend_.respond(request["id"], {{"answers", answers}});
    nextRequest();
    changed();
    return {};
}

// A question Codex asked without waiting (an async agent message): the
// answer goes to the thread as an ordinary prompt, one line per question.
std::string CodexSession::answerAsync(const std::string &choice)
{
    if (choice == "deny") {
        async_ = nullptr;
        asyncAnswers_.clear();
        changed();
        maybeContinue();
        return {};
    }
    const json questions = member(async_, "questions");
    const int current = async_.value("current", 0);
    if (!questions.is_array() || current < 0 || current >= static_cast<int>(questions.size()))
        return "bad-choice";
    const json &question = questions[static_cast<std::size_t>(current)];
    std::string picked;
    if (choice == "allow" || choice.rfind("option:", 0) == 0) {
        const std::string number = choice == "allow" ? "1" : choice.substr(7);
        const int options = static_cast<int>(question["options"].size());
        if (number.empty() || number.size() > 2 || number.find_first_not_of("0123456789") != std::string::npos)
            return "bad-choice";
        const int n = std::stoi(number);
        if (n < 1 || n > options)
            return "bad-choice";
        picked = question["options"][static_cast<std::size_t>(n - 1)].value("label", "");
    } else if (choice.rfind("text:", 0) == 0) {
        picked = choice.substr(5);
        if (picked.empty() || picked.size() > 2000)
            return "bad-choice";
    } else {
        return "bad-choice";
    }
    asyncAnswers_.push_back("Answer to your question \"" + question.value("question", "") + "\": " + picked);
    if (current + 1 < static_cast<int>(questions.size())) {
        async_["current"] = current + 1;
        changed();
        return {};
    }
    std::string text;
    for (const auto &line : asyncAnswers_)
        text += (text.empty() ? "" : "\n") + line;
    async_ = nullptr; // closed before the prompt: its own hook would close it too
    asyncAnswers_.clear();
    Prompt prompt;
    prompt.text = text;
    this->prompt(prompt);
    return {};
}

void CodexSession::promptAccepted(const Prompt &)
{
    if (async_.is_null())
        return;
    async_ = nullptr;
    asyncAnswers_.clear();
}

void CodexSession::reply(bool allow)
{
    const json request = request_;
    request_ = nullptr;
    const json result = decision(str(request, "method"), member(request, "params"), allow, collected_);
    collected_ = json::object();
    if (result.is_null()) {
        backend_.respondError(request["id"], -32000, "declined by the owner");
        // A refusal ends the turn: the approvals waiting behind it with it.
        for (const auto &waiting : queued_)
            backend_.respondError(waiting["id"], -32000, "declined by the owner");
        queued_.clear();
        if (!turnId_.empty())
            backend_.call("turn/interrupt", {{"threadId", id_}, {"turnId", turnId_}});
    } else {
        backend_.respond(request["id"], result);
    }
    nextRequest();
}

namespace {

// Codex's three permission presets (as its /permissions picker): approval
// policy and sandbox together.
struct CodexPreset {
    const char *id, *name, *approval, *sandbox;
};
constexpr CodexPreset kCodexPresets[] = {
    {"read-only", "Read only", "on-request", "readOnly"},
    {"auto", "Auto", "on-request", "workspaceWrite"},
    {"full-access", "Full access", "never", "dangerFullAccess"},
};

} // namespace

void CodexSession::setSettings(const json &approval, const json &sandbox, const json &model, const json &effort)
{
    // Another combination (a granular policy, untrusted, an external
    // sandbox) is none of the presets: no mode.
    json mode;
    const std::string type = sandbox.is_object() ? str(sandbox, "type") : "";
    for (const auto &preset : kCodexPresets)
        if (approval.is_string() && approval.get<std::string>() == preset.approval && type == preset.sandbox)
            mode = preset.id;
    if (!sandbox.is_object() && approval.is_string()) // no sandbox in the answer: keep what we know
        mode = mode_;
    if (mode != mode_) {
        mode_ = mode;
        changed();
    }
    if (model.is_string())
        noteModel(model.get<std::string>());
    if (effort.is_string())
        noteEffort(effort);
}

// A preset goes with the next turn/start, approval policy and sandbox
// together; the app server keeps them from there on.
std::string CodexSession::setMode(const std::string &mode, const json &ref)
{
    for (const auto &preset : kCodexPresets) {
        if (mode != preset.id)
            continue;
        approval_ = preset.approval;
        sandbox_ = {{"type", preset.sandbox}};
        mode_ = mode;
        changed();
        modeEvent(ref, "done");
        return {};
    }
    return "unknown-mode";
}

// The model goes with the next turn/start and holds from there.
std::string CodexSession::setModel(const std::string &model, const json &ref)
{
    model_ = model;
    noteModel(model);
    modelEvent(ref, model, "done");
    return {};
}

// The reasoning effort goes with the next turn/start as well.
std::string CodexSession::setEffort(const std::string &effort, const json &ref)
{
    nextEffort_ = effort;
    noteEffort(effort);
    effortEvent(ref, effort, "done");
    return {};
}

bool CodexSession::stoppable() const
{
    return detached_ || !backend_.heldByTui(id_);
}

// A thread the daemon started is archived: unsubscribing would leave it
// loaded in the app server for good; archived, it is unloaded and kept in
// Codex's history, where `start.resume` finds it (a thread without a turn
// cannot be archived: it is only left). Another client's thread that no
// `pvai codex` TUI holds is only let go of: it stays in `codex resume`.
json CodexSession::describe() const
{
    json entry = Session::describe();
    entry["subagents"] = backend_.subagentsOf(id_);
    // An async question is a card without a waiting state.
    if (dialog_.empty() && !async_.is_null()) {
        entry["dialog"] = "question";
        entry["dialogInfo"] = async_;
    }
    return entry;
}

std::string CodexSession::stop()
{
    if (!detached_) {
        if (backend_.heldByTui(id_))
            return "not-detached";
        backend_.release(id_);
        end();
        return {};
    }
    CodexBackend &backend = backend_;
    const std::string id = id_;
    backend.call("thread/archive", {{"threadId", id}}, [&backend, id](const json &, const json &error) {
        if (!error.is_null())
            backend.call("thread/unsubscribe", {{"threadId", id}});
    });
    backend.markStopped(id);
    end();
    return {};
}

void CodexSession::interrupt()
{
    retry_ = nullptr; // changed() at the end tells the apps
    host_.log(id_ + ": interrupt from the app (state " + state_ + (turnPending_ ? ", a turn/start in flight" : "") + ")");
    if (!request_.is_null())
        reply(false);
    if (!turnId_.empty())
        backend_.call("turn/interrupt", {{"threadId", id_}, {"turnId", turnId_}});
    else if (state_ == "busy" || turnPending_) {
        // No turn to stop, yet busy: the state is stale (a turn/start that
        // never became a turn). Give it up here.
        turnPending_ = false;
        state_ = "idle";
        dialog_.clear();
        deliver();
    }
    changed();
}

// thread/items/list, newest first: what came before the daemon saw it.
void CodexSession::setOlderItems(const json &data)
{
    std::deque<json> older;
    for (auto entry = data.rbegin(); entry != data.rend(); ++entry)
        for (auto &e : entries(member(*entry, "item"), integer(*entry, "completedAtMs", integer(*entry, "startedAtMs", 0))))
            older.push_back(std::move(e));
    // What arrived live meanwhile is newer.
    older.insert(older.end(), entries_.begin(), entries_.end());
    entries_ = std::move(older);
    trimEntries();
    historyReset();
}

void CodexSession::setLimits(const json &limits)
{
    usage_["fiveHour"] = limits["fiveHour"];
    usage_["sevenDay"] = limits["sevenDay"];
    usage_["resets"] = limits["resets"];
    usageChanged();
}

// Redeems a rate-limit reset credit of the account (`creditId`: that one,
// empty: the app server's pick); the outcome follows as a `usageReset` event.
std::string CodexSession::usageReset(const std::string &creditId, const json &ref)
{
    if (!backend_.ready())
        return "not-ready";
    backend_.redeemReset(creditId, [this, ref](const std::string &outcome, const std::string &error) {
        json event = {{"type", "usageReset"}, {"ref", ref}, {"session", id_}, {"state", error.empty() ? "done" : "failed"}};
        if (error.empty())
            event["outcome"] = outcome;
        else
            event["error"] = error;
        host_.broadcast(event);
    });
    return {};
}

// An item as protocol entries.
std::vector<json> CodexSession::entries(const json &item, long long ms)
{
    std::vector<json> out;
    const std::string type = str(item, "type"), id = str(item, "id");
    const json base = {{"id", id}, {"time", isoTime(ms)}};
    auto emit = [&](json entry, const std::string &suffix = {}) {
        entry.update(base);
        if (!suffix.empty())
            entry["id"] = id + suffix;
        out.push_back(std::move(entry));
    };
    // A shell command also names the files its output shows (setCommandFiles).
    auto tool = [&](const std::string &name, const std::string &text, const std::string &command = {}) {
        json entry = {{"kind", "tool"}, {"tool", name}, {"text", cut(text, 300)}};
        if (!command.empty())
            setCommandFiles(entry, command);
        setCall(entry, id);
        emit(std::move(entry));
    };
    auto result = [&](const std::string &name, const std::string &text, bool error, std::size_t limit = kMaxResult) {
        if (text.empty() && !error)
            return;
        json entry = {{"kind", "result"}, {"tool", name}, {"text", cut(text, limit)}, {"error", error}};
        setCall(entry, id);
        emit(std::move(entry), ":result");
    };
    if (type == "userMessage") {
        std::string text;
        if (item.contains("content") && item["content"].is_array())
            for (const auto &part : item["content"])
                if (str(part, "type") == "text")
                    text += (text.empty() ? "" : "\n") + str(part, "text");
        if (!text.empty()) {
            json entry = {{"kind", "prompt"}, {"text", cut(text, kMaxText)}};
            if (text.rfind(kContinuationPrefix, 0) == 0)
                entry["from"] = "pvai"; // pvai's own continuation turn, not the owner
            emit(std::move(entry));
        }
    } else if (type == "agentMessage") {
        if (const std::string text = str(item, "text"); !text.empty())
            emit({{"kind", "text"}, {"text", cut(text, kMaxText)}});
    } else if (type == "commandExecution") {
        std::string command = str(item, "command");
        if (item.contains("commandActions") && item["commandActions"].is_array() && item["commandActions"].size() == 1)
            if (const std::string action = str(item["commandActions"][0], "command"); !action.empty())
                command = action;
        tool("shell", command, command);
        std::string output = str(item, "aggregatedOutput");
        if (const auto it = outputs_.find(id); it != outputs_.end()) {
            if (output.empty())
                output = it->second;
            outputs_.erase(it);
        }
        const json code = member(item, "exitCode");
        const std::string status = str(item, "status");
        result("shell", output, (code.is_number() && code.get<long long>() != 0) || status == "failed" || status == "declined");
    } else if (type == "fileChange") {
        std::string paths;
        if (item.contains("changes") && item["changes"].is_array())
            for (const auto &change : item["changes"])
                paths += (paths.empty() ? "" : ", ") + str(change, "path");
        tool("edit", paths);
        const std::string status = str(item, "status");
        if (status == "failed" || status == "declined")
            result("edit", status, true);
        else if (status == "completed")
            result("edit", fileChangeDiff(member(item, "changes")), false, kMaxLongResult);
    } else if (type == "mcpToolCall" || type == "dynamicToolCall") {
        const std::string name = type == "mcpToolCall" ? str(item, "server") + "." + str(item, "tool") : str(item, "tool");
        tool(name, member(item, "arguments").dump());
        const json error = member(item, "error");
        if (error.is_object())
            result(name, str(error, "message"), true);
        else if (item.contains("result") && !item["result"].is_null())
            result(name, item["result"].dump(), false);
    } else if (type == "collabAgentToolCall") {
        // A subagent as Claude Code's Agent tool shows it: the task it got,
        // and the answers a call reports (wait, close: the finished ones).
        const std::string call = str(item, "tool");
        const std::string answers = agentAnswers(member(item, "agentsStates"));
        if (call == "spawnAgent")
            tool("Agent", str(item, "prompt"));
        else if (!answers.empty())
            tool("Agent", call);
        if (!answers.empty())
            result("Agent", answers, false, kMaxLongResult);
    } else if (type == "webSearch") {
        tool("web_search", str(item, "query"));
    } else if (type == "contextCompaction") {
        emit({{"kind", "command"}, {"text", "/compact"}});
    }
    return out;
}

void CodexSession::onNotification(const std::string &method, const json &params)
{
    if (method == "thread/closed" || method == "thread/archived" || method == "thread/deleted") {
        end();
    } else if (method == "thread/status/changed") {
        const json status = member(params, "status");
        if (str(status, "type") == "notLoaded") {
            end();
            return;
        }
        auto [state, dialog] = stateOf(status);
        // turn/start is on its way (the thread is not busy yet), or the turn
        // has not reported its end: no other prompt may go in.
        // Once turn/start was answered, an idle thread is the truth.
        if (state == "idle" && ((turnPending_ && !turnStartAnswered_) || !turnId_.empty()))
            return;
        if (state == "idle")
            turnPending_ = false;
        // A dialog we hold the request for says better what it is.
        if (state == "waiting" && !request_.is_null())
            dialog = dialogOf(str(request_, "method"));
        if (state == state_ && dialog == dialog_)
            return;
        state_ = state;
        dialog_ = dialog;
        if (request_.is_null())
            dialogInfo_ = nullptr;
        deliver();
        changed();
        maybeContinue();
    } else if (method == "model/rerouted") {
        // Codex moved the turn to another model on its own (a limit, a
        // capacity problem): the app hears it.
        noteModel(str(params, "toModel"), str(params, "reason").empty() ? "rerouted" : str(params, "reason"));
    } else if (method == "thread/settings/updated") {
        const json settings = member(params, "threadSettings");
        setSettings(member(settings, "approvalPolicy"), member(settings, "sandboxPolicy"), member(settings, "model"), member(settings, "effort"));
    } else if (method == "turn/started") {
        turnId_ = str(member(params, "turn"), "id");
        turnPending_ = false;
        turnStartAnswered_ = true;
        dropFinished();
        answer_.clear();
        if (state_ == "idle") {
            state_ = "busy";
            changed();
        }
    } else if (method == "turn/completed") {
        const json turn = member(params, "turn");
        const std::string done = str(turn, "id");
        // An `error` already ended and reported this turn (Codex may send no
        // turn/completed for it at all, or one after): nothing more to say,
        // and a turn that started since keeps running.
        if (!done.empty() && done == failedTurn_) {
            endedTurn_ = done;
            return;
        }
        // The completion of another turn than the one running is not ours.
        if (!done.empty() && !turnId_.empty() && done != turnId_)
            return;
        endedTurn_ = done;
        const json error = member(turn, "error");
        if (str(turn, "status") == "interrupted" || error.is_object() || str(turn, "status") == "failed")
            dropFinished();
        if (str(turn, "status") == "interrupted") {
            pushEntries({{{"kind", "interrupted"}, {"id", str(turn, "id") + ":interrupted"}, {"time", nowIso()}}});
            turnOver();
        } else if (error.is_object() || str(turn, "status") == "failed") {
            const std::string message = str(error, "message");
            failTurn(done, message, authFailure(member(error, "codexErrorInfo"), message));
        } else {
            rearmLogin(); // a turn worked: the next login problem is news again
            say(answer_);
        }
        finishTurn();
    } else if (method == "error") {
        // A failure of the turn. `willRetry` ones ("Reconnecting... 2/5") are
        // not the end. The last one may be all there is: Codex has sent no
        // turn/completed after it (checked against codex 0.166 with no login).
        if (flag(params, "willRetry")) {
            setRetry(retryOf(member(params, "error")));
            return;
        }
        clearRetry();
        const json error = member(params, "error");
        const std::string turn = str(params, "turnId");
        if (!turn.empty() && (turn == failedTurn_ || turn == endedTurn_ || (!turnId_.empty() && turn != turnId_)))
            return; // reported already, or another turn's
        const std::string message = str(error, "message");
        failTurn(turn, message, authFailure(member(error, "codexErrorInfo"), message));
        endedTurn_ = turn;
        finishTurn();
    } else if (method == "item/completed") {
        const json item = member(params, "item");
        const std::string type = str(item, "type");
        if (type == "agentMessage") {
            answer_ = str(item, "text");
            const json asked = member(item, "questions");
            if (asked.is_array() && !asked.empty())
                showAsync(asked);
        } else if (type == "userMessage")
            for (const auto &e : entries(item, 0))
                promptVoice(str(e, "text"), nullptr, true);
        else
            spawnedBy(item);
        pushEntries(entries(item, integer(params, "completedAtMs")));
    } else if (method == "item/agentMessage/delta") {
        clearRetry();
    } else if (method == "item/started") {
        clearRetry();
        // A file change's approval names only the item: its paths are here.
        const json item = member(params, "item");
        spawnedBy(item);
        if (str(item, "type") == "fileChange" && item.contains("changes") && item["changes"].is_array()) {
            std::string paths;
            for (const auto &change : item["changes"])
                paths += (paths.empty() ? "" : "\n") + str(change, "path");
            files_[str(item, "id")] = paths;
        }
    } else if (method == "item/commandExecution/outputDelta") {
        std::string &output = outputs_[str(params, "itemId")];
        if (output.size() < kMaxResult + 16)
            output += str(params, "delta");
    } else if (method == "thread/tokenUsage/updated") {
        const json usage = member(params, "tokenUsage");
        const json context = contextOf(integer(member(usage, "last"), "totalTokens"), member(usage, "modelContextWindow"));
        if (context != usage_["context"]) {
            usage_["context"] = context;
            usageChanged();
        }
    } else if (method == "serverRequest/resolved") {
        const json resolved = member(params, "requestId");
        if (!request_.is_null() && request_["id"] == resolved) {
            request_ = nullptr;
            nextRequest();
            changed();
        } else {
            // Answered elsewhere while it waited its turn here.
            const auto it = std::find_if(queued_.begin(), queued_.end(), [&](const json &q) { return q["id"] == resolved; });
            if (it != queued_.end())
                queued_.erase(it);
        }
    }
}

// Codex asks its clients (all of a thread's subscribers; the first answer
// counts) to approve something.
void CodexSession::onRequest(const json &requestId, const std::string &method, const json &params)
{
    if (dialogOf(method).empty()) {
        // Not the owner's to answer: Codex must not wait for a reply that never comes.
        backend_.respondError(requestId, -32601, "not supported by pvai");
        return;
    }
    const json request = {{"id", requestId}, {"method", method}, {"params", params}};
    // Codex may ask again before the owner answered: the first stays
    // on screen, the others wait their turn (none is dropped: an approval
    // left unanswered would hold its turn forever).
    if (!request_.is_null()) {
        if (queued_.size() < kMaxQueuedRequests)
            queued_.push_back(request);
        else
            backend_.respondError(requestId, -32000, "too many open requests");
        return;
    }
    show(request);
    changed();
}

// An async question: a card for the owner, no waiting state. A new one
// replaces the open one.
void CodexSession::showAsync(const json &questions)
{
    json shown = questionsOfAsync(questions);
    std::string text;
    for (const auto &q : shown)
        text += (text.empty() ? "" : "\n") + q.value("question", "");
    json info = dialogInfo("", text, "");
    info["questions"] = shown;
    info["current"] = 0;
    info["async"] = true;
    async_ = info;
    asyncAnswers_.clear();
    attention("question", text);
    changed();
}

// Puts an approval on screen: the thread waits on it until it is answered.
void CodexSession::show(const json &request)
{
    request_ = request;
    collected_ = json::object();
    const std::string method = str(request, "method");
    const json params = member(request, "params");
    const std::string dialog = dialogOf(method);
    state_ = "waiting";
    dialog_ = dialog;
    std::string text = str(params, "command");
    if (text.empty())
        text = str(params, "reason");
    if (text.empty())
        text = str(params, "message");
    if (text.empty() && params.contains("questions") && params["questions"].is_array() && !params["questions"].empty())
        text = str(params["questions"][0], "question");
    dialogInfo_ = infoOf(method, params);
    if (method == "item/fileChange/requestApproval") {
        const auto it = files_.find(str(params, "itemId"));
        dialogInfo_ = dialogInfo("edit", it == files_.end() ? "" : it->second, str(params, "reason"));
    }
    attention(dialog, text);
}

// The approval on screen is over: the next waiting one comes up, else the
// thread goes on.
void CodexSession::nextRequest()
{
    if (queued_.empty()) {
        resumeFromDialog();
        return;
    }
    const json next = queued_.front();
    queued_.pop_front();
    show(next);
}

// ---- CodexBackend ----

CodexBackend::CodexBackend(Host &host)
    : RpcBackend(host)
{
    bin_ = codexBinary();
    // Before the first rescan or a thread/started can adopt anything.
    loadOwn();
}

namespace {

std::string ownPath() { return configDir() + "/codex-threads.json"; }

} // namespace

void CodexBackend::loadOwn()
{
    own_.clear();
    try {
        const std::string text = readWholeFile(ownPath());
        const json file = json::parse(text, nullptr, false);
        if (file.is_object() && file.contains("threads") && file["threads"].is_array()) {
            for (const auto &id : file["threads"])
                if (id.is_string() && !id.get<std::string>().empty())
                    own_.insert(id.get<std::string>());
        } else if (!trim(text).empty()) {
            setAside(ownPath());
        }
    } catch (...) {
        own_.clear();
    }
}

// Written through a temporary file in the same directory (mode 0600), like labels.json.
void CodexBackend::saveOwn() const
{
    try {
        if (writeAtomically(ownPath(), json{{"threads", own_}}.dump(1) + "\n") != Written::Ok)
            host_.log("cannot write " + ownPath());
    } catch (...) {
    }
}

void CodexBackend::rememberOwn(const std::string &thread)
{
    if (!thread.empty() && own_.insert(thread).second)
        saveOwn();
}

void CodexBackend::forgetOwn(const std::string &thread)
{
    if (own_.erase(thread))
        saveOwn();
}

json CodexBackend::modes() const
{
    json modes = json::array();
    for (const auto &preset : kCodexPresets)
        modes.push_back({{"id", preset.id}, {"name", preset.name}});
    return modes;
}

// `codex login status`: status 0 when logged in (a ChatGPT login or an API key); then
// the account's name from the app server (account/read), when it answers.
void CodexBackend::refreshLogin(std::function<void(bool changed)> done)
{
    if (bin_.empty())
        return done(false);
    host_.runProcess({bin_, "login", "status"}, std::chrono::seconds(30), [this, done](int status, const std::string &output) {
        // Exit 0 is a login: "Logged in using ChatGPT", but also "API key configured - sk-..." for an API key.
        const json now = status == 0 && output.find("Not logged in") == std::string::npos;
        const bool changed = now != loggedIn_;
        loggedIn_ = now;
        readAccount([done, changed](bool accountChanged) { done(changed || accountChanged); });
    });
}

// account/read: {"account": {"type": "chatgpt", "email": ..., "planType": ...}
// | {"type": "apiKey"} | null}. Only the email is taken, never a token
// (account/read has none, and auth.json is not read).
void CodexBackend::readAccount(std::function<void(bool changed)> done)
{
    auto apply = [this, done](const json &account) {
        json name;
        if (account.is_object() && str(account, "type") == "chatgpt" && member(account, "email").is_string()
            && loggedIn_ != json(false))
            name = account["email"];
        const bool changed = name != accountName_;
        accountName_ = name;
        done(changed);
    };
    if (!ready_)
        return apply(json());
    call("account/read", json::object(), [apply](const json &result, const json &error) {
        apply(error.is_null() ? member(result, "account") : json());
    });
}

// ---- Login and logout through the app server ----
//
// The app server holds the account in memory, and the CLI's login does not
// reach a running server reliably (0.171 never took over a login made with
// `codex login` after a logout). So the server itself logs in and out:
// account/login/start gives a link and a code, account/login/completed says
// how it ended, account/read confirms the account before `done` is sent.

namespace {

constexpr auto kLoginTime = std::chrono::minutes(30);
constexpr auto kLogoutTime = std::chrono::minutes(1);
constexpr auto kConnectTime = std::chrono::seconds(30);

std::string accountType(const json &account)
{
    const std::string type = account.is_object() ? str(account, "type") : "";
    return type == "chatgpt" || type == "apiKey" ? type : "none";
}

} // namespace

void CodexBackend::beginAuth(const json &ref, bool logout)
{
    auth_ = Auth{};
    auth_.active = true;
    auth_.logout = logout;
    auth_.ref = ref;
    auth_.connectBy = Clock::now() + kConnectTime;
    auth_.until = Clock::now() + (logout ? kLogoutTime : kLoginTime);
    emitAuth(logout ? "running" : "waiting");
    if (ready_)
        sendAuth();
}

std::string CodexBackend::login(const json &ref, const std::string &method)
{
    if (auth_.active)
        return "busy";
    if (!method.empty() && method != "account")
        return "bad-method";
    beginAuth(ref, false);
    return {};
}

std::string CodexBackend::logout(const json &ref)
{
    if (auth_.active)
        return "busy";
    beginAuth(ref, true);
    return {};
}

std::string CodexBackend::loginCancel()
{
    if (!auth_.active || auth_.logout)
        return "no-login";
    host_.log("codex: login cancelled");
    cancelOnServer(auth_.loginId);
    finishAuth(false, "cancelled");
    return {};
}

void CodexBackend::cancelOnServer(const std::string &loginId)
{
    if (!loginId.empty() && ready_)
        call("account/login/cancel", {{"loginId", loginId}});
}

void CodexBackend::emitAuth(const std::string &state, const std::string &error)
{
    json message = {{"type", auth_.logout ? "logout" : "login"}, {"ref", auth_.ref}, {"assistant", "codex"},
                    {"state", state}, {"text", nullptr}};
    if (!auth_.logout) {
        message["url"] = auth_.url.empty() ? json() : json(auth_.url);
        message["code"] = auth_.code.empty() ? json() : json(auth_.code);
    }
    if (!error.empty())
        message["error"] = error;
    host_.broadcast(message);
}

void CodexBackend::sendAuth()
{
    if (!auth_.active || auth_.sent)
        return;
    auth_.sent = true;
    const unsigned generation = auth_.generation;
    if (auth_.logout) {
        host_.log("codex: logout started (app server)");
        call("account/logout", json::object(), [this, generation](const json &, const json &error) {
            if (generation != auth_.generation)
                return;
            if (!error.is_null()) {
                host_.log("codex: logout failed: " + cut(str(error, "message"), 200));
                return finishAuth(false, cut(str(error, "message"), 200));
            }
            confirmAccount(generation, [this](const std::string &type) {
                host_.log("codex: account after logout: " + type);
                finishAuth(type == "none", type == "none" ? "" : "the app server still holds an account");
            });
        });
        return;
    }
    host_.log("codex: login started (app server)");
    call("account/login/start", {{"type", "chatgptDeviceCode"}}, [this, generation](const json &result, const json &error) {
        const std::string loginId = str(result, "loginId");
        if (generation != auth_.generation) {
            // Cancelled (or timed out) while the request was on its way: the server's login is cancelled too.
            cancelOnServer(loginId);
            return;
        }
        if (!error.is_null() || loginId.empty() || str(result, "userCode").empty() || str(result, "verificationUrl").empty()) {
            const std::string why = !error.is_null() ? cut(str(error, "message"), 200) : "the app server gave no device code";
            host_.log("codex: login completed failed: " + why);
            return finishAuth(false, why);
        }
        auth_.loginId = loginId;
        auth_.url = str(result, "verificationUrl");
        auth_.code = str(result, "userCode");
        emitAuth("waiting");
    });
}

// account/login/completed {success, error, loginId}.
void CodexBackend::loginCompleted(const json &params)
{
    if (!auth_.active || auth_.logout || auth_.loginId.empty())
        return;
    const json id = member(params, "loginId");
    if (id.is_string() && id.get<std::string>() != auth_.loginId)
        return;
    const unsigned generation = auth_.generation;
    if (!flag(params, "success")) {
        std::string why = member(params, "error").is_string() ? cut(str(params, "error"), 200) : "";
        if (why.empty())
            why = "the login failed";
        host_.log("codex: login completed failed: " + why);
        return finishAuth(false, why);
    }
    host_.log("codex: login completed ok");
    confirmAccount(generation, [this](const std::string &type) {
        host_.log("codex: account after login: " + type);
        finishAuth(type != "none", type == "none" ? "the app server holds no account after the login" : "");
    });
}

void CodexBackend::confirmAccount(unsigned generation, std::function<void(const std::string &type)> done)
{
    call("account/read", json::object(), [this, generation, done](const json &result, const json &error) {
        if (generation != auth_.generation)
            return;
        done(error.is_null() ? accountType(member(result, "account")) : "none");
    });
}

// The login or logout is over: the apps hear it, after the login state is read
// again (so the `assistants` that follows is right), and a login that went
// through makes the next login problem news again.
void CodexBackend::finishAuth(bool ok, const std::string &error)
{
    if (!auth_.active)
        return;
    const unsigned generation = ++auth_.generation;
    auto announce = [this, generation, ok, error] {
        if (generation != auth_.generation)
            return;
        emitAuth(ok ? "done" : "failed", error);
        const bool wasLogin = !auth_.logout;
        auth_ = Auth{};
        auth_.generation = generation;
        if (ok && wasLogin)
            for (Session *session : host_.sessions())
                if (session->assistant() == "codex")
                    session->rearmLogin();
        host_.assistantsChanged();
    };
    if (!ok) {
        announce();
        refreshLogin([this](bool changed) {
            if (changed)
                host_.assistantsChanged();
        });
        return;
    }
    // Still busy while the login is read again (late answers of the ended one are ignored).
    refreshLogin([announce](bool) { announce(); });
}

void CodexBackend::logVersions()
{
    host_.runProcess({bin_, "--version"}, std::chrono::seconds(10), [this, server = serverVersion_](int status, const std::string &output) {
        std::string cli = trim(output);
        if (const auto space = cli.find_last_of(" \t"); space != std::string::npos)
            cli = cli.substr(space + 1);
        if (status != 0 || cli.empty())
            cli = "unknown";
        host_.log("codex: CLI " + cli + ", app server " + (server.empty() ? "unknown" : server));
        if (cli != "unknown" && !server.empty() && cli != server)
            host_.log("codex: warning: the CLI (" + cli + ") and the app server (" + server + ") are different versions");
    });
}

// Connects to the app server when it is not; starts it (Codex's own daemon)
// when it does not run, at most once a minute.
void CodexBackend::tick(Clock::time_point now)
{
    if (bin_.empty())
        return;
    expireCalls(now);
    if (auth_.active) {
        if (now >= auth_.until) {
            host_.log(std::string("codex: ") + (auth_.logout ? "logout" : "login") + " timed out");
            cancelOnServer(auth_.loginId);
            finishAuth(false, "timed out");
        } else if (!auth_.sent && ready_) {
            sendAuth();
        } else if (!auth_.sent && now >= auth_.connectBy) {
            host_.log("codex: the app server is not ready, the login or logout fails");
            finishAuth(false, "the Codex app server is not reachable");
        }
    }
    if (link_.isOpen()) {
        if (ready_ && now >= nextRescan_) {
            nextRescan_ = now + kRescan;
            rescan();
        }
        if (!link_.flush())
            lost();
        return;
    }
    if (link_.upgrading()) {
        // service() reads the answer; here only the time it may take.
        if (now >= link_.upgradeBy())
            openFailed(now);
        return;
    }
    if (!retryDue(now))
        return;
    if (!link_.open())
        openFailed(now);
}

// No app server, or one that did not answer the upgrade.
void CodexBackend::openFailed(Clock::time_point now)
{
    link_.close();
    // A server that keeps failing is asked less often: 10 s, 20 s, 30 s.
    nextTry_ = now + kRetry * std::min(++openFailures_, 3);
    if (!lastStart_ || now - *lastStart_ > std::chrono::minutes(1)) {
        lastStart_ = now;
        spawnDetached(homeDir(), {bin_, "app-server", "daemon", "start"});
        nextTry_ = now + std::chrono::seconds(3);
    }
}

void CodexBackend::initialized(const json &result)
{
    link_.notify("initialized", nullptr);
    serverVersion_ = agentVersion(str(result, "userAgent"));
    logVersions();
    sendAuth(); // a login or logout that waited for the server
    for (CodexSession *session : sessionsOf<CodexSession>())
        session->setVersion(serverVersion_);
    readLimits();
    call("model/list", json::object(), [this](const json &result, const json &) {
        json models = json::array();
        if (result.contains("data") && result["data"].is_array())
            for (const auto &model : result["data"])
                if (!flag(model, "hidden") && !str(model, "model").empty())
                    models.push_back(str(model, "model"));
        const bool changed = models != models_;
        models_ = models;
        if (changed)
            host_.assistantsChanged();
    });
    readAccount([this](bool changed) {
        if (changed)
            host_.assistantsChanged();
    });
    nextRescan_ = Clock::now() + kRescan;
    rescan();
}

std::optional<Clock::time_point> CodexBackend::deadline() const
{
    if (bin_.empty())
        return std::nullopt;
    auto next = link_.isOpen() ? nextRescan_ : link_.upgrading() ? link_.upgradeBy() : nextTry_;
    if (auth_.active)
        next = std::min(next, auth_.sent ? auth_.until : std::min(auth_.until, auth_.connectBy));
    if (const auto call = callDeadline())
        next = std::min(next, *call);
    return next;
}

void CodexBackend::onLost()
{
    if (auth_.active && auth_.sent)
        finishAuth(false, "Codex app server ended");
    adopting_.clear(); // their answers will not come
    expected_.clear();
    scanned_ = false;
    subagents_.clear();
    for (CodexSession *session : sessionsOf<CodexSession>())
        session->end();
}

void CodexBackend::service()
{
    if (link_.upgrading()) {
        const CodexLink::Upgrade answer = link_.upgrade();
        if (answer == CodexLink::Upgrade::failed)
            openFailed(Clock::now());
        if (answer != CodexLink::Upgrade::done)
            return;
        openFailures_ = 0;
        ready_ = false;
        initialize({{"clientInfo", {{"name", "pvai"}, {"title", "PhiVoice AI"}, {"version", kVersion}}},
                    {"capabilities", {{"experimentalApi", true}}}});
    }
    std::vector<json> messages;
    const bool alive = link_.read(messages);
    for (const auto &message : messages) {
        if (!message.is_object())
            continue;
        const std::string method = str(message, "method");
        // Codex's messages are the app server's to shape: anything not an
        // object where one belongs reads as an empty one, and a surprise in
        // one message costs that message, not the daemon.
        auto object = [&](const char *key) -> const json & { return objectIn(message, key); };
        try {
            if (method.empty()) {
                dispatchResponse(message);
            } else if (message.contains("id")) {
                const json &params = object("params");
                // A subagent thread's request is its parent session's to show.
                std::string thread = str(params, "threadId");
                if (const auto sub = subagents_.find(thread); sub != subagents_.end())
                    thread = sub->second.parent;
                if (auto *session = sessionAs<CodexSession>(host_, thread))
                    session->onRequest(message["id"], method, params);
                else // no thread, or one no session handles: Codex must not wait for a reply
                    respondError(message["id"], -32601, "not supported by pvai");
            } else {
                const json &params = object("params");
                if (method == "account/rateLimits/updated") {
                    setLimits(member(params, "rateLimits"), nullptr);
                } else if (method == "account/login/completed") {
                    loginCompleted(params);
                } else if (method == "account/updated") {
                    readLimits();
                    refreshLogin([this](bool changed) {
                        if (changed)
                            host_.assistantsChanged();
                    });
                } else if (method == "thread/archived" || method == "thread/deleted") {
                    forgetOwn(str(params, "threadId"));
                    if (subagentEvent(method, params)) {
                    } else if (auto *session = sessionAs<CodexSession>(host_, str(params, "threadId"))) {
                        session->onNotification(method, params);
                    }
                } else if (method == "thread/started") {
                    const json thread = member(params, "thread");
                    if (member(thread, "parentThreadId").is_null())
                        adopt(str(thread, "id"));
                    else
                        noteSubagent(thread, true);
                } else if (subagentEvent(method, params)) {
                } else if (auto *session = sessionAs<CodexSession>(host_, str(params, "threadId"))) {
                    session->onNotification(method, params);
                }
            }
        } catch (const json::exception &e) {
            host_.log(std::string("codex: ") + method + ": " + e.what());
        }
        if (!link_.isOpen())
            return;
    }
    if (!alive || !link_.flush())
        lost();
    else
        for (CodexSession *session : sessionsOf<CodexSession>())
            session->maybeContinue();
}

// The threads loaded in the app server: those of Codex TUIs and of other
// clients. Thread events reach only a thread's subscribers, so each is
// resumed (which subscribes) once.
void CodexBackend::rescan()
{
    // The first scan after (re)connect finds the children of the time before:
    // none is waited for. Later scans find children that started since.
    const bool initial = !scanned_;
    call("thread/loaded/list", json::object(), [this, initial](const json &result, const json &) {
        if (!result.contains("data") || !result["data"].is_array())
            return;
        scanned_ = true;
        std::set<std::string> loaded;
        for (const auto &id : result["data"])
            if (id.is_string())
                loaded.insert(id.get<std::string>());
        std::erase_if(released_, [&](const std::string &id) { return !loaded.count(id); });
        // A stopped thread that is no longer loaded is archived and gone.
        std::erase_if(stopped_, [&](const std::string &id) { return !loaded.count(id); });
        // Threads the daemon started that are not loaded any more are no sessions;
        // `start.resume` adds them again. One with a session or being resumed is
        // kept: this list may have been taken before it was started.
        bool pruned = false;
        for (auto it = own_.begin(); it != own_.end();) {
            if (!loaded.count(*it) && !host_.session(*it) && !adopting_.count(*it)) {
                it = own_.erase(it);
                pruned = true;
            } else
                ++it;
        }
        if (pruned)
            saveOwn();
        if (std::erase_if(subagents_, [&](const auto &entry) { return !loaded.count(entry.first); }))
            host_.sessionsChanged();
        for (const auto &id : loaded) {
            if (!initial && canExpect(id))
                expected_.insert(id); // if it is a child of a live session, it is a fresh one
            adopt(id);
        }
    });
}

// A thread nobody tracks yet: not a session, not a subagent, not stopped.
bool CodexBackend::canExpect(const std::string &id) const
{
    return !id.empty() && !host_.session(id) && !subagents_.count(id) && !stopped_.count(id) && !released_.count(id);
}

// A session's turn spawned this child: wait for it, and take it on so its
// status events reach us (thread/resume subscribes).
void CodexBackend::spawned(const std::string &parent, const std::string &child)
{
    if (!canExpect(child))
        return;
    if (auto *session = sessionAs<CodexSession>(host_, parent))
        session->childWorking(child, {});
    expected_.insert(child);
    adopt(child);
}

namespace {

bool activeStatus(const json &holder)
{
    const json status = member(holder, "status");
    return status.is_object() && str(status, "type") == "active";
}

} // namespace

// A subagent thread (one with parentThreadId): it shows in its parent's
// `subagents` while it works. Codex's own helpers (review, compact) are
// subagents too; their kind stands in for a role.
void CodexBackend::noteSubagent(const json &thread, bool fresh, bool finishedCounts)
{
    const std::string id = str(thread, "id");
    const std::string parent = str(thread, "parentThreadId");
    if (id.empty() || parent.empty())
        return;
    std::string type = str(thread, "agentRole");
    const json source = member(thread, "source");
    if (type.empty() && source.is_object() && source.contains("subAgent") && source["subAgent"].is_string())
        type = source["subAgent"].get<std::string>();
    std::string description = shortTitle(str(thread, "preview"));
    if (description.empty())
        description = str(thread, "agentNickname");
    const bool active = activeStatus(thread);
    Subagent agent{parent,
                   {{"id", id},
                    {"type", type},
                    {"description", description},
                    {"name", str(thread, "agentNickname")},
                    {"background", true},
                    {"startedAt", integer(thread, "createdAt")}},
                   active};
    auto known = subagents_.find(id);
    const bool isNew = known == subagents_.end();
    const bool wasActive = !isNew && known->second.active;
    const bool news = isNew || known->second.active != agent.active || known->second.entry != agent.entry;
    if (!isNew)
        agent.listed = known->second.listed;
    subagents_[id] = std::move(agent);
    // Only a child seen being started is waited for: one found by the first
    // rescan after (re)connect never makes a turn. One new to a later rescan
    // is fresh; if it is finished already (it was quick), that counts too.
    if (fresh && (isNew || (active && !wasActive)))
        if (auto *session = sessionAs<CodexSession>(host_, parent)) {
            session->childWorking(id, str(thread, "agentNickname"));
            if (finishedCounts && !active)
                session->childDone(id);
        }
    if (news)
        host_.sessionsChanged();
}

// A notification about a subagent thread: its status, or that it closed.
// True when it was one.
bool CodexBackend::subagentEvent(const std::string &method, const json &params)
{
    const auto it = subagents_.find(str(params, "threadId"));
    if (it == subagents_.end())
        return false;
    if (method == "thread/status/changed") {
        const bool active = activeStatus(params);
        if (active != it->second.active) {
            it->second.active = active;
            it->second.listed = true;
            host_.sessionsChanged();
            if (auto *session = sessionAs<CodexSession>(host_, it->second.parent)) {
                if (active)
                    session->childWorking(it->first, str(it->second.entry, "name"));
                else
                    session->childDone(it->first);
            }
        }
    } else if (method == "turn/completed") {
        if (auto *session = sessionAs<CodexSession>(host_, it->second.parent))
            session->childDone(it->first);
    } else if (method == "thread/closed" || method == "thread/archived" || method == "thread/deleted") {
        const std::string parent = it->second.parent, child = it->first;
        subagents_.erase(it);
        host_.sessionsChanged();
        if (auto *session = sessionAs<CodexSession>(host_, parent))
            session->childDone(child);
    }
    return true;
}

json CodexBackend::subagentsOf(const std::string &thread) const
{
    json out = json::array();
    for (const auto &[id, agent] : subagents_)
        if (agent.parent == thread && (agent.active || agent.listed)) {
            json entry = agent.entry;
            entry["state"] = agent.active ? "running" : "finished";
            out.push_back(std::move(entry));
        }
    sortByStart(out);
    return out;
}

void CodexBackend::turnEnded(const std::string &thread)
{
    bool changed = false;
    for (auto &[id, agent] : subagents_)
        if (agent.parent == thread && !agent.active && agent.listed) {
            agent.listed = false;
            changed = true;
        }
    if (changed)
        host_.sessionsChanged();
}

bool CodexBackend::heldByTui(const std::string &thread) const
{
    return std::any_of(tuis_.begin(), tuis_.end(), [&](const Tui &tui) { return tui.threads.count(thread) > 0; });
}

std::optional<proc::Ref> CodexBackend::tuiProcess(const std::string &thread) const
{
    for (const auto &tui : tuis_)
        if (tui.threads.count(thread))
            return tui.process;
    return std::nullopt;
}

std::string CodexBackend::tuiTerminal(const std::string &thread) const
{
    for (const auto &tui : tuis_)
        if (tui.threads.count(thread))
            return tui.terminal;
    return {};
}

bool CodexSession::restorable() const
{
    return detached_ || backend_.heldByTui(id_);
}

std::string CodexSession::terminalProgram() const
{
    return detached_ ? std::string() : backend_.tuiTerminal(id_);
}

std::optional<proc::Ref> CodexSession::processRef() const
{
    return detached_ ? std::nullopt : backend_.tuiProcess(id_);
}

void CodexBackend::release(const std::string &thread)
{
    call("thread/unsubscribe", {{"threadId", thread}});
    released_.insert(thread);
}

void CodexBackend::processStarted(unsigned long long id, const json &hello)
{
    Tui tui{id, str(hello, "cwd"), {}, {}, cut(oneLine(str(hello, "terminal"), 64), 64)};
    // The TUI's pid, kept only when it is a codex TUI (never the app server, the daemon or pid 1).
    if (const json p = member(hello, "pid"); p.is_number_integer()) {
        tui.process = proc::make(static_cast<pid_t>(p.get<long long>()), proc::Kind::CodexTui, program());
        if (!tui.process)
            host_.log("codex: attached pid " + std::to_string(p.get<long long>()) + " is no codex TUI here: not killable");
    }
    if (const std::string resume = str(hello, "resume"); !resume.empty()) {
        tui.threads.insert(resume);
        released_.erase(resume);
    }
    tuis_.push_back(std::move(tui));
    host_.sessionsChanged(); // a resumed thread is no longer stoppable
}

// The TUI is gone: its threads that are not the daemon's own (detached) are
// unsubscribed, which unloads them unless another client holds them, and
// leave the list.
void CodexBackend::processEnded(unsigned long long id)
{
    const auto it = std::find_if(tuis_.begin(), tuis_.end(), [&](const Tui &tui) { return tui.id == id; });
    if (it == tuis_.end())
        return;
    for (const auto &thread : it->threads) {
        auto *session = sessionAs<CodexSession>(host_, thread);
        if (!session || session->detached())
            continue;
        release(thread);
        session->end();
    }
    tuis_.erase(it);
}

// A thread without a turn yet has nothing to resume; it is taken on a later
// scan, once it has one. (A TUI also leaves an empty thread behind each
// start, which can be neither resumed nor archived.)
void CodexBackend::adopt(const std::string &id)
{
    if (id.empty() || host_.session(id) || stopped_.count(id) || adopting_.count(id) || released_.count(id)
        || subagents_.count(id) || !takeId(id))
        return;
    adopting_.insert(id);
    call("thread/resume", {{"threadId", id}, {"excludeTurns", true}}, [this, id](const json &result, const json &) {
        adopting_.erase(id);
        const bool fresh = expected_.erase(id) > 0;
        if (!result.contains("thread"))
            return;
        if (member(result["thread"], "parentThreadId").is_null()) {
            if (CodexSession *session = addSession(result["thread"], own_.count(id) > 0))
                session->setSettings(member(result, "approvalPolicy"), member(result, "sandbox"), member(result, "model"), member(result, "reasoningEffort"));
        } else
            noteSubagent(result["thread"], fresh, fresh);
    }, kLongCallTime);
}

CodexSession *CodexBackend::addSession(const json &thread, bool detached)
{
    const std::string id = str(thread, "id");
    // Subagents' threads are part of their parent's turn.
    if (id.empty() || !member(thread, "parentThreadId").is_null() || !takeId(id))
        return nullptr;
    if (detached)
        rememberOwn(id);
    if (auto *existing = sessionAs<CodexSession>(host_, id)) {
        if (detached)
            existing->setDetached();
        return existing;
    }
    auto owned = std::make_unique<CodexSession>(host_, *this, thread, detached);
    CodexSession *session = owned.get();
    // A TUI's thread: the only `pvai codex` running in its folder.
    if (!detached) {
        Tui *only = nullptr;
        int count = 0;
        for (auto &tui : tuis_)
            if (tui.cwd == session->cwd()) {
                only = &tui;
                ++count;
            }
        if (count == 1)
            only->threads.insert(id);
    }
    host_.addSession(std::move(owned));
    Host &host = host_;
    call("thread/items/list", {{"threadId", id}, {"limit", 200}, {"sortDirection", "desc"}}, [&host, id](const json &result, const json &) {
        auto *session = sessionAs<CodexSession>(host, id);
        if (session && result.contains("data") && result["data"].is_array())
            session->setOlderItems(result["data"]);
    });
    return session;
}

// account/rateLimits/read: the windows and the reset credits.
void CodexBackend::readLimits(std::function<void()> done)
{
    call("account/rateLimits/read", json::object(), [this, done](const json &result, const json &) {
        setLimits(member(result, "rateLimits"), member(result, "rateLimitResetCredits"));
        if (done)
            done();
    });
}

// The reset credits as `usage.resets`: null when the account has none.
// `credits` is the server's list, which may be shorter than `availableCount`.
static json resetsOf(const json &credits)
{
    if (!credits.is_object())
        return nullptr;
    json list = json::array();
    if (const json &all = member(credits, "credits"); all.is_array())
        for (const auto &credit : all)
            if (credit.is_object())
                list.push_back({{"id", member(credit, "id")}, {"title", member(credit, "title")},
                                {"expiresAt", member(credit, "expiresAt")}, {"status", member(credit, "status")}});
    const long long available = integer(credits, "availableCount", 0);
    if (available <= 0 && list.empty())
        return nullptr;
    return {{"available", available}, {"credits", list}};
}

// `limits` is the server's `rateLimits` (primary and secondary window);
// `credits` its `rateLimitResetCredits`, or null (the update notification has
// none: the last ones stay).
void CodexBackend::setLimits(const json &limits, const json &credits)
{
    if (!limits.is_object())
        return;
    // A window goes by its length: 300 minutes is the five-hour window, 10080
    // the seven-day one. A window of another or no length takes the slot its
    // position names (primary: five-hour, secondary: seven-day) if the length
    // left it free.
    json fiveHour, sevenDay;
    std::vector<std::pair<json, bool>> rest; // window, is primary
    for (const char *key : {"primary", "secondary"}) {
        const json w = member(limits, key);
        if (!w.is_object())
            continue;
        const json mapped = {{"percent", member(w, "usedPercent")}, {"resetsAt", member(w, "resetsAt")}};
        const long long minutes = integer(w, "windowDurationMins", 0);
        if (minutes == 300 && fiveHour.is_null())
            fiveHour = mapped;
        else if (minutes == 10080 && sevenDay.is_null())
            sevenDay = mapped;
        else
            rest.emplace_back(mapped, std::string(key) == "primary");
    }
    for (auto &[w, primary] : rest) {
        json &slot = primary ? fiveHour : sevenDay;
        if (slot.is_null())
            slot = w;
    }
    json fresh = {{"fiveHour", fiveHour}, {"sevenDay", sevenDay}, {"resets", credits.is_null() ? limits_["resets"] : resetsOf(credits)}};
    if (fresh == limits_)
        return;
    limits_ = fresh;
    for (CodexSession *session : sessionsOf<CodexSession>())
        session->setLimits(limits_);
}

// account/rateLimitResetCredit/consume. The key is new for each redeem and
// stays the same on the one retry after an error, so a lost answer cannot
// redeem twice. Afterwards the limits are read again.
void CodexBackend::redeemReset(const std::string &creditId, std::function<void(const std::string &outcome, const std::string &error)> done)
{
    const std::string h = randomHex(16);
    const std::string key = h.substr(0, 8) + "-" + h.substr(8, 4) + "-4" + h.substr(13, 3) + "-a" + h.substr(17, 3) + "-" + h.substr(20, 12);
    json params = {{"idempotencyKey", key}};
    if (!creditId.empty())
        params["creditId"] = creditId;
    auto attempt = std::make_shared<std::function<void(bool)>>();
    *attempt = [this, params, done, attempt](bool retry) {
        call("account/rateLimitResetCredit/consume", params, [this, done, attempt, retry](const json &result, const json &error) {
            if (!error.is_null() && !error.empty()) {
                if (retry && ready_)
                    return (*attempt)(false);
                const std::string text = str(error, "message");
                return done({}, text.empty() ? "redeem failed" : text);
            }
            const std::string outcome = str(result, "outcome");
            readLimits([done, outcome] { done(outcome, {}); });
        });
    };
    (*attempt)(true);
}

void CodexBackend::listThreads(const std::string &cwd, bool archived, std::function<void(json)> done)
{
    call("thread/list",
         {{"cwd", cwd}, {"archived", archived}, {"limit", kMaxConversations}, {"sortKey", "updated_at"}, {"sortDirection", "desc"}},
         [done](const json &result, const json &) {
             done(result.contains("data") && result["data"].is_array() ? result["data"] : json::array());
         });
}

// The threads of `cwd`, archived ones too (`stop` puts them there), without
// those that are loaded.
void CodexBackend::conversations(const std::string &cwd, std::function<void(std::vector<Conversation>)> done)
{
    if (!ready_)
        return done({});
    listThreads(cwd, false, [this, cwd, done](json open) {
        listThreads(cwd, true, [this, open, done](json archived) {
            std::vector<Conversation> out;
            for (const json *list : std::initializer_list<const json *>{&open, &archived})
                for (const auto &thread : *list) {
                    const std::string id = str(thread, "id");
                    if (id.empty() || host_.session(id) || !member(thread, "parentThreadId").is_null()
                        || flag(thread, "ephemeral"))
                        continue;
                    std::string title = str(thread, "name");
                    if (title.empty())
                        title = str(thread, "preview");
                    addConversation(out, id, conversationTitle(std::move(title)), integer(thread, "updatedAt"));
                }
            trimConversations(out);
            done(std::move(out));
        });
    });
}

// A new thread in `cwd`, or an ended one again; `args` may name the model
// (`-m`, `--model`).
void CodexBackend::start(const StartRequest &request, Started done)
{
    if (!ready_)
        return done({}, "no-assistant");
    // Known not to be logged in (from `codex login status`): no thread, as
    // Kimi's start answers. Unknown starts as before.
    if (loggedIn_ == json(false))
        return done({}, "not-logged-in");
    json params = {{"developerInstructions", kVoiceContext}};
    if (const auto model = modelArgument(request.args))
        params["model"] = *model;
    const std::string label = request.label;
    auto started = [this, label, done](const json &result, const json &error, const char *failure) {
        CodexSession *session = error.is_null() && result.contains("thread") ? addSession(result["thread"], true) : nullptr;
        if (!session) {
            if (!error.is_null()) {
                // No session exists to show it in: the daemon's log and the `rejected` reason carry it.
                const std::string message = str(error, "message");
                const json data = member(error, "data");
                host_.log("codex: " + std::string(failure) + ": " + (message.empty() ? error.dump() : message));
                if (authFailure(data.is_object() ? member(data, "codexErrorInfo") : json(), message))
                    return done({}, "not-logged-in");
            } else if (const std::string id = str(member(result, "thread"), "id"); !id.empty() && !goodSessionId(id)) {
                return done({}, "bad-start");
            }
            return done({}, failure);
        }
        session->setLabel(label);
        session->setSettings(member(result, "approvalPolicy"), member(result, "sandbox"), member(result, "model"), member(result, "reasoningEffort"));
        done(session->id(), {});
    };
    if (request.resume.empty()) {
        params["cwd"] = request.cwd;
        call("thread/start", params, [started](const json &result, const json &error) { started(result, error, "bad-start"); });
        return;
    }
    const std::string id = request.resume;
    if (auto *running = sessionAs<CodexSession>(host_, id)) {
        rememberOwn(id);
        running->setDetached();
        running->setLabel(label);
        return done(id, {});
    }
    // Archived by `stop`, or not: unarchive answers an error for the
    // latter, which does not matter.
    stopped_.erase(id);
    adopting_.insert(id);
    params["threadId"] = id;
    params["excludeTurns"] = true;
    call("thread/unarchive", {{"threadId", id}}, [this, id, params, started](const json &, const json &) {
        call("thread/resume", params, [this, id, started](const json &result, const json &error) {
            adopting_.erase(id);
            started(result, error, "unknown-conversation");
        }, kLongCallTime);
    });
}

} // namespace pvai
