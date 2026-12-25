#include "procctl.h"

// POSIX only; Windows: procctl_win.cpp.
#ifndef _WIN32

#include <signal.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifdef __APPLE__
#include <libproc.h>
#include <sys/proc_info.h>
#endif

namespace pvai::proc {

namespace {

std::string baseName(const std::string &path)
{
    const auto slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

#ifdef __linux__
std::string stripDeleted(std::string path)
{
    static const std::string suffix = " (deleted)";
    if (path.size() > suffix.size() && path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0)
        path.resize(path.size() - suffix.size());
    return path;
}
#endif

std::string resolved(const std::string &path)
{
    std::error_code ec;
    const auto real = std::filesystem::canonical(path, ec);
    return ec ? path : real.string();
}

bool anyWord(const std::vector<std::string> &words, const std::string &needle)
{
    return std::any_of(words.begin(), words.end(), [&](const std::string &w) { return w.find(needle) != std::string::npos; });
}

bool isInterpreter(const std::string &name)
{
    return name == "node" || name == "nodejs" || name == "bun";
}

} // namespace

#ifdef __linux__

bool supported() { return true; }

namespace {
// Fields of /proc/PID/stat after the command (which may hold spaces and
// parentheses): index 0 is the state (field 3 of the file).
bool statFields(pid_t pid, std::vector<std::string> &fields)
{
    std::ifstream in("/proc/" + std::to_string(pid) + "/stat");
    std::string line((std::istreambuf_iterator<char>(in)), {});
    const auto close = line.rfind(')');
    if (close == std::string::npos)
        return false;
    std::istringstream rest(line.substr(close + 1));
    fields.clear();
    for (std::string f; rest >> f;)
        fields.push_back(f);
    return fields.size() > 20;
}

long long bootTime()
{
    static const long long boot = [] {
        std::ifstream in("/proc/stat");
        for (std::string line; std::getline(in, line);)
            if (line.rfind("btime ", 0) == 0)
                return std::atoll(line.c_str() + 6);
        return 0LL;
    }();
    return boot;
}
} // namespace

std::optional<Start> startOf(pid_t pid)
{
    std::vector<std::string> f;
    if (pid <= 0 || !statFields(pid, f))
        return std::nullopt;
    if (f[0] == "Z" || f[0] == "X") // a zombie is as good as gone
        return std::nullopt;
    const long long ticks = std::atoll(f[19].c_str()); // field 22 of the file
    const long hz = std::max<long>(1, ::sysconf(_SC_CLK_TCK));
    return Start{ticks, bootTime() + ticks / hz};
}

std::string exePath(pid_t pid)
{
    std::error_code ec;
    const auto target = std::filesystem::read_symlink("/proc/" + std::to_string(pid) + "/exe", ec);
    return ec ? std::string() : stripDeleted(target.string());
}

std::vector<std::string> cmdline(pid_t pid)
{
    std::ifstream in("/proc/" + std::to_string(pid) + "/cmdline", std::ios::binary);
    std::string all((std::istreambuf_iterator<char>(in)), {});
    std::vector<std::string> words;
    std::string word;
    for (char c : all) {
        if (c == '\0') {
            words.push_back(word);
            word.clear();
        } else {
            word += c;
        }
    }
    if (!word.empty())
        words.push_back(word);
    return words;
}

pid_t parentOf(pid_t pid)
{
    std::vector<std::string> f;
    return pid > 0 && statFields(pid, f) ? static_cast<pid_t>(std::atol(f[1].c_str())) : 0;
}

std::vector<pid_t> childrenOf(pid_t parent)
{
    std::vector<pid_t> out;
    std::error_code ec;
    for (std::filesystem::directory_iterator it("/proc", ec), end; !ec && it != end; it.increment(ec)) {
        const std::filesystem::directory_entry entry = *it;
        const std::string name = entry.path().filename().string();
        if (name.empty() || !std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isdigit(c); }))
            continue;
        std::vector<std::string> f;
        const pid_t pid = static_cast<pid_t>(std::atol(name.c_str()));
        if (statFields(pid, f) && std::atol(f[1].c_str()) == parent) // field 4: ppid
            out.push_back(pid);
    }
    return out;
}

#elif defined(__APPLE__)

bool supported() { return true; }

std::optional<Start> startOf(pid_t pid)
{
    proc_bsdinfo info{};
    if (pid <= 0 || proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) != static_cast<int>(sizeof info))
        return std::nullopt;
    if (info.pbi_status == 5) // SZOMB (<sys/proc.h> is not public)
        return std::nullopt;
    return Start{static_cast<long long>(info.pbi_start_tvsec) * 1000000LL + static_cast<long long>(info.pbi_start_tvusec),
                 static_cast<long long>(info.pbi_start_tvsec)};
}

std::string exePath(pid_t pid)
{
    char buf[PROC_PIDPATHINFO_MAXSIZE];
    const int n = proc_pidpath(pid, buf, sizeof buf);
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string();
}

// Not read on macOS: a node-run agent is then not recognised (see PROTOCOL.md).
std::vector<std::string> cmdline(pid_t) { return {}; }

pid_t parentOf(pid_t pid)
{
    proc_bsdinfo info{};
    if (pid <= 0 || proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) != static_cast<int>(sizeof info))
        return 0;
    return static_cast<pid_t>(info.pbi_ppid);
}

std::vector<pid_t> childrenOf(pid_t parent)
{
    std::vector<pid_t> out(256);
    for (;;) {
        const int bytes = proc_listpids(PROC_PPID_ONLY, static_cast<uint32_t>(parent), out.data(), static_cast<int>(out.size() * sizeof(pid_t))); // bytes (proc_listchildpids counts pids instead)
        if (bytes <= 0)
            return {};
        const std::size_t n = static_cast<std::size_t>(bytes) / sizeof(pid_t);
        if (n < out.size()) {
            out.resize(n);
            return out;
        }
        out.resize(out.size() * 2);
    }
}

#else

bool supported() { return false; }
std::optional<Start> startOf(pid_t) { return std::nullopt; }
std::string exePath(pid_t) { return {}; }
std::vector<std::string> cmdline(pid_t) { return {}; }
std::vector<pid_t> childrenOf(pid_t) { return {}; }
pid_t parentOf(pid_t) { return 0; }

#endif

pid_t selfPid() { return ::getpid(); }

bool isPvaiWrapper(pid_t pid)
{
    const std::string exe = exePath(pid);
    if (exe.empty())
        return false;
    const std::string name = baseName(exe);
    if (name == "pvai" || name == "pvaiw")
        return true;
    const std::string self = exePath(::getpid());
    return !self.empty() && exe == self;
}

bool isAgent(pid_t pid, Kind kind, const std::string &program)
{
    const std::string exe = exePath(pid);
    if (exe.empty())
        return false;
    const std::string name = baseName(exe);
    const std::vector<std::string> words = cmdline(pid);
    const bool codex = kind == Kind::CodexTui;
    if (codex && anyWord(words, "app-server"))
        return false; // the shared app server is never a target
    const std::string standard = codex ? "codex" : "claude";
    const std::string package = codex ? "@openai/codex" : "@anthropic-ai/claude-code";
    if (name == standard)
        return true;
    // Claude Code's native install runs from versions/<number>, named by the version.
    if (!codex && exe.find("/claude/versions/") != std::string::npos)
        return true;
    if (!program.empty()) {
        if (exe == resolved(program) || name == baseName(program))
            return true;
        // A configured script run by node: the script is the command line's word.
        if (isInterpreter(name) && !words.empty() && std::any_of(words.begin() + 1, words.end(), [&](const std::string &w) {
                return !w.empty() && w[0] != '-' && (w == program || resolved(w) == resolved(program));
            }))
            return true;
    }
    if (isInterpreter(name) && anyWord(words, package))
        return true;
    return false;
}

std::optional<Ref> make(pid_t pid, Kind kind, const std::string &program)
{
    if (!supported() || pid <= 1 || pid == ::getpid())
        return std::nullopt;
    const auto start = startOf(pid);
    if (!start)
        return std::nullopt;
    if (kind == Kind::Wrapper ? !isPvaiWrapper(pid) : !isAgent(pid, kind, program))
        return std::nullopt;
    return Ref{pid, start->token, start->startedAt, kind, program};
}

Check verify(const Ref &ref, std::string &why)
{
    if (ref.pid <= 1 || ref.pid == ::getpid()) {
        why = "pid " + std::to_string(ref.pid) + " is not a target";
        return Check::Mismatch;
    }
    const auto start = startOf(ref.pid);
    if (!start) {
        why = "pid " + std::to_string(ref.pid) + " no longer exists";
        return Check::Gone;
    }
    if (start->token != ref.token) {
        why = "pid " + std::to_string(ref.pid) + " has another start time (" + std::to_string(start->token) + ", recorded "
            + std::to_string(ref.token) + ")";
        return Check::Mismatch;
    }
    const bool program = ref.kind == Kind::Wrapper ? isPvaiWrapper(ref.pid) : isAgent(ref.pid, ref.kind, ref.program);
    if (!program) {
        why = "pid " + std::to_string(ref.pid) + " runs " + (exePath(ref.pid).empty() ? std::string("an unknown program") : exePath(ref.pid))
            + ", not the expected " + (ref.kind == Kind::Wrapper ? "pvai wrapper" : "codex");
        return Check::Mismatch;
    }
    return Check::Ok;
}

#if defined(__linux__) || defined(__APPLE__)
void terminate(pid_t pid) { ::kill(pid, SIGTERM); }
void kill(pid_t pid) { ::kill(pid, SIGKILL); }
#else
void terminate(pid_t) {}
void kill(pid_t) {}
#endif

std::vector<pid_t> agentChildren(const Ref &ref)
{
    std::vector<pid_t> out;
    if (ref.kind != Kind::Wrapper)
        return out;
    for (const pid_t child : childrenOf(ref.pid))
        if (child > 1 && child != ::getpid() && isAgent(child, Kind::Wrapper, ref.program))
            out.push_back(child);
    return out;
}

} // namespace pvai::proc

#endif // _WIN32
