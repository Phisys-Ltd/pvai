// Installing an assistant and logging it in, from the app (PROTOCOL.md,
// "Install and login"): one child process per assistant at a time, its
// output read as it comes. An install is a shell script (its plan of steps in
// a "pvai-steps: NAME ..." line, the running step in "pvai-step: NAME" lines,
// the progress of a download in "pvai-percent: N" lines); a login runs the
// assistant's own login command in a pseudo-terminal, which shows a link and
// a code (Claude Code asks for a code back instead; Codex logs in and out
// through its app server, see CodexBackend). A logout runs the assistant's
// own logout command like an install runs its script.
#pragma once

#include "common.h"

#include "sys.h"

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace pvai {

class Setup {
public:
    using Clock = std::chrono::steady_clock;
    // Every event goes to every app; `finished` runs when a task ended
    // (the assistant's name, its kind: install, login or logout, success, and
    // the reason of a failure as far as the log may hold it: an install's
    // `error`, for a login only words of our own, never its output; else empty).
    using Emit = std::function<void(const json &event)>;
    using Finished = std::function<void(const std::string &assistant, const std::string &kind, bool ok, const std::string &reason)>;

    Setup(Emit emit, Finished finished);
    ~Setup();
    Setup(const Setup &) = delete;
    Setup &operator=(const Setup &) = delete;

    // Each returns the reason for a `rejected`, or empty. `binary` is the
    // assistant's program for a login.
    std::string install(const std::string &assistant, const json &ref);
    // `method` "token" (Claude Code only): `claude setup-token`, whose token
    // is stored (claudeTokenPath), never sent on; "" or "account": the
    // assistant's own login. "bad-method" for anything else.
    std::string login(const std::string &assistant, const std::string &binary, const json &ref, const std::string &method = {});
    std::string logout(const std::string &assistant, const std::string &binary, const json &ref);
    std::string loginCode(const std::string &assistant, const std::string &code);
    std::string loginCancel(const std::string &assistant);
    bool busy(const std::string &assistant) const { return tasks_.count(assistant) > 0; }

    // The daemon's loop.
    std::vector<int> fds() const;
    void service(int fd);
    void tick(Clock::time_point now);
    std::optional<Clock::time_point> deadline() const;

private:
    struct Task {
        bool install = false;
        bool logout = false;
        bool token = false;  // login: `claude setup-token`; its output is never passed on
        json ref;
        pid_t pid = -1;
        int fd = -1;
        std::string buffer;  // output not yet a whole line (an install's, a logout's)
        std::string output;  // the output so far, without escape sequences (a login's)
        std::string step;    // install: the current step
        std::vector<std::string> plan; // install: all its steps, empty when the script did not say
        int percent = -1;    // install: of the current step, -1 when not known
        std::string state;   // login: waiting, code-needed
        std::string url, code, last;
        Clock::time_point until;
        // The process is on its way out (its output ended, it was cancelled or
        // timed out): the daemon's tick reaps it without ever blocking, and
        // the task ends when it has gone. `forced` is the reason of a task
        // ended by us ("cancelled", "timed out"), empty after a natural end.
        bool ending = false;
        std::string forced;
        std::optional<Clock::time_point> killAt; // SIGTERM sent: SIGKILL after this
        bool killed = false;
        // Windows only: the install script's file and folder, removed with the
        // task; and whether PowerShell said a policy blocks scripts.
        std::vector<std::string> scratch;
        bool blocked = false;
    };

    static const char *kindOf(const Task &task) { return task.install ? "install" : task.logout ? "logout" : "login"; }
    void spawn(const std::string &assistant, Task task, const std::vector<std::string> &argv, bool pty);
    void line(const std::string &assistant, Task &task, const std::string &text);
    void loginOutput(const std::string &assistant, Task &task);
    void end(const std::string &assistant, int status, const std::string &why = {});
    // Stops a task's process: SIGTERM now, SIGKILL if it is still there after
    // kKillAfter; the task ends with `why` once it is reaped.
    void stopTask(const std::string &assistant, Task &task, const std::string &why);
    // Whether the ended process has gone, without waiting; then the task ends.
    void reapEnding(const std::string &assistant);
    void finishNatural(const std::string &assistant, int status);
    void event(const std::string &assistant, const Task &task, const std::string &state, const std::string &error = {});

    Emit emit_;
    Finished finished_;
    std::map<std::string, Task> tasks_;
};

// The install script for an assistant (claude, codex, kimi), or empty;
// PVAI_INSTALL_<NAME> replaces it (a shell command, for tests).
std::string installScript(const std::string &assistant);

} // namespace pvai
