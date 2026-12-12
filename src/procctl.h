// All process inspection and signalling of `stop` with `force` lives here
// (the daemon calls nothing else); a Windows build gets its own
// implementation behind the platform layer (needs: startOf, exePath,
// cmdline, childrenOf, terminate, kill; or supported() false).
//
// The platform layer under `stop` with `force`: which process a session
// stands for, and whether a pid still is that process. A pid alone is never
// enough (it can be reused): the start time recorded when the session
// registered must match, and the program must be the expected one.
// Linux (/proc) and macOS (libproc) are implemented in procctl.cpp, Windows
// (pid_t is the process id there, as in sys.h) in procctl_win.cpp; elsewhere
// nothing is killable (`supported()` is false, so no session reports a pid).
#pragma once

#include <sys/types.h>

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <vector>

namespace pvai::proc {

enum class Kind {
    Wrapper,  // a `pvai run` (Claude Code's wrapper); its child is Claude Code
    CodexTui, // the `codex` TUI under `pvai codex`
};

// A process as the daemon recorded it. In memory only.
struct Ref {
    pid_t pid = 0;
    long long token = 0;     // the start time in the platform's own unit (compared for equality)
    long long startedAt = 0; // the same moment, Unix seconds
    Kind kind = Kind::Wrapper;
    std::string program;     // the configured agent program (path or name), may be empty
};

enum class Check { Ok, Gone, Mismatch };

bool supported();
struct Start {
    long long token = 0;
    long long startedAt = 0;
};
// The process's start time; none when there is no such process.
std::optional<Start> startOf(pid_t pid);
// The executable's path (empty when unknown) and the command line's words.
std::string exePath(pid_t pid);
std::vector<std::string> cmdline(pid_t pid);
std::vector<pid_t> childrenOf(pid_t pid);
// The parent's pid; 0 when unknown (no such process, or no way to tell).
pid_t parentOf(pid_t pid);
// This process's own pid.
pid_t selfPid();

// Whether an executable path is a shell (or a shell's launcher): what Claude
// Code runs a hook or status line command through (`/bin/sh -c ...`).
inline bool isShellProgram(const std::string &exe)
{
    const auto slash = exe.find_last_of("/\\");
    std::string name = slash == std::string::npos ? exe : exe.substr(slash + 1);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".exe") == 0)
        name.resize(name.size() - 4);
    for (const char *shell : {"sh", "dash", "bash", "zsh", "fish", "ksh", "mksh", "ash", "csh", "tcsh", "busybox", "env", "cmd", "powershell", "pwsh"})
        if (name == shell)
            return true;
    return false;
}
// The Claude Code process that ran this hook or status line: the first
// ancestor that is not a shell. 0 when it cannot be told (platform without
// process inspection, ancestry unreadable).
inline pid_t claudeAncestor()
{
    pid_t pid = parentOf(selfPid());
    for (int hops = 0; pid > 1 && hops < 16; ++hops) {
        const std::string exe = exePath(pid);
        if (exe.empty() || !isShellProgram(exe))
            return pid; // an unreadable program is not walked past: it is the best answer there is
        pid = parentOf(pid);
    }
    return 0;
}

// Whether `pid` runs a pvai wrapper: the daemon's own executable, or one
// named pvai or pvaiw.
bool isPvaiWrapper(pid_t pid);
// Whether `pid` runs the agent of `kind`: Claude Code (a `claude` program, or
// `node` running Claude Code's cli.js) for Wrapper; for CodexTui a `codex`
// program (or `node` running @openai/codex), never an `app-server`.
// `program` is the configured program, accepted by its name or resolved path.
bool isAgent(pid_t pid, Kind kind, const std::string &program);

// A Ref for a process just seen: none when the pid is not that kind of
// process (a refusal at register time), or the pid is the daemon, 1 or less.
std::optional<Ref> make(pid_t pid, Kind kind, const std::string &program);
// Whether `ref` still is the process it was made for. `why` says what failed.
Check verify(const Ref &ref, std::string &why);
// The signals, to one pid (never a group). Call verify() first. On Windows
// both end the process, and only a pid that verify() or agentChildren() just
// checked: it is checked again on the handle that ends it (procctl_win.cpp).
void terminate(pid_t pid); // SIGTERM
void kill(pid_t pid);      // SIGKILL
// The direct children of the (verified) process that run its agent.
std::vector<pid_t> agentChildren(const Ref &ref);

} // namespace pvai::proc
