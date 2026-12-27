// The progress of an install: the plan, step, percent and expected time on the `install` events, and the real
// install script with a fake curl, node and npm (no network). On Windows the PowerShell script with a fake
// curl.exe, installer and node.exe: this program, copied under the fakes' names. The launcher of codex and kimi
// is started by spawnChild and through cmd.exe.
//
// usage: pvai-setup-test
#include "setup.h"
#include "support.h"

#ifndef _WIN32
#include <poll.h>
#endif

using namespace pvai;
using namespace pvai::test;
using namespace pvai::test::textfile;
namespace fs = std::filesystem;

namespace {

// Runs one install to its end; every event it sent.
std::vector<json> install(const std::string &assistant)
{
    std::vector<json> events;
    std::string logged;
    Setup setup([&](const json &event) { events.push_back(event); },
                [&](const std::string &, const std::string &, bool, const std::string &reason) { logged = reason; });
    check(setup.install(assistant, 7).empty(), "install of " + assistant + " starts");
#ifdef _WIN32
    const auto until = Setup::Clock::now() + std::chrono::seconds(90); // PowerShell starts slowly on a loaded machine
#else
    const auto until = Setup::Clock::now() + std::chrono::seconds(30);
#endif
    while (setup.busy(assistant) && Setup::Clock::now() < until) {
        std::vector<pvai::pollfd> polled;
        for (const int fd : setup.fds())
            polled.push_back({fd, POLLIN, 0});
        ::poll(polled.data(), polled.size(), 20);
        for (const auto &entry : polled)
            if (entry.revents)
                setup.service(entry.fd);
        setup.tick(Setup::Clock::now());
    }
    check(!setup.busy(assistant), "and ends");
    check(!events.empty() && logged == events.back().value("error", ""), "the log's reason is the event's error: " + logged);
    return events;
}

std::string dump(const std::vector<json> &events)
{
    std::string out;
    for (const json &event : events)
        out += "\n     " + event.dump();
    return out;
}

bool noNumbers(const json &e)
{
    return !e.contains("steps") && !e.contains("stepIndex") && !e.contains("expectSeconds");
}

std::string stepOf(const json &e)
{
    return e.contains("step") && e["step"].is_string() ? e["step"].get<std::string>() : std::string();
}

// The events of a finished install against its plan: numbers on every running event with a step, none elsewhere,
// percent only in `percentStep` and never going back, no marker line as output.
void checkPlan(const std::vector<json> &events, const std::vector<std::pair<std::string, int>> &plan, const std::string &percentStep)
{
    bool numbers = true, others = true, percentPlace = true, forward = true, markers = true;
    std::vector<std::string> seen;
    int last = -1;
    for (const json &e : events) {
        const std::string step = stepOf(e);
        if (e.value("state", "") == "running" && !step.empty()) {
            std::size_t at = 0;
            while (at < plan.size() && plan[at].first != step)
                ++at;
            numbers = numbers && at < plan.size() && e.value("steps", 0U) == plan.size() && e.value("stepIndex", 0U) == at + 1
                      && e.value("expectSeconds", 0) == plan[at].second;
            if (seen.empty() || seen.back() != step)
                seen.push_back(step);
        } else {
            others = others && noNumbers(e) && !e.contains("percent");
        }
        if (e.contains("percent")) {
            percentPlace = percentPlace && step == percentStep && e["percent"].is_number_integer();
            const int percent = e.value("percent", -1);
            forward = forward && percent >= last && percent >= 0 && percent <= 100;
            last = percent;
        }
        markers = markers && (!e["text"].is_string() || e["text"].get<std::string>().rfind("pvai-", 0) != 0);
    }
    std::vector<std::string> names;
    for (const auto &[name, seconds] : plan)
        names.push_back(name);
    check(numbers, "steps, stepIndex and expectSeconds on every running event with a step" + dump(events));
    check(seen == names, "the steps come in the plan's order");
    check(others, "no new fields on other events");
    check(percentPlace, "percent only while the step with a known size runs");
    check(forward, "percent never goes back");
    check(markers, "no marker line is the output line");
}

// The values of `percent`, each time it changed.
std::vector<int> percents(const std::vector<json> &events)
{
    std::vector<int> out;
    for (const json &e : events)
        if (e.contains("percent") && (out.empty() || out.back() != e["percent"].get<int>()))
            out.push_back(e["percent"].get<int>());
    return out;
}

bool endsWith(const std::vector<json> &events, const std::string &state)
{
    return !events.empty() && events.back().value("state", "") == state;
}

} // namespace

#ifdef _WIN32

namespace {

fs::path widePath(const std::string &path)
{
    return fs::path(sys::widen(path));
}


std::string readBytes(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string{std::istreambuf_iterator<char>(in), {}};
}

// node.exe: its version from the file beside it; npm-cli.js writes a package whose program it runs itself.
int fakeNode(const fs::path &dir, int argc, char **argv)
{
    if (argc == 2 && std::string(argv[1]) == "-v") {
        std::printf("%s\n", readBytes(dir / "version").c_str());
        return 0;
    }
    if (argc < 2)
        return 2;
    if (fs::path(argv[1]).filename() == "npm-cli.js") {
        if (argc != 7 || std::string(argv[2]) != "install")
            return 2;
        const std::string package = argv[6];
        const std::string name = package == "@openai/codex" ? "codex" : "kimi";
        const fs::path root = widePath(argv[5]) / "node_modules" / package;
        fs::create_directories(root / "bin");
        std::ofstream(root / "package.json") << json{{"name", package}, {"bin", {{name, "bin/" + name + ".js"}}}}.dump();
        std::ofstream(root / "bin" / (name + ".js")) << "";
        std::puts("added 1 package");
        return 0;
    }
    // A program of a package.
    const std::string name = fs::path(argv[1]).stem().string();
    if (argc == 3 && std::string(argv[2]) == "--version") {
        std::printf("%s 9.9.9\n", name.c_str());
        return 0;
    }
    if (argc >= 4 && std::string(argv[2]) == "--dump") {
        json seen = {{"args", json::array()}, {"path", std::getenv("PATH")}};
        for (int i = 4; i < argc; ++i)
            seen["args"].push_back(argv[i]);
        std::ofstream(widePath(argv[3]), std::ios::binary) << seen.dump();
        return 0;
    }
    return 2;
}

// What this program does under a fake's name; -1: it is the test.
int fake(int argc, char **argv)
{
    std::wstring self(32768, L'\0');
    self.resize(GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
    const fs::path program(self);
    const std::wstring name = program.filename().wstring();
    if (argc == 3 && std::string(argv[1]) == "--sleep") {
        Sleep(static_cast<DWORD>(std::atoi(argv[2])) * 1000);
        return 0;
    }
    if (name == L"claude.exe") {
        std::puts("1.2.3 (Claude Code)");
        return 0;
    }
    if (name == L"git.exe" && argc == 2 && std::string(argv[1]) == "--exec-path") {
        std::printf("%s\n", readBytes(program.parent_path() / "exec-path").c_str());
        return 0;
    }
    if (name == L"node.exe")
        return fakeNode(program.parent_path(), argc, argv);
    if (name != L"curl.exe")
        return -1;
    const fs::path dir = program.parent_path();
    std::string url, out;
    bool head = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-o" && i + 1 < argc)
            out = argv[++i];
        else if (arg == "--max-time")
            ++i;
        else if (arg.rfind("-", 0) != 0)
            url = arg;
        else if (arg.find('I') != std::string::npos)
            head = true;
    }
    std::ofstream(dir / "curl.calls", std::ios::app) << url << (head ? " HEAD" : "") << "\n";
    const std::string base = "https://nodejs.org/dist/latest-v22.x/";
    if (url == base + "SHASUMS256.txt" && !out.empty()) {
        std::ofstream(widePath(out), std::ios::binary) << readBytes(dir / "SHASUMS256.txt");
        return 0;
    }
    if (url.rfind(base + "node-v22.99.0-win-", 0) == 0) {
        const std::string zip = readBytes(dir / "node.zip");
        if (head) {
            if (fs::exists(dir / "head.fail"))
                return 22;
            std::printf("HTTP/2 302\ncontent-length: 0\n\nHTTP/2 200\nContent-Length: %zu\n\n", zip.size());
            return 0;
        }
        // In four pieces, slower than the script looks.
        std::ofstream to(widePath(out), std::ios::binary);
        for (std::size_t i = 0, piece = zip.size() / 4 + 1; i < 4; ++i) {
            to << zip.substr(std::min(i * piece, zip.size()), piece) << std::flush;
            if (fs::exists(dir / "get.fail")) {
                std::fputs("curl: (56) Recv failure: Connection was reset\n", stderr);
                return 56;
            }
            Sleep(800);
        }
        return 0;
    }
    if (url != "https://claude.ai/install.ps1" || out.empty())
        return 22;
    std::ifstream in(dir / "install.ps1", std::ios::binary);
    const std::string script{std::istreambuf_iterator<char>(in), {}};
    std::ofstream to(widePath(out), std::ios::binary);
    if (fs::exists(dir / "get.fail")) {
        to << script.substr(0, script.size() / 2);
        std::fputs("curl: (56) Recv failure: Connection was reset\n", stderr);
        return 56;
    }
    to << script;
    return 0;
}

std::string sha256(const std::string &data)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int size = 0;
    EVP_Digest(data.data(), data.size(), digest, &size, EVP_sha256(), nullptr);
    std::string hex;
    for (unsigned int i = 0; i < size; ++i)
        hex += {"0123456789abcdef"[digest[i] >> 4], "0123456789abcdef"[digest[i] & 15]};
    return hex;
}

// Runs a program to its end; its exit status, -1 when it did not start.
int run(const std::vector<std::string> &argv, const std::string &cwd)
{
    ChildOptions options;
    options.argv = argv;
    options.search = true;
    options.cwd = cwd;
    const pid_t pid = spawnChild(options);
    int status = -1;
    if (pid <= 0 || sys::waitpid(pid, &status, 0) != pid)
        return -1;
    return status;
}

// Codex and Kimi Code: the real script with the fake curl and node.
void nodeTests(const std::string &home, const std::string &fakes, const std::wstring &self)
{
    const std::string data = home + "/data/pvai";
    const std::string bin = home + "/.local/bin";
    const std::string local = home + "/AppData/Local";
    const char *cpu = std::getenv("PROCESSOR_ARCHITECTURE");
    const std::string folder = std::string("node-v22.99.0-win-") + (cpu && std::string(cpu) == "ARM64" ? "arm64" : "x64");
    auto file = [](const std::string &path, const std::string &text) {
        fs::create_directories(widePath(path).parent_path());
        std::ofstream(widePath(path), std::ios::binary) << text;
    };

    // The system's Node, and the zip of the one to download.
    fs::copy_file(fs::path(self), widePath(fakes + "/node.exe"));
    file(fakes + "/node_modules/npm/bin/npm-cli.js", "");
    const std::string pack = fakes + "/pack/" + folder;
    file(pack + "/node_modules/npm/bin/npm-cli.js", "");
    fs::copy_file(fs::path(self), widePath(pack + "/node.exe"));
    file(pack + "/version", "v22.99.0");
    std::string padding(200000, '\0');
    randomBytes(padding.data(), padding.size());
    file(pack + "/padding", padding);
    const std::string tar = sys::slashes(std::getenv("SystemRoot")) + "/System32/tar.exe";
    check(run({tar, "-a", "-cf", "../node.zip", folder}, fakes + "/pack") == 0, "the fake Node zip is made");
    const std::string sums = std::string(64, '1') + "  node-v22.99.0.tar.gz\n" + sha256(readBytes(widePath(fakes + "/node.zip"))) + "  " + folder + ".zip\n";
    file(fakes + "/SHASUMS256.txt", sums);

    auto systemNode = [&](const std::string &version) { file(fakes + "/version", version); };
    auto reset = [&] {
        std::error_code ec;
        fs::remove_all(widePath(data), ec);
        fs::remove_all(widePath(home + "/.local"), ec);
        fs::remove(widePath(fakes + "/curl.calls"), ec);
    };
    auto installed = [&](const std::string &name, const std::string &node) {
        const std::string text = readBytes(widePath(bin + "/" + name + ".cmd"));
        return text.rfind("@echo off\r\nrem pvai-launcher\r\n", 0) == 0 && text.find(node) != std::string::npos
               && std::all_of(text.begin(), text.end(), [](unsigned char c) { return c < 128; });
    };
    auto downloaded = [&] { return fs::exists(widePath(data + "/" + folder + "/node.exe")); };
    const std::string own = "%USERPROFILE%\\data\\pvai\\" + folder + "\\node.exe";

    // Kimi Code asks for Git Bash. KIMI_SHELL_PATH names a fake one, so that the cases below do not depend on
    // this machine's Git; those of Git Bash take it away.
    file(fakes + "/bash/bash.exe", "");
    ::setenv("KIMI_SHELL_PATH", (fakes + "/bash/bash.exe").c_str(), 1);
    ::setenv("PVAI_INSTALL_GIT_ROOTS", (home + "/no-git").c_str(), 1); // instead of those under Program Files

    // The system's Node is too old: Node 22 is downloaded, with percent.
    systemNode("v1.0.0");
    for (const std::string &name : {std::string("codex"), std::string("kimi")}) {
        reset();
        const std::vector<json> events = install(name);
        checkPlan(events, {{"node", 20}, {"npm", 40}, {"check", 3}}, "node");
        const std::vector<int> seen = percents(events);
        check(seen.size() >= 3 && seen.back() == 100, "the download reports its progress up to 100" + dump(events));
        const std::string npm = std::string("npm install ") + (name == "kimi" ? "@moonshot-ai/kimi-code" : "@openai/codex");
        check(std::any_of(events.begin(), events.end(), [&](const json &e) { return stepOf(e) == "npm" && e["text"].is_string() && e["text"] == npm; }),
              "the npm step has a line of its own" + dump(events));
        check(endsWith(events, "done") && installed(name, own) && downloaded(), name + " is installed with the downloaded Node" + dump(events));
        check(!fs::exists(widePath(data + "/t/" + name)) && !fs::exists(widePath(data + "/install/" + name + ".ps1")),
              "the script and its folder are gone");
    }

    // The downloaded Node is there: it is taken again.
    {
        fs::remove(widePath(fakes + "/curl.calls"));
        const std::vector<json> events = install("codex");
        checkPlan(events, {{"npm", 40}, {"check", 3}}, "");
        check(endsWith(events, "done") && installed("codex", own) && !fs::exists(widePath(fakes + "/curl.calls")),
              "the downloaded Node serves the next one" + dump(events));
    }

    // A daemon started without PATHEXT: the steps run all the same, and a failure stays one.
    {
        const std::string pathext = std::getenv("PATHEXT") ? std::getenv("PATHEXT") : ".COM;.EXE;.BAT;.CMD";
        ::unsetenv("PATHEXT");
        reset();
        const std::vector<json> events = install("codex");
        checkPlan(events, {{"node", 20}, {"npm", 40}, {"check", 3}}, "node");
        check(endsWith(events, "done") && installed("codex", own) && downloaded(), "installed without PATHEXT" + dump(events));
        reset();
        file(fakes + "/get.fail", "");
        const std::vector<json> failed = install("codex");
        fs::remove(widePath(fakes + "/get.fail"));
        check(endsWith(failed, "failed") && failed.back().value("error", "").rfind("curl: (56)", 0) == 0, "a broken download fails without PATHEXT" + dump(failed));
        ::setenv("PATHEXT", pathext.c_str(), 1);
    }

    // A system Node that is new enough; kimi asks for more than codex.
    systemNode("v22.0.0");
    reset();
    {
        const std::vector<json> events = install("codex");
        checkPlan(events, {{"npm", 40}, {"check", 3}}, "");
        check(endsWith(events, "done") && installed("codex", "%USERPROFILE%\\fake\\node.exe")
                  && !fs::exists(widePath(fakes + "/curl.calls")),
              "installed with the system's Node, without a download" + dump(events));
    }
    {
        const std::vector<json> events = install("kimi");
        checkPlan(events, {{"node", 20}, {"npm", 40}, {"check", 3}}, "node");
        check(endsWith(events, "done") && installed("kimi", own), "Node 22.0 is too old for kimi" + dump(events));
    }

    // Kimi Code and Git Bash. The PATH without the folders that have a git.exe.
    {
        const std::string before = std::getenv("PATH");
        std::string without;
        std::istringstream entries(before);
        for (std::string entry; std::getline(entries, entry, ';');)
            if (!entry.empty() && !fs::exists(widePath(entry + "/git.exe")))
                without += entry + ";";
        ::setenv("PATH", without.c_str(), 1);
        ::setenv("KIMI_SHELL_PATH", (home + "/none/bash.exe").c_str(), 1); // set, but not there
        const std::string needs =
            "Kimi Code needs Git for Windows (Git Bash), which is not installed: https://git-scm.com/downloads/win";
        systemNode("v1.0.0");
        reset();
        {
            const std::vector<json> events = install("kimi");
            check(endsWith(events, "failed") && events.back().value("error", "") == needs,
                  "without Git Bash kimi fails and says what is missing" + dump(events));
            check(std::all_of(events.begin(), events.end(), [](const json &e) { return noNumbers(e) && stepOf(e).empty(); }),
                  "at once: no plan and no step" + dump(events));
            check(!fs::exists(widePath(fakes + "/curl.calls")) && !downloaded() && !fs::exists(widePath(bin + "/kimi.cmd")),
                  "and nothing is loaded or installed");
        }
        systemNode("v22.99.0"); // from here on no download is needed
        check(endsWith(install("codex"), "done"), "codex does not ask for Git Bash");
        auto proceeds = [&](const std::string &how) {
            reset();
            const std::vector<json> events = install("kimi");
            checkPlan(events, {{"npm", 40}, {"check", 3}}, "");
            check(endsWith(events, "done") && installed("kimi", "%USERPROFILE%\\fake\\node.exe"),
                  "kimi installs: " + how + dump(events));
        };
        ::setenv("KIMI_SHELL_PATH", (fakes + "/bash/bash.exe").c_str(), 1);
        proceeds("KIMI_SHELL_PATH");
        ::unsetenv("KIMI_SHELL_PATH");

        // git.exe on the PATH, in cmd beside bin\bash.exe.
        const std::string git = home + "/portable";
        file(git + "/bin/bash.exe", "");
        fs::create_directories(widePath(git + "/cmd"));
        fs::copy_file(fs::path(self), widePath(git + "/cmd/git.exe"));
        ::setenv("PATH", (git + "/cmd;" + without).c_str(), 1);
        proceeds("git.exe on the PATH");

        // A git.exe elsewhere (a shim): its --exec-path says where Git is.
        const std::string shim = home + "/shim";
        const std::string other = home + "/other-git";
        fs::create_directories(widePath(shim));
        fs::copy_file(fs::path(self), widePath(shim + "/git.exe"));
        file(shim + "/exec-path", other + "/mingw64/libexec/git-core");
        ::setenv("PATH", (shim + ";" + without).c_str(), 1);
        reset();
        {
            const std::vector<json> events = install("kimi");
            check(endsWith(events, "failed") && events.back().value("error", "") == needs, "a git.exe without a bash.exe" + dump(events));
        }
        file(other + "/usr/bin/bash.exe", "");
        proceeds("where git --exec-path points");

        ::setenv("PATH", without.c_str(), 1);
        file(local + "/Programs/Git/bin/bash.exe", "");
        proceeds("Git for one user");
        fs::remove_all(widePath(local + "/Programs"));
        ::setenv("PATH", before.c_str(), 1);
        ::setenv("KIMI_SHELL_PATH", (fakes + "/bash/bash.exe").c_str(), 1);
    }

    // The size cannot be learned: no percent.
    systemNode("v1.0.0");
    reset();
    file(fakes + "/head.fail", "");
    {
        const std::vector<json> events = install("codex");
        checkPlan(events, {{"node", 20}, {"npm", 40}, {"check", 3}}, "");
        check(endsWith(events, "done") && installed("codex", own) && percents(events).empty(), "no size: installed without percent" + dump(events));
    }
    fs::remove(widePath(fakes + "/head.fail"));

    reset();
    file(fakes + "/get.fail", "");
    {
        const std::vector<json> events = install("codex");
        check(endsWith(events, "failed") && events.back().value("error", "").rfind("curl: (56)", 0) == 0 && !downloaded()
                  && !fs::exists(widePath(bin + "/codex.cmd")),
              "a broken Node download fails the install" + dump(events));
    }
    fs::remove(widePath(fakes + "/get.fail"));

    reset();
    file(fakes + "/SHASUMS256.txt", std::string(64, '0') + "  " + folder + ".zip\n");
    {
        const std::vector<json> events = install("codex");
        check(endsWith(events, "failed") && events.back().value("error", "") == "checksum mismatch for " + folder + ".zip" && !downloaded(),
              "a wrong checksum: not unpacked" + dump(events));
    }
    file(fakes + "/SHASUMS256.txt", sums);

    // The launcher: found as the program, started by pvai without cmd.exe, and by cmd.exe for the user.
    reset();
    check(endsWith(install("codex"), "done"), "installed for the launcher cases");
    const std::string launcher = bin + "/codex.cmd";
    ::unsetenv("PVAI_CODEX");
    check(binaryFromEnv("PVAI_CODEX", "codex") == launcher, "pvai finds the launcher: " + binaryFromEnv("PVAI_CODEX", "codex"));
    const std::string out = home + "/dump.json";
    auto seen = [&]() {
        const json got = json::parse(readBytes(widePath(out)), nullptr, false);
        fs::remove(widePath(out));
        return got.is_object() ? got : json{{"args", json::array()}, {"path", ""}};
    };
    auto nodeFirst = [&](const json &got) {
        return sys::slashes(got.value("path", "")).rfind(data + "/" + folder + ";", 0) == 0;
    };
    {
        const std::vector<std::string> args = {"two words", "line\nbreak", "100% %PATH% & \"q\"", "J\xc3\xb6rg", ""};
        std::vector<std::string> argv = {launcher, "--dump", out};
        argv.insert(argv.end(), args.begin(), args.end());
        check(run(argv, home) == 0, "the launcher starts directly, with a line break in an argument");
        const json got = seen();
        check(got["args"] == json(args), "the arguments arrive as given: " + got.dump());
        check(nodeFirst(got), "Node's folder is first on the PATH");
    }
    {
        check(run({"cmd.exe", "/d", "/c", "call", launcher, "--dump", out, "two words"}, home) == 0, "the launcher runs in cmd.exe");
        const json got = seen();
        check(got["args"] == json({"two words"}) && nodeFirst(got), "with its arguments and Node on the PATH: " + got.dump());
    }
    check(run({launcher, "--version"}, home) == 0, "--version the same way");
    // Anything but our lines, or a program that is gone: cmd.exe, which takes no line break.
    const std::string ours = readBytes(widePath(launcher));
    file(launcher, ours + "rem changed\r\n");
    check(run({launcher, "--dump", out, "line\nbreak"}, home) < 0, "a changed launcher is not taken apart");
    check(run({launcher, "--dump", out, "one"}, home) == 0 && seen()["args"] == json({"one"}), "it runs through cmd.exe");
    file(launcher, ours);
    fs::remove(widePath(data + "/n/codex/node_modules/@openai/codex/bin/codex.js"));
    check(run({launcher, "--dump", out, "line\nbreak"}, home) < 0, "nor one whose program is gone");
}

// A handle to the process whose pid `file` holds; null when it is not there.
HANDLE processOf(const std::string &file)
{
    std::ifstream in(widePath(file));
    DWORD pid = 0;
    return in >> pid ? OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid) : nullptr;
}

int windowsTests()
{
    TestHome testHome;
    // A profile with a space and letters beyond ASCII.
    const std::string home = testHome.path + "/J\xc3\xb6rg M\xc3\xbcller";
    const std::string local = home + "/AppData/Local";
    fs::create_directories(widePath(local));
    fs::create_directories(widePath(home + "/AppData/Roaming"));
    ::setenv("HOME", home.c_str(), 1);
    ::setenv("USERPROFILE", home.c_str(), 1);
    ::setenv("APPDATA", (home + "/AppData/Roaming").c_str(), 1);
    ::setenv("LOCALAPPDATA", local.c_str(), 1);
    ::setenv("XDG_DATA_HOME", (home + "/data").c_str(), 1);
    ::unsetenv("PVAI_INSTALL_CLAUDE");
    ::unsetenv("PVAI_INSTALL_KIMI");

    // The marker cases, as PowerShell (PVAI_INSTALL_<NAME> is PowerShell text here).
    ::setenv("PVAI_INSTALL_CODEX",
             "function Say($t) { [Console]::Out.WriteLine($t) }\n"
             "Say 'pvai-steps: node npm check'; Say 'pvai-step: node'; Say 'downloading'\n"
             "foreach ($p in '0','0','37','37','20','abc','101','-1','38','100','100') { Say \"pvai-percent: $p\" }\n"
             "Say 'unpacked'; Say 'pvai-step: npm'; Say 'adding'; Say 'pvai-step: other'; Say 'odd'\n"
             "Say 'pvai-step: check'; Say '1.0'",
             1);
    {
        const std::vector<json> events = install("codex");
        std::vector<json> planned, unplanned;
        for (const json &e : events)
            (stepOf(e) == "other" && e.value("state", "") == "running" ? unplanned : planned).push_back(e);
        checkPlan(planned, {{"node", 20}, {"npm", 40}, {"check", 3}}, "node");
        check(percents(events) == std::vector<int>({0, 37, 38, 100}), "each whole percent once" + dump(events));
        check(!unplanned.empty() && std::all_of(unplanned.begin(), unplanned.end(), noNumbers), "a step not in the plan: no numbers");
        check(endsWith(events, "done"), "done");
    }
    ::setenv("PVAI_INSTALL_CODEX",
             "foreach ($l in 'pvai-step: download','fetching','pvai-step: check','2.0') { [Console]::Out.WriteLine($l) }", 1);
    {
        const std::vector<json> events = install("codex");
        auto event = [](const char *state, const json &step, const json &text) {
            return json{{"type", "install"}, {"ref", 7}, {"assistant", "codex"}, {"state", state}, {"step", step}, {"text", text}};
        };
        const std::vector<json> expected = {event("running", nullptr, nullptr),       event("running", "download", nullptr),
                                            event("running", "download", "fetching"), event("running", "check", "fetching"),
                                            event("running", "check", "2.0"),         event("done", "check", "2.0")};
        check(events == expected, "no plan line: the events as before" + dump(events));
    }
    ::unsetenv("PVAI_INSTALL_CODEX");

    // The real script. curl.exe is this program, node.exe too (first on the PATH); a real curl would meet a proxy
    // that is not there.
    const std::string fakes = home + "/fake";
    fs::create_directories(widePath(fakes));
    std::wstring self(32768, L'\0');
    self.resize(GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
    fs::copy_file(fs::path(self), widePath(fakes + "/curl.exe"));
    ::setenv("PVAI_TEST_FAKE", (fakes + "/curl.exe").c_str(), 1);
    ::setenv("PVAI_INSTALL_TOOLS_DIR", fakes.c_str(), 1); // the fake curl instead of System32's
    ::setenv("PATH", (fakes + ";" + std::getenv("PATH")).c_str(), 1);
    for (const char *proxy : {"HTTPS_PROXY", "HTTP_PROXY", "ALL_PROXY"})
        ::setenv(proxy, "http://127.0.0.1:9", 1);
    const std::string claude = home + "/.local/bin/claude.exe";
    const std::string tmp = home + "/data/pvai/t/claude";
    const std::string scriptFile = home + "/data/pvai/install/claude.ps1";
    auto installer = [&](const std::string &text) {
        std::ofstream(widePath(fakes + "/install.ps1"), std::ios::binary) << text;
        std::error_code ec;
        fs::remove(widePath(claude), ec);
        fs::remove(widePath(fakes + "/curl.calls"), ec);
    };
    const std::string good = "[Console]::Out.WriteLine('installing')\r\n"
                             // The installer's notes: the one on the PATH is not passed on, others are.
                             "[Console]::Out.WriteLine(\"$([char]0x26A0) Setup notes:\")\r\n"
                             "[Console]::Out.WriteLine(\"$([char]0x25CF) Native installation exists but C:\\x\\.local\\bin is not in your PATH. Add it by opening: System Properties\")\r\n"
                             "[Console]::Out.WriteLine(\"$([char]0x25CF) another note\")\r\n"
                             "if ([Net.ServicePointManager]::SecurityProtocol -band [Net.SecurityProtocolType]::Tls12) { [Console]::Out.WriteLine('tls12') }\r\n"
                             "$bin = Join-Path $env:USERPROFILE '.local\\bin'\r\n"
                             "$null = [IO.Directory]::CreateDirectory($bin)\r\n"
                             "Copy-Item -LiteralPath $env:PVAI_TEST_FAKE -Destination (Join-Path $bin 'claude.exe')\r\n";
    auto says = [](const std::vector<json> &events, const std::string &text) {
        return std::any_of(events.begin(), events.end(), [&](const json &e) { return e["text"].is_string() && e["text"] == text; });
    };

    nodeTests(home, fakes, self);

    installer(good);
    // What a cancelled run left is gone before the next one.
    fs::create_directories(widePath(tmp));
    std::ofstream(widePath(tmp + "/left-over")) << "x";
    {
        const std::vector<json> events = install("claude");
        checkPlan(events, {{"download", 30}, {"check", 3}}, "");
        check(endsWith(events, "done") && says(events, "installing") && says(events, "1.2.3 (Claude Code)"),
              "claude is installed and answers --version" + dump(events));
        check(fs::exists(widePath(claude)) && fs::exists(widePath(fakes + "/curl.calls")), "from the fake download, into the profile");
        check(says(events, "tls12"), "the installer runs with TLS 1.2 switched on");
        check(says(events, "\xE2\x97\x8F another note") && std::none_of(events.begin(), events.end(), [](const json &e) {
                  const std::string text = e["text"].is_string() ? e["text"].get<std::string>() : "";
                  return text.find("PATH") != std::string::npos || text.find("Setup notes") != std::string::npos;
              }), "its note on the PATH is left out, another one is not" + dump(events));
        check(!fs::exists(widePath(tmp)) && !fs::exists(widePath(scriptFile)), "the script and its folder are gone");
        check(sys::slashes(findBinary("claude")) == claude, "pvai finds claude.exe, though it is not on the PATH: " + findBinary("claude"));
    }

    // HOME is not the profile (a Git user's HOME): what the installers put there is found all the same.
    ::setenv("HOME", testHome.path.c_str(), 1);
    check(sys::slashes(findBinary("claude")) == claude, "found by %USERPROFILE% when HOME is elsewhere: " + findBinary("claude"));
    ::setenv("HOME", home.c_str(), 1);

    // A group policy that lets PowerShell run no script file: PowerShell's own output, from a policy set on a child.
    ::setenv("PVAI_INSTALL_CLAUDE",
             "[IO.File]::WriteAllText(\"$PSScriptRoot\\inner.ps1\", 'exit 0')\n"
             "& \"$PSHOME\\powershell.exe\" -NoProfile -NonInteractive -ExecutionPolicy Restricted -File \"$PSScriptRoot\\inner.ps1\"\n"
             "exit $LASTEXITCODE",
             1);
    {
        const std::vector<json> events = install("claude");
        check(endsWith(events, "failed") && events.back().value("error", "").rfind("a group policy forbids", 0) == 0,
              "a blocked script says so" + dump(events));
    }
    ::unsetenv("PVAI_INSTALL_CLAUDE");

    installer(good);
    std::ofstream(widePath(fakes + "/get.fail")) << "";
    {
        const std::vector<json> events = install("claude");
        check(endsWith(events, "failed") && events.back().value("error", "").rfind("curl: (56)", 0) == 0 && !says(events, "installing")
                  && !fs::exists(widePath(claude)),
              "a broken download fails and nothing of it runs" + dump(events));
        check(endsWith(events, "failed") && noNumbers(events.back()), "failed carries no new fields");
    }
    fs::remove(widePath(fakes + "/get.fail"));

    installer("");
    {
        const std::vector<json> events = install("claude");
        check(endsWith(events, "failed") && events.back().value("error", "") == "the installer download is empty",
              "an empty download fails" + dump(events));
    }

    installer("[Console]::Out.WriteLine('not enough disk space'); exit 3\r\n");
    {
        const std::vector<json> events = install("claude");
        check(endsWith(events, "failed") && events.back().value("error", "") == "not enough disk space",
              "a failing installer fails with its last line" + dump(events));
    }

    installer("[Console]::Out.WriteLine('nothing to do')\r\n");
    {
        const std::vector<json> events = install("claude");
        check(endsWith(events, "failed") && events.back().value("error", "").rfind("the installer left no ", 0) == 0,
              "an installer that leaves no claude.exe fails" + dump(events));
    }

    // Cancel: the installer and what it started end with it.
    installer("$child = Start-Process -FilePath $env:PVAI_TEST_FAKE -ArgumentList '--sleep','60' -NoNewWindow -PassThru\r\n"
              "[IO.File]::WriteAllText(\"$env:USERPROFILE\\installer.pid\", \"$PID\")\r\n"
              "[IO.File]::WriteAllText(\"$env:USERPROFILE\\child.tmp\", \"$($child.Id)\")\r\n"
              "[IO.File]::Move(\"$env:USERPROFILE\\child.tmp\", \"$env:USERPROFILE\\child.pid\")\r\n"
              "Start-Sleep -Seconds 60\r\n");
    {
        HANDLE installerProcess = nullptr, child = nullptr;
        {
            Setup setup([](const json &) {}, [](const std::string &, const std::string &, bool, const std::string &) {});
            check(setup.install("claude", 7).empty(), "a long install starts");
            const auto until = Setup::Clock::now() + std::chrono::seconds(60);
            while (!fs::exists(widePath(home + "/child.pid")) && setup.busy("claude") && Setup::Clock::now() < until) {
                std::vector<pvai::pollfd> polled;
                for (const int fd : setup.fds())
                    polled.push_back({fd, POLLIN, 0});
                ::poll(polled.data(), polled.size(), 20);
                for (const auto &entry : polled)
                    if (entry.revents)
                        setup.service(entry.fd);
                setup.tick(Setup::Clock::now());
            }
            installerProcess = processOf(home + "/installer.pid");
            child = processOf(home + "/child.pid");
            check(installerProcess && child && WaitForSingleObject(installerProcess, 0) == WAIT_TIMEOUT
                      && WaitForSingleObject(child, 0) == WAIT_TIMEOUT,
                  "the installer and its child run");
        } // ~Setup: the daemon goes down
        for (const auto &[process, what] : {std::pair{installerProcess, "the installer"}, std::pair{child, "its child"}}) {
            const bool gone = process && WaitForSingleObject(process, 10000) == WAIT_OBJECT_0;
            check(gone, std::string(what) + " has ended");
            if (process) {
                if (!gone)
                    TerminateProcess(process, 1);
                CloseHandle(process);
            }
        }
    }
    return finish();
}

} // namespace

int main(int argc, char **argv)
{
    const int asFake = fake(argc, argv);
    return asFake >= 0 ? asFake : windowsTests();
}

#else

int main()
{
    TestHome testHome;
    const std::string home = testHome.path;
    ::unsetenv("PVAI_INSTALL_CLAUDE");
    ::unsetenv("PVAI_INSTALL_KIMI");

    // A script with a plan, percent lines (repeated, going back, nonsense) and a step the plan does not name.
    ::setenv("PVAI_INSTALL_CODEX",
             "echo 'pvai-steps: node npm check'; echo 'pvai-step: node'; echo downloading\n"
             "for p in 0 0 37 37 20 abc 101 -1 38 100 100; do echo \"pvai-percent: $p\"; done\n"
             "echo unpacked; echo 'pvai-step: npm'; echo adding; echo 'pvai-step: other'; echo odd\n"
             "echo 'pvai-step: check'; echo 1.0",
             1);
    {
        const std::vector<json> events = install("codex");
        std::vector<json> planned, unplanned;
        for (const json &e : events)
            (stepOf(e) == "other" && e.value("state", "") == "running" ? unplanned : planned).push_back(e);
        checkPlan(planned, {{"node", 20}, {"npm", 40}, {"check", 3}}, "node");
        check(percents(events) == std::vector<int>({0, 37, 38, 100}), "each whole percent once" + dump(events));
        int sent = 0;
        for (const json &e : events)
            sent += e.contains("percent") && e.value("text", "") == "downloading";
        check(sent == 4, "a percent line sends an event only when the percent changed");
        check(!unplanned.empty() && std::all_of(unplanned.begin(), unplanned.end(), noNumbers), "a step not in the plan: no numbers");
        check(endsWith(events, "done"), "done");
    }

    // Without a plan line the events are as they were before.
    ::setenv("PVAI_INSTALL_CODEX", "echo 'pvai-step: download'; echo fetching; echo 'pvai-step: check'; echo 2.0", 1);
    {
        const std::vector<json> events = install("codex");
        auto event = [](const char *state, const json &step, const json &text) {
            return json{{"type", "install"}, {"ref", 7}, {"assistant", "codex"}, {"state", state}, {"step", step}, {"text", text}};
        };
        const std::vector<json> expected = {event("running", nullptr, nullptr),       event("running", "download", nullptr),
                                            event("running", "download", "fetching"), event("running", "check", "fetching"),
                                            event("running", "check", "2.0"),         event("done", "check", "2.0")};
        check(events == expected, "no plan line: the events as before" + dump(events));
    }
    ::unsetenv("PVAI_INSTALL_CODEX");

    // The real script. curl, node and npm are fakes before the system's PATH; the "Node tarball" is made here and
    // handed out in four pieces.
    const std::string fake = home + "/fake";
    const std::string npm = "#!/bin/sh\n# install -g --prefix DIR PACKAGE\nmkdir -p \"$4/bin\"; n=$(basename \"$4\")\n"
                            "printf '#!/bin/sh\\necho %s 9.9.9\\n' \"$n\" > \"$4/bin/$n\"; chmod 755 \"$4/bin/$n\"; echo 'added 1 package'\n";
    writeFile(fake + "/npm", npm, true);
    writeFile(fake + "/curl", R"SH(#!/bin/sh
d=$(dirname "$0"); out=""; head=""; url=""
while [ $# -gt 0 ]; do
  case "$1" in -o) out=$2; shift;; --max-time) shift;; -*I*) head=1;; -*) ;; *) url=$1;; esac
  shift
done
echo "$url ${head:+HEAD}" >> "$d/curl.calls"
case "$url" in
*/SHASUMS256.txt) cp "$d/SHASUMS256.txt" "$out";;
*/install.sh) cp "$d/install.sh" "$out";;
*.tar.gz)
  size=$(($(wc -c < "$d/node.tar.gz")))
  if [ -n "$head" ]; then
    [ ! -e "$d/head.fail" ] || exit 22
    printf 'HTTP/2 302\r\ncontent-length: 0\r\n\r\nHTTP/2 200\r\nContent-Length: %s\r\n\r\n' "$size"
  else
    : > "$out"
    for i in 0 1 2 3; do
      dd if="$d/node.tar.gz" bs=$((size / 4 + 1)) skip=$i count=1 2>/dev/null >> "$out"
      if [ -e "$d/get.fail" ]; then echo 'curl: (56) connection reset' >&2; exit 56; fi
      sleep 0.8
    done
  fi;;
*) exit 22;;
esac
)SH",
              true);
    writeFile(fake + "/install.sh",
              "mkdir -p \"$HOME/.local/bin\"; echo installing\n"
              "printf '#!/bin/sh\\necho 1.2.3\\n' > \"$HOME/.local/bin/claude\"; chmod 755 \"$HOME/.local/bin/claude\"\n");
    writeFile(fake + "/make.sh", R"SH(set -eu
cd "$(dirname "$0")"
case "$(uname -s)" in Linux) os=linux;; *) os=darwin;; esac
case "$(uname -m)" in x86_64|amd64) m=x64;; *) m=arm64;; esac
n=node-v22.99.0-$os-$m
mkdir -p "pkg/$n/bin"
printf '#!/bin/sh\necho v22.99.0\n' > "pkg/$n/bin/node"
cp npm "pkg/$n/bin/npm"
chmod 755 "pkg/$n/bin/node"
dd if=/dev/urandom of="pkg/$n/padding" bs=1000 count=200 2>/dev/null
tar -czf node.tar.gz -C pkg "$n"
if command -v sha256sum >/dev/null 2>&1; then s=$(sha256sum node.tar.gz | awk '{print $1}'); else s=$(shasum -a 256 node.tar.gz | awk '{print $1}'); fi
echo "$s  $n.tar.gz" > SHASUMS256.txt
)SH");
    check(std::system(("/bin/sh '" + fake + "/make.sh'").c_str()) == 0, "the fake Node tarball is made");
    ::setenv("PATH", (fake + ":/usr/bin:/bin").c_str(), 1);
    auto nodeOnPath = [&](const std::string &version) { writeFile(fake + "/node", "#!/bin/sh\necho " + version + "\n", true); };
    auto reset = [&] {
        fs::remove_all(home + "/.local");
        fs::remove(fake + "/curl.calls");
    };
    auto installedRuns = [&](const std::string &name) {
        return std::system(("\"$HOME/.local/bin/" + name + "\" --version >/dev/null").c_str()) == 0;
    };

    // Node is too old: it is downloaded, with percent.
    nodeOnPath("v1.0.0");
    for (const std::string &name : {std::string("codex"), std::string("kimi")}) {
        reset();
        const std::vector<json> events = install(name);
        checkPlan(events, {{"node", 20}, {"npm", 40}, {"check", 3}}, "node");
        const std::vector<int> seen = percents(events);
        check(seen.size() >= 3 && seen.back() == 100, "the download reports its progress up to 100" + dump(events));
        check(endsWith(events, "done") && installedRuns(name), name + " is installed with the downloaded Node");
        check(std::any_of(events.begin(), events.end(),
                          [](const json &e) {
                              return e.contains("text") && e["text"].is_string() && e["text"].get<std::string>().rfind("npm install @", 0) == 0;
                          }),
              "the npm step has a text of its own, not the download's" + dump(events));
    }

    // A good Node is there: no node step, nothing downloaded.
    nodeOnPath("v99.0.0");
    reset();
    {
        const std::vector<json> events = install("codex");
        checkPlan(events, {{"npm", 40}, {"check", 3}}, "");
        check(endsWith(events, "done") && installedRuns("codex") && !fs::exists(fake + "/curl.calls"), "installed without a download");
    }

    // The size cannot be learned: the download as before, without percent.
    nodeOnPath("v1.0.0");
    reset();
    writeFile(fake + "/head.fail", "");
    {
        const std::vector<json> events = install("codex");
        checkPlan(events, {{"node", 20}, {"npm", 40}, {"check", 3}}, "");
        check(endsWith(events, "done") && installedRuns("codex"), "no size: installed without percent");
    }
    fs::remove(fake + "/head.fail");

    // curl fails part way: the install fails and nothing is unpacked.
    reset();
    writeFile(fake + "/get.fail", "");
    {
        const std::vector<json> events = install("codex");
        check(endsWith(events, "failed") && !fs::exists(home + "/.local/share/pvai/node") && !fs::exists(home + "/.local/bin/codex"),
              "a failed download fails the install" + dump(events));
        check(endsWith(events, "failed") && noNumbers(events.back()) && !events.back().contains("percent"), "failed carries no new fields");
    }
    fs::remove(fake + "/get.fail");

    // A wrong checksum: not unpacked.
    reset();
    const std::string sums = readFile(fake + "/SHASUMS256.txt");
    writeFile(fake + "/SHASUMS256.txt", std::string(64, '0') + sums.substr(64));
    {
        const std::vector<json> events = install("codex");
        check(endsWith(events, "failed") && events.back().value("error", "").rfind("checksum mismatch", 0) == 0
                  && !fs::exists(home + "/.local/share/pvai/node"),
              "a wrong checksum fails the install" + dump(events));
    }

    // Claude Code's installer: two steps, no percent.
    reset();
    {
        const std::vector<json> events = install("claude");
        checkPlan(events, {{"download", 30}, {"check", 3}}, "");
        check(endsWith(events, "done") && installedRuns("claude"), "claude is installed");
    }
    return finish();
}
#endif
