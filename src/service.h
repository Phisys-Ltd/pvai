// pvai install-service: the daemon as a systemd user service (Linux) or a
// LaunchAgent in the owner's GUI domain (macOS), so it runs after every boot
// or login instead of only on demand.
#pragma once

#include <optional>
#include <string>
#include <vector>

namespace pvai {

int installService();
int uninstallService();
// The Task Scheduler task for the daemon on Windows: started at `user`'s
// logon ("DOMAIN\\name"), runs `exe daemon` in that user's session without
// elevation, is restarted a minute after a failure and has no time limit.
// Pure; registered by installService() on Windows (task "pvai").
std::string windowsTaskXml(const std::string &exe, const std::string &user);
// The LaunchAgent property list for the daemon: exe is the absolute path of
// pvai, home the owner's home directory, log the file launchd appends the
// daemon's output to. Pure; written by installService() on macOS.
std::string launchAgentPlist(const std::string &exe, const std::string &home, const std::string &log);
// When the user service is installed, starts the daemon through it; false
// when there is none, this process uses another runtime directory than the
// service (isServiceRuntimeDir) or systemd would not start it (the caller then
// starts the daemon itself). On macOS the agent is kickstarted, or bootstrapped
// into the GUI domain when it is installed but not loaded.
bool startServiceDaemon();
// The unit or plist `text` with the program path replaced by `exe`, nullopt
// when it holds that path already (or is not recognised). *old: the path in it.
std::optional<std::string> retargetService(const std::string &text, bool plist, const std::string &exe, std::string *old = nullptr);
// A LaunchAgent plist pvai wrote before 0.12.2, with the app association
// (AssociatedBundleIdentifiers) added after its Label; nullopt when it has one
// already or is not pvai's.
std::optional<std::string> associateAppInPlist(const std::string &text);
// When an installed service file names another binary than stableExe() (a
// Homebrew upgrade moved it), rewrites that one path and prints one line.
// On macOS an older plist also gets the app association (associateAppInPlist).
// Nothing is reloaded or restarted: it takes effect at the next daemon restart.
void refreshServiceBinary();
// Windows: the logon task also runs every minute to bring a crashed daemon
// back (Task Scheduler restarts only a task that failed to start). A
// `pvai daemon stop` is kept with a marker in the runtime directory: a
// daemon started by the task (`daemon --task`) leaves at once while it is
// there and the machine has not restarted since. Anything that starts the
// daemon on purpose clears it. No-ops elsewhere.
void setDaemonStopped(bool stopped);
bool daemonStoppedOnPurpose();

// pvai firewall [--remove]: inbound Windows Firewall rules for pvai.exe and
// pvaiw.exe in `dir`, private networks only. Each program gets one rule for
// TCP (direct access, port 7471 by default) and one for UDP 5353 (mDNS, so
// devices find the host); an existing rule of the same name is deleted
// first, so running it again changes nothing. With remove only the deletes.
// Pure: the netsh argument lists, in order.
std::vector<std::vector<std::string>> windowsFirewallCommands(const std::string &dir, bool remove);
// Runs those commands for the directory of this program. Needs an elevated
// process on Windows: when it is not, it starts itself again elevated (UAC)
// with `elevated` set and waits for it. Elsewhere it says it is Windows only
// and returns 2.
int runFirewall(bool remove, bool elevated);

} // namespace pvai
