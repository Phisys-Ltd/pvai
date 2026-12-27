// Claude Code: each session is a `pvai run` wrapper around a claude process
// in a PTY. Prompts and answers to dialogs are typed into it; the hooks,
// the status line and the transcript report back.
#pragma once

#include "session.h"
#include "transcript.h"

#include "sys.h"

#include <filesystem>
#include <map>

namespace pvai {

// The levels of Claude Code's /effort that a session can be set to.
inline json claudeEfforts() { return {"low", "medium", "high", "xhigh", "max"}; }

// The oldest `pvai run` that answers `answer`, `clearInput`, `mode`, `model`
// and `restart` as the daemon expects (0.5.44: the `key` class of `input`,
// the screen after a prompt that was not typed). Typing works with any.
constexpr const char *kMinWrapperVersion = "0.5.44";

class ClaudeSession : public Session {
public:
    // `wrapper` is the `pvai run` connection; the session ends with it.
    ClaudeSession(Host &host, Conn &wrapper, const json &registration);

    std::string assistant() const override { return "claude"; }
    json describe() const override;
    const std::string &claudeSession() const { return claudeSession_; }

    std::string answer(const std::string &choice) override;
    void loginDone() override;
    void interrupt() override;
    // Once Claude Code's own session id is known (`--resume` needs it), and
    // only under a wrapper that can (pvai 0.5.0 and later).
    bool restartable() const override { return canRestart_ && !claudeSession_.empty(); }
    std::string restart() override;
    std::string resumable() const;
    // The wrapper keeps the owner's label for its next register.
    void labelPushed(const std::string &label) override { wrapper_.send({{"type", "label"}, {"label", label}}); }
    // At the prompt (idle, or blocked by what the box holds), under a
    // wrapper that can (pvai 0.5.30 and later).
    bool clearable() const override { return canClear_ && (state_ == "idle" || (state_ == "waiting" && blocked_)); }
    std::string clear() override;
    std::string armUndelivered(const std::string &reason, bool inBox) override;
    json history(int limit) override;
    std::vector<Prompt> unsent() const override;
    std::vector<Prompt> pending() const override;
    std::string conversationId() const override { return claudeSession_; }
    bool wrapperTooOld() const override;
    const std::string &wrapperVersion() const { return wrapperVersion_; }
    // A wrapper that reports no version at all (before 0.5.52): no /model through it.
    bool wrapperUnversioned() const override { return wrapperVersion_.empty(); }
    void tick(Clock::time_point now) override;
    std::optional<Clock::time_point> deadline() const override;
    std::optional<proc::Ref> processRef() const override { return proc_; }
    bool terminateGracefully() override;
    void skewStartForTest() override
    {
        if (proc_)
            proc_->token += 1;
    }

    // From the hook, the status line and the wrapper.
    // `claudePid`: the Claude Code process that ran the hook or status line
    // (0: unknown). Only the one this wrapper started counts.
    void onHook(const json &event, long long claudePid);
    void onStatus(const json &status, long long claudePid);
    // The wrapper started Claude Code again (a restart): a new process.
    void onClaudePid(long long pid);
    void onInput(bool escape, const std::string &key = {});
    void onDraft(bool dirty);
    void onDialog(const std::string &kind);
    // `working`: the screen shows work going on (a spinner line above the
    // prompt box); empty from a wrapper that does not say.
    void onScreen(const std::string &text, bool prompt, const std::string &mode = {}, bool login = false,
                  std::optional<bool> working = std::nullopt);
    std::string setMode(const std::string &mode, const json &ref) override;
    std::string setModel(const std::string &model, const json &ref) override;
    json efforts() const override { return claudeEfforts(); }
    std::string setEffort(const std::string &effort, const json &ref) override;
    // `signal`: the wrapper itself was signalled (a closing terminal, a host going down).
    void onExited(int status, const std::string &screen, int signal = 0);
    std::vector<std::string> restoreArgs() const override { return args_; }
    std::string terminalProgram() const override { return terminal_; }
    // It exited by itself or was stopped; a wrapper that got a signal, or vanished without a word, did not.
    bool endedDeliberately() const override { return stopping_ || (exitedSeen_ && exitSignal_ == 0); }
    void onTyped(bool ok, const std::string &screen, const std::string &how = "", const std::string &reason = "", const std::string &box = "", const std::string &expected = "", int wakes = 0);
    void onSubmitted(bool ok, const std::string &why = "", const std::string &screen = "");
    void onSnapshot(const std::string &screen);
    bool confirmsDelivery() const override { return verify_; }

protected:
    bool wrapperOlder() const; // than the daemon; unversioned counts
    bool restartNow() const;
    void submit(const Prompt &prompt) override;
    void terminate();
    bool stopping_ = false; // `stop` asked for the end
    std::optional<proc::Ref> proc_; // the wrapper, as it registered (in memory only)
    long long claudePid_ = 0;       // the Claude Code the wrapper started; 0: not known, nothing counts
    long long droppedPid_ = 0;      // the foreign pid last logged, and when
    Clock::time_point droppedAt_{};

private:
    void armEscapeCheck(bool forceIdle = false);
    void runEscapeChecks(Clock::time_point now);
    void pollTranscript();
    void checkClaudeQueue();
    bool canSubmit() const override { return !(inFlight_ && queuedInClaude_); }
    void scanSubagents(Clock::time_point now);
    // Whether the transcript shows a turn that runs, from what the tail has
    // read (after one more read of the new bytes); see TranscriptTail::turnRunningNow.
    bool turnRunningNow(long long *runAt = nullptr);
    bool turnHoldsScreenBusy();
    bool turnSaidRunning() const;
    void catchUp();
    void syncMarks();
    static bool limitAhead(const json &limited);
    void drain(); // reads the transcript and hands the new entries to the subscribers
    void remember() const;
    void claimKept();
    void openScreenDialog();
    void logDialog(const std::string &text);
    std::string chosenLabel(const std::string &choice) const;
    bool restoredIdle() const;
    bool ownProcess(long long claudePid, const std::string &what);
    bool ours(const std::string &claudeSession, const std::string &source) const;
    void noteMode(const std::string &mode);
    void pressModeKey();
    void modeDone(const std::string &state, const std::string &error = {});
    void delivered();
    void dropQueued(const std::string &text);
    bool notDelivered(const std::string &screen, bool retry, bool quiet = false, const std::string &reason = "", const std::optional<std::string> &giveUp = std::nullopt);
    bool notDeliveredByReturn(const std::string &screen, const std::string &reason);
    bool notDeliveredForTest(const std::string &screen, const std::string &code);
    static std::string undeliveredMessage(const std::string &reason, bool stands);
    std::string staleNote() const;
    void dropUndelivered();
    void dropStuck(const std::string &why, bool fromQueue = true);
    void revealRetry();
    void lost(const Prompt &prompt, const std::string &why);
    void unblock();
    void retryIfBlocked();
    void endSlash();

    Conn &wrapper_;
    std::vector<std::string> args_; // `register.args`, what a restore starts it with again
    std::string terminal_;          // `register.terminal`
    bool exitedSeen_ = false;
    int exitSignal_ = 0;
    bool canRestart_ = false;
    std::string claudeSession_;
    std::string wrapperVersion_; // `register.version`, empty before 0.5.52
    std::string transcript_;
    TranscriptTail tail_;
    Clock::time_point nextTail_ = Clock::now();
    // A slash command went in: it ends with its output in the transcript,
    // not with a Stop.
    bool slashPending_ = false;
    bool slashModel_ = false; // the pending slash command is the one setModel queued
    bool slashEffort_ = false; // ... or the one setEffort queued
    std::string effortTarget_;
    json effortRef_;
    void effortDone(const std::string &state, const std::string &error = {});
    std::string modelTarget_;
    json modelRef_;
    std::optional<Clock::time_point> modelAt_; // the /model in Claude Code is due its output by then
    void modelDone(const std::string &state, const std::string &error = {});
    bool slashOpenedDialog(const std::string &screen) const; // a failed Return check that is its dialog
    void markSlash(const Prompt &prompt);
    bool typedUnchecked_ = false; // the wrapper answers `typed` also for a prompt sent anyway (0.5.71)
    bool uncheckedInFlight_ = false; // the prompt in flight was sent anyway
    bool submitCheck_ = false; // the wrapper checks that Return took (`submitCheck`, 0.5.63)
    std::size_t slashMark_ = 0;
    // A pending /compact also ends with any compaction in the transcript.
    bool slashCompact_ = false;
    std::size_t compactMark_ = 0;
    std::string slashText_;
    bool slashShell_ = false; // the pending command is a shell command (!): its output ends it
    std::size_t localDone() const { return slashShell_ ? tail_.shellOutputs() : tail_.localOutputs(); }
    std::string lastEvent_; // the last hook event's key, to drop one that comes twice
    Clock::time_point lastEventAt_{};
    // After an Esc in the terminal: where the transcript ended then, and
    // when to look whether Claude Code wrote an interrupt behind it.
    off_t escapeOffset_ = -1;
    std::vector<Clock::time_point> escapeChecks_;
    // The app asked to stop the turn: if no interrupt shows up in the
    // transcript, the turn is given up anyway and the queue dropped.
    bool forceIdle_ = false;
    // The text of the prompt the daemon typed last (with the mic mark), while
    // its turn is the one running: what Claude Code puts back into the box
    // when an Esc comes before any reply.
    std::string typedText_;
    bool clearIf_ = false; // the wrapper can empty the box only when it holds that text (`clearIf`)
    // A prompt went in; UserPromptSubmit should confirm it by then. Claude
    // Code without a login answers "Not logged in" and fires no hook.
    std::optional<Clock::time_point> submitDeadline_;
    long long typedAt_ = 0; // unix seconds when the last prompt was typed
    // The prompt in flight stands in Claude Code's own queue (the transcript
    // has its enqueue and no dequeue): it was typed while a turn still ran,
    // the box emptied, and no UserPromptSubmit comes until Claude Code takes
    // the queue up. It stays in flight, nothing is typed after it, and it is
    // reported when it is not taken up in kQueuedWait after the turn's end.
    bool returnWent_ = false; // the wrapper pressed Return for the prompt in flight (`submitted` ok)
    bool queuedInClaude_ = false;
    std::optional<Clock::time_point> queuedUntil_;
    static constexpr std::chrono::seconds kQueuedWait{20};
    // Turns Claude Code started on its own, seen so far (see wakeTurns()).
    std::size_t wakeMark_ = 0;
    // The usage limit the session waits on (see Session.limited in the
    // protocol), and how much of the tail's limit and turn-end counts has
    // been reacted to.
    json limited_;
    long long limitedSince_ = 0; // when limited_ was taken (unix seconds)
    void setLimited(const json &limited, long long since);
    void apiErrorEnded(const std::string &error);
    // The prompt of the running turn (from UserPromptSubmit), and the one a
    // login failure kept for after the login: in memory only.
    std::optional<Prompt> turnPrompt_, loginPrompt_;
    void keepForLogin();
    std::size_t hitMark_ = 0, clearMark_ = 0, endMark_ = 0, authMark_ = 0, replyMark_ = 0, retryMark_ = 0, errorMark_ = 0;
    bool loginSeen_ = false; // the footer shows "Not logged in" now
    // A turn ended in the transcript while busy: when to look whether the
    // Stop hook came (it does not for every end).
    std::optional<Clock::time_point> stopCheck_;
    static constexpr std::chrono::seconds kStopWait{3};
    static constexpr std::chrono::seconds kLimitGrace{180}; // past the reset, a limit is given up
    // The dialog the screen shows now (see onScreen), when a turn's one
    // counts, and the state it interrupted.
    std::string screenText_;
    std::optional<Clock::time_point> screenAt_;
    std::string screenFrom_ = "idle";
    std::string dialogLogged_; // the last log line about the screen dialog
    // Busy again since a screen dialog closed: the transcript's reply count
    // then. Empty once a reply, a hook or another dialog speaks for the turn.
    std::optional<std::size_t> restoredBusy_;
    Clock::time_point began_ = Clock::now();
    // Delivery under a wrapper that verifies (pvai 0.5.15 and later): the
    // prompt typed now, until UserPromptSubmit (or for a slash command the
    // wrapper's `typed`) confirms it; the wrapper's answer is due by
    // typedDeadline_. A prompt that did not go in is queued again in front
    // and the session blocked: waiting on a "screen" dialog showing the
    // screen, until the prompt box is free again (retryOnPrompt_: at once,
    // else only after the owner answered from the app).
    bool verify_ = false;
    // The test hook: armed (in memory only) until the next prompt is typed; then
    // `testPaste_` holds the reason while a paste without Return is awaited.
    struct TestUndelivered {
        std::string reason;
        bool inBox = false;
    };
    std::optional<TestUndelivered> testArmed_;
    std::optional<std::string> testPaste_;
    bool canClear_ = false;
    bool canPace_ = false; // the wrapper takes `paced` keys (0.5.33)
    // An AskUserQuestion dialog: a choice, the next question, a typed answer.
    std::string answerQuestion(const std::string &choice);
    void questionAnswered(bool advance);
    std::optional<Prompt> inFlight_;
    std::optional<Clock::time_point> typedDeadline_;
    std::optional<Prompt> slashPrompt_; // the pending slash or shell command as typed, for one retype
    bool snapshotPending_ = false;
    // The log line of a command that stays pending (claude.cpp, kSlashLogAfter).
    bool slashLogged() const;
    Clock::time_point slashLogAt() const;
    void beginSlashLog(Clock::time_point now);
    void endSlashLog(const std::string &status);
    std::optional<Clock::time_point> slashLogTime_; // the last one
    std::optional<Clock::time_point> slashLogWait_; // one waits for the wrapper's snapshot until then
    std::string slashLogLine_;
    bool blocked_ = false;
    bool blockedByReturn_ = false; // blocked because Claude Code did not take a Return (the prompt was tried once)
    bool returnFailed_ = false;
    std::string blockReason_; // dialogInfo.reason of that screen dialog: "update-installed"
    bool quietRetry_ = false; // blocked by a failed typed check that is retried: the app sees busy, no dialog
    std::string quietGist_;
    Clock::time_point quietUntil_{};
    bool retryOnPrompt_ = false;
    std::optional<Clock::time_point> typedPauseUntil_; // no retry typing before this (failed typed check)
    std::string failedScreen_;
    int sameFails_ = 0;
    bool typedPause() const;
    bool promptFree_ = false;
    // Since when the screen shows a free prompt box with no dialog and no
    // work at all (the wrapper says so): what ends a slash or shell command
    // that wrote no output and fired no hook, and a limit with no reset time.
    std::optional<Clock::time_point> idleScreenSince_;
    // A turn no hook announced (a background agent or task started it): the
    // wrapper's screen says Claude Code works (`working`) for kScreenBusy,
    // while the daemon thought it idle; the session counts as busy until a
    // hook ends it or the screen has shown no work for kScreenIdle.
    bool screenWorking_ = false;
    std::optional<Clock::time_point> workingSince_; // `working` has been true since then, with a free prompt box and no dialog
    bool screenBusy_ = false;                       // busy by the screen alone
    long long screenBusyAt_ = 0;                    // when it became so (unix time): older turn lines in the transcript are stale
    static constexpr std::chrono::seconds kScreenBusy{2};
    static constexpr std::chrono::seconds kScreenIdle{4};
    std::optional<Clock::time_point> slashSince_; // the pending slash command went in (or was submitted) then
    Clock::time_point quietFrom() const;          // needs idleScreenSince_
    static constexpr std::chrono::seconds kSlashQuiet{10};
    static constexpr std::chrono::seconds kShellQuiet{20};     // free screen after work seen: interrupted
    static constexpr std::chrono::seconds kShellNeverRan{600}; // free screen, work never seen
    static constexpr std::chrono::seconds kLimitQuiet{120};
    static constexpr std::chrono::seconds kRestoredQuiet{30};  // idle prompt after a dialog closed to busy: no turn runs
    static constexpr std::chrono::seconds kCompactQuiet{120};  // a compaction ends by its boundary or SessionStart; this only bounds one that never started
    bool limitExpired() const;
    bool slashAbandoned(Clock::time_point now) const;
    std::chrono::seconds slashQuiet() const;
    bool slashWorked_ = false; // the screen showed the pending shell command working
    bool sendUnchecked_ = false; // answer `send`: the next prompt without the check
    std::optional<Clock::time_point> retryAt_;
    // A mode change under way: Shift+Tab until the footer shows the mode,
    // at most once round the cycle.
    bool screenModes_ = false; // the wrapper reports the footer's mode (0.5.25)
    std::string modeTarget_, modeFrom_, modeSeen_;
    json modeRef_;
    int modePresses_ = 0;
    std::optional<Clock::time_point> modeDeadline_;
    // Subagents, from <transcript without .jsonl>/subagents/agent-<id>.meta.json:
    // by id, the meta file's mtime when last read and the protocol entry
    // (null once finished or given up).
    struct Subagent {
        std::filesystem::file_time_type mtime;
        json entry;
        json base; // the entry from the meta file alone, before a task notification or quiet time ended it
    };
    bool quiet() const;
    bool hasRunningSubagent() const;
    std::map<std::string, Subagent> subagents_;
    std::optional<std::filesystem::file_time_type> subagentsDirTime_; // the folder's mtime at the last full scan
    std::filesystem::file_time_type created_ = std::filesystem::file_time_type::clock::now();
    Clock::time_point nextSubagents_ = Clock::now();
    Clock::time_point lastTail_ = Clock::now(), lastSubagents_ = Clock::now();
};

// `pvai run` in the owner's terminal: theirs to end.
class TerminalClaudeSession : public ClaudeSession {
public:
    using ClaudeSession::ClaudeSession;
    bool detached() const override { return false; }
    std::string stop() override { return "not-detached"; }
};

// Started by the daemon (`pvai run --detached`), no terminal of its own.
class DetachedClaudeSession : public ClaudeSession {
public:
    using ClaudeSession::ClaudeSession;
    bool detached() const override { return true; }
    std::string stop() override;
    std::string restart() override;
    std::optional<StartRequest> replacement() const override { return replacement_; }

private:
    std::optional<StartRequest> replacement_;
};

class ClaudeBackend : public Backend {
public:
    using Backend::Backend;

    std::string name() const override { return "claude"; }
    std::string title() const override { return "Claude Code"; }
    json models() const override { return {"opus", "sonnet", "haiku", "fable"}; }
    json efforts() const override { return claudeEfforts(); }
    // Sessions come from wrappers whatever the daemon's PATH says.
    bool available() const override { return true; }
    bool installedHere() const override { return !binary().empty(); }
    void refreshLogin(std::function<void(bool changed)> done) override;
    json describe() const override;
    // The fallback token (PROTOCOL.md, "Claude token login"): `set-token`
    // stored one; `done` runs when what that changes is known. Logout drops
    // the token and the decision.
    void tokenStored(std::function<void()> done);
    void dropToken();
    // "token" (the fallback is active, or the environment has a token),
    // "account", or "none" (the account is not logged in and there is no token).
    std::string loginMethod() const;
    json modes() const override;
    static json claudeModes();

    void conversations(const std::string &cwd, std::function<void(std::vector<Conversation>)> done) override;
    void forget(const std::string &cwd, const std::string &id, std::function<void(const std::string &)> done) override;
    void start(const StartRequest &request, Started done) override;
    // The reason `start` would reject `request` for ("unknown-conversation",
    // "not-installed", "not-logged-in"), or empty.
    std::string startProblem(const StartRequest &request) const;

    // A wrapper registered: its session, of the kind it says.
    std::unique_ptr<ClaudeSession> attach(Conn &wrapper, const json &registration);

    // Where Claude Code keeps the transcripts of `cwd`.
    static std::string projectDir(const std::string &cwd);

protected:
    std::string binary() const override;

private:
    void launch(const std::string &bin, const StartRequest &request, Started done);
    bool trustTried_ = false; // the inbox trust run was decided for this daemon run
    // `claude auth status --json` with the stored token in its environment
    // (never on the command line); sets loggedIn_.
    void statusWithToken(std::function<void()> done);

    // The cached decision: the account login as the last check without the
    // token saw it (empty: not known), and whether the fallback is active.
    std::optional<bool> account_;
    bool fallback_ = false;

    // Conversation titles by transcript path, read once per (mtime, size).
    struct Title {
        std::filesystem::file_time_type mtime;
        std::uintmax_t size = 0;
        std::string title;
        bool known = false;
    };
    std::map<std::string, Title> titles_;
};

} // namespace pvai
