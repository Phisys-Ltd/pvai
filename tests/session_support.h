// The pieces the session test programs share: the fake Codex app server and
// the fake Kimi agent, the helpers around the app protocol, and the Fixture
// (a fake HOME with fake `claude`/`codex`/`kimi` programs and a daemon with its
// own runtime directory and port). Every program builds its own Fixture, so the
// programs can run side by side (ctest -j).
#pragma once
#include <algorithm>
#include <map>
#include <set>
#include "support.h"
#include "procctl.h"

#include <cstdio>
#include <cstdlib>
#include <climits>
#include <fcntl.h>
#include <sys/stat.h>

#include <ctime>
#include <fstream>
#include <memory>
#include <sstream>
#include <thread>

namespace pvai::test {
namespace fs = std::filesystem;

inline std::string g_pvai;

inline void writeFile(const std::string &path, const std::string &text, bool executable = false)
{
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream(path) << text;
    if (executable)
        fs::permissions(path, fs::perms::owner_all);
}

inline std::string readFile(const std::string &path)
{
    std::ifstream in(path);
    return std::string(std::istreambuf_iterator<char>(in), {});
}


#ifndef _WIN32 // fork and exec; Windows has tests/procctl_win_test.cpp
// ---- Processes the force-stop tests spawn themselves: nothing else is ever signalled.

// Starts `exe args...`, with SIGTERM ignored when asked (an ignored signal survives exec).
inline pid_t spawnProgram(const std::string &exe, const std::vector<std::string> &args, bool ignoreTerm)
{
    const pid_t pid = ::fork();
    if (pid == 0) {
        if (ignoreTerm)
            ::signal(SIGTERM, SIG_IGN);
        std::vector<char *> argv;
        argv.push_back(const_cast<char *>(exe.c_str()));
        for (const auto &arg : args)
            argv.push_back(const_cast<char *>(arg.c_str()));
        argv.push_back(nullptr);
        ::execv(exe.c_str(), argv.data());
        ::_exit(127);
    }
    // Back only once the exec happened (until then the child still is this test program).
    const std::string want = fs::path(exe).filename().string();
    for (int i = 0; i < 100 && pid > 0 && fs::path(proc::exePath(pid)).filename().string() != want; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return pid;
}

// Whether the process is gone (a zombie that is reaped here counts).
inline bool processGone(pid_t pid, int ms = 0)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    for (;;) {
        ::waitpid(pid, nullptr, WNOHANG); // only reaps what is our own child
        if (!proc::startOf(pid))
            return true;
        if (std::chrono::steady_clock::now() >= until)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

inline void copyProgram(const std::string &from, const std::string &to)
{
    fs::create_directories(fs::path(to).parent_path());
    fs::copy_file(from, to, fs::copy_options::overwrite_existing);
    fs::permissions(to, fs::perms::owner_all);
#ifdef __APPLE__
    // A copied system binary keeps its platform signature and the kernel kills it (SIGKILL) at exec: sign the copy ad hoc.
    if (std::system(("codesign --force -s - '" + to + "' >/dev/null 2>&1").c_str()) != 0)
        std::fprintf(stderr, "codesign of %s failed\n", to.c_str());
#endif
}
#endif

inline json app()
{
    return {{"type", "hello"}, {"client", "test-app"}, {"version", "0"}};
}

// The pid the daemon expects hooks of session `id` from: the child of a real
// `pvai run --id <id>` (the program it started), else the 4242 that the fake
// wrappers of these tests register with.
inline std::map<std::string, long long> g_claudePids; // sessions that registered with another pid

// The pgrep pattern is anchored to argv[0] being the pvai binary: the tests start
// the wrapper through `/bin/sh -c 'cd ... && pvai run ...'`, and where sh is bash
// (macOS) that launcher shell survives with the same text in its command line and
// a lower pid; its child is the wrapper, not the program, so an unanchored match
// would pick the wrong pid and the daemon would drop the real SessionStart.
inline long long claudePidOf(const std::string &id)
{
    if (const auto known = g_claudePids.find(id); known != g_claudePids.end())
        return known->second;
    std::string out;
    if (FILE *p = ::popen(("pgrep -f -- '^[^ ]*pvai run .*--id " + id + " ' 2>/dev/null | head -1").c_str(), "r")) {
        char buf[64];
        while (std::fgets(buf, sizeof buf, p))
            out += buf;
        ::pclose(p);
    }
    const long long wrapper = std::atoll(out.c_str());
    if (wrapper <= 0)
        return 4242;
    if (FILE *p = ::popen(("pgrep -P " + std::to_string(wrapper) + " 2>/dev/null | head -1").c_str(), "r")) {
        std::string kid;
        char buf[64];
        while (std::fgets(buf, sizeof buf, p))
            kid += buf;
        ::pclose(p);
        if (std::atoll(kid.c_str()) > 0)
            return std::atoll(kid.c_str());
    }
    return 4242;
}

inline void hook(const std::string &id, json event)
{
    LineClient c;
    c.send({{"type", "hook"}, {"claudePid", claudePidOf(id)}, {"id", id}, {"event", std::move(event)}});
    c.next(300);
}

// The session `id` in a `sessions` message, or an empty object.
inline json sessionIn(const json &sessions, const std::string &id)
{
    if (sessions.is_object() && sessions.contains("sessions"))
        for (const auto &s : sessions["sessions"])
            if (s.value("id", "") == id)
                return s;
    return json::object();
}

// `j[key]` when that is an object, else an empty one.
inline json sub(const json &j, const char *key)
{
    return j.is_object() && j.contains(key) && j[key].is_object() ? j[key] : json::object();
}

// The next `sessions` list in which `id` matches `pred`.
inline json waitSession(LineClient &client, const std::string &id, const std::function<bool(const json &)> &pred, int ms = 3000)
{
    const json found = client.next("sessions", [&](const json &m) {
        const json s = sessionIn(m, id);
        return !s.empty() && pred(s);
    }, ms);
    return sessionIn(found, id);
}

// Waits until session `id` is not in the daemon's list (a fresh client reads the list, so a broadcast that an
// earlier `next` skipped does not matter), up to `ms`.
inline bool waitGone(const std::string &id, int ms = 30000)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    for (;;) {
        {
            LineClient b;
            b.send(app());
            const json list = b.next("sessions", {}, 1000);
            if (list.contains("sessions") && sessionIn(list, id).empty())
                return true;
        }
        if (std::chrono::steady_clock::now() >= until)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

// Everything the app hears for `ms`: whether the session was ever listed as
// waiting or with a dialog, and the kinds of attention raised for it.
struct Observed {
    bool shown = false;
    std::vector<std::string> attention;
    bool has(const std::string &kind) const { return std::find(attention.begin(), attention.end(), kind) != attention.end(); }
};
inline Observed observe(LineClient &client, const std::string &id, int ms)
{
    Observed seen;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until) {
        const json m = client.next(static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count()));
        if (!m.is_object() || m.empty())
            break;
        if (m.value("type", "") == "attention" && m.value("session", "") == id)
            seen.attention.push_back(m.value("kind", ""));
        const json entry = sessionIn(m, id);
        if (!entry.empty() && (entry.value("state", "") == "waiting" || !entry.value("dialog", json()).is_null()))
            seen.shown = true;
    }
    return seen;
}

// ---- A fake Codex app server: one WebSocket client on its control socket.

class FakeCodex : public FakeServer {
public:
    explicit FakeCodex(const std::string &path) : FakeServer(path) { start(); }
    ~FakeCodex() override { stop(); }

    // The first message from the daemon with that method (or a response with
    // that id) since the start, waiting up to 3 s; null when none came.
    json received(const std::function<bool(const json &)> &pred, int ms = 3000) { return take(pred, ms, false); }
    json call(const std::string &method, const std::function<bool(const json &)> &params = {}, int ms = 3000)
    {
        return received([&](const json &m) { return m.value("method", "") == method && (!params || params(m.value("params", json()))); }, ms);
    }

    // More threads that thread/loaded/list reports.
    void load(const std::string &id)
    {
        std::lock_guard lock(loadedMutex_);
        loadedMore_.push_back(id);
    }

    // A v2-style subagent thread of t-new: thread/resume answers it and, with `listed`, thread/loaded/list
    // reports it (no thread/started ever comes). Set its status with activeKid.
    void loadKid(const std::string &id, const std::string &name, bool active, bool listed = true)
    {
        std::lock_guard lock(loadedMutex_);
        kids_[id] = {{"id", id}, {"parentThreadId", "t-new"}, {"agentNickname", name}, {"agentRole", nullptr},
                     {"source", {{"subAgent", {{"thread_spawn", {{"parent_thread_id", "t-new"}, {"agent_nickname", name}}}}}}},
                     {"preview", ""}, {"createdAt", 1793000100}, {"status", {{"type", active ? "active" : "idle"}}}};
        if (listed)
            loadedMore_.push_back(id);
    }
    void setKidActive(const std::string &id, bool active)
    {
        std::lock_guard lock(loadedMutex_);
        if (kids_.count(id))
            kids_[id]["status"] = {{"type", active ? "active" : "idle"}};
    }
    void unload(const std::string &id)
    {
        std::lock_guard lock(loadedMutex_);
        kids_.erase(id);
        loadedMore_.erase(std::remove(loadedMore_.begin(), loadedMore_.end(), id), loadedMore_.end());
    }

    std::atomic<int> upgradeDelayMs{0}; // the next WebSocket upgrades are answered this much later
    std::atomic<int> threadListCalls{0};
    std::atomic<int> rejectTurn{0}; // turn/start answers an error: 1 a model the account may not use, 2 a login problem
    std::atomic<bool> holdTurn{false};     // turn/start is not answered
    std::string turnAnswerId;              // turn/start answers {"turn": {"id": ...}} (guarded by the test's timing)
    std::atomic<bool> answerWithTurn{false};
    std::atomic<bool> rejectStart{false}; // thread/start answers an error
    std::atomic<bool> hasAccount{false};  // account/read answers a ChatGPT account
    std::atomic<bool> loginFail{false};   // account/login/completed says success false
    std::atomic<bool> loginHold{false};   // account/login/completed does not come (the owner has not entered the code)
    std::atomic<bool> limitsReset{false};  // account/rateLimits/read after a redeem: windows at 0, one credit less, windows in swapped order
    std::string consumeOutcome = "reset";  // what account/rateLimitResetCredit/consume answers
    std::string loginMarker;              // file `codex login status` looks at: made by a login, removed by a logout
    std::atomic<bool> kidActive{false}; // the subagent thread t-kid of t-new (found by the first rescan: idle until a test says so)
    json kid() const
    {
        return {{"id", "t-kid"}, {"parentThreadId", "t-new"}, {"agentRole", "explorer"}, {"agentNickname", "Hume"},
                {"preview", "Look around the repo"}, {"createdAt", 1793000000},
                {"status", {{"type", kidActive ? "active" : "idle"}, {"activeFlags", json::array()}}}};
    }

protected:
    // The WebSocket upgrade.
    void onAccept(int fd) override
    {
        std::string request;
        char c;
        while (request.find("\r\n\r\n") == std::string::npos && sys::read(fd, &c, 1) == 1)
            request += c;
        std::this_thread::sleep_for(std::chrono::milliseconds(upgradeDelayMs.load()));
        const std::string reply = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n";
        (void)sys::write(fd, reply.data(), reply.size());
    }

    std::string encode(const json &message) override
    {
        const std::string payload = message.dump();
        std::string f(1, static_cast<char>(0x81));
        if (payload.size() < 126) {
            f += static_cast<char>(payload.size());
        } else {
            f += static_cast<char>(126);
            f += static_cast<char>((payload.size() >> 8) & 0xff);
            f += static_cast<char>(payload.size() & 0xff);
        }
        f += payload;
        return f;
    }

    void onData(const std::string &chunk) override
    {
        in_raw_.append(chunk);
        for (;;) {
            if (in_raw_.size() < 2)
                return;
            std::size_t length = static_cast<unsigned char>(in_raw_[1]) & 0x7f, at = 2;
            if (length == 126) {
                if (in_raw_.size() < 4)
                    return;
                length = (static_cast<unsigned char>(in_raw_[2]) << 8) | static_cast<unsigned char>(in_raw_[3]);
                at = 4;
            }
            if (in_raw_.size() < at + 4 + length)
                return;
            std::string payload = in_raw_.substr(at + 4, length);
            for (std::size_t i = 0; i < length; ++i)
                payload[i] = static_cast<char>(payload[i] ^ in_raw_[at + i % 4]);
            const unsigned opcode = static_cast<unsigned char>(in_raw_[0]) & 0x0f;
            in_raw_.erase(0, at + 4 + length);
            if (opcode != 1)
                continue;
            const json message = json::parse(payload, nullptr, false);
            push(message);
            onMessage(message);
        }
    }

    void reply(const json &id, const json &result) { writeNow({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}); }

    // What the app server would say to each call.
    void onMessage(const json &m) override
    {
        const std::string method = m.value("method", "");
        if (!m.contains("id") || method.empty())
            return;
        const json id = m["id"];
        const json params = m.value("params", json::object());
        auto thread = [](const std::string &tid, const std::string &cwd) {
            return json{{"id", tid}, {"cwd", cwd}, {"status", {{"type", "idle"}}}, {"model", "gpt-test"}, {"parentThreadId", nullptr}};
        };
        if (method == "initialize")
            reply(id, {{"userAgent", "codex_test/7.7.7 (Linux; test)"}});
        else if (method == "account/read")
            reply(id, hasAccount ? json{{"account", {{"type", "chatgpt"}, {"email", "codex.user@example.com"}, {"planType", "plus"}}}, {"requiresOpenaiAuth", true}}
                                 : json{{"account", nullptr}, {"requiresOpenaiAuth", true}});
        else if (method == "account/login/start") {
            reply(id, {{"type", params.value("type", "")}, {"loginId", "login-1"}, {"userCode", "ABCD-12345"},
                       {"verificationUrl", "https://auth.openai.com/codex/device"}});
            if (!loginHold) {
                if (!loginFail) {
                    hasAccount = true;
                    if (!loginMarker.empty())
                        std::ofstream(loginMarker) << "in";
                }
                writeNow({{"jsonrpc", "2.0"}, {"method", "account/login/completed"},
                          {"params", {{"success", !loginFail}, {"error", loginFail ? json("the code expired") : json()}, {"loginId", "login-1"}}}});
            }
        } else if (method == "account/login/cancel")
            reply(id, {{"status", "canceled"}});
        else if (method == "account/logout") {
            hasAccount = false;
            if (!loginMarker.empty())
                std::remove(loginMarker.c_str());
            reply(id, json::object());
        } else if (method == "account/rateLimits/read") {
            const json five = {{"usedPercent", limitsReset ? 0 : 100}, {"windowDurationMins", 300}, {"resetsAt", 1797113492}};
            const json seven = {{"usedPercent", limitsReset ? 0 : 47}, {"windowDurationMins", 10080}, {"resetsAt", 1797663949}};
            const json credit1 = {{"id", "RateLimitResetCredit_a"}, {"resetType", "codexRateLimits"}, {"status", "available"}, {"grantedAt", 1794520552},
                                  {"expiresAt", 1797112552}, {"title", "Full reset (Weekly + 5 hr)"}, {"description", "x"}};
            const json credit2 = {{"id", "RateLimitResetCredit_b"}, {"resetType", "codexRateLimits"}, {"status", "available"}, {"grantedAt", 1795670297},
                                  {"expiresAt", nullptr}, {"title", "Full reset (Weekly + 5 hr)"}, {"description", "y"}};
            reply(id, {{"ordinaryUsageAllowed", true},
                       {"rateLimits", {{"limitId", "codex"}, {"primary", limitsReset ? seven : five}, {"secondary", limitsReset ? five : seven}}},
                       {"rateLimitResetCredits", {{"availableCount", limitsReset ? 1 : 2}, {"credits", limitsReset ? json::array({credit2}) : json::array({credit1, credit2})}}}});
        } else if (method == "account/rateLimitResetCredit/consume") {
            if (consumeOutcome == "reset")
                limitsReset = true;
            reply(id, {{"outcome", consumeOutcome}});
        }
        else if (method == "model/list")
            reply(id, {{"data", {{{"model", "gpt-test"}, {"hidden", false}}, {{"model", "gpt-hidden"}, {"hidden", true}}}}});
        else if (method == "thread/loaded/list")
        {
            json data = {"t-tui", "t-kid"};
            std::lock_guard lock(loadedMutex_);
            for (const auto &more : loadedMore_)
                data.push_back(more);
            reply(id, {{"data", data}});
        }
        else if (method == "thread/resume") {
            const std::string tid = params.value("threadId", "");
            if (tid == "t-tui" || tid == "t-new" || tid == "t-arch" || tid == "t-tui2" || tid == "t-free" || tid == "t-force")
                reply(id, {{"thread", thread(tid, "/tmp")}});
            else if (tid == "t-kid")
                reply(id, {{"thread", kid()}});
            else if (json v2 = v2Kid(tid); !v2.is_null())
                reply(id, {{"thread", v2}});
            else
                writeNow({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32600}, {"message", "no such thread"}}}});
        } else if (method == "thread/items/list") {
            json data = json::array();
            if (params.value("threadId", "") == "t-tui")
                data.push_back({{"item", {{"type", "agentMessage"}, {"id", "i1"}, {"text", "earlier answer"}}}, {"completedAtMs", 1000}});
            reply(id, {{"data", data}});
        } else if (method == "turn/start" && holdTurn) {
            // no answer
        } else if (method == "turn/start" && answerWithTurn) {
            reply(id, {{"turn", {{"id", turnAnswerId}, {"status", "inProgress"}}}});
        } else if (method == "turn/start" && rejectTurn > 0) {
            if (rejectTurn == 1)
                writeNow({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32600},
                          {"message", "The 'gpt-6.1-sol' model is not supported when using Codex with a ChatGPT account."}}}});
            else
                writeNow({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32600}, {"message", "unexpected status 401 Unauthorized: Missing bearer"},
                          {"data", {{"codexErrorInfo", {{"httpConnectionFailed", {{"httpStatusCode", 401}}}}}}}}}});
        } else if (method == "thread/start" && rejectStart)
            writeNow({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32600}, {"message", "thread/start refused"}}}});
        else if (method == "thread/start")
            reply(id, {{"thread", thread("t-new", params.value("cwd", ""))}, {"approvalPolicy", "on-request"},
                       {"sandbox", {{"type", "workspaceWrite"}, {"networkAccess", false}}}, {"model", "gpt-test"}, {"reasoningEffort", "medium"}});
        else if (method == "thread/list") {
            ++threadListCalls;
            const bool archived = params.value("archived", false);
            json data = json::array();
            if (archived)
                data.push_back({{"id", "t-arch"}, {"preview", "\xF0\x9F\x8E\x99 archived one"}, {"updatedAt", 200}, {"parentThreadId", nullptr}});
            else {
                data.push_back({{"id", "t-old"}, {"preview", "old prompt"}, {"updatedAt", 100}, {"parentThreadId", nullptr}});
                data.push_back({{"id", "t-new"}, {"preview", "loaded"}, {"updatedAt", 300}, {"parentThreadId", nullptr}});
                data.push_back({{"id", "t-sub"}, {"preview", "a subagent"}, {"updatedAt", 400}, {"parentThreadId", "t-old"}});
            }
            reply(id, {{"data", data}});
        } else
            reply(id, json::object());
    }

    std::string in_raw_;
    json v2Kid(const std::string &id)
    {
        std::lock_guard lock(loadedMutex_);
        return kids_.count(id) ? kids_[id] : json(nullptr);
    }
    std::map<std::string, json> kids_;
    std::mutex loadedMutex_;
    std::vector<std::string> loadedMore_;
};


// binary as a relay (--fake-kimi) between its stdio and this socket; the
// test plays the agent, one JSON-RPC message per line.
class FakeKimi : public FakeServer {
public:
    explicit FakeKimi(const std::string &path) : FakeServer(path, true) { start(); }
    ~FakeKimi() override { stop(); }

    void update(const std::string &session, const json &update)
    {
        send({{"jsonrpc", "2.0"}, {"method", "session/update"}, {"params", {{"sessionId", session}, {"update", update}}}});
    }

    json call(const std::string &method, int ms = 3000)
    {
        return take([&](const json &m) { return m.value("method", "") == method; }, ms);
    }
    json answerTo(const json &id, int ms = 3000)
    {
        return take([&](const json &m) { return !m.contains("method") && m.value("id", json()) == id; }, ms);
    }
};

// --fake-kimi SOCKET: stdin to the socket, the socket to stdout.
inline int relay(const char *path)
{
    const int fd = sys::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path);
    if (sys::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0)
        return 1;
    for (;;) {
        pvai::pollfd p[2] = {{STDIN_FILENO, POLLIN, 0}, {fd, POLLIN, 0}};
        if (::poll(p, 2, -1) < 0)
            return 1;
        char chunk[65536];
        for (int i = 0; i < 2; ++i)
            if (p[i].revents & (POLLIN | POLLHUP)) {
                const ssize_t n = sys::read(p[i].fd, chunk, sizeof chunk);
                if (n <= 0)
                    return 0;
                if (sys::write(i == 0 ? fd : STDOUT_FILENO, chunk, static_cast<std::size_t>(n)) != n)
                    return 1;
            }
    }
}

// A Claude user line of a transcript.
inline std::string userLine(const std::string &text, bool meta = false)
{
    return json({{"type", "user"}, {"isMeta", meta}, {"message", {{"role", "user"}, {"content", text}}}}).dump() + "\n";
}

// What a program needs of the world: `codex` and `kimi` start the fake Codex
// app server and the fake Kimi agent (the daemon finds them on their sockets).
struct FixtureOptions {
    bool codex = false;
    bool kimi = false;
};

struct Fixture {
    TestHome testHome;
    std::string home = testHome.path;
    // The inbox is canonical: HOME behind a symlink (macOS /tmp) shows as its real path.
    std::string realHome = [&] {
        char r[PATH_MAX];
        return ::realpath(home.c_str(), r) ? std::string(r) : home;
    }();
    std::string configHome = home + "/.config";
    std::string runtime = testHome.runtime;
    std::string bin = home + "/bin";
    std::string kimiSocket = home + "/kimi.sock";
    std::string project; // ended Claude conversations live here
    std::string transcripts;
    std::string daemonLog = home + "/daemon.log";
    int appPort = 0;
    std::unique_ptr<FakeCodex> codex;
    std::unique_ptr<FakeKimi> kimi;
    DaemonProcess daemon;
    std::unique_ptr<LineClient> client; // the app (connected once the daemon is up)
    json welcome;

    Fixture(const char *self, const char *pvaiPath, const FixtureOptions &options)
    {
        ::signal(SIGPIPE, SIG_IGN);
        g_pvai = fs::canonical(pvaiPath).string();
        // claude: a version that `update` raises, and a session that records
        // its arguments and waits. codex: an update that fails.
        writeFile(bin + "/claude.version", "1.0.0\n");
        writeFile(bin + "/claude", R"SH(#!/bin/sh
d=$(dirname "$0")
t="${XDG_CONFIG_HOME:-$HOME/.config}/pvai/claude-token"
if [ -e "$t" ]; then echo "after $*"; else echo "before $*"; fi >> "$d/claude.calls"
case "$1" in
--version) echo "$(cat "$d/claude.version") (Claude Code)";;
update) echo 2.0.0 > "$d/claude.version"; echo updated;;
setup-token)
  stty size > "$d/setup-token.size" 2>/dev/null
  m=$(cat "$d/setup-token.mode"); u=$(cat "$d/setup-token.url"); k=$(cat "$d/setup-token.tok")
  echo 'Opening browser to sign in'
  if [ "$m" = wrapped ]; then printf 'If the browser did not open, visit: %s\n' "$u" | fold -w 80
  else printf 'If the browser did not open, visit: %s\n' "$u"; fi
  printf 'Paste code here if prompted > '; read code; echo
  case "$m" in
  ok) echo 'Your OAuth token (valid for 1 year):'; echo "$k"; echo 'Store this token securely.';;
  wrapped) echo 'Your OAuth token (valid for 1 year):'; echo "$k" | fold -w 80; echo; echo 'Store this token securely.';;
  fail) echo "$k"; exit 1;;
  *) echo 'Long-lived token created.';;
  esac;;
auth) if [ "$2" = status ]; then
    echo "${CLAUDE_CODE_OAUTH_TOKEN-unset}" >> "$d/claude.statusenv"
    if [ -n "$CLAUDE_CODE_OAUTH_TOKEN" ]; then echo '{"loggedIn": true, "authMethod": "oauth_token"}'
    elif [ -e "$d/claude.in" ]; then echo '{"loggedIn": true, "authMethod": "claude.ai", "email": "claude.user@example.com"}'
    else echo '{"loggedIn": false}'; fi
  elif [ "$2" = logout ]; then
    if [ -e "$d/logout.fail" ]; then echo 'logout failed'; exit 1; fi
    sleep 1; rm -f "$d/claude.in"; echo 'Logged out'
  elif [ -e "$d/login.linkonly" ]; then echo 'If the browser did not open, visit: https://claude.com/cai/oauth/authorize?code=true&state=linkonly'; sleep 2; exit 1
  else echo 'Opening browser to sign in'; echo 'If the browser did not open, visit: https://claude.com/cai/oauth/authorize?code=true&state=s1'
    printf 'Paste code here if prompted > '; read code; [ "$code" = good#s1 ] || { echo 'Invalid code'; exit 1; }
    touch "$d/claude.in"; echo 'Login successful'; fi;;
*) echo "$@" >> "$d/claude.args"; echo "${CLAUDE_CODE_OAUTH_TOKEN-unset}" >> "$d/claude.env"; exec sleep 30;;
esac
)SH",
                  true);
        writeFile(bin + "/codex",
                  "#!/bin/sh\nd=$(dirname \"$0\")\ncase \"$1\" in\n--version) echo codex-cli 5.5.5;;\n"
                  "update) echo checking; echo 'npm ERR! needs root' >&2; exit 1;;\n"
                  "app-server) echo \"$*\" >> \"$d/codex.calls\";;\n"
                  "login) if [ \"$2\" = status ]; then [ -e \"$d/codex.in\" ] && { echo 'Logged in using ChatGPT'; exit 0; }; echo 'Not logged in'; exit 1; fi\n"
                  "  echo 'the CLI login must not be used' >> \"$d/codex.cli-auth\"; exit 1;;\n"
                  "logout) echo 'the CLI logout must not be used' >> \"$d/codex.cli-auth\"; exit 1;;\nesac\n",
                  true);
        ::setenv("PATH", (bin + ":" + std::getenv("PATH")).c_str(), 1);
        guardAgainstRealAgents(home, bin + "/codex");
        ::setenv("PVAI_CODEX", (bin + "/codex").c_str(), 1);
        ::setenv("PVAI_CLAUDE", (bin + "/claude").c_str(), 1);
        // An install of claude puts the program back that a test moved away.
        ::setenv("PVAI_INSTALL_CLAUDE",
                 ("echo 'pvai-step: download'; echo fetching; sleep 0.3; mv '" + bin + "/claude.away' '" + bin
                  + "/claude'; echo 'pvai-step: check'; '" + bin + "/claude' --version")
                     .c_str(),
                 1);
        writeFile(bin + "/kimi",
                  "#!/bin/sh\ncase \"$1\" in\n--version) echo 2.4.1;;\nacp) exec '" + fs::canonical(self).string()
                      + "' --fake-kimi '" + kimiSocket + "';;\nesac\n",
                  true);
        ::setenv("PVAI_KIMI", (bin + "/kimi").c_str(), 1);
        guardAgainstRealAgents(home, bin + "/codex");
        ::unsetenv(kEnvId);
        ::setenv("PVAI_TYPED_BOUND_MS", "5000", 1); // transient typed failures (drawing, typing, held) give up after 5 s, not 120 s
        ::setenv("PVAI_QUIET_DIV", "40", 1); // the screen-quiet times of the daemon: 10 s -> 0.25 s ...
        ::unsetenv("CLAUDE_CODE_ENABLE_PROMPT_SUGGESTION"); // a choice exported where this runs (a pvai session) is not the test's default
        ::unsetenv(kEnvClaudeToken); // the daemon must not inherit a login from the machine running this test
        appPort = freePortPair();

        project = realHome + "/proj"; // canonical: a wrapper reports getcwd(), Claude Code names its transcript folder by it
        fs::create_directories(project);
        std::string encoded = project;
        for (char &c : encoded)
            if (!std::isalnum(static_cast<unsigned char>(c)))
                c = '-';
        transcripts = home + "/.claude/projects/" + encoded;
        writeFile(transcripts + "/c0ffee00-1111-2222-3333-444455556666.jsonl",
                  userLine("caveat", true) + userLine("<command-name>/model</command-name>") + userLine("\xF0\x9F\x8E\x99 Erste Frage hier"));
        writeFile(transcripts + "/deadbeef-only-a-command.jsonl", userLine("<command-name>/model</command-name>"));
        writeFile(transcripts + "/running-1.jsonl", userLine("still running"));

        if (options.codex) {
            codex = std::make_unique<FakeCodex>(home + "/.codex/app-server-control/app-server-control.sock");
            codex->loginMarker = bin + "/codex.in";
        }
        if (options.kimi)
            kimi = std::make_unique<FakeKimi>(kimiSocket);

        // The daemon logs to stderr: into a file for the token checks.
        const int saved = ::dup(STDERR_FILENO);
        const int logFd = ::open(daemonLog.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (logFd >= 0)
            ::dup2(logFd, STDERR_FILENO);
        sys::close(logFd);
        daemon.start(g_pvai, appPort, 1200, true);
        ::dup2(saved, STDERR_FILENO);
        sys::close(saved);

        client = std::make_unique<LineClient>();
        client->send(app());
        welcome = client->next("welcome");
    }
};

// Short names for what the checks use, so a section reads as it did in one long main().
#define FIXTURE_NAMES \
    [[maybe_unused]] auto &a = *fixture.client; \
    [[maybe_unused]] auto &daemon = fixture.daemon; \
    [[maybe_unused]] const std::string &home = fixture.home; \
    [[maybe_unused]] const std::string &realHome = fixture.realHome; \
    [[maybe_unused]] const std::string &configHome = fixture.configHome; \
    [[maybe_unused]] const std::string &runtime = fixture.runtime; \
    [[maybe_unused]] const std::string &bin = fixture.bin; \
    [[maybe_unused]] const std::string &project = fixture.project; \
    [[maybe_unused]] const std::string &transcripts = fixture.transcripts; \
    [[maybe_unused]] const std::string &daemonLog = fixture.daemonLog; \
    [[maybe_unused]] const int appPort = fixture.appPort; \
    [[maybe_unused]] const json welcome = fixture.welcome;
#define FIXTURE_CODEX [[maybe_unused]] FakeCodex &codex = *fixture.codex;
#define FIXTURE_KIMI [[maybe_unused]] FakeKimi &kimi = *fixture.kimi;

} // namespace pvai::test
