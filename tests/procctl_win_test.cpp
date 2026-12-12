// procctl on Windows (src/procctl_win.cpp), and `stop` with `force` against a
// daemon of its own (a temporary HOME, its own socket and port: never the
// installed one). Only processes this test starts are ever ended: copies of
// this very program that just sleep, named pvai.exe (a wrapper), claude.exe,
// codex.exe and stranger.exe.
//
// usage: pvai-procctl-test /path/to/pvai.exe
//        (inside: --sleep SECONDS, --parent CHILD.exe SECONDS)
#ifdef _WIN32

#include "procctl.h"
#include "support.h"

#include <ctime>

using namespace pvai;
using namespace pvai::test;
namespace fs = std::filesystem;

namespace {

std::vector<HANDLE> g_started; // every process this test started, ended at the end

// Starts `exe args`, without a window; its pid, -1 on failure.
pid_t start(const std::string &exe, const std::string &args)
{
    std::wstring line = L"\"" + sys::widen(exe) + L"\" " + sys::widen(args);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(sys::widen(exe).c_str(), line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return -1;
    CloseHandle(pi.hThread);
    g_started.push_back(pi.hProcess);
    return static_cast<pid_t>(pi.dwProcessId);
}

// Whether the process has ended within `ms`.
bool gone(pid_t pid, int ms = 0)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    for (;;) {
        if (!proc::startOf(pid))
            return true;
        if (std::chrono::steady_clock::now() >= until)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

// The child running claude.exe (a console program has a conhost.exe child too).
pid_t claudeChild(pid_t parent)
{
    for (int i = 0; i < 100; ++i) {
        for (const pid_t kid : proc::childrenOf(parent))
            if (fs::path(proc::exePath(kid)).filename() == "claude.exe")
                return kid;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return 0;
}

std::string lower(std::string s)
{
    for (auto &c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool endsWith(const std::string &text, const std::string &tail)
{
    return text.size() >= tail.size() && lower(text).compare(text.size() - tail.size(), tail.size(), lower(tail)) == 0;
}

json sessionIn(const json &sessions, const std::string &id)
{
    if (sessions.is_object() && sessions.contains("sessions"))
        for (const auto &s : sessions["sessions"])
            if (s.value("id", "") == id)
                return s;
    return json::object();
}

json waitSession(LineClient &client, const std::string &id, const std::function<bool(const json &)> &pred, int ms = 3000)
{
    const json found = client.next("sessions", [&](const json &m) {
        const json s = sessionIn(m, id);
        return !s.empty() && pred(s);
    }, ms);
    return sessionIn(found, id);
}

int sleeper(int argc, char **argv)
{
    if (argc == 3 && std::string(argv[1]) == "--sleep") {
        Sleep(static_cast<DWORD>(std::atoi(argv[2])) * 1000);
        return 0;
    }
    if (argc == 4 && std::string(argv[1]) == "--parent") {
        start(argv[2], std::string("--sleep ") + argv[3]);
        Sleep(static_cast<DWORD>(std::atoi(argv[3])) * 1000);
        return 0;
    }
    // As claude.exe under a real `pvai run` (PVAI_CLAUDE, by hand): whatever
    // the arguments, it stays two minutes.
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    if (fs::path(self).filename() == L"claude.exe") {
        if (argc == 2 && std::string(argv[1]) == "--version") {
            std::printf("1.0.0 (Claude Code)\n");
            return 0;
        }
        if (argc >= 2 && std::string(argv[1]) == "auth") { // the daemon's login probe
            std::printf("{\"loggedIn\": false}\n");
            return 0;
        }
        Sleep(120 * 1000);
        return 0;
    }
    return -1;
}

} // namespace

int main(int argc, char **argv)
{
    if (const int code = sleeper(argc, argv); code >= 0)
        return code;
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s /path/to/pvai\n", argv[0]);
        return 2;
    }
    const std::string pvai = fs::canonical(argv[1]).generic_string();
    const TestHome home;
    const std::string tools = home.path + "/tools";
    fs::create_directories(tools);
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    for (const char *name : {"pvai.exe", "claude.exe", "codex.exe", "stranger.exe"})
        fs::copy_file(fs::path(self), fs::path(tools) / name, fs::copy_options::overwrite_existing);
    const std::string wrapperExe = tools + "/pvai.exe", claudeExe = tools + "/claude.exe", codexExe = tools + "/codex.exe",
                      strangerExe = tools + "/stranger.exe";

    check(proc::supported(), "supported on Windows");
    check(!proc::startOf(0) && !proc::startOf(-4) && proc::exePath(0).empty(), "no pid, no process");

    // ---- The plain functions on a codex TUI stand-in.
    {
        const pid_t pid = start(codexExe, "--sleep 120");
        check(pid > 0, "started codex.exe");
        const auto s = proc::startOf(pid);
        const long long now = static_cast<long long>(std::time(nullptr));
        check(s && s->token > 0 && s->startedAt > now - 60 && s->startedAt <= now + 1,
              "startOf: a creation time, and startedAt in Unix seconds (" + std::to_string(s ? s->startedAt : 0) + " vs " + std::to_string(now) + ")");
        const auto again = proc::startOf(pid);
        check(again && s && again->token == s->token, "startOf is stable");
        check(endsWith(proc::exePath(pid), "/codex.exe") && proc::exePath(pid).find('\\') == std::string::npos,
              "exePath with forward slashes: " + proc::exePath(pid));
        const auto words = proc::cmdline(pid);
        check(words.size() == 3 && words[1] == "--sleep" && words[2] == "120", "cmdline (NtQueryInformationProcess): " + json(words).dump());
        check(proc::isAgent(pid, proc::Kind::CodexTui, "") && !proc::isPvaiWrapper(pid) && !proc::isAgent(pid, proc::Kind::Wrapper, ""),
              "codex.exe is a codex TUI, no wrapper, no Claude");
        check(proc::isAgent(pid, proc::Kind::CodexTui, "C:/elsewhere/CODEX.EXE"), "names compare without case");

        auto ref = proc::make(pid, proc::Kind::CodexTui, "");
        check(ref.has_value() && ref->pid == pid && s && ref->token == s->token, "make: a ref");
        // A wrong start time (a reused pid): not verified, and nothing ends it.
        proc::Ref skewed = *ref;
        skewed.token += 1;
        std::string why;
        const auto r = proc::verify(skewed, why);
        check(r == proc::Check::Mismatch && why.find("another start time") != std::string::npos, "wrong token: mismatch: " + why);
        proc::terminate(pid);
        proc::kill(pid);
        check(!gone(pid, 500), "after a mismatch neither terminate nor kill ends it");
        // A ref of another kind: mismatch too.
        proc::Ref asWrapper = *ref;
        asWrapper.kind = proc::Kind::Wrapper;
        const auto r2 = proc::verify(asWrapper, why);
        check(r2 == proc::Check::Mismatch && why.find("not the expected pvai wrapper") != std::string::npos,
              "another program: mismatch: " + why);
        proc::kill(pid);
        check(!gone(pid, 300), "and no kill after that either");
        // Verified: terminate ends it; then it is gone.
        check(proc::verify(*ref, why) == proc::Check::Ok, "verify: ok");
        proc::terminate(pid);
        check(gone(pid, 3000), "terminate after verify ends it");
        const auto r3 = proc::verify(*ref, why);
        check(r3 == proc::Check::Gone, "then: gone (" + why + ")");
        check(!proc::make(pid, proc::Kind::CodexTui, ""), "no ref for a pid that is gone");
    }

    // ---- A wrapper with its Claude child; a stranger.
    {
        const pid_t wrapper = start(wrapperExe, "--parent \"" + claudeExe + "\" 120");
        const pid_t kid = claudeChild(wrapper);
        check(kid > 0 && endsWith(proc::exePath(kid), "/claude.exe"), "the wrapper has a claude.exe child");
        check(proc::isPvaiWrapper(wrapper) && !proc::isPvaiWrapper(kid) && proc::isAgent(kid, proc::Kind::Wrapper, ""),
              "pvai.exe is a wrapper, claude.exe Claude Code");
        const auto ref = proc::make(wrapper, proc::Kind::Wrapper, "");
        check(ref.has_value(), "make: the wrapper");
        // Only children created after the parent count (a pid in the snapshot names its parent by id only).
        const auto kids = proc::childrenOf(wrapper);
        const auto ws = proc::startOf(wrapper);
        check(ws && std::find(kids.begin(), kids.end(), kid) != kids.end() && std::all_of(kids.begin(), kids.end(), [&](pid_t k) {
                  const auto ks = proc::startOf(k);
                  return !ks || ks->token >= ws->token;
              }),
              "childrenOf: the claude.exe child, none older than the wrapper");
        std::string why;
        const bool verified = ref && proc::verify(*ref, why) == proc::Check::Ok;
        check(verified, "verify the wrapper: " + why);
        const auto children = ref ? proc::agentChildren(*ref) : std::vector<pid_t>();
        check(children.size() == 1 && children[0] == kid, "agentChildren: the claude.exe child");
        proc::kill(wrapper);
        check(gone(wrapper, 3000), "kill ends the wrapper");
        check(gone(kid, 3000), "and its Claude child with it (Windows has no SIGTERM the wrapper could pass on)");

        const pid_t stranger = start(strangerExe, "--sleep 120");
        check(!proc::make(stranger, proc::Kind::Wrapper, "") && !proc::make(stranger, proc::Kind::CodexTui, ""), "a stranger gets no ref");
        check(proc::make(stranger, proc::Kind::CodexTui, strangerExe).has_value(), "unless it is the configured program");
        proc::kill(stranger);
        check(!gone(stranger, 300), "kill without a verify ends nothing");
        check(!proc::make(static_cast<pid_t>(GetCurrentProcessId()), proc::Kind::CodexTui, ""), "never this process");
    }

    // ---- `stop` with `force` in a daemon of this test's own.
    {
        const int port = freePortPair();
        DaemonProcess daemon;
        daemon.start(pvai, port, 800);
        LineClient a;
        a.send({{"type", "hello"}, {"client", "test-app"}, {"version", "0"}});
        check(!a.next("welcome").empty(), "the test daemon answers");
        auto registerWrapper = [&](LineClient &w, const std::string &id, pid_t pid) {
            w.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", id}, {"cwd", home.path}, {"label", id}, {"pid", static_cast<long long>(pid)}});
            return waitSession(a, id, [](const json &) { return true; });
        };

        // 1. terminate to the wrapper first, then (3 s later) the process ends, with its Claude child.
        const pid_t p1 = start(wrapperExe, "--parent \"" + claudeExe + "\" 120");
        const pid_t k1 = claudeChild(p1);
        const auto s1 = proc::startOf(p1);
        {
            LineClient w1;
            const json f1 = registerWrapper(w1, "force-1", p1);
            check(f1.value("pid", 0LL) == p1 && f1.value("killable", false) && s1 && f1.value("startedAt", 0LL) == s1->startedAt,
                  "the session shows pid, startedAt, killable: " + f1.dump());
            a.send({{"type", "stop"}, {"ref", 71}, {"session", "force-1"}, {"force", true}});
            const json stopping = a.next("stopping");
            check(stopping.value("force", false) && stopping.value("session", "") == "force-1", "stopping with force: " + stopping.dump());
            check(!w1.next("terminate").empty(), "the wrapper is told to terminate first");
            check(!gone(p1, 1000), "the process is not ended at once");
            check(gone(p1, 5000), "a wrapper still there after 3 s is ended");
            check(k1 > 0 && gone(k1, 2000), "with its Claude child");
        }

        // 2. Another start time: not-verified, and the process lives.
        const pid_t p2 = start(wrapperExe, "--sleep 120");
        {
            LineClient w2;
            registerWrapper(w2, "force-2", p2);
            a.send({{"type", "testSkewStart"}, {"ref", 73}, {"session", "force-2"}});
            a.next("testArmed");
            a.send({{"type", "stop"}, {"ref", 74}, {"session", "force-2"}, {"force", true}});
            const json skewed = a.next("rejected");
            check(skewed.value("reason", "") == "not-verified", "another start time: not-verified: " + skewed.dump());
            check(!gone(p2, 4000), "no termination, also not later");
        }

        // 3. A pid that runs another program: not killable, not-supported.
        const pid_t p3 = start(strangerExe, "--sleep 120");
        {
            LineClient w3;
            const json f3 = registerWrapper(w3, "force-3", p3);
            check(f3.value("pid", json()).is_null() && !f3.value("killable", true), "a stranger's pid is no pid: " + f3.dump());
            a.send({{"type", "stop"}, {"ref", 75}, {"session", "force-3"}, {"force", true}});
            check(a.next("rejected").value("reason", "") == "not-supported", "so force is not-supported");
            check(!gone(p3, 300), "and the stranger lives");
        }

        // 4. The wrapper is gone: gone, and the session is dropped.
        const pid_t p4 = start(wrapperExe, "--sleep 120");
        {
            LineClient w4;
            registerWrapper(w4, "force-4", p4);
            TerminateProcess(g_started.back(), 1);
            check(gone(p4, 3000), "the fake wrapper died");
            a.send({{"type", "stop"}, {"ref", 76}, {"session", "force-4"}, {"force", true}});
            const json vanished = a.next("rejected");
            check(vanished.value("reason", "") == "gone", "a pid that no longer exists: gone: " + vanished.dump());
            check(!a.next("sessions", [](const json &m) { return sessionIn(m, "force-4").empty(); }).empty(), "and the session is dropped");
        }
        a.send({{"type", "stop"}, {"ref", 79}, {"session", "no-such"}, {"force", true}});
        check(a.next("rejected").value("reason", "") == "unknown-session", "force on an unknown session");
        daemon.stop();
    }

    for (HANDLE h : g_started) { // only what this test started
        TerminateProcess(h, 1);
        WaitForSingleObject(h, 2000);
        CloseHandle(h);
    }
    // Grandchildren (the claude.exe sleepers) of a wrapper that was ended above are gone already.
    return finish();
}

#else
int main() { return 0; }
#endif
