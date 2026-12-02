// launchAgentPlist(): keys, daemon arguments and XML escaping.
#include "service.h"
#include "support.h"

using namespace pvai;
using namespace pvai::test;

static bool has(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

int main()
{
    const std::string plain = launchAgentPlist("/usr/local/bin/pvai", "/Users/me", "/var/folders/x/T/pvai-501/daemon.log");
    check(has(plain, "<key>Label</key>\n    <string>com.phisys.pvai</string>"), "label");
    check(has(plain, "<string>/usr/local/bin/pvai</string>\n        <string>daemon</string>"), "program arguments run the daemon");
    check(has(plain, "<key>RunAtLoad</key>\n    <true/>"), "RunAtLoad");
    check(has(plain, "<key>KeepAlive</key>\n    <dict>\n        <key>SuccessfulExit</key>\n        <false/>"), "KeepAlive on failure only");
    check(has(plain, "<key>ProcessType</key>\n    <string>Interactive</string>"), "ProcessType");
    check(has(plain, "<key>AbandonProcessGroup</key>\n    <true/>"), "sessions outlive the daemon");
    check(has(plain, "<string>/Users/me/.local/bin:/usr/local/bin:/opt/homebrew/bin:/usr/bin:/bin</string>"), "PATH");
    check(has(plain, "<key>StandardOutPath</key>\n    <string>/var/folders/x/T/pvai-501/daemon.log</string>"), "stdout log");
    check(has(plain, "<key>StandardErrorPath</key>\n    <string>/var/folders/x/T/pvai-501/daemon.log</string>"), "stderr log");
    check(plain.rfind("<?xml", 0) == 0 && has(plain, "</dict>\n</plist>\n"), "well-formed envelope");

    const std::string odd = launchAgentPlist("/Applications/A&B <x>/pvai", "/Users/o'neil \"q\"", "/tmp/l&g");
    check(has(odd, "<string>/Applications/A&amp;B &lt;x&gt;/pvai</string>"), "exe escaped");
    check(has(odd, "/Users/o&apos;neil &quot;q&quot;/.local/bin"), "home escaped");
    check(has(odd, "<string>/tmp/l&amp;g</string>"), "log escaped");
    check(!has(odd, "A&B") && !has(odd, "<x>"), "no raw specials");

    // windowsTaskXml(): the logon task on Windows.
    const std::string task = windowsTaskXml("C:/Users/A&B/pvai/pvaiw.exe", "TITAN\\o<n>");
    auto has = [&](const std::string &part) { return task.find(part) != std::string::npos; };
    check(has("<Command>C:/Users/A&amp;B/pvai/pvaiw.exe</Command>") && has("<Arguments>daemon --task</Arguments>"),
          "task: the program, escaped, runs `daemon --task`");
    check(has("<LogonTrigger>") && has("<UserId>TITAN\\o&lt;n&gt;</UserId>") && has("<RegistrationTrigger>"),
          "task: at the user's logon and from the registration on");
    check(has("<Interval>PT1M</Interval>") && has("<MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>")
              && has("<ExecutionTimeLimit>PT0S</ExecutionTimeLimit>") && has("<RunLevel>LeastPrivilege</RunLevel>"),
          "task: every minute while none runs, no time limit, not elevated");
    return finish();
}
