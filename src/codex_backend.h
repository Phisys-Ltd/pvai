// Codex: its shared app server's threads are the sessions. Prompts become
// turns, answers to dialogs replies to the server's approval requests, and
// the server's notifications report back. No wrapper, no transcript file.
#pragma once

#include "codex.h"
#include "rpc_backend.h"
#include "session.h"

#include <deque>
#include <map>
#include <set>

namespace pvai {

class CodexBackend;

// The reasoning efforts Codex's app server takes. Its protocol only says "a
// value the model advertises" (model/list supportedReasoningEfforts); these
// are the levels it has advertised.
inline json codexEfforts() { return {"minimal", "low", "medium", "high", "xhigh"}; }

// The first words of the input of a continuation turn (see maybeContinue).
inline constexpr const char *kContinuationPrefix = "[pvai] ";

class CodexSession : public BufferedSession {
public:
    CodexSession(Host &host, CodexBackend &backend, const json &thread, bool detached);

    std::string assistant() const override { return "codex"; }
    // Threads this daemon started (or resumed) can be stopped, those of a
    // Codex TUI cannot. (The thread's originator is no help: it names
    // whichever client loaded it last.)
    bool detached() const override { return detached_; }
    void setDetached() { detached_ = true; changed(); }
    json describe() const override;
    // Not while a `pvai codex` TUI has it open: that is the owner's to end.
    bool stoppable() const override;
    // The `pvai codex` TUI that holds this thread, for `stop` with `force`.
    std::optional<proc::Ref> processRef() const override;
    // The terminal program of the TUI that holds this thread (`attach.terminal`).
    std::string terminalProgram() const override;
    bool restorable() const override;

    std::string answer(const std::string &choice) override;
    std::string setMode(const std::string &mode, const json &ref) override;
    std::string setModel(const std::string &model, const json &ref) override;
    json efforts() const override { return codexEfforts(); }
    std::string setEffort(const std::string &effort, const json &ref) override;
    // The thread's settings (thread/start and resume answers, settings
    // updates): its mode from approval policy and sandbox, its model.
    void setSettings(const json &approval, const json &sandbox, const json &model, const json &effort = json());
    std::string stop() override;
    void interrupt() override;

    // A subagent thread of this thread started working or is done (see
    // childDone in the .cpp for the rule that turns a finished one into a
    // turn of this thread). `name` is its nickname, may be empty.
    void childWorking(const std::string &child, const std::string &name);
    // A collabAgentToolCall item: the subagents a spawnAgent call names.
    void spawnedBy(const json &item);
    void childDone(const std::string &child);
    // Starts the one continuation turn for finished subagents when the thread is idle.
    void maybeContinue();
    // The parent's turn ended: finished subagents leave the agent list.

    // From the app server.
    void onNotification(const std::string &method, const json &params);
    void onRequest(const json &requestId, const std::string &method, const json &params);
    void setOlderItems(const json &data);
    void setLimits(const json &limits);
    // Redeems a rate-limit reset credit; see CodexBackend::redeemReset.
    std::string usageReset(const std::string &creditId, const json &ref) override;

protected:
    bool canSubmit() const override;
    void promptAccepted(const Prompt &prompt) override;
    void submit(const Prompt &prompt) override;

private:
    std::vector<json> entries(const json &item, long long ms);
    void reply(bool allow);
    std::string answerQuestion(const std::string &choice);
    std::string answerAsync(const std::string &choice);
    void showAsync(const json &questions);
    void show(const json &request);
    void nextRequest();
    // A turn failed (turn/completed with an error, an `error` that is not a
    // retry, a rejected turn/start): a text entry, `say` and, for a login
    // problem, the "login" attention. `turn` may be empty (a rejection).
    void turnStartAnswered(const std::string &turn);
    void failTurn(const std::string &turn, const std::string &message, bool login);
    // The turn is over for good: nothing runs, the prompt is free again.
    void finishTurn();
    // Starts the one continuation turn for finished subagents when the thread is idle.
    void dropFinished();

    // Subagents this thread spawned and has not consumed: id -> nickname, and
    // whether each is finished (its result waits in the thread's context).
    struct Child {
        std::string name;
        bool finished = false;
    };
    std::map<std::string, Child> children_;

    CodexBackend &backend_;
    bool detached_;
    std::string turnId_;       // the running turn
    bool turnPending_ = false; // turn/start sent, turn/started not seen yet
    bool turnStartAnswered_ = false; // ... and turn/start has been answered: an idle status settles it
    json request_;             // the approval the thread waits on: id, method, params
    json collected_ = json::object(); // a blocking question's answers so far, by question id
    json async_;                      // the open async question's dialogInfo, null when none
    std::vector<std::string> asyncAnswers_; // its answered questions as prompt lines
    std::deque<json> queued_;  // approvals that came while one is shown, shown in turn
    std::map<std::string, std::string> outputs_; // command output by item id, while it runs
    std::map<std::string, std::string> files_;   // a file change's paths by item id, while it runs
    std::string failedTurn_;   // the turn failTurn reported last: its other report is no news
    std::string endedTurn_;    // the turn that completed last
    std::string answer_;       // the turn's last agent message so far
    std::string approval_;     // a new approval policy for the next turn/start
    json sandbox_;             // a new sandbox policy for it
    std::string model_;        // a new model for it
    std::string nextEffort_;  // a new reasoning effort for it
};

class CodexBackend : public RpcBackend {
public:
    explicit CodexBackend(Host &host);

    std::string name() const override { return "codex"; }
    std::string title() const override { return "Codex"; }
    json models() const override { return models_; }
    json efforts() const override { return codexEfforts(); }
    json modes() const override;
    void refreshLogin(std::function<void(bool changed)> done) override;
    // Login and logout go through the app server (account/login/start,
    // account/login/completed, account/login/cancel, account/logout), so the
    // server that runs the threads is the one that holds the account.
    bool ownAuth() const override { return true; }
    bool authBusy() const override { return auth_.active; }
    std::string login(const json &ref, const std::string &method) override;
    std::string loginCancel() override;
    std::string logout(const json &ref) override;

    void conversations(const std::string &cwd, std::function<void(std::vector<Conversation>)> done) override;
    void start(const StartRequest &request, Started done) override;
    void processStarted(unsigned long long id, const json &hello) override;
    void processEnded(unsigned long long id) override;

    void service() override;
    void tick(Clock::time_point now) override;
    std::optional<Clock::time_point> deadline() const override;

    // For its sessions.
    // A stopped thread is archived or let go of: not the daemon's own any more.
    void markStopped(const std::string &thread)
    {
        stopped_.insert(thread);
        forgetOwn(thread);
    }
    bool heldByTui(const std::string &thread) const;
    // The TUI holding `thread`, as it attached (none: no TUI, or its pid is no codex).
    std::optional<proc::Ref> tuiProcess(const std::string &thread) const;
    std::string tuiTerminal(const std::string &thread) const;
    // Lets go of a thread that is not ours (unsubscribes; not taken on again
    // while it stays loaded).
    void release(const std::string &thread);
    const json &limits() const { return limits_; }
    // Redeems a rate-limit reset credit (`creditId` empty: the server's pick) and
    // reads the limits again; `done` gets the outcome ("reset", "nothingToReset",
    // "noCredit", "alreadyRedeemed") or an error text.
    void redeemReset(const std::string &creditId, std::function<void(const std::string &outcome, const std::string &error)> done);
    const std::string &serverVersion() const { return serverVersion_; }
    // The subagent threads of `thread` that are working now, oldest first.
    // Finished ones stay listed (`state` "finished") until the thread's next turn ends.
    json subagentsOf(const std::string &thread) const;
    // The thread's turn ended: its finished subagents leave the list.
    void turnEnded(const std::string &thread);
    // A session's turn spawned `child` (spawnAgent item): wait for it.
    void spawned(const std::string &parent, const std::string &child);

protected:
    Link &link() override { return link_; }
    const Link &link() const override { return link_; }
    std::string locate() const override { return codexBinary(); }
    std::string endedText() const override { return "Codex app server ended"; }
    void onLost() override;
    void initialized(const json &result) override;

private:
    void rescan();
    // The account the app server says is logged in (account/read): the
    // email of a ChatGPT login, else null (an API key has no name).
    void readAccount(std::function<void(bool changed)> done);
    // A login or logout in progress (one at a time), see login() in the .cpp.
    struct Auth {
        bool active = false;
        bool logout = false;
        bool sent = false;           // the request went to the app server
        unsigned generation = 0;     // bumped when it ends: answers of an ended one are ignored
        json ref;
        std::string loginId, url, code;
        Clock::time_point connectBy; // the app server must be ready by then
        Clock::time_point until;     // the whole login
    };
    void beginAuth(const json &ref, bool logout);
    void sendAuth();
    void emitAuth(const std::string &state, const std::string &error = {});
    void finishAuth(bool ok, const std::string &error);
    void loginCompleted(const json &params);
    // account/read, then `done` with the account's type: chatgpt, apiKey or none.
    void confirmAccount(unsigned generation, std::function<void(const std::string &type)> done);
    void cancelOnServer(const std::string &loginId);
    void logVersions();
    void adopt(const std::string &id);
    // The ids of the threads this daemon started (new or resumed), kept in
    // codex-threads.json of the config directory so they stay detached across
    // a restart of the daemon. Load and save never throw: a missing or broken
    // file is an empty set.
    void loadOwn();
    void saveOwn() const;
    void rememberOwn(const std::string &thread);
    void forgetOwn(const std::string &thread);
    CodexSession *addSession(const json &thread, bool detached);
    void readLimits(std::function<void()> done = {});
    void setLimits(const json &limits, const json &credits);
    void listThreads(const std::string &cwd, bool archived, std::function<void(json)> done);
    void noteSubagent(const json &thread, bool fresh = false, bool finishedCounts = false);
    bool canExpect(const std::string &id) const;
    bool subagentEvent(const std::string &method, const json &params);

    CodexLink link_;
    void openFailed(Clock::time_point now);
    int openFailures_ = 0;
    Clock::time_point nextRescan_ = Clock::now();
    std::optional<Clock::time_point> lastStart_;
    json limits_ = {{"fiveHour", nullptr}, {"sevenDay", nullptr}, {"resets", nullptr}};
    json models_ = json::array();
    std::string serverVersion_;
    Auth auth_;
    std::set<std::string> own_;      // threads the daemon started: detached, also after a restart
    std::set<std::string> stopped_;  // threads stopped here: not adopted again
    std::set<std::string> adopting_; // thread/resume sent
    std::set<std::string> expected_; // threads whose resume answer is a fresh child (spawn item, later rescan)
    bool scanned_ = false;           // a rescan answered since the connect
    // Loaded subagent threads (parentThreadId set) by id: their parent, the
    // protocol entry and whether they work now.
    struct Subagent {
        std::string parent;
        json entry;
        bool active = false;
        bool listed = true; // false once finished and the parent's turn ended
    };
    std::map<std::string, Subagent> subagents_;
    // TUIs started by `pvai codex`, and the threads that are theirs: the one
    // `codex resume` named, and those taken on while it was the only TUI in
    // the thread's folder. When a TUI ends, its threads leave.
    struct Tui {
        unsigned long long id = 0;
        std::string cwd;
        std::set<std::string> threads;
        std::optional<proc::Ref> process; // the TUI itself (attach.pid), in memory only
        std::string terminal;             // the terminal program it runs in (attach.terminal)
    };
    std::vector<Tui> tuis_;
    // Threads left when their TUI ended: not taken on again while they stay
    // loaded (another client may hold them); once unloaded, forgotten.
    std::set<std::string> released_;
};

} // namespace pvai
