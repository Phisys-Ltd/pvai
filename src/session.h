// What every kind of session and every assistant has in common. The daemon
// (daemon.cpp) holds the peers and routes the protocol; a Backend is one
// assistant on this host (Claude Code, Codex, ...), a Session one running
// conversation of it. A new assistant is one Backend subclass and its
// Session subclasses, registered in Daemon's constructor; no handler in
// the daemon names an assistant.
#pragma once

#include "common.h"
#include "procctl.h"
#include "text.h"

#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pvai {

using Clock = std::chrono::steady_clock;

struct Prompt {
    std::string text;
    bool voice = false;
    json ref; // the app's `ref`, for `delivered`
    std::vector<std::string> files; // uploaded files (paths in the session's inbox) that go with it
    bool agent = false; // an agent message the owner released ([Message ...] first line)
    bool modelSwitch = false; // Claude Code's /model or /effort from setModel or setEffort: its output tells the outcome
    int typedFailures = 0; // typed checks that failed for it in a row (transient reasons do not count)
    std::optional<Clock::time_point> typedSince; // its first failed typed check; transient reasons give up only after a bound
    int returnFailures = 0; // Returns Claude Code did not take for it: the second one drops it
    std::uint64_t id = 0; // pvai's number for a prompt ("q<id>" in `queue`, for `unqueue`); Session::prompt gives every prompt one, a kept prompt brings its own
    std::string origin; // who sent it: the device's fingerprint, "owner" for this host's own clients; empty for a prompt of the daemon itself
    std::string released; // an agent message's key (sender and proposal), taken once unless it is lost
};

struct StartRequest {
    std::string cwd; // an existing directory
    std::string label;
    std::vector<std::string> args;
    std::string resume; // a Conversation's id, or empty for a new one
    std::string id;     // the session id to take (a wrapper replaced), or empty for a new one
};

class Session;

// What backends and sessions need from the daemon.
class Host {
public:
    virtual ~Host() = default;
    virtual void broadcast(const json &message) = 0; // to every app
    virtual void sessionsChanged() = 0;              // a `sessions` list is due
    virtual void assistantsChanged() = 0;            // an `assistants` message is due (models, login, account moved)
    virtual void toSubscribers(const std::string &session, const json &message) = 0;
    // Live sessions only: an ended one is gone from here at once.
    virtual Session *session(const std::string &id) = 0;
    virtual std::vector<Session *> sessions() = 0;
    virtual void addSession(std::unique_ptr<Session> session) = 0;
    // A child process with stdin from /dev/null; `done` gets its exit status
    // (-1 when killed after `timeout`) and stdout and stderr together. `env`
    // is set in the child on top of the daemon's environment (never put a
    // secret on `argv`).
    virtual void runProcess(const std::vector<std::string> &argv, std::chrono::seconds timeout,
                            std::function<void(int status, const std::string &output)> done,
                            const std::vector<std::pair<std::string, std::string>> &env = {}) = 0;
    virtual void log(const std::string &text) = 0;
    // A released agent message (Prompt::released) was lost before it went in.
    virtual void forgetReleased(const std::string &) {}
    // An id for a new Claude Code session ("w" and eight hex digits) that is
    // not in use.
    virtual std::string newSessionId() = 0;
    // The prompts kept for an ended conversation of `cwd` (oldest first),
    // taken out of the daemon's memory: a session that went on with that
    // conversation queues them again.
    virtual std::vector<Prompt> takeKept(const std::string &conversation, const std::string &cwd) = 0;
    // The owner renames a session: answers the reason to reject ("bad-label",
    // "taken") or empty when it went through (stored, kept over restarts).
    virtual std::string renameSession(Session &session, const std::string &label) = 0;
    // Entries on their way to the subscribers, in order: the daemon adds what
    // it knows that the assistant's own record does not (`from`, the guest
    // who sent a prompt; see "Sharing a session"). Not part of the transcript.
    virtual void decorateEntries(Session &, std::vector<json> &) {}
    // `session.history(limit)` as the apps see it: decorated, with the
    // daemon's own entries (dialog answers) in their place.
    virtual json historyView(Session &session, int limit);
};

class Session {
public:
    Session(Host &host, std::string id, std::string cwd, std::string label);
    virtual ~Session() = default;
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    const std::string &id() const { return id_; }
    const std::string &label() const { return label_; }
    const std::string &cwd() const { return cwd_; }
    const std::string &state() const { return state_; }
    // A label from the assistant or the starting request; ignored once the
    // owner renamed the session.
    void setLabel(const std::string &label);
    // The owner's rename (already checked): wins over every setLabel after it.
    void applyLabel(const std::string &label);
    std::string rename(const std::string &label) { return host_.renameSession(*this, label); }
    virtual std::string assistant() const = 0;
    // Started by the daemon (stop ends it), not in a terminal or TUI of the
    // owner's.
    virtual bool detached() const = 0;
    // `stop` can end it: what the daemon started, and what nobody else holds.
    virtual bool stoppable() const { return detached(); }
    // The process `stop` with `force` may end for this session, as recorded
    // when it registered or attached: a Claude wrapper under `pvai run` or
    // `pvai start`, a Codex TUI under `pvai codex`. None for the rest.
    virtual std::optional<proc::Ref> processRef() const { return std::nullopt; }
    // `force`'s first stage for a session whose process takes a message
    // (Claude's wrapper: `terminate`). Returns whether it sent one.
    virtual bool terminateGracefully() { return false; }
    // What a restore after a reboot needs of it (PROTOCOL.md, "Restoring sessions
    // after a reboot"): the arguments to start it with again (the model), the
    // terminal program it runs in (a session in a terminal; empty when unknown),
    // and whether its end was the owner's or the assistant's own doing rather
    // than a signal or a vanished process (a host going down).
    virtual std::vector<std::string> restoreArgs() const;
    virtual std::string terminalProgram() const { return {}; }
    virtual bool endedDeliberately() const { return false; }
    // A session of pvai's own (started by the daemon, or held by a wrapper or
    // TUI of pvai), not one the daemon only sees (a thread another client of
    // Codex's app server runs). Only these are restored.
    virtual bool restorable() const { return true; }
    // Test hook: records another start time, as a reused pid would have.
    virtual void skewStartForTest() {}
    // The entry in `sessions`.
    virtual json describe() const;
    json queueView() const;

    // The app's requests. Each returns the reason for a `rejected`, or empty.
    // A prompt is queued and goes in when the session's prompt is free;
    // true when it went in at once.
    bool prompt(const Prompt &prompt);
    const std::deque<Prompt> &queued() const { return queue_; }
    // Takes a queued prompt (`queue[].id`, "q<n>") out again before it is
    // typed: "" and its whole text in `text`, or "not-queued" (typed
    // already, dropped, or no such prompt).
    std::string unqueue(const std::string &id, std::string &text);
    // What the app sent and the assistant has not taken: a prompt typed
    // and not confirmed yet, then the queue. Not the daemon's own commands.
    virtual std::vector<Prompt> unsent() const;
    // Every prompt the daemon holds that has still to go in; its files stay in
    // the inbox when room is made.
    virtual std::vector<Prompt> pending() const { return unsent(); }
    // The assistant's own id of the conversation, once known; the daemon
    // keeps what this session did not take under it when the session ends.
    virtual std::string conversationId() const { return {}; }
    // The `pvai run` that holds the session is too old for the requests that
    // need it to do more than type (see kMinWrapperVersion).
    virtual bool wrapperTooOld() const { return false; }
    virtual bool wrapperUnversioned() const { return false; }
    // A typed prompt counts only once the assistant confirms it (`delivered`).
    virtual bool confirmsDelivery() const { return false; }
    virtual std::string answer(const std::string &choice) = 0;
    // Switches the session's mode (one of its backend's `modes`); the
    // result follows as a `mode` event to every app.
    virtual std::string setMode(const std::string &, const json &) { return "not-supported"; }
    // Switches the session's model (one of its backend's `models`, or any
    // name the assistant takes); the result follows as a `model` event.
    virtual std::string setModel(const std::string &, const json &) { return "not-supported"; }
    // The effort levels this session's assistant takes (its backend's
    // `efforts`), empty when it has none.
    virtual json efforts() const { return json::array(); }
    // Switches the session's effort (one of `efforts`); the result follows
    // as an `effort` event.
    virtual std::string setEffort(const std::string &, const json &) { return "not-supported"; }
    // Redeems a rate-limit reset credit of the account (`creditId`, empty: any);
    // the outcome follows as a `usageReset` event.
    virtual std::string usageReset(const std::string &, const json &) { return "not-supported"; }
    virtual std::string stop() = 0;
    virtual void interrupt() = 0;
    // Ends the session's process and starts it again, going on with the
    // same conversation (a newer installed version takes over); the session
    // keeps its id.
    virtual bool restartable() const { return false; }
    virtual std::string restart() { return "not-restartable"; }
    // What the daemon starts once this session is gone: a restart that
    // replaces the wrapper itself.
    virtual std::optional<StartRequest> replacement() const { return std::nullopt; }
    // Empties the session's prompt box (the owner's draft, a command left
    // in shell mode), so that queued prompts can go in.
    virtual bool clearable() const { return false; }
    virtual std::string clear() { return "not-supported"; }
    // A test hook (see `test-undelivered`): the next prompt ends undelivered with `reason`.
    virtual std::string armUndelivered(const std::string &, bool) { return "not-supported"; }
    // Up to `limit` of the last conversation entries, oldest first.
    virtual json history(int limit) = 0;

    // Time-driven work (escape checks, transcript polling) and when it is
    // next due.
    virtual void tick(Clock::time_point) {}
    virtual std::optional<Clock::time_point> deadline() const { return std::nullopt; }

    // The assistant's own version, shown in `usage`; a change is news.
    void setVersion(const std::string &version);

    // Gone from `sessions` at the end of the daemon's loop.
    void end();
    bool ended() const { return ended_; }
    // A login went through (or a turn worked): the next login problem is news again.
    void rearmLogin() { loginReported_ = false; }
    // A login (or a stored token) went through on this host: a session may offer what the missing login cost it.
    virtual void loginDone() {}

protected:
    // Types the oldest queued prompt when the session's prompt is free.
    bool deliver();
    bool held_ = false; // a prompt was dropped after refused Returns: the queue is not typed until the owner acts or a hook shows work
    virtual bool canSubmit() const { return true; }
    virtual void submit(const Prompt &prompt) = 0;
    // The owner's prompt came in (queued or typed at once): a dialog that
    // does not block may close.
    virtual void promptAccepted(const Prompt &) {}

    // A turn ended: what to speak, to every app.
    // `exact`: `answer` is the whole text to speak (an error message), not an
    // answer to find the 🔊 line or the first sentence in.
    void say(const std::string &answer, bool exact = false);
    // `held` (since 0.15.0): the prompt stays in the assistant's own queue,
    // counts as delivered and goes in with the next one.
    void attention(const std::string &kind, const std::string &text, bool held = false);
    // The assistant's login is gone or no longer good: `attention` of kind
    // "login", once per incident (until a turn succeeds or a login goes through).
    void loginAttention(const std::string &text);
    // The whole history again to every subscriber (the conversation moved).
    void historyReset();
    void sendEntries(std::vector<json> entries);
    // The session list moved; a new state goes into the daemon's log.
    void changed();
    // The assistant retries on its own: `attempt`, `of`, `at` (epoch seconds),
    // `status` (HTTP) and `text` (at most 200 bytes) are set when known.
    // Broadcast when it changes; clearRetry when answers flow again or the turn ends.
    void setRetry(json retry);
    void clearRetry() { setRetry(nullptr); }
    // `usage` to every app.
    void usageChanged();
    // The owner or the assistant answered a dialog the session waited on:
    // the turn goes on.
    void resumeFromDialog();

    Host &host_;
    std::string id_;
    std::string cwd_;
    std::string label_;
    bool renamed_ = false; // the owner chose label_: setLabel leaves it
    // The session's own process (a Claude wrapper) learns the owner's label.
    virtual void labelPushed(const std::string &) {}
    std::string state_ = "starting";
    std::string dialog_; // while waiting: "permission", "question" or "trust"
    json retry_;         // the assistant retries a throttled or broken request (retryJson); null otherwise
    json dialogInfo_;    // what the dialog is about (dialogInfo()); shown while dialog_ is set
    std::deque<Prompt> queue_;
    bool draft_ = false;     // the owner has typed into the prompt and not sent it
    bool voiceTurn_ = false; // the running turn's prompt was spoken
    bool spokenLast_ = false; // the owner's last own prompt was spoken
    bool prompted_ = false;  // the running turn began with a prompt (promptVoice ran)
    std::string turnOrigin_; // the running turn's prompt's `origin`; empty when no app's prompt started it
    // A turn starts with `text` as its prompt: spoken when it has the 🎙
    // mark; an agent message (`[Message `) goes on as the owner's last
    // prompt did, any other text is the owner typing and ends that.
    // `typed` is the prompt the daemon typed itself, when the hook confirms
    // one: its own flags decide (a 🎙 prompt is spoken, an agent message
    // changes nothing, any other text is the owner's), not the text, which
    // Claude Code may have wrapped (a paste).
    // The turn's origin is the prompt's, none without `typed`; `keepOrigin`
    // leaves it as it was (the same prompt seen a second time).
    void promptVoice(const std::string &text, const Prompt *typed = nullptr, bool keepOrigin = false);
    // A turn without a prompt (a background task or agent came back): it
    // is spoken when the owner's last prompt was.
    void wakeVoice() { voiceTurn_ = spokenLast_; }
    // A turn ended or was given up: the next one starts clean.
    void turnOver()
    {
        retry_ = nullptr;
        voiceTurn_ = false;
        prompted_ = false;
        turnOrigin_.clear();
    }
    json turnOrigin() const { return turnOrigin_.empty() ? json() : json(turnOrigin_); }
    json usage_;             // context window, rate limits, model, cost, version
    json mode_;              // the permission mode's id, null when unknown
    json effort_;            // the effort level, null when unknown

    // A mode change is done or failed (`error`): every app hears it.
    void modeEvent(const json &ref, const std::string &state, const std::string &error = {});
    // A model change is done or failed: every app hears it.
    void modelEvent(const json &ref, const std::string &model, const std::string &state, const std::string &error = {});
    // usage.model moved: the new one, and when the assistant changed it on
    // its own (a limit, a fallback), an `attention` of kind "model".
    void noteModel(const std::string &model, const std::string &why = {});
    // An effort change is done or failed: every app hears it.
    void effortEvent(const json &ref, const std::string &effort, const std::string &state, const std::string &error = {});
    // The effort level moved (a switch, the owner's /effort, a thread's settings).
    void noteEffort(const json &effort);

private:
    bool ended_ = false;
    bool loginReported_ = false;
    std::string loggedState_ = "starting";
};

// A session that keeps its last entries itself (the assistant has no
// transcript file to read): `history` answers from the buffer.
class BufferedSession : public Session {
public:
    using Session::Session;
    json history(int limit) override;

protected:
    // Buffers the entries and sends them to the subscribers (unless quiet()).
    void pushEntries(std::vector<json> fresh);
    // A turn that failed: a text entry "<assistant>: <message>" ("the turn
    // failed" for an empty one; "<assistant> is not logged in." for a login
    // problem, which also sends the login attention) and `say` of it.
    void failure(const std::string &assistant, const std::string &message, bool login);
    // Drops the oldest entries beyond what `history` keeps.
    void trimEntries();
    virtual bool quiet() const { return false; }

    std::deque<json> entries_;
};

// An ended conversation that `start` can resume.
struct Conversation {
    std::string id;
    std::string title;
    long long at = 0; // last activity, Unix time
};

class Backend {
public:
    // `done` gets the new session's id, or the reason for a `rejected`.
    using Started = std::function<void(const std::string &session, const std::string &reason)>;
    struct UpdateResult {
        std::string before, after; // versions
        std::string error;         // why the update failed
    };

    explicit Backend(Host &host);
    virtual ~Backend() = default;
    Backend(const Backend &) = delete;
    Backend &operator=(const Backend &) = delete;

    virtual std::string name() const = 0;  // "claude", "codex"; `start.assistant`
    virtual std::string title() const = 0; // for the app: "Claude Code"
    virtual json models() const = 0;       // what `start` can ask for
    virtual json modes() const { return json::array(); } // [{id, name}] a session's mode can be
    virtual json efforts() const { return json::array(); } // the effort levels a session can be set to
    virtual bool available() const = 0;    // installed on this host, or sessions of it can come
    // `start` can start it: its program is on this host.
    virtual bool installedHere() const { return available(); }
    virtual json describe() const;         // the entry in `welcome.assistants`

    // The installed version, empty when unknown; read in the background.
    const std::string &installed() const { return installed_; }
    // Logged in on this host: true, false, or null when unknown.
    const json &loggedIn() const { return loggedIn_; }
    // The account's name (an email) when the assistant says it, else null
    // (a token login, an API key, not known). Never a token.
    const json &account() const { return accountName_; }
    // An assistant that logs in and out itself, without a child process of
    // Setup (Codex: its app server): the daemon hands login, login-cancel and
    // logout to it; it sends the `login` and `logout` events itself and reads
    // the login again when it is done. Each returns the reason for a
    // `rejected`, or empty.
    virtual bool ownAuth() const { return false; }
    virtual bool authBusy() const { return false; }
    virtual std::string login(const json &, const std::string &) { return "not-supported"; }
    virtual std::string loginCancel() { return "no-login"; }
    virtual std::string logout(const json &) { return "not-supported"; }
    // Reads it again where the assistant can say (`done` with true when it
    // changed); after an install, looks for the program again.
    virtual void refreshLogin(std::function<void(bool changed)> done) { done(false); }
    virtual void findProgram() {}
    // The program `start` and a login run, empty when not installed.
    std::string program() const { return binary(); }
    // What says why `start` answers `no-assistant`, where the program said it;
    // the `text` of that `rejected`.
    virtual std::string unavailableText() const { return {}; }
    void refreshVersion(std::function<void()> done = {});
    virtual void update(std::function<void(const UpdateResult &)> done);

    virtual void conversations(const std::string &cwd, std::function<void(std::vector<Conversation>)> done) = 0;
    // Deletes an ended conversation for good; `done` gets the reason for a
    // `rejected`, or empty.
    virtual void forget(const std::string &, const std::string &, std::function<void(const std::string &)> done)
    {
        done("not-supported");
    }
    virtual void start(const StartRequest &request, Started done) = 0;

    // A process of this assistant that pvai started in the owner's terminal
    // (`pvai codex`) said hello; `id` stands for it until processEnded.
    virtual void processStarted(unsigned long long, const json &) {}
    // Processes of this backend that serve every session (Kimi's one `kimi
    // acp`): never the target of `stop` with `force`.
    virtual std::vector<pid_t> sharedProcesses() const { return {}; }
    virtual void processEnded(unsigned long long) {}

    // The daemon's loop: an fd to watch, its events, time-driven work.
    virtual int fd() const { return -1; }
    virtual short events() const { return 0; }
    virtual void service() {}
    virtual void tick(Clock::time_point) {}
    virtual std::optional<Clock::time_point> deadline() const { return std::nullopt; }

protected:
    virtual std::string binary() const = 0;
    virtual std::vector<std::string> updateArgs() const { return {"update"}; }

    Host &host_;
    std::string installed_;
    json loggedIn_;
    json accountName_; // see account()
    bool updating_ = false;
};

// Shared text helpers (trim, cut, oneLine and str are in text.h).
// The last line that starts with 🔊, without the marker.
std::string speakLine(const std::string &answer);
// The first sentence of an answer as plain text, at most about 200 bytes.
std::string firstSentence(const std::string &answer);
std::string basename(const std::string &path);
std::string isoTime(long long ms);
// The current time as isoTime gives it.
std::string nowIso();
// The context bar: `used` tokens against the model's window `size`; the
// percent is null unless both are numbers and the window is not empty.
json contextOf(const json &used, const json &size);
// Subagent entries, the earliest `startedAt` first.
void sortByStart(json &entries);
// A conversation's title or a subagent's description: one line of at most
// kTitleMax bytes.
std::string shortTitle(std::string_view text);
// The same without the leading mic mark of a spoken prompt.
std::string conversationTitle(std::string text);
// Newest first, at most kMaxConversations.
void trimConversations(std::vector<Conversation> &list);
// The model named by the last `-m` or `--model` in `args`, if one is.
std::optional<std::string> modelArgument(const std::vector<std::string> &args);
// The first word of a `--version` output that starts with a digit.
std::string versionIn(const std::string &output);

extern const char *const kMicMark;   // 🎙 + space
extern const char *const kSpeakMark; // 🔊
constexpr std::size_t kMaxConversations = 20;
constexpr std::size_t kTitleMax = 80;
constexpr std::size_t kDialogTextMax = 2000;

// `dialogInfo`: the tool a dialog is about (empty: none), what it would do
// (a command, a path, a URL, a question), the assistant's own words about
// it, and for a shell command its description; each cut to kDialogTextMax.
json dialogInfo(const std::string &tool, const std::string &text, const std::string &message,
                const std::string &description = {});

} // namespace pvai
