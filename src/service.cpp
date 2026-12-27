#include "service.h"
#include "files.h"

#include "common.h"

#include "sys.h"
#ifdef _WIN32
#include <shellapi.h>
#endif

#include <cerrno>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace pvai {

constexpr const char *kLaunchLabel = "com.phisys.pvai";
// Login Items in System Settings shows a bare program as its signer with an
// empty icon; with the PhiVoice AI app (same team) installed it shows that
// app's name and icon instead (macOS 13+).
constexpr const char *kAppAssociation =
    "    <key>AssociatedBundleIdentifiers</key>\n"
    "    <array>\n"
    "        <string>com.phisys.PhiVoiceAI</string>\n"
    "    </array>\n";
#ifdef _WIN32
constexpr const char *kTaskName = "pvai"; // the Task Scheduler task
#endif

namespace {

std::string xmlEscape(const std::string &text)
{
    std::string out;
    for (char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default: out += c;
        }
    }
    return out;
}

std::string xmlUnescape(std::string text)
{
    for (const auto &[entity, plain] : {std::pair<const char *, const char *>{"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&amp;", "&"}}) {
        for (std::size_t at = 0; (at = text.find(entity, at)) != std::string::npos; at += std::strlen(plain))
            text.replace(at, std::strlen(entity), plain);
    }
    return text;
}

} // namespace

std::string windowsTaskXml(const std::string &exe, const std::string &user)
{
    const std::string who = xmlEscape(user);
    return
        "<?xml version=\"1.0\" encoding=\"UTF-16\"?>\n"
        "<!-- Written by pvai install-service; pvai uninstall-service removes it. -->\n"
        "<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\n"
        "  <RegistrationInfo>\n"
        "    <Description>pvai: Claude Code sessions reachable by voice (pvai daemon)</Description>\n"
        "  </RegistrationInfo>\n"
        "  <Triggers>\n"
        "    <LogonTrigger>\n"
        "      <Enabled>true</Enabled>\n"
        "      <UserId>" + who + "</UserId>\n"
        "      <Repetition>\n"
        "        <Interval>PT1M</Interval>\n"
        "        <StopAtDurationEnd>false</StopAtDurationEnd>\n"
        "      </Repetition>\n"
        "    </LogonTrigger>\n"
        // The logon trigger's repetition only starts with the next logon:
        // this one runs it from the registration on.
        "    <RegistrationTrigger>\n"
        "      <Enabled>true</Enabled>\n"
        "      <Repetition>\n"
        "        <Interval>PT1M</Interval>\n"
        "        <StopAtDurationEnd>false</StopAtDurationEnd>\n"
        "      </Repetition>\n"
        "    </RegistrationTrigger>\n"
        "  </Triggers>\n"
        "  <Principals>\n"
        "    <Principal id=\"Author\">\n"
        "      <UserId>" + who + "</UserId>\n"
        "      <LogonType>InteractiveToken</LogonType>\n"
        "      <RunLevel>LeastPrivilege</RunLevel>\n"
        "    </Principal>\n"
        "  </Principals>\n"
        "  <Settings>\n"
        "    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\n"
        "    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\n"
        "    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\n"
        "    <AllowHardTerminate>true</AllowHardTerminate>\n"
        "    <StartWhenAvailable>true</StartWhenAvailable>\n"
        "    <AllowStartOnDemand>true</AllowStartOnDemand>\n"
        "    <Enabled>true</Enabled>\n"
        "    <Hidden>false</Hidden>\n"
        "    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\n"
        // 7, the scheduler's default, runs the daemon and all it starts (sessions,
        // Claude Code, its builds) below normal, with low I/O and memory priority.
        "    <Priority>4</Priority>\n"
        "    <IdleSettings>\n"
        "      <StopOnIdleEnd>false</StopOnIdleEnd>\n"
        "      <RestartOnIdle>false</RestartOnIdle>\n"
        "    </IdleSettings>\n"
        "    <RestartOnFailure>\n"
        "      <Interval>PT1M</Interval>\n"
        "      <Count>999</Count>\n"
        "    </RestartOnFailure>\n"
        "  </Settings>\n"
        "  <Actions Context=\"Author\">\n"
        "    <Exec>\n"
        "      <Command>" + xmlEscape(exe) + "</Command>\n"
        "      <Arguments>daemon --task</Arguments>\n"
        "    </Exec>\n"
        "  </Actions>\n"
        "</Task>\n";
}

std::string launchAgentPlist(const std::string &exe, const std::string &home, const std::string &log)
{
    auto esc = [](const std::string &text) { return xmlEscape(text); };
    // Sessions the daemon starts need claude and codex on the PATH; a
    // LaunchAgent gets only the system default.
    const std::string path = home + "/.local/bin:/usr/local/bin:/opt/homebrew/bin:/usr/bin:/bin";
    return
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<!-- Written by pvai install-service; pvai uninstall-service removes it. -->\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "    <key>Label</key>\n"
        "    <string>" + std::string(kLaunchLabel) + "</string>\n"
        + std::string(kAppAssociation) +
        "    <key>ProgramArguments</key>\n"
        "    <array>\n"
        "        <string>" + esc(exe) + "</string>\n"
        "        <string>daemon</string>\n"
        "    </array>\n"
        "    <key>RunAtLoad</key>\n"
        "    <true/>\n"
        "    <key>KeepAlive</key>\n"
        "    <dict>\n"
        "        <key>SuccessfulExit</key>\n"
        "        <false/>\n"
        "    </dict>\n"
        "    <key>ThrottleInterval</key>\n"
        "    <integer>3</integer>\n"
        "    <key>ProcessType</key>\n"
        "    <string>Interactive</string>\n"
        "    <key>AbandonProcessGroup</key>\n"
        "    <true/>\n"
        "    <key>EnvironmentVariables</key>\n"
        "    <dict>\n"
        "        <key>PATH</key>\n"
        "        <string>" + esc(path) + "</string>\n"
        "    </dict>\n"
        "    <key>StandardOutPath</key>\n"
        "    <string>" + esc(log) + "</string>\n"
        "    <key>StandardErrorPath</key>\n"
        "    <string>" + esc(log) + "</string>\n"
        "</dict>\n"
        "</plist>\n";
}

namespace {

constexpr const char *kUnit = "pvai.service";

std::string unitPath()
{
    const char *config = std::getenv("XDG_CONFIG_HOME");
    const std::string base = config && *config ? config : homeDir() + "/.config";
    return base + "/systemd/user/" + kUnit;
}

// Runs a command and returns its exit status (-1 when it did not run).
int runQuiet(const std::vector<std::string> &argv, bool quiet, int timeoutMs = 0)
{
    ChildOptions options;
    options.argv = argv;
    options.search = true;
    options.dropEnv = false;
    if (quiet)
        options.out = options.err = Stdio::null();
    const pid_t pid = spawnChild(options);
    if (pid < 0)
        return -1;
    int status = 0;
    if (timeoutMs > 0) {
        // A helper that hangs (no user bus, a stuck manager) is killed.
        int waited = 0;
        for (;;) {
            const pid_t r = sys::waitpid(pid, &status, WNOHANG);
            if (r == pid)
                break;
            if (r < 0 && errno != EINTR)
                return -1;
            if (r == 0 && waited >= timeoutMs) {
                sys::kill(pid, SIGKILL);
                while (sys::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                }
                return -1;
            }
            ::usleep(20 * 1000);
            waited += 20;
        }
    } else if (sys::waitpid(pid, &status, 0) < 0) {
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// systemd reads % as a specifier and needs quotes around values with blanks.
std::string unitValue(const std::string &text)
{
    std::string out;
    for (char c : text) {
        if (c == '%')
            out += "%%";
        else if (c == '"' || c == '\\')
            out += std::string("\\") + c;
        else
            out += c;
    }
    return out;
}

std::string unitText()
{
    std::string text =
        "# Written by pvai install-service; pvai uninstall-service removes it.\n"
        "[Unit]\n"
        "Description=pvai: Claude Code and Codex sessions reachable by voice\n"
        "\n"
        "[Service]\n"
        "ExecStart=\"" + unitValue(stableExe()) + "\" daemon\n";
    // The user manager's environment is bare; sessions the daemon starts
    // need the PATH and locale the owner works with.
    for (const char *name : {"PATH", "LANG", "LC_ALL"})
        if (const char *value = std::getenv(name); value && *value)
            text += "Environment=\"" + std::string(name) + "=" + unitValue(value) + "\"\n";
    text +=
        "Restart=on-failure\n"
        "RestartSec=3\n"
        "# Sessions outlive their daemon, as they do with pvai daemon restart.\n"
        "KillMode=process\n"
        "\n"
        "[Install]\n"
        "WantedBy=default.target\n";
    return text;
}

bool haveSystemd()
{
#ifdef __linux__
    struct stat st;
    return ::stat("/run/systemd/system", &st) == 0 && !findBinary("systemctl").empty();
#else
    return false;
#endif
}

#ifdef __APPLE__
std::string agentPath()
{
    return homeDir() + "/Library/LaunchAgents/" + kLaunchLabel + ".plist";
}

std::string guiDomain()
{
    return "gui/" + std::to_string(::getuid());
}

std::string agentTarget()
{
    return guiDomain() + "/" + kLaunchLabel;
}

// The GUI domain exists only while the owner is logged in at the Mac.
bool haveGuiDomain()
{
    return !findBinary("launchctl").empty() && runQuiet({"launchctl", "print", guiDomain()}, true, 5000) == 0;
}

bool agentLoaded()
{
    return runQuiet({"launchctl", "print", agentTarget()}, true, 5000) == 0;
}

int installLaunchAgent()
{
    // A daemon started from an ssh login lives outside the GUI security
    // session: it cannot read the Keychain and Claude shows "not logged in".
    const char *ssh = std::getenv("SSH_CONNECTION");
    if ((ssh && *ssh) || !haveGuiDomain()) {
        std::fputs("pvai install-service: run this in Terminal on the Mac, not over ssh: "
                   "the agent must be loaded into your GUI session (the Keychain needs it)\n", stderr);
        return 1;
    }
    const std::string path = agentPath();
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), error);
    {
        AtomicOptions options;
        options.mode = 0644;
        if (writeAtomically(path, launchAgentPlist(stableExe(), homeDir(), runtimeDir() + "/daemon.log"), options) != Written::Ok) {
            std::fprintf(stderr, "pvai install-service: cannot write %s\n", path.c_str());
            return 1;
        }
    }
    std::printf("wrote %s\n", path.c_str());
    const bool loaded = agentLoaded();
    if (!loaded) {
        const int fd = connectUnix(daemonSocket());
        if (fd >= 0) {
            sys::close(fd);
            std::puts("installed; a daemon already runs outside launchd: pvai daemon restart moves it in");
            return 0;
        }
    } else {
        // A new binary path or plist takes effect only after a reload.
        runQuiet({"launchctl", "bootout", agentTarget()}, true);
        for (int i = 0; i < 50 && agentLoaded(); ++i)
            ::usleep(100 * 1000);
    }
    int status = -1;
    for (int i = 0; i < 20 && status != 0; ++i) {
        status = runQuiet({"launchctl", "bootstrap", guiDomain(), path}, i < 19);
        if (status != 0)
            ::usleep(250 * 1000);
    }
    if (status != 0) {
        std::fputs("pvai install-service: launchctl bootstrap failed\n", stderr);
        return 1;
    }
    std::puts(loaded ? "reloaded and started; it starts again at every login"
                     : "loaded and started; it starts again at every login");
    return 0;
}

int removeLaunchAgent()
{
    const std::string path = agentPath();
    if (::access(path.c_str(), F_OK) != 0) {
        std::puts("no service installed");
        return 0;
    }
    // bootout ends the daemon it supervises; sessions stay.
    if (haveGuiDomain())
        runQuiet({"launchctl", "bootout", agentTarget()}, true);
    if (::unlink(path.c_str()) != 0) {
        std::fprintf(stderr, "pvai uninstall-service: cannot remove %s\n", path.c_str());
        return 1;
    }
    std::printf("removed %s\n", path.c_str());
    return 0;
}

bool startLaunchAgent()
{
    if (::access(agentPath().c_str(), F_OK) != 0 || !haveGuiDomain())
        return false;
    if (agentLoaded())
        return runQuiet({"launchctl", "kickstart", "-k", agentTarget()}, true, 5000) == 0;
    // Installed but unloaded (a daemon ran outside it, or the agent was booted out).
    return runQuiet({"launchctl", "bootstrap", guiDomain(), agentPath()}, true, 5000) == 0;
}
#endif

#ifdef _WIN32
// The program the task starts: pvaiw.exe next to pvai.exe (the same program
// without a console window), else pvai.exe itself.
std::string taskExe()
{
    const std::string exe = stableExe();
    const auto slash = exe.find_last_of("/\\");
    const std::string windowless = exe.substr(0, slash == std::string::npos ? 0 : slash + 1) + "pvaiw.exe";
    struct stat st;
    return ::stat(windowless.c_str(), &st) == 0 ? windowless : exe;
}

std::string taskUser()
{
    const char *domain = std::getenv("USERDOMAIN");
    const std::string name = userName();
    return domain && *domain ? std::string(domain) + "\\" + name : name;
}

bool taskInstalled()
{
    return runQuiet({"schtasks.exe", "/Query", "/TN", kTaskName}, true, 10000) == 0;
}

int installTask()
{
    setDaemonStopped(false);
    const std::string exe = taskExe();
    // schtasks reads the definition from a file, UTF-16 with a byte order mark.
    const std::string path = runtimeDir() + "/pvai-task.xml";
    {
        const std::wstring text = sys::widen(windowsTaskXml(exe, taskUser()));
        std::string bytes = "\xFF\xFE";
        bytes.append(reinterpret_cast<const char *>(text.data()), text.size() * sizeof(wchar_t));
        if (writeAtomically(path, bytes) != Written::Ok) {
            std::fprintf(stderr, "pvai install-service: cannot write %s\n", path.c_str());
            return 1;
        }
    }
    const int status = runQuiet({"schtasks.exe", "/Create", "/TN", kTaskName, "/XML", path, "/F"}, true, 20000);
    ::unlink(path.c_str());
    if (status != 0) {
        std::fputs("pvai install-service: schtasks /Create failed\n", stderr);
        return 1;
    }
    std::printf("task \"%s\" starts %s daemon at every logon\n", kTaskName, exe.c_str());
    const int fd = connectUnix(daemonSocket());
    if (fd >= 0) {
        sys::close(fd);
        std::puts("installed; a daemon already runs outside the task: pvai daemon restart moves it in");
        return 0;
    }
    if (runQuiet({"schtasks.exe", "/Run", "/TN", kTaskName}, true, 20000) != 0) {
        std::fputs("pvai install-service: installed, but schtasks /Run failed\n", stderr);
        return 1;
    }
    std::puts("installed and started");
    return 0;
}

int removeTask()
{
    if (!taskInstalled()) {
        std::puts("no service installed");
        return 0;
    }
    // The running daemon stays; pvai daemon stop ends it.
    if (runQuiet({"schtasks.exe", "/Delete", "/TN", kTaskName, "/F"}, true, 20000) != 0) {
        std::fputs("pvai uninstall-service: schtasks /Delete failed\n", stderr);
        return 1;
    }
    std::printf("removed the task \"%s\" (the running daemon stays: pvai daemon stop ends it)\n", kTaskName);
    return 0;
}
#endif

} // namespace

int installService()
{
#ifdef _WIN32
    return installTask();
#endif
#ifdef __APPLE__
    return installLaunchAgent();
#endif
    if (!haveSystemd()) {
        std::fputs("pvai install-service: needs Linux with systemd or macOS; the daemon still starts on demand\n", stderr);
        return 1;
    }
    const std::string path = unitPath();
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), error);
    {
        AtomicOptions options;
        options.mode = 0644;
        if (writeAtomically(path, unitText(), options) != Written::Ok) {
            std::fprintf(stderr, "pvai install-service: cannot write %s\n", path.c_str());
            return 1;
        }
    }
    std::printf("wrote %s\n", path.c_str());
    // Lingering starts the user's systemd at boot, without a login.
    // Without polkit (a minimal server) a user may not turn it on.
    const bool lingers = runQuiet({"loginctl", "enable-linger"}, false) == 0;
    if (!lingers)
        std::fputs("pvai: loginctl enable-linger failed: the daemon runs only while you are logged in, until an "
                   "administrator runs `loginctl enable-linger USER` for you once\n", stderr);
    if (runQuiet({"systemctl", "--user", "daemon-reload"}, false) != 0
        || runQuiet({"systemctl", "--user", "enable", kUnit}, false) != 0) {
        std::fputs("pvai install-service: systemctl --user failed (no user session bus?)\n", stderr);
        return 1;
    }
    const int fd = connectUnix(daemonSocket());
    if (fd >= 0) {
        sys::close(fd);
        std::puts("enabled; a daemon already runs outside the service: pvai daemon restart moves it in");
        return 0;
    }
    if (runQuiet({"systemctl", "--user", "start", kUnit}, false) != 0) {
        std::fputs("pvai install-service: enabled, but systemctl --user start failed\n", stderr);
        return 1;
    }
    std::puts(lingers ? "enabled and started; it starts again after every boot"
                      : "enabled and started; it starts again at every login and ends with the last logout");
    return 0;
}

int uninstallService()
{
#ifdef _WIN32
    return removeTask();
#endif
#ifdef __APPLE__
    return removeLaunchAgent();
#endif
    const std::string path = unitPath();
    if (::access(path.c_str(), F_OK) != 0) {
        std::puts("no service installed");
        return 0;
    }
    // The running daemon stays; pvai daemon stop ends it.
    runQuiet({"systemctl", "--user", "disable", kUnit}, false);
    if (::unlink(path.c_str()) != 0) {
        std::fprintf(stderr, "pvai uninstall-service: cannot remove %s\n", path.c_str());
        return 1;
    }
    runQuiet({"systemctl", "--user", "daemon-reload"}, true);
    std::printf("removed %s (lingering, if on, stays on: loginctl disable-linger turns it off)\n", path.c_str());
    return 0;
}

std::optional<std::string> retargetService(const std::string &text, bool plist, const std::string &exe, std::string *old)
{
    std::string head, tail, current, wanted;
    std::size_t at;
    if (plist) {
        const auto key = text.find("<key>ProgramArguments</key>");
        if (key == std::string::npos)
            return std::nullopt;
        head = "<string>";
        tail = "</string>";
        at = text.find(head, key);
        if (at == std::string::npos)
            return std::nullopt;
        at += head.size();
        const auto end = text.find(tail, at);
        if (end == std::string::npos)
            return std::nullopt;
        current = xmlUnescape(text.substr(at, end - at));
        wanted = xmlEscape(exe);
        if (old)
            *old = current;
        if (current == exe)
            return std::nullopt;
        return text.substr(0, at) + wanted + text.substr(end);
    }
    head = "\nExecStart=\"";
    at = text.find(head);
    if (at == std::string::npos)
        return std::nullopt;
    at += head.size();
    std::size_t end = at;
    while (end < text.size() && text[end] != '"' && text[end] != '\n') {
        if (text[end] == '\\' && end + 1 < text.size())
            ++end;
        ++end;
    }
    if (end >= text.size() || text[end] != '"')
        return std::nullopt;
    const std::string raw = text.substr(at, end - at);
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size())
            ++i;
        else if (raw[i] == '%' && i + 1 < raw.size() && raw[i + 1] == '%')
            ++i;
        current += raw[i];
    }
    if (old)
        *old = current;
    if (current == exe)
        return std::nullopt;
    return text.substr(0, at) + unitValue(exe) + text.substr(end);
}

std::optional<std::string> associateAppInPlist(const std::string &text)
{
    if (text.find("Written by pvai install-service") == std::string::npos
        || text.find("<key>AssociatedBundleIdentifiers</key>") != std::string::npos)
        return std::nullopt;
    const std::string label = std::string("<string>") + kLaunchLabel + "</string>\n";
    const auto at = text.find(label, text.find("<key>Label</key>"));
    if (at == std::string::npos)
        return std::nullopt;
    const auto after = at + label.size();
    return text.substr(0, after) + kAppAssociation + text.substr(after);
}

void refreshServiceBinary()
{
#ifdef _WIN32
    return; // the task names the installed program's path; install-service rewrites it
#endif
#ifdef __APPLE__
    const std::string path = agentPath();
    const bool plist = true;
#else
    const std::string path = unitPath();
    const bool plist = false;
#endif
    std::string text;
    if (!readWholeFile(path, text))
        return;
    bool associated = false;
    if (plist)
        if (auto added = associateAppInPlist(text)) {
            text = std::move(*added);
            associated = true;
        }
    const std::string self = selfExe();
    const std::string stable = stableExe(self);
    std::string old;
    auto fresh = retargetService(text, plist, stable, &old);
    if (fresh) {
        // A build run from somewhere else (a work tree) must not take the service
        // over: only a program that is installed (it has a stable link), or a
        // service whose binary is gone, or is this very file, is followed.
        struct stat oldStat, selfStat;
        const bool oldThere = ::stat(old.c_str(), &oldStat) == 0;
        const bool same = oldThere && ::stat(self.c_str(), &selfStat) == 0 && oldStat.st_dev == selfStat.st_dev && oldStat.st_ino == selfStat.st_ino;
        if (stable == self && oldThere && !same)
            fresh.reset();
    }
    if (!fresh && !associated)
        return;
    AtomicOptions options;
    options.mode = 0644;
    if (writeAtomically(path, fresh ? *fresh : text, options) != Written::Ok)
        return;
    if (!fresh)
        return; // the association shows in System Settings after the agent's next load (login)
    std::fprintf(stderr, "pvai: %s now starts %s (was %s); it takes effect at the next daemon restart\n", path.c_str(), stable.c_str(), old.c_str());
}

void setDaemonStopped(bool stopped)
{
#ifdef _WIN32
    const std::string marker = runtimeDir() + "/stopped";
    if (!stopped) {
        ::unlink(marker.c_str());
        return;
    }
    std::ofstream(marker) << "pvai daemon stop\n";
#else
    (void)stopped;
#endif
}

bool daemonStoppedOnPurpose()
{
#ifdef _WIN32
    struct stat st;
    if (::stat((runtimeDir() + "/stopped").c_str(), &st) != 0)
        return false;
    // Older than the last boot: forgotten, as a stop is on POSIX.
    const auto bootedAt = std::time(nullptr) - static_cast<std::time_t>(GetTickCount64() / 1000);
    return st.st_mtime >= bootedAt;
#else
    return false;
#endif
}

bool startServiceDaemon()
{
    // The service is the user's, not this runtime directory's: a CLI pointed
    // at another one (the tests) must not start the installed daemon.
    if (!isServiceRuntimeDir(runtimeDir()))
        return false;
#ifdef _WIN32
    return taskInstalled() && runQuiet({"schtasks.exe", "/Run", "/TN", kTaskName}, true, 10000) == 0;
#endif
#ifdef __APPLE__
    return startLaunchAgent();
#endif
    if (!haveSystemd() || ::access(unitPath().c_str(), F_OK) != 0)
        return false;
    return runQuiet({"systemctl", "--user", "start", kUnit}, true, 5000) == 0;
}

std::vector<std::vector<std::string>> windowsFirewallCommands(const std::string &dir, bool remove)
{
    std::string base = dir;
    for (char &c : base)
        if (c == '/')
            c = '\\';
    if (!base.empty() && base.back() != '\\')
        base += '\\';
    std::vector<std::vector<std::string>> commands;
    for (const char *program : {"pvai.exe", "pvaiw.exe"}) {
        const std::string tcp = std::string("name=pvai (") + program + ")";
        const std::string udp = std::string("name=pvai mDNS (") + program + ")";
        commands.push_back({"netsh", "advfirewall", "firewall", "delete", "rule", tcp});
        commands.push_back({"netsh", "advfirewall", "firewall", "delete", "rule", udp});
        if (remove)
            continue;
        const std::string path = "program=" + base + program;
        commands.push_back({"netsh", "advfirewall", "firewall", "add", "rule", tcp, "dir=in", "action=allow", path,
                            "protocol=TCP", "profile=private", "enable=yes"});
        commands.push_back({"netsh", "advfirewall", "firewall", "add", "rule", udp, "dir=in", "action=allow", path,
                            "protocol=UDP", "localport=5353", "profile=private", "enable=yes"});
    }
    return commands;
}

#ifdef _WIN32
namespace {

bool processElevated()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    const bool ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof elevation, &size);
    CloseHandle(token);
    return ok && elevation.TokenIsElevated;
}

// This program again, elevated through UAC, without a window; its exit
// status, or -1 when it did not start (UAC declined: ERROR_CANCELLED).
int runElevated(const std::wstring &parameters)
{
    const std::wstring exe = sys::widen(selfExe());
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.lpVerb = L"runas";
    info.lpFile = exe.c_str();
    info.lpParameters = parameters.c_str();
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info) || !info.hProcess)
        return -1;
    WaitForSingleObject(info.hProcess, INFINITE);
    DWORD status = 1;
    GetExitCodeProcess(info.hProcess, &status);
    CloseHandle(info.hProcess);
    return static_cast<int>(status);
}

} // namespace
#endif

int runFirewall(bool remove, bool elevated)
{
#ifdef _WIN32
    const std::string exe = selfExe();
    const auto slash = exe.find_last_of("/\\");
    const std::string dir = slash == std::string::npos ? "." : exe.substr(0, slash);
    if (!processElevated()) {
        if (elevated) {
            std::fputs("pvai firewall: still not elevated after UAC\n", stderr);
            return 1;
        }
        std::puts("pvai firewall: Windows asks for an administrator's consent (UAC)");
        std::fflush(stdout);
        const int status = runElevated(remove ? L"firewall --remove --elevated" : L"firewall --elevated");
        if (status < 0) {
            std::fprintf(stderr, "pvai firewall: not elevated (%s); nothing changed\n", sys::lastError().c_str());
            return 1;
        }
        if (status != 0) {
            std::fputs("pvai firewall: netsh failed in the elevated run\n", stderr);
            return status;
        }
    } else {
        for (const auto &command : windowsFirewallCommands(dir, remove)) {
            // A delete of a rule that is not there fails; only the adds count.
            const int status = runQuiet(command, true, 30000);
            if (command[3] == "add" && status != 0) {
                std::fprintf(stderr, "pvai firewall: netsh failed: %s\n", command[5].c_str());
                return 1;
            }
        }
    }
    if (remove)
        std::puts("removed the Windows Firewall rules for pvai.exe and pvaiw.exe");
    else
        std::printf("Windows Firewall: pvai.exe and pvaiw.exe in %s accept connections on private networks\n"
                    "(TCP, and UDP 5353 for mDNS); pvai firewall --remove takes the rules away\n",
                    dir.c_str());
    return 0;
#else
    (void)remove;
    (void)elevated;
    std::fputs("pvai firewall: Windows only (see docs/INSTALL.md for ufw, firewalld and macOS)\n", stderr);
    return 2;
#endif
}

} // namespace pvai
