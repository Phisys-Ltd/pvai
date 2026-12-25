#include "restore.h"

#include "files.h"
#include "procctl.h"
#include "sys.h"
#include "text.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ctime>
#include <set>

#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#else
#include <wtsapi32.h>
#endif

#ifdef __APPLE__
#include <sys/sysctl.h>
#include <sys/time.h>
#endif

namespace pvai::restore {

namespace {

const char *env(const char *name)
{
    const char *value = std::getenv(name);
    return value && *value ? value : nullptr;
}

bool numeric(const std::string &text)
{
    return !text.empty() && std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isdigit(c); });
}

std::string lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

#ifndef __APPLE__ // (macOS opens its terminals with osascript and open)
// Whether `name` is an executable in PATH.
bool onPath(const std::string &name)
{
    const char *path = env("PATH");
    if (!path)
        return false;
#ifdef _WIN32
    const char separator = ';';
    const std::string suffix = ".exe";
#else
    const char separator = ':';
    const std::string suffix;
#endif
    std::string rest = path;
    for (std::size_t at = 0; at <= rest.size();) {
        std::size_t end = rest.find(separator, at);
        if (end == std::string::npos)
            end = rest.size();
        const std::string dir = rest.substr(at, end - at);
        at = end + 1;
        if (dir.empty())
            continue;
        std::error_code ec;
        const std::filesystem::path candidate = std::filesystem::path(dir) / (name + suffix);
        if (std::filesystem::is_regular_file(candidate, ec))
#ifdef _WIN32
            return true;
#else
            if (::access(candidate.c_str(), X_OK) == 0)
                return true;
#endif
    }
    return false;
}
#endif

// A program name (a process's executable) as a terminal's name, or empty.
std::string terminalOfProgram(const std::string &exe)
{
    std::string name = lower(exe.substr(exe.find_last_of("/\\") == std::string::npos ? 0 : exe.find_last_of("/\\") + 1));
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".exe") == 0)
        name.resize(name.size() - 4);
    static const std::vector<std::pair<std::string, std::string>> known = {
        {"konsole", "konsole"},
        {"gnome-terminal-server", "gnome-terminal"},
        {"gnome-terminal", "gnome-terminal"},
        {"xfce4-terminal", "xfce4-terminal"},
        {"xterm", "xterm"},
        {"kitty", "kitty"},
        {"alacritty", "alacritty"},
        {"wezterm-gui", "wezterm"},
        {"wezterm", "wezterm"},
        {"foot", "foot"},
        {"ghostty", "ghostty"},
        {"windowsterminal", "windows-terminal"},
        {"wt", "windows-terminal"},
        {"terminal", "apple-terminal"},
        {"iterm2", "iterm2"},
        {"conhost", "conhost"},
    };
    for (const auto &[program, terminal] : known)
        if (name == program)
            return terminal;
    return {};
}

#ifdef _WIN32
// pvaiw.exe (the logon task's daemon) is a GUI program and gets no console:
// pvai.exe beside it is the same program with one.
std::string consoleProgram(const std::string &program)
{
    const std::size_t slash = program.find_last_of("/\\");
    const std::size_t at = slash == std::string::npos ? 0 : slash + 1;
    if (lower(program.substr(at)) != "pvaiw.exe")
        return program;
    const std::string console = program.substr(0, at) + "pvai.exe";
    std::error_code ec;
    return std::filesystem::is_regular_file(std::filesystem::path(sys::widen(console)), ec) ? console : program;
}

// Whether the user chose the Windows Console Host as the default terminal
// (Settings, "Default terminal application"). Unset or "let Windows decide"
// is Windows Terminal where that is installed.
bool defaultIsConsoleHost()
{
    wchar_t value[64] = {};
    DWORD size = sizeof value;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Console\\%%Startup", L"DelegationTerminal", RRF_RT_REG_SZ, nullptr, value, &size) != ERROR_SUCCESS)
        return false;
    return _wcsicmp(value, L"{B23D10C0-E52E-411E-9D5B-C09FDF709C7D}") == 0;
}
#endif

#ifdef __APPLE__
std::string quoteShell(const std::string &word)
{
    std::string out = "'";
    for (const char c : word) {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    return out + "'";
}

// A string for an AppleScript literal.
std::string quoteScript(const std::string &text)
{
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\')
            out += '\\';
        out += c;
    }
    return out + "\"";
}
#endif

#ifdef _WIN32
// The boot time as pvai up to 0.14.0 stored it: it moves with every step of
// the wall clock. Only for comparing with such a file, and when there is no
// boot counter to read.
long long bootTimeByClock()
{
    return static_cast<long long>(std::time(nullptr)) - static_cast<long long>(GetTickCount64() / 1000);
}
#endif

#ifdef _WIN32
// When the user signed in to this process's session (FILETIME), 0 when that
// cannot be told. A stored time of the session, the same for every token in
// it: an elevated process has another logon id, but not another session.
// Session 0 (services, SSH) has no sign-in of its own.
long long logonTime()
{
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || session == 0)
        return 0;
    LPWSTR buffer = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfo, &buffer, &bytes))
        return 0;
    const long long at = bytes >= sizeof(WTSINFOW) ? reinterpret_cast<const WTSINFOW *>(buffer)->LogonTime.QuadPart : 0;
    WTSFreeMemory(buffer);
    return at > 0 ? at : 0;
}
#endif

} // namespace

// ---- Boot identity ----

std::string bootId()
{
    if (const char *test = env("PVAI_TEST_BOOT_ID"))
        return test;
#if defined(_WIN32)
    // The OS loader's count of boots and the sign-in: no running clock in
    // either, both readable without elevated rights. A shutdown with Fast
    // Startup does not count as a boot, but it signs the user out, and no
    // process of the user outlives that. Not a bare number: sameBoot() allows
    // numbers to drift.
    DWORD count = 0, size = sizeof count;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management\\PrefetchParameters",
                     L"BootId", RRF_RT_REG_DWORD, nullptr, &count, &size) == ERROR_SUCCESS) {
        const long long signedIn = logonTime();
        return "bootid-" + std::to_string(count) + (signedIn ? " logon-" + std::to_string(signedIn) : std::string());
    }
    return std::to_string(bootTimeByClock());
#elif defined(__APPLE__)
    timeval boot{};
    std::size_t size = sizeof boot;
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    if (::sysctl(mib, 2, &boot, &size, nullptr, 0) == 0)
        return std::to_string(static_cast<long long>(boot.tv_sec));
    return {};
#else
    std::ifstream in("/proc/sys/kernel/random/boot_id");
    std::string id;
    std::getline(in, id);
    id = trim(id);
    if (!id.empty())
        return id;
    std::ifstream stat("/proc/stat");
    for (std::string line; std::getline(stat, line);)
        if (line.rfind("btime ", 0) == 0)
            return trim(line.substr(6));
    return {};
#endif
}

bool sameBoot(const std::string &a, const std::string &b)
{
    if (a == b)
        return true;
#ifdef _WIN32
    // One side from an older pvai (a boot time), the other this boot's count:
    // the boot time is checked against the one of now, as the older pvai did,
    // so that an update alone does not look like a reboot.
    const bool countA = a.rfind("bootid-", 0) == 0, countB = b.rfind("bootid-", 0) == 0;
    // One side without a sign-in (session 0): the boot count alone decides.
    // Two different sign-ins are two.
    if (countA && countB) {
        const std::size_t signA = a.find(" logon-"), signB = b.find(" logon-");
        return (signA == std::string::npos) != (signB == std::string::npos) && a.substr(0, signA) == b.substr(0, signB);
    }
    if ((countA && numeric(b)) || (countB && numeric(a)))
        return std::llabs(std::atoll((countA ? b : a).c_str()) - bootTimeByClock()) <= 5;
#endif
    if (numeric(a) && numeric(b))
        return std::llabs(std::atoll(a.c_str()) - std::atoll(b.c_str())) <= 5;
    return false;
}

// ---- The terminal this process runs in ----

std::string detectTerminal()
{
    if (env("KONSOLE_VERSION"))
        return "konsole";
    if (env("WT_SESSION"))
        return "windows-terminal";
    if (env("GNOME_TERMINAL_SERVICE"))
        return "gnome-terminal";
    if (env("KITTY_WINDOW_ID"))
        return "kitty";
    if (env("ALACRITTY_SOCKET") || env("ALACRITTY_LOG"))
        return "alacritty";
    if (env("WEZTERM_PANE") || env("WEZTERM_EXECUTABLE"))
        return "wezterm";
    if (env("ITERM_SESSION_ID"))
        return "iterm2";
    if (const char *bundle = env("__CFBundleIdentifier")) {
        const std::string id = lower(bundle);
        if (id == "com.apple.terminal")
            return "apple-terminal";
        if (id == "com.googlecode.iterm2")
            return "iterm2";
        if (id == "com.mitchellh.ghostty")
            return "ghostty";
        if (id.find("vscode") != std::string::npos || id.find("vscodium") != std::string::npos)
            return "vscode";
    }
    if (const char *program = env("TERM_PROGRAM")) {
        const std::string name = lower(program);
        if (name == "apple_terminal")
            return "apple-terminal";
        if (name == "iterm.app")
            return "iterm2";
        if (name == "vscode")
            return "vscode";
        if (const std::string known = terminalOfProgram(name); !known.empty())
            return known;
    }
    // The terminal emulators that set nothing: a parent process is one.
    pid_t pid = proc::parentOf(proc::selfPid());
    for (int hops = 0; pid > 1 && hops < 24; ++hops) {
        if (const std::string known = terminalOfProgram(proc::exePath(pid)); !known.empty())
            return known;
        pid = proc::parentOf(pid);
    }
    if (env("VTE_VERSION"))
        return "gnome-terminal"; // a VTE terminal that is none of the above: the GNOME one is the nearest
#ifdef _WIN32
    return "conhost";
#else
    return {};
#endif
}

std::vector<std::string> restorableArgs(const std::vector<std::string> &args)
{
    static const std::set<std::string> withValue = {"--model", "--permission-mode", "--effort", "-m"};
    static const std::set<std::string> plain = {"--dangerously-skip-permissions", "--allow-dangerously-skip-permissions", "--verbose"};
    std::vector<std::string> out;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (plain.count(arg)) {
            out.push_back(arg);
        } else if (withValue.count(arg) && i + 1 < args.size() && !args[i + 1].empty() && args[i + 1][0] != '-') {
            out.push_back(arg);
            out.push_back(args[++i]);
        } else if (const auto eq = arg.find('='); eq != std::string::npos && withValue.count(arg.substr(0, eq))) {
            out.push_back(arg);
        }
    }
    return out;
}

// ---- Record ----

json Record::toJson() const
{
    json j = {{"id", id}, {"assistant", assistant}, {"cwd", cwd}, {"label", label}, {"conversation", conversation}, {"ran", ran},
              {"terminal", terminal}, {"args", args}, {"since", since}};
    if (endedAt)
        j["endedAt"] = endedAt;
    if (restored)
        j["restored"] = true;
    if (!resumedFrom.empty())
        j["resumedFrom"] = resumedFrom;
    return j;
}

Record Record::fromJson(const json &j)
{
    Record r;
    r.id = str(j, "id");
    r.assistant = str(j, "assistant");
    r.cwd = str(j, "cwd");
    r.label = str(j, "label");
    r.conversation = str(j, "conversation");
    r.ran = str(j, "ran");
    r.terminal = str(j, "terminal");
    if (j.is_object() && j.contains("args") && j["args"].is_array())
        for (const auto &a : j["args"])
            if (a.is_string())
                r.args.push_back(a.get<std::string>());
    r.since = j.is_object() && j.contains("since") && j["since"].is_number_integer() ? j["since"].get<long long>() : 0;
    r.endedAt = j.is_object() && j.contains("endedAt") && j["endedAt"].is_number_integer() ? j["endedAt"].get<long long>() : 0;
    r.restored = j.is_object() && j.value("restored", false);
    r.resumedFrom = str(j, "resumedFrom");
    return r;
}

// ---- Store ----

Store::Store(std::string path, std::string boot) : path_(std::move(path)), boot_(std::move(boot)) {}

void Store::load(long long now)
{
    std::ifstream in(path_);
    std::string text((std::istreambuf_iterator<char>(in)), {});
    written_ = text;
    const json file = json::parse(text, nullptr, false);
    records_.clear();
    restorables_.clear();
    unconfirmed_.clear();
    rebooted_ = false;
    foreign_ = false;
    dirty_ = true; // the next save compares
    const json version = member(file, "version");
    if (file.is_object() && version.is_number_integer() && version.get<long long>() > kVersion) {
        foreign_ = true;
        std::fprintf(stderr, "pvai daemon: %s is of a newer pvai, left as it is\n", path_.c_str());
        return;
    }
    if (!file.is_object()) {
        if (!trim(text).empty()) {
            setAside(path_);
            written_.clear();
        }
        return;
    }
    const std::string before = str(file, "boot");
    std::vector<Record> last;
    if (file.contains("sessions") && file["sessions"].is_array())
        for (const auto &entry : file["sessions"]) {
            Record r = Record::fromJson(entry);
            if (!r.id.empty())
                last.push_back(std::move(r));
        }
    if (file.contains("restorable") && file["restorable"].is_array())
        for (const auto &entry : file["restorable"]) {
            Restorable r;
            r.token = str(entry, "token");
            r.record = Record::fromJson(entry.contains("record") ? entry["record"] : json());
            r.expires = entry.is_object() && entry.contains("expires") && entry["expires"].is_number_integer() ? entry["expires"].get<long long>() : 0;
            if (!r.token.empty() && !r.record.id.empty() && r.expires > now)
                restorables_.push_back(std::move(r));
        }
    if (before.empty() || sameBoot(before, boot_)) {
        for (auto &r : last) {
            unconfirmed_[r.id] = now + kUnconfirmed;
            records_[r.id] = std::move(r);
        }
        return;
    }
    // The host rebooted: nothing of the last run is alive.
    rebooted_ = true;
    for (auto &r : last) {
        if (r.conversation.empty())
            continue; // nothing to continue
        const bool duplicate = std::any_of(restorables_.begin(), restorables_.end(), [&](const Restorable &o) {
            return o.record.assistant == r.assistant && o.record.conversation == r.conversation;
        });
        if (duplicate)
            continue;
        Restorable restorable;
        restorable.token = "r" + randomHex(4);
        restorable.record = std::move(r);
        restorable.record.endedAt = 0;
        restorable.expires = now + kExpire;
        restorables_.push_back(std::move(restorable));
    }
}

void Store::sync(Record record, long long now)
{
    unconfirmed_.erase(record.id);
    auto found = records_.find(record.id);
    // A session a restore started has no conversation of its own until its first hook: the one it was resumed with.
    if (record.conversation.empty())
        record.conversation = record.resumedFrom;
    if (found == records_.end()) {
        record.since = record.since ? record.since : now;
        records_[record.id] = std::move(record);
        dirty_ = true;
        return;
    }
    const Record &old = found->second;
    record.since = old.since ? old.since : now;
    record.restored = old.restored || record.restored;
    if (record.resumedFrom.empty())
        record.resumedFrom = old.resumedFrom;
    // A session that is not known to have a conversation (yet) keeps the old one.
    if (record.conversation.empty())
        record.conversation = old.conversation.empty() ? record.resumedFrom : old.conversation;
    if (record.terminal.empty() && record.ran == old.ran)
        record.terminal = old.terminal;
    record.endedAt = 0;
    if (record == old)
        return;
    found->second = std::move(record);
    dirty_ = true;
}

void Store::ended(const std::string &id, bool deliberate, long long now)
{
    unconfirmed_.erase(id);
    const auto found = records_.find(id);
    if (found == records_.end())
        return;
    if (deliberate)
        records_.erase(found);
    else if (!found->second.endedAt)
        found->second.endedAt = now;
    else
        return;
    dirty_ = true;
}

void Store::drop(const std::string &id)
{
    unconfirmed_.erase(id);
    if (records_.erase(id))
        dirty_ = true;
}

const Record *Store::find(const std::string &id) const
{
    const auto found = records_.find(id);
    return found == records_.end() ? nullptr : &found->second;
}

bool Store::prune(long long now)
{
    bool changed = false;
    for (auto it = records_.begin(); it != records_.end();) {
        const auto waiting = unconfirmed_.find(it->first);
        const bool stale = (it->second.endedAt && now - it->second.endedAt >= kEndedKeep) || (waiting != unconfirmed_.end() && now >= waiting->second);
        if (stale) {
            unconfirmed_.erase(it->first);
            it = records_.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    if (std::erase_if(restorables_, [&](const Restorable &r) { return !r.busy && now >= r.expires; }) > 0) {
        ++version_;
        changed = true;
    }
    dirty_ = dirty_ || changed;
    return changed;
}

long long Store::nextPrune() const
{
    long long next = 0;
    auto take = [&](long long at) {
        if (at > 0 && (next == 0 || at < next))
            next = at;
    };
    for (const auto &[id, r] : records_) {
        if (r.endedAt)
            take(r.endedAt + kEndedKeep);
        if (const auto waiting = unconfirmed_.find(id); waiting != unconfirmed_.end())
            take(waiting->second);
    }
    for (const auto &r : restorables_)
        if (!r.busy)
            take(r.expires);
    return next;
}

Restorable *Store::findRestorable(const std::string &token)
{
    for (auto &r : restorables_)
        if (r.token == token)
            return &r;
    return nullptr;
}

std::optional<Restorable> Store::take(const std::string &token)
{
    for (auto it = restorables_.begin(); it != restorables_.end(); ++it)
        if (it->token == token) {
            Restorable out = std::move(*it);
            restorables_.erase(it);
            ++version_;
            dirty_ = true;
            return out;
        }
    return std::nullopt;
}

std::size_t Store::dismiss(const std::vector<std::string> &tokens)
{
    const std::size_t gone = std::erase_if(restorables_, [&](const Restorable &r) {
        return !r.busy && (tokens.empty() || std::find(tokens.begin(), tokens.end(), r.token) != tokens.end());
    });
    if (gone) {
        ++version_;
        dirty_ = true;
    }
    return gone;
}

void Store::setBusy(const std::string &token, bool busy)
{
    if (Restorable *r = findRestorable(token)) {
        r->busy = busy;
        ++version_;
    }
}

void Store::removeIf(const std::function<bool(const Restorable &)> &gone)
{
    if (std::erase_if(restorables_, [&](const Restorable &r) { return !r.busy && gone(r); }) > 0) {
        ++version_;
        dirty_ = true;
    }
}

json Store::toJson() const
{
    json sessions = json::array(), restorable = json::array();
    for (const auto &[id, r] : records_)
        sessions.push_back(r.toJson());
    for (const auto &r : restorables_)
        restorable.push_back({{"token", r.token}, {"expires", r.expires}, {"record", r.record.toJson()}}); // one under restore stays until it is done
    return {{"version", kVersion}, {"boot", boot_}, {"sessions", sessions}, {"restorable", restorable}};
}

bool Store::save()
{
    if (foreign_ || !dirty_)
        return true;
    const std::string text = toJson().dump(1) + "\n";
    if (text == written_) {
        dirty_ = false;
        return true;
    }
    // Synced (the default): this is the file a power cut must leave behind. It
    // is written only when its content changed.
    if (writeAtomically(path_, text) != Written::Ok)
        return false;
    written_ = text;
    dirty_ = false;
    return true;
}

// ---- Terminals ----

bool graphicalSession(std::vector<std::pair<std::string, std::string>> &out)
{
    out.clear();
    if (const char *test = env("PVAI_TEST_GUI"))
        return std::string(test) == "1";
#if defined(_WIN32)
    return true;
#elif defined(__APPLE__)
    // The console belongs to the user who is logged in at the screen.
    struct stat st;
    return ::stat("/dev/console", &st) == 0 && st.st_uid == ::getuid();
#else
    // The daemon started from the graphical session, or imported it.
    if (env("DISPLAY") || env("WAYLAND_DISPLAY")) {
        for (const char *name : {"DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "DBUS_SESSION_BUS_ADDRESS", "XDG_RUNTIME_DIR", "XDG_SESSION_TYPE"})
            if (const char *value = env(name))
                out.emplace_back(name, value);
        return true;
    }
    // Else a display of this user: a Wayland socket in the user's own runtime
    // directory (mode 0700, so only this user's), or an X11 socket this user owns.
    std::string runtime = env("XDG_RUNTIME_DIR") ? env("XDG_RUNTIME_DIR") : "/run/user/" + std::to_string(::getuid());
    std::error_code ec;
    struct stat dirStat;
    const bool ownRuntime = ::stat(runtime.c_str(), &dirStat) == 0 && dirStat.st_uid == ::getuid();
    if (ownRuntime) {
        for (std::filesystem::directory_iterator it(runtime, ec), end; !ec && it != end; it.increment(ec)) {
            const std::filesystem::directory_entry entry = *it;
            const std::string name = entry.path().filename().string();
            struct stat st;
            if (name.rfind("wayland-", 0) == 0 && name.find(".lock") == std::string::npos && ::stat(entry.path().c_str(), &st) == 0
                && S_ISSOCK(st.st_mode) && st.st_uid == ::getuid()) {
                out.emplace_back("WAYLAND_DISPLAY", name);
                out.emplace_back("XDG_RUNTIME_DIR", runtime);
                const std::string bus = runtime + "/bus";
                if (::stat(bus.c_str(), &st) == 0 && S_ISSOCK(st.st_mode))
                    out.emplace_back("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + bus);
                return true;
            }
        }
    }
    for (std::filesystem::directory_iterator it("/tmp/.X11-unix", ec), end; !ec && it != end; it.increment(ec)) {
            const std::filesystem::directory_entry entry = *it;
        const std::string name = entry.path().filename().string();
        struct stat st;
        if (name.size() > 1 && name[0] == 'X' && numeric(name.substr(1)) && ::stat(entry.path().c_str(), &st) == 0 && S_ISSOCK(st.st_mode)
            && st.st_uid == ::getuid()) {
            out.emplace_back("DISPLAY", ":" + name.substr(1));
            if (ownRuntime) {
                out.emplace_back("XDG_RUNTIME_DIR", runtime);
                const std::string bus = runtime + "/bus";
                if (::stat(bus.c_str(), &st) == 0 && S_ISSOCK(st.st_mode))
                    out.emplace_back("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + bus);
            }
            return true;
        }
    }
    return false;
#endif
}

std::optional<Launch> terminalLaunch(const std::string &terminal, const std::string &cwd, const std::vector<std::string> &command,
                                     std::string &why)
{
    Launch launch;
    launch.cwd = cwd;
    if (const char *test = env("PVAI_TEST_TERMINAL")) {
        if (const char *gui = env("PVAI_TEST_GUI"); gui && std::string(gui) != "1") {
            why = "no-graphical-session";
            return std::nullopt;
        }
        launch.terminal = terminal.empty() ? "default" : terminal;
        launch.argv = {test, launch.terminal, cwd};
        launch.argv.insert(launch.argv.end(), command.begin(), command.end());
        return launch;
    }
    if (!graphicalSession(launch.env)) {
        why = "no-graphical-session";
        return std::nullopt;
    }
#if defined(_WIN32)
    // No cmd.exe and no wt.exe in between: the folder, the label and the
    // arguments are data from restore.json, and cmd reads & | ^ % < > ( ) !
    // in them, wt splits its command line at ; and both expand %VAR%. The
    // program gets a new console window instead, its folder as its current
    // one; the default terminal (Windows Terminal, else the console host)
    // shows it.
    launch.argv = command;
    if (!launch.argv.empty())
        launch.argv[0] = consoleProgram(launch.argv[0]);
    launch.newConsole = true;
    launch.terminal = defaultIsConsoleHost() || !onPath("wt") ? "conhost" : "windows-terminal";
    return launch;
#elif defined(__APPLE__)
    std::string shell = "cd " + quoteShell(cwd) + " && exec";
    for (const auto &word : command)
        shell += " " + quoteShell(word);
    if (terminal == "iterm2") {
        launch.terminal = "iterm2";
        launch.argv = {"osascript", "-e", "tell application \"iTerm\" to create window with default profile command " + quoteScript("/bin/sh -c " + quoteShell(shell))};
    } else {
        launch.terminal = "apple-terminal";
        launch.argv = {"osascript", "-e", "tell application \"Terminal\" to do script " + quoteScript(shell), "-e",
                       "tell application \"Terminal\" to activate"};
    }
    return launch;
#else
    // How each terminal takes a working directory and the command to run.
    struct Style {
        const char *name;
        std::vector<std::string> before; // "%CWD" stands for the directory
    };
    static const std::vector<Style> styles = {
        {"konsole", {"--workdir", "%CWD", "-e"}},
        {"gnome-terminal", {"--working-directory=%CWD", "--"}},
        {"xfce4-terminal", {"--working-directory=%CWD", "-x"}},
        {"xterm", {"-e"}}, // the directory is the process's own
        {"kitty", {"--directory", "%CWD"}},
        {"alacritty", {"--working-directory", "%CWD", "-e"}},
        {"wezterm", {"start", "--cwd", "%CWD", "--"}},
        {"foot", {"--working-directory=%CWD"}},
    };
    const Style *chosen = nullptr;
    for (const auto &style : styles)
        if (terminal == style.name && onPath(style.name))
            chosen = &style;
    if (chosen) {
        launch.terminal = chosen->name;
        launch.argv = {chosen->name};
        for (const auto &word : chosen->before) {
            std::string copy = word;
            if (const auto at = copy.find("%CWD"); at != std::string::npos)
                copy.replace(at, 4, cwd);
            launch.argv.push_back(copy);
        }
    } else if (onPath("x-terminal-emulator")) {
        launch.terminal = "x-terminal-emulator";
        launch.argv = {"x-terminal-emulator", "-e"};
    } else {
        // The program the session ran in is not here and there is no default one: any of the known ones.
        for (const auto &style : styles)
            if (onPath(style.name)) {
                launch.terminal = style.name;
                launch.argv = {style.name};
                for (const auto &word : style.before) {
                    std::string copy = word;
                    if (const auto at = copy.find("%CWD"); at != std::string::npos)
                        copy.replace(at, 4, cwd);
                    launch.argv.push_back(copy);
                }
                break;
            }
        if (launch.argv.empty()) {
            why = "no-terminal-program";
            return std::nullopt;
        }
    }
    launch.argv.insert(launch.argv.end(), command.begin(), command.end());
    return launch;
#endif
}

} // namespace pvai::restore
