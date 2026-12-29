// writeAtomically, token(), stableExe(), cutHookEvent, Draft's Esc handling,
// retargetService and the hook entries install-hooks writes and replaces.
#include "draft.h"
#include "inbox.h"
#include "pairing.h"
#include "run.h"
#include "service.h"
#include "session.h"
#include "text.h"
#include "support.h"

#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <io.h>
#endif

#include <condition_variable>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

using namespace pvai;
using namespace pvai::test;
namespace fs = std::filesystem;

// `n` racers running `body` at once; what each returned, one per line. On
// POSIX they are processes (fork), as pvai's callers are; Windows has no
// fork, so there they are threads.
static std::string race(int n, const std::function<std::string()> &body)
{
    std::string all;
#ifdef _WIN32
    std::mutex lock;
    std::vector<std::thread> racers;
    for (int k = 0; k < n; ++k)
        racers.emplace_back([&] {
            const std::string out = body();
            const std::lock_guard<std::mutex> hold(lock);
            all += out + "\n";
        });
    for (auto &racer : racers)
        racer.join();
#else
    int fds[2];
    if (::pipe(fds) != 0)
        return all;
    std::vector<pid_t> kids;
    for (int k = 0; k < n; ++k) {
        const pid_t pid = ::fork();
        if (pid == 0) {
            writeAll(fds[1], body() + "\n");
            ::_exit(0);
        }
        kids.push_back(pid);
    }
    for (const pid_t pid : kids)
        ::waitpid(pid, nullptr, 0);
    ::close(fds[1]);
    char buffer[512];
    for (ssize_t n; (n = ::read(fds[0], buffer, sizeof buffer)) > 0;)
        all.append(buffer, static_cast<std::size_t>(n));
    ::close(fds[0]);
#endif
    return all;
}

static std::string slurp(const std::string &p)
{
    std::ifstream in(p, std::ios::binary);
    std::stringstream b;
    b << in.rdbuf();
    return b.str();
}

// The child of the case "one socket as stdin and stdout": it says "here", then
// gives each line back after "echo:".
static int echoLines()
{
    std::string line;
    std::cout << "here" << std::endl;
    while (std::getline(std::cin, line))
        std::cout << "echo:" << line << std::endl;
    return 0;
}

// The next bytes on a non-blocking `fd` until they hold `wanted`, for 5 s.
static bool readUntil(int fd, const std::string &wanted)
{
    std::string got;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (got.find(wanted) == std::string::npos) {
        char buffer[256];
        const auto n = sys::read(fd, buffer, sizeof buffer);
        if (n > 0)
            got.append(buffer, static_cast<std::size_t>(n));
        else if (std::chrono::steady_clock::now() >= until)
            return false;
        else
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

int main(int, char **argv)
{
    if (std::string(argv[1]) == "--echo")
        return echoLines();
    const std::string pvaiBinary = argv[1];
    TestHome home;

    // ---- startFolder(): HOME without a slash at its end; no folder when it is none
    {
        const std::string before = std::getenv("HOME");
        ::setenv("HOME", (home.path + "//").c_str(), 1);
        check(startFolder() == home.path, "the start folder has no slash at its end: " + startFolder());
#ifdef _WIN32
        const char *profile = std::getenv("USERPROFILE");
        const std::string own = profile ? profile : "";
        ::setenv("USERPROFILE", home.path.c_str(), 1);
        ::setenv("HOME", "/c/Users/x", 1); // as Git Bash spells it
        check(startFolder() == home.path, "HOME is no Windows path: the profile folder: " + startFolder());
        ::setenv("USERPROFILE", own.c_str(), 1);
#else
        for (const char *none : {"relative", "/nonexistent/x"}) {
            ::setenv("HOME", none, 1);
            check(startFolder().empty(), std::string("no start folder for HOME=") + none + ": " + startFolder());
        }
        ::setenv("HOME", "/", 1);
        check(startFolder() == "/", "the root stays the root: " + startFolder());
#endif
        ::setenv("HOME", before.c_str(), 1);
    }

#ifdef _WIN32
    // ---- Windows: the daemon's log is renamed while it is open, its own stderr only.
    {
        const std::string log = home.path + "/own.log", other = home.path + "/other.log";
        const std::string big(9u << 20, 'x');
        auto size = [](const std::string &path) {
            std::error_code ec;
            const auto n = fs::file_size(path, ec);
            return ec ? std::uintmax_t{0} : n;
        };
        const int saved = ::_dup(::_fileno(stderr));
        check(logToFile(other, false), "stderr onto a file");
        std::ofstream(log, std::ios::binary) << big;
        check(!rotateOwnLog(log) && size(log) == big.size(), "a log that is not stderr's is left alone");
        fs::remove(log);
        check(logToFile(log, false), "stderr onto the log");
        std::fputs("small\n", stderr);
        check(!rotateOwnLog(log), "a small log stays");
        std::fputs(big.c_str(), stderr);
        std::fflush(stderr);
        check(rotateOwnLog(log) && size(log + ".old") > big.size() && size(log) == 0, "a big one moves while it is open");
        std::fputs("after\n", stderr);
        std::fflush(stderr);
        check(slurp(log) == "after\r\n" || slurp(log) == "after\n", "and stderr goes on in a new one: " + slurp(log));
        std::fputs(big.c_str(), stderr);
        std::fflush(stderr);
        {
            std::ifstream reader(log, std::ios::binary); // shares no delete
            check(!rotateOwnLog(log) && size(log) > big.size(), "a reader holds it: nothing moves");
            std::fputs("still here\n", stderr);
            std::fflush(stderr);
        }
        check(rotateOwnLog(log) && slurp(log + ".old").find("still here") != std::string::npos, "the next pass moves it, over the old one");
        // A second writer's short append (pvai run) goes to the file of that name.
        const int fd = openLogAppend(log);
        check(fd >= 0 && writeAll(fd, "appended\n", 9), "a short append");
        if (fd >= 0)
            sys::close(fd);
        check(slurp(log).find("appended") != std::string::npos, "it is in the log");
        ::_dup2(saved, ::_fileno(stderr));
        ::_close(saved);
    }
#endif

    // ---- One socket as a child's stdin and stdout (the daemon starts Kimi Code so).
    // On Windows each stream is a thread on that socket: neither making the
    // second nor its send() may wait for the first one's pending recv().
    {
        const std::string self = fs::canonical(argv[0]).generic_string();
        std::mutex lock;
        std::condition_variable finished;
        bool done = false;
        // A spawn that hangs ends the test.
        std::thread watchdog([&] {
            std::unique_lock hold(lock);
            if (!finished.wait_for(hold, std::chrono::seconds(30), [&] { return done; })) {
                std::printf("FAIL one socket as stdin and stdout: it hangs\n");
                std::fflush(stdout);
                std::_Exit(1);
            }
        });
        // A pair, and a child with its end as stdout and, if asked, as stdin.
        auto spawnOn = [&](int pair[2], bool alsoStdin) {
            ChildOptions options;
            options.argv = {self, "--echo"};
            options.out = Stdio::descriptor(pair[1]);
            options.in = alsoStdin ? options.out : Stdio::null();
            return spawnChild(options);
        };

        // As the daemon does it; the second line goes out after the first answer.
        int pair[2];
        bool ok = sys::socketPair(pair) == 0;
        if (ok) {
            setCloseOnExec(pair[0]);
            setCloseOnExec(pair[1]);
            const pid_t pid = spawnOn(pair, true);
            sys::close(pair[1]);
            setNonBlocking(pair[0]);
            ok = pid > 0 && writeAll(pair[0], "ping\n") && readUntil(pair[0], "echo:ping")
                && writeAll(pair[0], "pong\n") && readUntil(pair[0], "echo:pong");
            sys::close(pair[0]); // the child reads the end and leaves
            if (pid > 0)
                sys::waitpid(pid, nullptr, 0);
        }
        check(ok, "one socket as stdin and stdout: the child starts and data goes both ways");

        // The same with the recv() surely pending before the spawn (above it
        // depends on which thread is quicker).
        ok = sys::socketPair(pair) == 0;
        if (ok) {
            setCloseOnExec(pair[0]);
            setCloseOnExec(pair[1]);
            std::string held;
            std::thread reader([&] {
                char buffer[16];
                const auto n = sys::read(pair[1], buffer, sizeof buffer);
                if (n > 0)
                    held.assign(buffer, static_cast<std::size_t>(n));
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            const pid_t pid = spawnOn(pair, false);
            setNonBlocking(pair[0]);
            // Without stdin the child says "here" and ends.
            ok = pid > 0 && readUntil(pair[0], "here");
            if (pid > 0)
                sys::waitpid(pid, nullptr, 0);
            ok = writeAll(pair[0], "in") && ok;
            reader.join();
            ok = ok && held == "in";
            sys::close(pair[0]);
            sys::close(pair[1]);
        }
        check(ok, "a socket with a recv() pending: a child starts with it and writes through it");

        {
            const std::lock_guard hold(lock);
            done = true;
        }
        finished.notify_one();
        watchdog.join();
    }

    // ---- oneLine: line breaks and tabs part words, other control characters are dropped.
    check(oneLine("Fix the bug\nin foo.cpp", 100) == "Fix the bug in foo.cpp", "a line break becomes a space");
    check(oneLine("\ta \r\n\n b  c\x01" "d\n", 100) == "a b  cd", "breaks and the spaces around them become one, others stay");

    // ---- nestedDeeper: brackets outside strings.
    check(!nestedDeeper("[[{}]]", 3) && nestedDeeper("[[{}]]", 2), "the depth is counted");
    check(!nestedDeeper(R"({"a":"[[[[\"[[","b":["\\"]})", 2), "brackets in strings do not count");
    check(!nestedDeeper("[][][]{}{}", 1), "siblings do not add up");

    // ---- compareVersions: a pre-release sorts before its release, after the one before.
    {
        check(compareVersions("0.14.0-alpha.1", "0.13.0") > 0, "alpha of 0.14.0 is newer than 0.13.0");
        check(compareVersions("0.14.0-alpha.1", "0.5.44") > 0, "alpha is newer than kMinWrapperVersion");
        check(compareVersions("0.14.0-alpha.1", "0.14.0") < 0, "alpha is older than its release");
        check(compareVersions("0.14.0-alpha.1", "0.14.0-alpha.2") < 0 && compareVersions("0.14.0-alpha.2", "0.14.0-alpha.2") == 0,
              "pre-releases compare among themselves");
        check(compareVersions("0.13.0", "0.14.0-alpha.1") < 0 && compareVersions("0.13.1", "0.13.0") > 0, "plain versions still compare");
    }

    // ---- writeAtomically: a temp file of its own, mode kept, no leftovers.
    {
        const std::string path = home.path + "/atomic.txt";
        AtomicOptions options;
        options.mode = 0640;
        check(writeAtomically(path, "one", options) == Written::Ok && slurp(path) == "one", "writeAtomically writes");
#ifndef _WIN32 // no mode bits there
        struct stat st;
        ::stat(path.c_str(), &st);
        const mode_t mask = [] { const mode_t m = ::umask(0); ::umask(m); return m; }();
        check((st.st_mode & 0777) == (0640 & ~mask), "writeAtomically keeps the wanted mode");
#endif
        check(writeAtomically(path, "two") == Written::Ok && slurp(path) == "two", "writeAtomically replaces");
        int leftovers = 0;
        for (const auto &entry : fs::directory_iterator(home.path))
            if (entry.path().filename().string().find("atomic.txt.") == 0)
                ++leftovers;
        check(leftovers == 0, "no temp file stays after a write");
        // two writers at once: the file always holds one whole value
        std::atomic<int> next{0};
        race(4, [&] {
            const char fill = static_cast<char>('a' + next++);
            for (int i = 0; i < 200; ++i)
                writeAtomically(path, std::string(4096, fill));
            return std::string();
        });
        const std::string last = slurp(path);
        check(last.size() == 4096 && last.find_first_not_of(last[0]) == std::string::npos, "concurrent writers leave one whole value");
        // a failure unlinks the temp file
        const std::string missing = home.path + "/nodir/file";
        check(writeAtomically(missing, "x") == Written::WriteFailed, "write into a missing directory fails");
        AtomicOptions veto;
        veto.beforeRename = [] { return false; };
        check(writeAtomically(path, "three", veto) == Written::Aborted && slurp(path) == last, "beforeRename can stop the rename");
        leftovers = 0;
        for (const auto &entry : fs::directory_iterator(home.path))
            if (entry.path().filename().string().find("atomic.txt.") == 0)
                ++leftovers;
        check(leftovers == 0, "an aborted write leaves no temp file");
    }

    // ---- token(): created once, every caller gets the file's content.
    {
        const std::string all = race(6, [] { return token(); });
        std::istringstream lines(all);
        std::string line, first;
        int count = 0;
        bool same = true;
        while (std::getline(lines, line)) {
            if (count++ == 0)
                first = line;
            same = same && line == first;
        }
        check(count == 6 && same && first.size() == 32, "racing first token() calls all return the same token");
        check(slurp(configDir() + "/token") == first + "\n", "and the file holds it");
#ifndef _WIN32 // no mode bits there
        struct stat st;
        ::stat((configDir() + "/token").c_str(), &st);
        check((st.st_mode & 0777) == 0600, "token file mode 0600");
#endif
    }

    // ---- stableExe(): a link to the very file in ~/.local/bin or PATH wins over the resolved path.
#ifdef _WIN32
    check(stableExe(home.path + "/pvai.exe") == home.path + "/pvai.exe", "Windows: stableExe is the file itself");
#else
    {
        // A file of our own, so that links the box may have under /usr/local/bin do not matter.
        const std::string real = home.path + "/real/pvai-real";
        fs::create_directories(home.path + "/real");
        std::ofstream(real) << "x";
        ::chmod(real.c_str(), 0755);
        const std::string bin = home.path + "/.local/bin";
        fs::create_directories(bin);
        const std::string oldPath = std::getenv("PATH");
        ::setenv("PATH", "/nonexistent", 1);
        check(stableExe(real) == real, "no link: the file itself");
        fs::create_symlink(real, bin + "/pvai");
        check(stableExe(real) == bin + "/pvai", "a link to this file in ~/.local/bin is the stable path");
        fs::remove(bin + "/pvai");
        std::ofstream(bin + "/pvai") << "other";
        check(stableExe(real) == real, "another file with that name is not a stable path");
        fs::remove(bin + "/pvai");
        fs::create_directories(home.path + "/pathbin");
        fs::create_symlink(real, home.path + "/pathbin/pvai");
        ::setenv("PATH", (home.path + "/pathbin").c_str(), 1);
        check(stableExe(real) == home.path + "/pathbin/pvai", "a link found in PATH counts");
        ::setenv("PATH", oldPath.c_str(), 1);
        check(stableExe("/nonexistent/pvai") == "/nonexistent/pvai", "a missing file stays as given");
    }
#endif

    // ---- cutHookEvent cuts a long prompt too.
    {
        json event = {{"hook_event_name", "UserPromptSubmit"}, {"prompt", std::string(200000, 'p')}};
        cutHookEvent(event);
        check(event["prompt"].get<std::string>().size() < kHookStringMax + 200, "UserPromptSubmit.prompt is cut");
    }

    // ---- Draft: an Esc at the end of a read waits for the rest of the sequence.
    {
        using Clock = Draft::Clock;
        const auto t0 = Clock::now();
        Draft split;
        split.feed("\x1b", 1, t0);
        split.feed("[A", 2, t0 + std::chrono::milliseconds(5)); // up arrow: history
        check(split.dirty(), "Esc, then [A in the next read: one key sequence (history)");
        Draft lone;
        lone.feed("\x1b", 1, t0);
        lone.feed("[A", 2, t0 + std::chrono::milliseconds(200)); // Esc stood alone, then "[A" typed
        check(lone.dirty(), "an Esc that stood alone for 200 ms, then [A typed: text");
        Draft escOnly;
        escOnly.feed("\x1b", 1, t0);
        check(!escOnly.dirty(), "a lone Esc adds nothing");
        Draft late;
        late.feed("\x1b", 1, t0);
        late.feed("\r", 1, t0 + std::chrono::milliseconds(300));
        check(!late.dirty(), "Esc, much later Return: empty");
        Draft typed;
        typed.feed("ab", 2, t0);
        typed.feed("\x1b", 1, t0);
        typed.feed("[D", 2, t0 + std::chrono::milliseconds(2)); // left arrow, no text
        check(typed.dirty(), "left arrow in a split read keeps the draft");
        Draft clear;
        clear.feed("ab", 2, t0);
        clear.feed("\x1b", 1, t0);
        clear.feed("[D\r", 3, t0 + std::chrono::milliseconds(2));
        check(!clear.dirty(), "a split arrow does not count [ and D as text: Return empties");
    }

    // ---- retargetService: only the binary path changes.
    {
        const std::string unit = "[Service]\nExecStart=\"/opt/Cellar/pvai/1/bin/pvai\" daemon\nRestart=on-failure\n";
        std::string old;
        const auto fresh = retargetService(unit, false, "/opt/bin/pvai", &old);
        check(fresh && old == "/opt/Cellar/pvai/1/bin/pvai"
                  && *fresh == "[Service]\nExecStart=\"/opt/bin/pvai\" daemon\nRestart=on-failure\n",
              "the unit's ExecStart path is replaced");
        check(!retargetService(*fresh, false, "/opt/bin/pvai"), "nothing to do when it names that path");
        const std::string plist = launchAgentPlist("/old/pvai", "/Users/me", "/tmp/log");
        const auto moved = retargetService(plist, true, "/new/pvai");
        check(moved && *moved == launchAgentPlist("/new/pvai", "/Users/me", "/tmp/log"), "the plist's program is replaced");

        // A plist from before the app association gets it after its Label, once.
        check(plist.find("<string>com.phisys.PhiVoiceAI</string>") != std::string::npos, "the plist names the app");
        check(!associateAppInPlist(plist), "a current plist is left alone");
        const std::string assoc = "    <key>AssociatedBundleIdentifiers</key>\n    <array>\n"
                                  "        <string>com.phisys.PhiVoiceAI</string>\n    </array>\n";
        std::string older = plist;
        older.erase(older.find(assoc), assoc.size());
        const auto associated = associateAppInPlist(older);
        check(associated && *associated == plist, "an older plist gets the association after its Label");
        check(!associateAppInPlist("<plist><dict><key>Label</key><string>com.phisys.pvai</string>\n</dict></plist>"),
              "a plist pvai did not write is left alone");
    }

    // ---- install-hooks: quoted command, older entries (bare path, other path) replaced, not doubled.
    {
        const std::string settings = home.path + "/.claude/settings.json";
        fs::create_directories(home.path + "/.claude");
        std::ofstream(settings) << R"({"hooks": {"Stop": [{"hooks": [{"type": "command", "command": "/old/Cellar/pvai/0.1/bin/pvai hook"}]},
            {"hooks": [{"type": "command", "command": "'/old dir/pvai' hook"}, {"type": "command", "command": "other-tool hook"}]}]},
            "statusLine": {"type": "command", "command": "/old/Cellar/pvai/0.1/bin/pvai statusline --chain 'my-line'"}})";
        const std::string original = slurp(settings);
        const std::string program = "'" + pvaiBinary + "'";
        const auto out = runCommand(program + " install-hooks </dev/null");
        const json now = json::parse(slurp(settings), nullptr, false);
        check(now.is_object() && now["hooks"]["Stop"].size() == 2, "old hook entries replaced, the other tool's kept: " + now.dump());
#ifdef _WIN32
        // Bare, for PowerShell as well as Git Bash (its short name when the path has a blank).
        const auto named = [](const std::string &command) { return command.find('\'') > command.find("pvai.exe "); };
#else
        const auto named = [](const std::string &command) { return command.rfind("'", 0) == 0; };
#endif
        int ours = 0;
        for (const auto &g : now["hooks"]["Stop"])
            for (const auto &h : g["hooks"])
                if (h["command"].get<std::string>().find("pvai") != std::string::npos
                    && named(h["command"].get<std::string>()) && h["command"].get<std::string>().size() > 5)
                    ++ours;
        check(ours == 1, "exactly one pvai hook on Stop, written for the shell");
        const std::string line = now["statusLine"]["command"].get<std::string>();
        check(named(line) && line.find(" statusline --chain 'my-line'") != std::string::npos, "status line written for the shell, chain kept: " + line);
        check(slurp(settings + ".pvai-bak") == original, "the backup holds the original bytes");
        const std::string firstBackup = slurp(settings + ".pvai-bak");
        runCommand(program + " uninstall-hooks </dev/null");
        runCommand(program + " install-hooks </dev/null");
        check(slurp(settings + ".pvai-bak") == firstBackup, "an existing backup is not overwritten");
#ifdef _WIN32
        // The daemon's pvaiw.exe wrote 0.15.1's entries, quoted. Each program replaces them and its own, doubles
        // none and names the console program, by a word both shells take, whatever the folder is called.
        const char *root = std::getenv("SystemRoot");
        const std::string powershell = sys::slashes(root ? root : "C:/Windows") + "/System32/WindowsPowerShell/v1.0/powershell.exe";
        const auto quoted = [](const std::string &text) {
            std::string out = "'";
            for (const char c : text)
                out += c == '\'' ? std::string("'\\''") : std::string(1, c);
            return out + "'";
        };
        for (const char *folderName : {"plain", "a folder", "J\xC3\xBCrgen-\xC3\xA9\xC3\x9F", "\xD0\x98\xD0\xB2\xD0\xB0\xD0\xBD", "a & b ($c); d,`e' f"}) {
            const std::string folder = home.path + "/" + folderName;
            fs::create_directories(sys::widen(folder));
            for (const char *name : {"/pvai.exe", "/pvaiw.exe"})
                fs::copy_file(sys::widen(pvaiBinary), sys::widen(folder + name), fs::copy_options::overwrite_existing);
            const auto old = [&] {
                const json hook = {{"type", "command"}, {"command", quoted(folder + "/pvaiw.exe") + " hook"}, {"timeout", 5}};
                json group, before;
                group["hooks"] = json::array({hook});
                before["hooks"]["Stop"] = json::array({group});
                before["statusLine"] = {{"type", "command"}, {"command", quoted(folder + "/pvaiw.exe") + " statusline"}};
                std::ofstream(settings) << before.dump();
            };
            old();
            for (const char *name : {"/pvaiw.exe", "/pvai.exe", "/pvaiw.exe"}) {
                runCommand(quoted(folder + name) + " install-hooks </dev/null");
                const json written = json::parse(slurp(settings), nullptr, false);
                const std::string from = std::string(folderName) + name + ": ";
                if (!written.is_object() || written["hooks"]["Stop"].size() != 1 || written["hooks"]["Stop"][0]["hooks"].size() != 1) {
                    check(false, "one hook on Stop, from " + from + written.dump());
                    continue;
                }
                check(true, "one hook on Stop, from " + from);
                const std::string command = written["hooks"]["Stop"][0]["hooks"][0]["command"].get<std::string>();
                const std::string word = command.substr(0, command.size() - 5);
                check(command.find("pvaiw") == std::string::npos, "it names the console program: " + command);
                check(written["statusLine"]["command"] == word + " statusline", "and so does the status line: " + written["statusLine"].dump());
                check(runCommand(word + " --version").out.find(kVersion) != std::string::npos, "Git Bash runs it: " + word);
                if (word.front() == '\'') // no short name on this drive, or one with such a sign as well
                    check(std::string(folderName) != "plain", "a plain path is not quoted");
                else
                    check(runCommand(powershell + " -NoProfile -NonInteractive -Command \"" + word + " --version\" </dev/null").out.find(kVersion) != std::string::npos,
                          "PowerShell runs it: " + word);
            }
            for (const bool upgraded : {true, false}) {
                if (!upgraded)
                    old();
                runCommand(quoted(folder + "/pvai.exe") + " uninstall-hooks </dev/null");
                check(slurp(settings).find("pvai") == std::string::npos,
                      std::string("uninstall-hooks removes ") + (upgraded ? "the new" : "0.15.1's") + " entries: " + slurp(settings));
            }
        }
#endif
#ifndef _WIN32 // symlinks need a privilege on Windows
        // a symlinked settings.json is written at its target
        const std::string target = home.path + "/dotfiles-settings.json";
        fs::rename(settings, target);
        fs::remove(settings + ".pvai-bak");
        fs::create_symlink(target, settings);
        runCommand(program + " uninstall-hooks </dev/null");
        const json after = json::parse(slurp(target), nullptr, false);
        check(fs::is_symlink(settings) && after.is_object() && slurp(target).find("pvai") == std::string::npos && slurp(target).find("other-tool") != std::string::npos, "a symlinked settings.json: the target is written, the link stays");
#endif
    }

    // ---- installedBy(): from the program's place and what the package tools left.
    {
        const std::string root = home.path + "/made", usr = "/usr/bin/pvai";
        const auto make = [&](const std::string &file) {
            fs::create_directories(fs::path(root + file).parent_path());
            std::ofstream(root + file) << "";
        };
        const auto is = [&](const std::string &exe, const std::string &value) {
            const std::string got = installedBy(exe, root);
            check(got == value, "installedBy(" + exe + ") is \"" + value + "\": " + got);
        };
        for (const char *exe : {"/opt/homebrew/bin/pvai", "/usr/local/Cellar/pvai/1/bin/pvai", "/home/linuxbrew/.linuxbrew/Cellar/pvai/1/bin/pvai"})
            is(exe, "homebrew");
        is("C:/Users/x/AppData/Local/Programs/pvai/pvaiw.exe", "msi");
        is(usr, "");
        is("/usr/local/bin/pvai", "");
        make("/var/db/receipts/com.phisys.pvai.bom");
        is("/usr/local/bin/pvai", "pkg");
        is("/home/x/build/pvai", "");
        make("/usr/bin/dnf");
        is(usr, ""); // no rpm database
        make("/var/lib/rpm/rpmdb.sqlite");
        is(usr, "dnf");
        make("/usr/bin/zypper");
        is(usr, "zypper");
        make("/var/lib/dpkg/info/pvai-other.list");
        is(usr, "zypper");
        make("/var/lib/dpkg/info/pvai.list");
        is(usr, "deb"); // dpkg before rpm; a downloaded file
        make("/var/lib/apt/lists/apt.phisys.com_dists_stable_InRelease");
        is(usr, "apt");
        is("/home/x/.local/bin/pvai", "");
#ifndef _WIN32 // no ':' in a file name there
        fs::rename(root + "/var/lib/dpkg/info/pvai.list", root + "/var/lib/dpkg/info/pvai:arm64.list");
        is(usr, "apt");
#endif
    }

    // ---- isServiceRuntimeDir: the installed service is started only for the runtime directory its daemon uses.
    {
        check(!isServiceRuntimeDir(runtimeDir()), "another XDG_RUNTIME_DIR: the service is not started");
        ::unsetenv("XDG_RUNTIME_DIR");
        check(isServiceRuntimeDir(runtimeDir()), "default environment: the service may be started");
#ifdef __linux__
        const std::string userRun = "/run/user/" + std::to_string(::getuid());
        if (fs::is_directory(userRun)) {
            ::setenv("XDG_RUNTIME_DIR", (userRun + "/").c_str(), 1);
            check(isServiceRuntimeDir(runtimeDir()), "XDG_RUNTIME_DIR as logind sets it: the service may be started");
        }
#endif
        ::setenv("XDG_RUNTIME_DIR", home.runtime.c_str(), 1);
    }

    // ---- removeStaleSessionFiles: what a dead `pvai run` left goes, everything else stays.
    {
        const std::string dir = home.path + "/stale";
        fs::create_directories(dir);
        auto file = [&](const std::string &name) { std::ofstream(dir + "/" + name) << "{}\n"; };
        // A socket file nobody listens on, as a killed process leaves it.
        auto deadSocket = [&](const std::string &name) {
            const int fd = listenUnix(dir + "/" + name);
            if (fd >= 0)
                sys::close(fd);
        };
        // By name in the listing: Windows may refuse to stat a socket file.
        auto there = [&](const std::string &name) {
            for (const auto &entry : fs::directory_iterator(dir))
                if (entry.path().filename().string() == name)
                    return true;
            return false;
        };
        const std::vector<std::string> others = {"daemon.lock", "daemon.log", "notes.claude", "w1234.claude", "w0000000g.claude",
                                                 "w00000001.log", "w00000001.claude.Ab12cd"};
        for (const auto &name : others)
            file(name);
        deadSocket("daemon.sock");
        deadSocket("app.sock");
        deadSocket("w00000001.sock"); // both files
        file("w00000001.claude");
        deadSocket("w00000002.sock"); // the socket only
        file("w00000003.claude");     // the .claude only: a terminal session
        const int live = listenUnix(dir + "/w00000004.sock");
        check(live >= 0, "a listening session socket");
        file("w00000004.claude");
        file("w00000005.claude"); // a session the daemon has
        std::this_thread::sleep_for(std::chrono::milliseconds(3100));
        deadSocket("w00000006.sock"); // just written: a `pvai run` that is starting
        file("w00000006.claude");
        const auto removed = removeStaleSessionFiles(dir, {"w00000005"}, std::chrono::seconds(2));
        check(removed == std::vector<std::string>{"w00000001", "w00000002", "w00000003"}, "stale: the three dead sessions are removed");
        check(!there("w00000001.sock") && !there("w00000001.claude") && !there("w00000002.sock") && !there("w00000003.claude"),
              "stale: both suffixes, also when only one of the two exists");
        check(there("w00000004.sock") && there("w00000004.claude"), "stale: a live listener keeps its files");
        check(there("w00000005.claude"), "stale: a registered session keeps its file");
        check(there("w00000006.sock") && there("w00000006.claude"), "stale: a young pair stays");
        bool kept = there("daemon.sock") && there("app.sock");
        for (const auto &name : others)
            kept = kept && there(name);
        check(kept, "stale: the daemon's files and unrelated names stay");
        check(removeStaleSessionFiles(dir, {"w00000005"}, std::chrono::seconds(60)).empty(), "stale: nothing more to remove");
        if (live >= 0)
            sys::close(live);
    }

    // ---- What is not seen but changes what is shown: C1 and bidirectional controls go.
    {
        const std::string marks = "a\xC2\x80\xC2\x9F" "b\xD8\x9C\xE2\x80\x8E\xE2\x80\x8F\xE2\x80\xAA\xE2\x80\xAE\xE2\x81\xA6\xE2\x81\xA9" "c";
        check(oneLine(marks, 100) == "abc" && cleanName(marks) == "abc" && sanitizeUploadName(marks) == "abc", "they are removed");
        const std::string kept = "\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB Gr\xC3\xBC\xC3\x9F" "e \xC2\xA0\xE2\x80\x93 \xD8\xA7";
        check(oneLine(kept, 100) == kept && sanitizeUploadName(kept) == kept, "a joiner and ordinary non-ASCII text stay");
        check(dropHidden("x\xE2\x80" "y\xC2z\xE2") == "x\xE2\x80" "y\xC2z\xE2", "a broken sequence eats nothing");
        check(dropHidden("\xC2\xE2\x80\xAE\x80" "z") == "z", "no new one is put together by taking one out");
        check(sanitizeUploadName("a.\xE2\x80\x8E./b") == "b" && sanitizeUploadName(".\xE2\x80\xAE.x") == "x", "dots around one do not hide");
        check(printableLine("a\nb\r\t\x1b[2J\x7f\xC2\x9B\xE2\x80\xAE\xC3\xBC") == "a\\nb\\r\\t\\x1b[2J\\x7f\\u009b\\u202e\xC3\xBC",
              "a log line shows control characters as escapes");
    }

    // ---- The first sentence does not end at a colon.
    check(firstSentence("Fixed: the parser now works. More.") == "Fixed: the parser now works.", "a colon is no end of a sentence");
    check(firstSentence("Really? Yes.") == "Really?" && firstSentence("Done! More.") == "Done!", "the other ends stay");

    // ---- Stamps of different shapes compare by the moment they name.
    {
        const long long base = unixMillis("2026-10-28T19:20:28.000Z");
        check(base == unixTime("2026-10-28T19:20:28Z") * 1000 && unixMillis("2026-10-28T19:20:28Z") == base, "without a fraction");
        check(unixMillis("2026-10-28T19:20:28.5Z") == base + 500 && unixMillis("2026-10-28T19:20:28.623456Z") == base + 623, "a fraction of any length");
        check(unixMillis("2026-10-28T21:20:28+02:00") == base && unixMillis("2026-10-28T14:50:28.000-0430") == base, "an offset");
        check(unixMillis("yesterday") == 0, "no stamp: 0");
    }

    // ---- A new session id skips one that is taken or has files.
    {
        const std::string dir = home.path + "/ids";
        fs::create_directories(dir);
        std::ofstream(dir + "/w00000002.sock") << "x";
        std::ofstream(dir + "/w00000003.claude") << "x";
        int next = 0;
        const auto draw = [&] { return "w0000000" + std::to_string(++next); };
        const std::string id = newSessionId(dir, [](const std::string &i) { return i == "w00000001"; }, draw);
        check(id == "w00000004" && next == 4, "drawn again while taken: " + id);
        const std::string own = newSessionId(dir);
        check(own.size() == 9 && own[0] == 'w', "its own draw: " + own);
    }

    // ---- readPass ends at its cap, however much more there is.
    {
        int calls = 0;
        readPass(1024 * 1024, [&] { ++calls; return 65536L; });
        check(calls == 16, "a source that never runs dry: " + std::to_string(calls) + " reads");
        calls = 0;
        readPass(1024, [&] { return ++calls < 3 ? 1L : 0L; });
        check(calls == 3, "ends when the source does");
    }

    // ---- A reaped child is forgotten: no signal can reach who gets its pid next.
    for (const bool waits : {true, false}) {
        ChildOptions options;
        options.argv = {pvaiBinary, "--version"};
        options.exe = pvaiBinary;
        options.out = Stdio::null();
        std::atomic<pid_t> child{spawnChild(options)};
        check(child > 0, "a child to reap");
        if (waits) {
            int status = 0;
            reapChild(child, &status, std::chrono::steady_clock::now() + std::chrono::seconds(10));
        } else {
            for (int i = 0; i < 500 && !childEnded(child); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(child == -1, waits ? "reapChild forgets the pid" : "childEnded forgets the pid");
        int status = 7;
        reapChild(child, &status, std::chrono::steady_clock::now());
        check(status == 7, "nothing is waited for a second time");
    }

#ifdef __linux__
    // ---- A CLI with a runtime directory of its own does not start an installed unit: a fake systemctl records its calls.
    if (fs::is_directory("/run/systemd/system")) {
        const std::string bin = home.path + "/bin", calls = home.path + "/systemctl.calls";
        fs::create_directories(bin);
        fs::create_directories(home.path + "/.config/systemd/user");
        std::ofstream(home.path + "/.config/systemd/user/pvai.service") << "[Service]\nExecStart=/nonexistent daemon\n";
        std::ofstream(bin + "/systemctl") << "#!/bin/sh\necho \"$@\" >>'" << calls << "'\n";
        fs::permissions(bin + "/systemctl", fs::perms::owner_all);
        ::setenv("PATH", (bin + ":/usr/bin:/bin").c_str(), 1);
        const std::string program = "'" + pvaiBinary + "'";
        runCommand(program + " token </dev/null");
        check(!fs::exists(calls), "systemctl is not called: " + slurp(calls));
        const int fd = connectUnix(daemonSocket());
        check(fd >= 0, "a daemon of this runtime directory was started instead");
        if (fd >= 0)
            sys::close(fd);
        runCommand(program + " daemon stop </dev/null");
        ::setenv("PATH", "/usr/bin:/bin", 1);
    }
#endif

#ifdef __APPLE__
    // ---- The same for the launch agent: a fake launchctl records its calls. It answers that the GUI
    // domain exists and the agent is loaded, so without the guard a kickstart would follow.
    {
        const std::string bin = home.path + "/bin", calls = home.path + "/launchctl.calls";
        fs::create_directories(bin);
        fs::create_directories(home.path + "/Library/LaunchAgents");
        std::ofstream(home.path + "/Library/LaunchAgents/com.phisys.pvai.plist")
            << launchAgentPlist("/nonexistent", home.path, home.path + "/daemon.log");
        std::ofstream(bin + "/launchctl") << "#!/bin/sh\necho \"$@\" >>'" << calls << "'\n"
                                          << "case \"$1\" in print|kickstart|bootstrap) exit 0;; esac\nexit 1\n";
        fs::permissions(bin + "/launchctl", fs::perms::owner_all);
        ::setenv("PATH", (bin + ":/usr/bin:/bin").c_str(), 1);
        // Never with the Mac's launchctl: that one would reach the installed agent.
        const bool faked = findBinary("launchctl") == bin + "/launchctl";
        check(faked, "launchctl is the fake one");
        if (faked) {
            const std::string program = "'" + pvaiBinary + "'";
            runCommand(program + " token </dev/null");
            check(!fs::exists(calls), "launchctl is not called: " + slurp(calls));
            const int fd = connectUnix(daemonSocket());
            check(fd >= 0, "a daemon of this runtime directory was started instead");
            if (fd >= 0)
                sys::close(fd);
            runCommand(program + " daemon stop </dev/null");
        }
        ::setenv("PATH", "/usr/bin:/bin", 1);
    }
#endif

    // ---- `pvai log` prints the whole log; `-f` its last 50 lines, then what is added.
    {
        const std::string log = runtimeDir() + "/daemon.log", out = home.path + "/log.out";
        std::string all, last;
        for (int i = 1; i <= 3000; ++i) { // more than one block of the reader
            const std::string line = "line " + std::to_string(i) + " " + std::string(40, '.') + "\n";
            all += line;
            if (i > 2950)
                last += line;
        }
        std::ofstream(log, std::ios::binary) << all;
        check(runCommand("'" + pvaiBinary + "' log </dev/null", false).out == all, "log: the whole file");
        ChildOptions options;
        options.argv = {pvaiBinary, "log", "-f"};
        options.exe = pvaiBinary;
        options.out = Stdio::append(out);
        const pid_t follower = spawnChild(options);
        for (int i = 0; i < 100 && slurp(out) != last; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        check(slurp(out) == last, "log -f: the last 50 lines");
        std::ofstream(log, std::ios::binary | std::ios::app) << "added\n";
        for (int i = 0; i < 100 && slurp(out) != last + "added\n"; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        check(slurp(out) == last + "added\n", "log -f: then what is added");
        // A rotation while it follows: the rename works, the new file is read from its start.
        std::error_code ec;
        fs::remove(log + ".old", ec);
        fs::rename(log, log + ".old", ec);
        check(!ec, "log -f holds no rename up: " + ec.message());
        std::ofstream(log, std::ios::binary) << "rotated\n";
        for (int i = 0; i < 100 && slurp(out) != last + "added\nrotated\n"; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        check(slurp(out) == last + "added\nrotated\n", "log -f: and goes on in the new file");
        sys::kill(follower, SIGTERM);
        sys::waitpid(follower, nullptr, 0);
        fs::remove(log);
        fs::remove(log + ".old", ec);
    }

    // ---- A `kimi acp` that ends during initialize: its own sentence in the log and in the `rejected`.
    {
        const std::string log = runtimeDir() + "/daemon.log", bin = home.path + "/kimi-bin";
        const std::string sentence = "ProbeShellNotFoundError: Git Bash was not found. Install it.";
        fs::create_directories(bin);
        // As Node ends on an uncaught error: the sentence is not the last line.
#ifdef _WIN32
        const std::string kimi = bin + "/kimi.cmd";
        textfile::writeFile(kimi,
                  "@echo off\nif \"%1\"==\"--version\" (echo 2.4.1& exit /b 0)\necho   [cause]: " + sentence
                      + " 1>&2\necho       at locate 1>&2\necho } 1>&2\necho Node.js v22.0.0 1>&2\nexit /b 1\n",
                  true);
#else
        const std::string kimi = bin + "/kimi";
        textfile::writeFile(kimi,
                  "#!/bin/sh\n[ \"$1\" = --version ] && { echo 2.4.1; exit 0; }\nprintf '  [cause]: %s\\n      at locate\\n}\\nNode.js v22.0.0\\n' '"
                      + sentence + "' >&2\nexit 1\n",
                  true);
#endif
        fs::remove(log);
        ChildOptions options;
        options.argv = {pvaiBinary, "daemon", "--port", std::to_string(freePortPair())};
        options.exe = pvaiBinary;
        options.ownGroup = true;
        options.out = Stdio::append(log);
        options.err = Stdio::sameAsOut();
        options.env = {{"PVAI_KIMI", kimi}};
        const pid_t daemon = spawnChild(options);
        const std::string line = "kimi: initialize: Kimi Code ended: " + sentence;
        for (int i = 0; i < 200 && slurp(log).find(line) == std::string::npos; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        check(slurp(log).find(line) != std::string::npos, "the log has kimi's sentence: " + slurp(log));
        {
            LineClient c;
            c.send({{"type", "hello"}, {"client", "test"}, {"version", "0"}});
            c.send({{"type", "start"}, {"ref", "k"}, {"assistant", "kimi"}, {"cwd", home.path}});
            const json answer = c.next("rejected");
            check(answer.value("reason", "") == "no-assistant" && answer.value("text", "") == sentence,
                  "start: rejected no-assistant with that sentence: " + answer.dump());
        }
        sys::kill(daemon, SIGTERM);
        sys::waitpid(daemon, nullptr, 0);
        fs::remove(log);
    }

#ifndef _WIN32
    // ---- A running daemon rotates the log its stderr is, and a peer's text does not write lines of its own.
    {
        const std::string log = runtimeDir() + "/daemon.log", old = log + ".old";
        fs::remove(log);
        fs::remove(old);
        ChildOptions options;
        options.argv = {pvaiBinary, "daemon", "--port", std::to_string(freePortPair())};
        options.exe = pvaiBinary;
        options.ownGroup = true;
        options.out = Stdio::append(log);
        options.err = Stdio::sameAsOut();
        options.env = {{"PVAI_STALE_SWEEP", "1"}, {"PVAI_CODEX", ""}};
        const pid_t daemon = spawnChild(options);
        int fd = -1;
        for (int i = 0; i < 100 && fd < 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            fd = connectUnix(daemonSocket());
        }
        check(fd >= 0, "a daemon that logs to daemon.log");
        if (fd >= 0)
            sys::close(fd);
        {
            LineClient c;
            c.send({{"type", "hello"}, {"client", "test"}, {"version", "0"}});
            c.send({{"type", "fetch"}, {"ref", "f"}, {"session", "nosuch"}, {"path", "/x\nFORGED line\x1b[2J"}});
            check(!c.next("rejected").empty(), "the fetch is refused");
        }
        const std::string text = slurp(log);
        check(text.find("/x\\nFORGED line\\x1b[2J") != std::string::npos && text.find("\nFORGED") == std::string::npos
                  && text.find('\x1b') == std::string::npos,
              "the path stays on its line, escaped");
        fs::resize_file(log, 9u * 1024 * 1024);
        for (int i = 0; i < 100 && !(fs::exists(old) && fs::exists(log)); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        check(fs::exists(old) && fs::file_size(old) >= 9u * 1024 * 1024, "the large log is renamed");
        {
            LineClient c;
            c.send({{"type", "hello"}, {"client", "test"}, {"version", "0"}});
            c.send({{"type", "fetch"}, {"ref", "f"}, {"session", "nosuch"}, {"path", "/after-rotation"}});
            c.next("rejected");
        }
        check(fs::exists(log) && fs::file_size(log) < 1024 * 1024 && slurp(log).find("/after-rotation") != std::string::npos,
              "the daemon writes into the new log");
        sys::kill(daemon, SIGTERM);
        sys::waitpid(daemon, nullptr, 0);
    }
#endif

#ifndef _WIN32
    // ---- The runtime directory: one that only its owner could write to is closed, any other is refused.
    // launchd creates it for the daemon's log after a reboot, with mode 0744.
    {
        const std::string before = std::getenv("XDG_RUNTIME_DIR");
        const std::string base = home.path + "/rt", dir = base + "/pvai";
        fs::create_directories(base);
        ::setenv("XDG_RUNTIME_DIR", base.c_str(), 1);
        const auto mode = [](const std::string &path) {
            struct stat st{};
            return ::lstat(path.c_str(), &st) == 0 ? static_cast<int>(st.st_mode & 07777) : -1;
        };
        const auto octal = [](int bits) {
            std::ostringstream out;
            out << std::oct << bits;
            return out.str();
        };
        const auto refusal = [] {
            try {
                runtimeDir();
                return std::string();
            } catch (const std::exception &e) {
                return std::string(e.what());
            }
        };
        const auto changedAt = [](const std::string &path) {
            struct stat st{};
            ::lstat(path.c_str(), &st);
#ifdef __APPLE__
            return std::pair(st.st_ctimespec.tv_sec, st.st_ctimespec.tv_nsec);
#else
            return std::pair(st.st_ctim.tv_sec, st.st_ctim.tv_nsec);
#endif
        };
        ::mkdir(dir.c_str(), 0700);
        textfile::writeFile(dir + "/daemon.log", "kept\n");
        for (const int open : {0744, 0755}) {
            ::chmod(dir.c_str(), open);
            const std::string why = refusal();
            check(why.empty() && mode(dir) == 0700, "a folder with mode " + octal(open) + " is closed and accepted: " + why);
        }
        check(slurp(dir + "/daemon.log") == "kept\n", "the file in it stays");
        for (const int writable : {0770, 0707, 0777}) {
            ::chmod(dir.c_str(), writable);
            check(refusal().find("is not a private directory") != std::string::npos && mode(dir) == writable,
                  "a folder others can write to is refused and keeps its mode " + octal(writable));
        }
        for (const int closed : {0700, 0500}) {
            ::chmod(dir.c_str(), closed);
            const auto at = changedAt(dir);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            check(refusal().empty() && mode(dir) == closed && changedAt(dir) == at,
                  "a folder closed already is not written to " + octal(closed));
        }
        ::chmod(dir.c_str(), 0700);
        const std::string good = base + "/good";
        fs::rename(dir, good);
        fs::create_directory_symlink(good, dir);
        check(refusal().find("is not a private directory") != std::string::npos, "a symlink to a good folder is refused");
        ::chmod(good.c_str(), 0755);
        check(!refusal().empty() && mode(good) == 0755, "and what it points to is left alone");
        ::setenv("XDG_RUNTIME_DIR", before.c_str(), 1);
    }

    // ---- `pvai daemon` starts in the folder as launchd leaves it after a reboot, and answers.
    {
        const std::string before = std::getenv("XDG_RUNTIME_DIR");
        const std::string base = home.path + "/boot", dir = base + "/pvai", log = dir + "/daemon.log";
        fs::create_directories(dir);
        textfile::writeFile(log, "");
        ::chmod(dir.c_str(), 0744);
        ChildOptions options;
        options.argv = {pvaiBinary, "daemon", "--port", std::to_string(freePortPair())};
        options.exe = pvaiBinary;
        options.ownGroup = true;
        options.out = Stdio::append(log);
        options.err = Stdio::sameAsOut();
        options.env = {{"XDG_RUNTIME_DIR", base}};
        const pid_t daemon = spawnChild(options);
        // Not daemonSocket() before the daemon answers: that would repair the folder itself.
        int fd = -1;
        for (int i = 0; i < 100 && fd < 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            fd = connectUnix(dir + "/daemon.sock");
        }
        check(fd >= 0, "a daemon starts in a runtime folder with mode 744: " + slurp(log));
        if (fd >= 0) {
            sys::close(fd);
            LineClient c(dir + "/daemon.sock");
            c.send({{"type", "hello"}, {"client", "test"}, {"version", "0"}});
            check(!c.next("welcome").empty(), "and answers");
        }
        struct stat st{};
        check(::lstat(dir.c_str(), &st) == 0 && (st.st_mode & 07777) == 0700, "the folder is closed now");
        sys::kill(daemon, SIGTERM);
        sys::waitpid(daemon, nullptr, 0);
        ::setenv("XDG_RUNTIME_DIR", before.c_str(), 1);
    }
#endif
    return finish();
}
