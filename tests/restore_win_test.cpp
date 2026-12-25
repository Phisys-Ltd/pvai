// The Windows side of a restore. The boot identity is the boot count, and a file
// of an older pvai still matches. Hostile names: the terminal launch starts
// the program itself in a console of its own (no cmd, no wt), and a batch file
// (an npm shim) gets its arguments verbatim. Folders, labels and arguments with
// cmd's characters arrive as they are and nothing else runs. A console window
// shows for a moment.
//
// usage: pvai-restore-win-test
#include "restore.h"
#include "sys.h"
#include "support.h"

#include <algorithm>

using namespace pvai;
using namespace pvai::test;
namespace fs = std::filesystem;

namespace {

fs::path wide(const std::string &path)
{
    return fs::path(sys::widen(path));
}

// As the child: `--dump <file> <words...>` writes the current directory, the
// words and whether there is a console, then renames into place. The words as
// the C runtime splits them (what node sees behind an npm shim);
// CommandLineToArgvW reads "" inside quotes differently.
int dump(int argc, char **argv)
{
    wchar_t cwd[4096];
    GetCurrentDirectoryW(4096, cwd);
    json out = {{"cwd", sys::slashes(sys::narrow(cwd))}, {"args", json::array()}, {"console", GetConsoleWindow() != nullptr},
                {"boot", restore::bootId()}};
    for (int i = 3; i < argc; ++i)
        out["args"].push_back(argv[i]); // ASCII here
    const std::wstring file = sys::widen(argv[2]);
    std::ofstream(fs::path(file + L".part"), std::ios::binary) << out.dump();
    MoveFileW((file + L".part").c_str(), file.c_str());
    return 0;
}

json readWhenThere(const std::string &file)
{
    for (int i = 0; i < 200; ++i) {
        std::ifstream in(wide(file), std::ios::binary);
        if (in)
            return json::parse(std::string(std::istreambuf_iterator<char>(in), {}), nullptr, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return json::object();
}

std::vector<std::string> names(const std::string &dir)
{
    std::vector<std::string> out;
    for (const auto &entry : fs::directory_iterator(wide(dir)))
        out.push_back(sys::narrow(entry.path().filename().wstring().c_str()));
    std::sort(out.begin(), out.end());
    return out;
}

json jsonOf(const std::vector<std::string> &words)
{
    json out = json::array();
    for (const auto &word : words)
        out.push_back(word);
    return out;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc > 2 && std::string(argv[1]) == "--dump")
        return dump(argc, argv);

    TestHome home("/tmp/pvai-test-", false);
    const std::string self = sys::slashes(selfExe());
    ::setenv("PVAI_TEST_HOSTILE", "expanded", 1);
    ::unsetenv("PVAI_TEST_TERMINAL");
    ::unsetenv("PVAI_TEST_GUI");

    // Without quotes around it, `md,pwned` after a & would make a folder.
    const std::vector<std::string> hostile = {
        "a&md,pwned", "a & md pwned", "x|md,pwned", "x^y", "%PVAI_TEST_HOSTILE%", "%USERNAME%", "%PATH%", "50%", "%%", "!x!",
        "!USERNAME!", "(a)", "a<pwned", "a>pwned", "a&echo.>pwned", "semi;md,pwned", "say \"hi\" & md pwned", "\"&md,pwned&\"",
        "back\\", "back\\\"&md,pwned", "with space\\", "", "plain-1.2_x:/y", "--model=a&b"};
    // What a folder name may hold of these (no < > | " there).
    const std::string folder = home.path + "/a&md,pwned ^%PVAI_TEST_HOSTILE% !x! (1) %USERNAME%;b";
    check(fs::create_directory(wide(folder)), "a folder with cmd's characters in its name");

    // ---- The boot identity: the boot count, no clock in it.
    {
        ::unsetenv("PVAI_TEST_BOOT_ID");
        const std::string boot = restore::bootId();
        DWORD session = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &session);
        const std::size_t sign = boot.find(" logon-");
        const std::string counted = boot.substr(0, sign);
        check(counted.rfind("bootid-", 0) == 0 && counted.size() > 7 && counted.find_first_not_of("0123456789", 7) == std::string::npos,
              "the boot identity starts with the boot count: " + boot);
        check(session == 0 ? sign == std::string::npos
                           : sign != std::string::npos && boot.size() > sign + 7 && boot.find_first_not_of("0123456789", sign + 7) == std::string::npos,
              "and names the sign-in, outside session 0");
        check(!restore::sameBoot(counted + " logon-1", counted + " logon-2"), "another sign-in in the same boot is another");
        check(restore::sameBoot(counted, counted + " logon-1") && restore::sameBoot(counted + " logon-1", counted),
              "without a sign-in the boot count decides");
        check(!restore::sameBoot(counted + "1", counted + " logon-1"), "and another count stays another");
        {
            const std::string file = home.path + "/signin.json";
            std::ofstream(wide(file), std::ios::binary)
                << json({{"version", 1}, {"boot", counted + " logon-1"},
                         {"sessions", json::array({{{"id", "w1"}, {"assistant", "claude"}, {"cwd", folder}, {"conversation", "c1"}}})},
                         {"restorable", json::array()}}).dump();
            restore::Store store(file, boot);
            store.load(1000);
            check(store.rebooted() == (session != 0), "after another sign-in the sessions are offered");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        check(restore::bootId() == boot && restore::sameBoot(boot, restore::bootId()), "the same at a second call");
        const long long count = std::atoll(boot.c_str() + 7);
        check(!restore::sameBoot(boot, "bootid-" + std::to_string(count + 1)) && !restore::sameBoot("bootid-" + std::to_string(count - 1), boot),
              "the next boot and the last one are others, however close the numbers");
        // What pvai up to 0.14.0 wrote: the wall clock's boot time.
        const long long byClock = static_cast<long long>(std::time(nullptr)) - static_cast<long long>(GetTickCount64() / 1000);
        check(restore::sameBoot(std::to_string(byClock), boot) && restore::sameBoot(std::to_string(byClock - 4), boot),
              "an older file of this boot is this boot");
        check(!restore::sameBoot(std::to_string(byClock - 3600), boot), "an older file of another boot is not");
        for (const auto &[stored, rebooted] : {std::pair{std::to_string(byClock), false}, {std::to_string(byClock - 3600), true}}) {
            const std::string file = home.path + "/restore.json";
            std::ofstream(wide(file), std::ios::binary)
                << json({{"version", 1}, {"boot", stored}, {"sessions", json::array({{{"id", "w1"}, {"assistant", "claude"}, {"cwd", folder}, {"conversation", "c1"}}})},
                         {"restorable", json::array()}}).dump();
            restore::Store store(file, boot);
            store.load(1000);
            check(store.rebooted() == rebooted && store.restorables().size() == (rebooted ? 1u : 0u),
                  std::string("an older file of ") + (rebooted ? "another boot offers its session" : "this boot offers nothing"));
            check(store.save(), "saved");
            std::ifstream in(wide(file), std::ios::binary);
            check(json::parse(std::string(std::istreambuf_iterator<char>(in), {}), nullptr, false).value("boot", "") == boot, "and then holds the boot count");
        }
    }

    // ---- The terminal a restore opens.
    {
        const std::string out = home.path + "/terminal.json";
        std::vector<std::string> command = {self, "--dump", out, "--name"};
        command.insert(command.end(), hostile.begin(), hostile.end());
        std::string why;
        for (const char *terminal : {"windows-terminal", "conhost", ""}) {
            const auto launch = restore::terminalLaunch(terminal, folder, command, why);
            check(launch && launch->argv == command && launch->cwd == folder && launch->newConsole,
                  std::string("terminal '") + terminal + "': the program itself, the folder as its own, no cmd or wt");
        }
        const auto launch = restore::terminalLaunch("", folder, command, why);
        ChildOptions options;
        options.argv = launch->argv;
        options.search = true;
        options.cwd = launch->cwd;
        options.detach = true;
        options.newConsole = launch->newConsole;
        options.env = launch->env;
        options.in = options.out = options.err = Stdio::null(); // as the daemon: not used with a console of its own
        check(spawnChild(options) >= 0, "it starts");
        const json got = readWhenThere(out);
        check(got.value("console", false), "it has a console");
        check(got.value("boot", "") == restore::bootId(), "another process, with its own console, has the same boot identity");
        check(got.value("cwd", "") == folder, "it runs in that folder: " + got.value("cwd", ""));
        std::vector<std::string> words(command.begin() + 3, command.end());
        check(got.value("args", json()) == jsonOf(words), "the label and arguments arrive verbatim: " + got.value("args", json()).dump());
        check(names(folder).empty(), "nothing else ran in the folder");
    }

    // ---- pvaiw.exe has no console: pvai.exe beside it is started.
    {
        std::ofstream(wide(home.path + "/pvaiw.exe")) << "x";
        std::ofstream(wide(home.path + "/pvai.exe")) << "x";
        std::string why;
        const auto launch = restore::terminalLaunch("", folder, {home.path + "/pvaiw.exe", "run"}, why);
        check(launch && launch->argv == std::vector<std::string>{home.path + "/pvai.exe", "run"}, "pvaiw.exe becomes pvai.exe");
    }

    // ---- A batch file, as npm installs claude: cmd.exe reads the line.
    {
        const std::string shim = folder + "/shim.cmd";
        const std::string out = home.path + "/shim.json";
        std::ofstream(wide(shim), std::ios::binary) << "@echo off\r\n\"" << self << "\" --dump %*\r\n";
        std::vector<std::string> argv = {shim, out};
        argv.insert(argv.end(), hostile.begin(), hostile.end());
        ChildOptions options;
        options.argv = argv;
        options.cwd = folder;
        options.out = options.err = Stdio::append(home.path + "/shim.log");
        const pid_t pid = spawnChild(options);
        int status = -1;
        check(pid > 0 && sys::waitpid(pid, &status, 0) == pid, "the batch file runs");
        const json got = readWhenThere(out);
        check(got.value("args", json()) == jsonOf(hostile), "its arguments arrive verbatim: " + got.value("args", json()).dump());
        check(names(folder) == std::vector<std::string>{"shim.cmd"}, "nothing else ran");

        options.argv = {shim, out, "a\r\nmd pwned"};
        check(spawnChild(options) < 0, "a line break in an argument of a batch file is refused");
    }
    return finish();
}
