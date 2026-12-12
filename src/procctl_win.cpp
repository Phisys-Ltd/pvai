// procctl.h on Windows: which process a session stands for, and ending it.
//
// The same rules as procctl.cpp (POSIX): a pid is only ever trusted together
// with the start time recorded for it (here the creation time from
// GetProcessTimes, 100 ns since 1601) and the expected program. Every check
// opens one handle and asks everything on that handle; a process is ended on
// the very handle its identity was checked on, so a pid reused in between
// cannot be hit (an open handle keeps its process object, and with it the
// pid, from being reused).
//
// Windows has no SIGTERM: terminate() and kill() both end the process
// (TerminateProcess, or TerminateJobObject when the daemon started the
// process into a job of its own). The gentle stage for Claude is the
// wrapper's `terminate` message the daemon sends before. Since the daemon
// calls terminate()/kill() with a pid only, the identity verify() or
// agentChildren() last checked for that pid is remembered here, and the pid
// is ended only when the process behind a fresh handle still has it.
#ifdef _WIN32

#include "procctl.h"

#include "sys.h"

#include <shellapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>

namespace pvai::proc {

namespace {

// FILETIME of 1970-01-01 (100 ns since 1601).
constexpr long long kUnixEpoch = 116444736000000000LL;

class Handle {
public:
    explicit Handle(HANDLE h = nullptr) : h_(h) {}
    ~Handle()
    {
        if (h_)
            CloseHandle(h_);
    }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    Handle(Handle &&other) noexcept : h_(other.h_) { other.h_ = nullptr; }
    HANDLE get() const { return h_; }
    explicit operator bool() const { return h_ != nullptr; }

private:
    HANDLE h_;
};

enum class Open { Ok, Gone, Denied };

// A handle to `pid` with `access` (plus what the checks need).
Handle openProcess(pid_t pid, DWORD access, Open &result)
{
    result = Open::Gone;
    if (pid <= 0)
        return Handle();
    HANDLE h = OpenProcess(access | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!h) {
        // ERROR_INVALID_PARAMETER: no such process. Anything else (access
        // denied: another user's or a protected process) is not "gone".
        result = GetLastError() == ERROR_INVALID_PARAMETER ? Open::Gone : Open::Denied;
        return Handle();
    }
    result = Open::Ok;
    return Handle(h);
}

Handle openProcess(pid_t pid, DWORD access = 0)
{
    Open ignored;
    return openProcess(pid, access, ignored);
}

// The creation time of a still running process; none once it has exited (a
// handle keeps an exited process's object: as good as gone, like a zombie).
std::optional<Start> startOn(HANDLE h)
{
    if (WaitForSingleObject(h, 0) != WAIT_TIMEOUT)
        return std::nullopt;
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(h, &created, &exited, &kernel, &user))
        return std::nullopt;
    const long long token = static_cast<long long>((static_cast<unsigned long long>(created.dwHighDateTime) << 32) | created.dwLowDateTime);
    return Start{token, (token - kUnixEpoch) / 10000000LL};
}

// The executable's full path, forward slashes, UTF-8; empty when unknown.
std::string exeOn(HANDLE h)
{
    std::wstring buffer(1024, L'\0');
    for (;;) {
        DWORD size = static_cast<DWORD>(buffer.size());
        if (QueryFullProcessImageNameW(h, 0, buffer.data(), &size)) {
            buffer.resize(size);
            return sys::slashes(sys::narrow(buffer));
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || buffer.size() >= 32768)
            return {};
        buffer.resize(buffer.size() * 2);
    }
}

// The command line through NtQueryInformationProcess(ProcessCommandLineInformation),
// which needs only PROCESS_QUERY_LIMITED_INFORMATION (Windows 8.1 and later),
// split as CommandLineToArgvW splits it. Empty when it cannot be read: then a
// node-run Claude Code or Codex is recognised by nothing but a configured
// program that is node itself (the exe), as on macOS.
std::vector<std::string> cmdlineOn(HANDLE h)
{
    struct Unicode {
        USHORT Length;
        USHORT MaximumLength;
        PWSTR Buffer;
    };
    using Query = LONG(NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static const Query query = [] {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll ? reinterpret_cast<Query>(reinterpret_cast<void *>(GetProcAddress(ntdll, "NtQueryInformationProcess"))) : nullptr;
    }();
    if (!query)
        return {};
    constexpr ULONG kProcessCommandLineInformation = 60;
    std::vector<unsigned char> buffer(4096);
    for (int round = 0; round < 4; ++round) {
        ULONG needed = 0;
        const LONG status = query(h, kProcessCommandLineInformation, buffer.data(), static_cast<ULONG>(buffer.size()), &needed);
        if (status >= 0) {
            const auto *text = reinterpret_cast<const Unicode *>(buffer.data());
            if (!text->Buffer || text->Length == 0)
                return {};
            const std::wstring line(text->Buffer, text->Length / sizeof(wchar_t));
            int count = 0;
            LPWSTR *argv = CommandLineToArgvW(line.c_str(), &count);
            std::vector<std::string> words;
            if (!argv)
                return words;
            for (int i = 0; i < count; ++i)
                words.push_back(sys::narrow(argv[i]));
            LocalFree(argv);
            return words;
        }
        // STATUS_INFO_LENGTH_MISMATCH / STATUS_BUFFER_TOO_SMALL / STATUS_BUFFER_OVERFLOW
        if (needed <= buffer.size())
            return {};
        buffer.resize(needed);
    }
    return {};
}

std::string lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::string baseName(const std::string &path)
{
    const auto slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

// A program's name to compare: lower case, without ".exe" (also ".cmd" and
// ".bat": npm's shims for a node package).
std::string stem(const std::string &path)
{
    std::string name = lower(baseName(path));
    for (const char *suffix : {".exe", ".cmd", ".bat"}) {
        const std::string s = suffix;
        if (name.size() > s.size() && name.compare(name.size() - s.size(), s.size(), s) == 0) {
            name.resize(name.size() - s.size());
            break;
        }
    }
    return name;
}

// A path to compare: canonical when it exists, forward slashes, lower case
// (NTFS compares names without case).
std::string comparable(const std::string &path)
{
    std::error_code ec;
    const auto real = std::filesystem::canonical(std::filesystem::path(sys::widen(path)), ec);
    return lower(sys::slashes(ec ? path : sys::narrow(real.wstring())));
}

bool anyWord(const std::vector<std::string> &words, const std::string &needle)
{
    return std::any_of(words.begin(), words.end(), [&](const std::string &w) { return lower(sys::slashes(w)).find(needle) != std::string::npos; });
}

bool isInterpreter(const std::string &name)
{
    return name == "node" || name == "nodejs" || name == "bun";
}

std::string selfExe()
{
    static const std::string self = exeOn(GetCurrentProcess());
    return self;
}

bool wrapperOn(HANDLE h)
{
    const std::string exe = exeOn(h);
    if (exe.empty())
        return false;
    const std::string name = stem(exe);
    if (name == "pvai" || name == "pvaiw")
        return true;
    // An in-place update renames the running pvaiw.exe (say to pvaiw.exe.old)
    // before it copies the new one, and a running image keeps the path it had
    // when it started: so the base name may carry a further ".suffix". Only
    // for the wrapper; agents are matched exactly. (procctl.cpp has the
    // analogue for Linux, the " (deleted)" of /proc/<pid>/exe.)
    const std::string base = lower(baseName(exe));
    for (const char *prefix : {"pvai.exe.", "pvaiw.exe."})
        if (base.compare(0, std::strlen(prefix), prefix) == 0)
            return true;
    return !selfExe().empty() && lower(exe) == lower(selfExe());
}

bool agentOn(HANDLE h, Kind kind, const std::string &program)
{
    const std::string exe = exeOn(h);
    if (exe.empty())
        return false;
    const std::string name = stem(exe);
    const std::vector<std::string> words = cmdlineOn(h);
    const bool codex = kind == Kind::CodexTui;
    if (codex && anyWord(words, "app-server"))
        return false; // the shared app server is never a target
    const std::string standard = codex ? "codex" : "claude";
    const std::string package = codex ? "@openai/codex" : "@anthropic-ai/claude-code";
    if (name == standard)
        return true;
    // Claude Code's native install runs from versions/<number>, named by the version.
    if (!codex && lower(exe).find("/claude/versions/") != std::string::npos)
        return true;
    if (!program.empty()) {
        if (lower(exe) == comparable(program) || name == stem(program))
            return true;
        // A configured script run by node: the script is the command line's word.
        if (isInterpreter(name) && !words.empty() && std::any_of(words.begin() + 1, words.end(), [&](const std::string &w) {
                return !w.empty() && w[0] != '-' && comparable(w) == comparable(program);
            }))
            return true;
    }
    if (isInterpreter(name) && anyWord(words, package))
        return true;
    return false;
}

bool programOn(HANDLE h, Kind kind, const std::string &program)
{
    return kind == Kind::Wrapper ? wrapperOn(h) : agentOn(h, kind, program);
}

bool isSelf(pid_t pid)
{
    return static_cast<DWORD>(pid) == GetCurrentProcessId();
}

// What verify() or agentChildren() last found a pid to be: terminate() and
// kill() end that process and no other.
struct Known {
    long long token = 0;
    Kind kind = Kind::Wrapper;
    std::string program;
    bool child = false; // an agent under a wrapper (agentChildren)
};
std::mutex g_mutex;
std::map<pid_t, Known> g_known;

void remember(pid_t pid, const Known &known)
{
    std::lock_guard lock(g_mutex);
    g_known[pid] = known;
}

void forget(pid_t pid)
{
    std::lock_guard lock(g_mutex);
    g_known.erase(pid);
}

std::optional<Known> known(pid_t pid)
{
    std::lock_guard lock(g_mutex);
    const auto it = g_known.find(pid);
    return it == g_known.end() ? std::nullopt : std::optional<Known>(it->second);
}

// Children of `parent` (created at `parentToken`): a pid in the snapshot names
// its parent by id only, and that id may since have been reused, so a child
// created before the parent is somebody else's.
std::vector<pid_t> childrenSince(pid_t parent, long long parentToken)
{
    std::vector<pid_t> out;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return out;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        if (entry.th32ParentProcessID != static_cast<DWORD>(parent) || entry.th32ProcessID == static_cast<DWORD>(parent)
            || entry.th32ProcessID == 0)
            continue;
        const pid_t pid = static_cast<pid_t>(entry.th32ProcessID);
        const Handle h = openProcess(pid);
        if (!h)
            continue;
        const auto start = startOn(h.get());
        if (start && start->token >= parentToken)
            out.push_back(pid);
    }
    CloseHandle(snapshot);
    return out;
}

// Ends `pid` if, on the handle that ends it, it still is what verify() or
// agentChildren() found. A wrapper takes its agent children along: Windows
// has no SIGTERM the wrapper could pass on to Claude Code.
void end(pid_t pid, UINT code)
{
    const auto expected = known(pid);
    if (!expected || pid <= 1 || isSelf(pid))
        return;
    const Handle h = openProcess(pid, PROCESS_TERMINATE);
    const auto start = h ? startOn(h.get()) : std::nullopt;
    const bool program = expected->child ? agentOn(h.get(), Kind::Wrapper, expected->program)
                                         : programOn(h.get(), expected->kind, expected->program);
    if (!start || start->token != expected->token || !program) {
        forget(pid);
        return;
    }
    // The children, each held on its own checked handle before the parent goes.
    std::vector<Handle> children;
    if (expected->kind == Kind::Wrapper && !expected->child)
        for (const pid_t child : childrenSince(pid, start->token)) {
            Handle c = openProcess(child, PROCESS_TERMINATE);
            const auto cs = c ? startOn(c.get()) : std::nullopt;
            if (cs && cs->token >= start->token && agentOn(c.get(), Kind::Wrapper, expected->program))
                children.push_back(std::move(c));
        }
    // A process the daemon started into a job of its own: the job (it and
    // what it started). Only when the handle's process really is in that job.
    BOOL inJob = FALSE;
    HANDLE job = sys::childJob(pid);
    if (job && IsProcessInJob(h.get(), job, &inJob) && inJob)
        TerminateJobObject(job, code);
    else
        TerminateProcess(h.get(), code);
    for (const Handle &child : children)
        TerminateProcess(child.get(), code);
    forget(pid); // verify() or agentChildren() name it again before the next step
}

} // namespace

bool supported() { return true; }

std::optional<Start> startOf(pid_t pid)
{
    const Handle h = openProcess(pid);
    return h ? startOn(h.get()) : std::nullopt;
}

std::string exePath(pid_t pid)
{
    const Handle h = openProcess(pid);
    return h ? exeOn(h.get()) : std::string();
}

std::vector<std::string> cmdline(pid_t pid)
{
    const Handle h = openProcess(pid);
    return h ? cmdlineOn(h.get()) : std::vector<std::string>();
}

pid_t selfPid() { return static_cast<pid_t>(GetCurrentProcessId()); }

// The parent named by the process snapshot, unless it started after the
// child (its id was reused: the real parent is gone).
pid_t parentOf(pid_t pid)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return 0;
    pid_t parent = 0;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry))
        if (entry.th32ProcessID == static_cast<DWORD>(pid)) {
            parent = static_cast<pid_t>(entry.th32ParentProcessID);
            break;
        }
    CloseHandle(snapshot);
    if (parent <= 0)
        return 0;
    const auto own = startOf(pid);
    const auto up = startOf(parent);
    return own && up && up->token <= own->token ? parent : 0;
}

std::vector<pid_t> childrenOf(pid_t pid)
{
    const auto start = startOf(pid);
    return start ? childrenSince(pid, start->token) : std::vector<pid_t>();
}

bool isPvaiWrapper(pid_t pid)
{
    const Handle h = openProcess(pid);
    return h && wrapperOn(h.get());
}

bool isAgent(pid_t pid, Kind kind, const std::string &program)
{
    const Handle h = openProcess(pid);
    return h && agentOn(h.get(), kind, program);
}

std::optional<Ref> make(pid_t pid, Kind kind, const std::string &program)
{
    if (pid <= 1 || isSelf(pid))
        return std::nullopt;
    const Handle h = openProcess(pid);
    if (!h)
        return std::nullopt;
    const auto start = startOn(h.get());
    if (!start || !programOn(h.get(), kind, program))
        return std::nullopt;
    return Ref{pid, start->token, start->startedAt, kind, program};
}

Check verify(const Ref &ref, std::string &why)
{
    const std::string pid = "pid " + std::to_string(ref.pid);
    if (ref.pid <= 1 || isSelf(ref.pid)) {
        why = pid + " is not a target";
        return Check::Mismatch;
    }
    Open opened;
    const Handle h = openProcess(ref.pid, 0, opened);
    if (!h) {
        forget(ref.pid);
        if (opened == Open::Denied) {
            why = pid + " cannot be inspected (" + sys::lastError() + ")";
            return Check::Mismatch;
        }
        why = pid + " no longer exists";
        return Check::Gone;
    }
    const auto start = startOn(h.get());
    if (!start) {
        forget(ref.pid);
        why = pid + " no longer exists";
        return Check::Gone;
    }
    if (start->token != ref.token) {
        forget(ref.pid);
        why = pid + " has another start time (" + std::to_string(start->token) + ", recorded " + std::to_string(ref.token) + ")";
        return Check::Mismatch;
    }
    if (!programOn(h.get(), ref.kind, ref.program)) {
        forget(ref.pid);
        const std::string exe = exeOn(h.get());
        why = pid + " runs " + (exe.empty() ? std::string("an unknown program") : exe) + ", not the expected "
            + (ref.kind == Kind::Wrapper ? "pvai wrapper" : "codex");
        return Check::Mismatch;
    }
    remember(ref.pid, Known{ref.token, ref.kind, ref.program, false});
    return Check::Ok;
}

void terminate(pid_t pid) { end(pid, 128 + 15); }
void kill(pid_t pid) { end(pid, 128 + SIGKILL); }

std::vector<pid_t> agentChildren(const Ref &ref)
{
    std::vector<pid_t> out;
    if (ref.kind != Kind::Wrapper)
        return out;
    for (const pid_t child : childrenSince(ref.pid, ref.token)) {
        if (child <= 1 || isSelf(child))
            continue;
        const Handle h = openProcess(child);
        const auto start = h ? startOn(h.get()) : std::nullopt;
        if (start && agentOn(h.get(), Kind::Wrapper, ref.program)) {
            remember(child, Known{start->token, Kind::Wrapper, ref.program, true});
            out.push_back(child);
        }
    }
    return out;
}

} // namespace pvai::proc

#endif // _WIN32
