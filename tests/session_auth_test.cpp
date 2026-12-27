// Installing and logging in: Claude Code not installed, install from the app, an API-error turn, Codex and
// Claude logins and logouts, the Claude token login.
//
// usage: pvai-session-auth-test /path/to/pvai
#include "session_support.h"

using namespace pvai;
using namespace pvai::test;

int main(int argc, char **argv)
{
    if (argc == 3 && std::string(argv[1]) == "--fake-kimi")
        return relay(argv[2]);
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s /path/to/pvai\n", argv[0]);
        return 2;
    }
    Fixture fixture(argv[0], argv[1], {true, false});
    FIXTURE_NAMES
    FIXTURE_CODEX

    // Claude Code not on this host: start is refused, welcome says so.
    fs::rename(bin + "/claude", bin + "/claude.away");
    a.send({{"type", "start"}, {"ref", 34}, {"assistant", "claude"}, {"cwd", project}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 34; }).value("reason", "") == "not-installed",
          "start without claude installed: not-installed");
    {
        LineClient b;
        b.send(app());
        const json list = b.next("welcome").value("assistants", json());
        check(!list.empty() && list[0].value("name", "") == "claude" && !list[0].value("installed", true),
              "welcome lists claude with installed false: " + list.dump());
    }
    // The daemon's log has the line (it is written after the event goes out).
    const auto logged = [log = daemonLog](const std::string &line) {
        for (int i = 0; i < 100; ++i) {
            if (readFile(log).find(" pvai daemon: " + line + "\n") != std::string::npos)
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    };
    // A failed install: the log names the reason the event carries.
    writeFile(bin + "/install.fail", "");
    a.send({{"type", "install"}, {"ref", 35}, {"assistant", "claude"}});
    const json broken = a.next("install", [](const json &m) { return m.value("ref", 0) == 35 && m.value("state", "") != "running"; }, 5000);
    check(broken.value("state", "") == "failed" && broken.value("error", "") == "needs a thing", "a failing install: " + broken.dump());
    check(logged("install of claude failed: needs a thing"), "the log says why the install failed");
    fs::remove(bin + "/install.fail");
    // Installed from the app: the install's steps, then the new state.
    a.send({{"type", "install"}, {"ref", 36}, {"assistant", "claude"}});
    json step = a.next("install", [](const json &m) { return m.value("step", json()) == "download"; });
    check(step.value("assistant", "") == "claude" && step.value("ref", 0) == 36 && step.value("state", "") == "running",
          "an install reports its steps: " + step.dump());
    const json installed = a.next("install", [](const json &m) { return m.value("state", "") != "running"; }, 5000);
    check(installed.value("state", "") == "done", "and ends done: " + installed.dump());
    const json nowInstalled = a.next("assistants", [](const json &m) {
        const json list = m.value("assistants", json::array());
        return !list.empty() && list[0].value("installed", false);
    });
    check(!nowInstalled.empty(), "assistants says claude is installed now");
    a.send({{"type", "install"}, {"ref", 37}, {"assistant", "claude"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 37; }).value("reason", "") == "already-installed",
          "a second install: already-installed");

    LineClient loginWrapper; // the session whose turn failed on its login, kept alive until the login below is done
    // A turn that ends in an API error: the StopFailure hook (instead of a Stop), or the error line in the transcript
    // (an older Claude Code), ends it without the owner's Esc.
    {
        auto isoNow = [] {
            std::time_t t = std::time(nullptr);
            char buffer[40];
            std::strftime(buffer, sizeof buffer, "%Y-%m-%dT%H:%M:%S.000Z", std::gmtime(&t));
            return std::string(buffer);
        };
        const std::string errFile = home + "/elsewhere/apierr.jsonl";
        writeFile(errFile, R"({"type":"system","subtype":"turn_duration","isSidechain":false})" "\n");
        LineClient ew;
        ew.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wapierr"}, {"cwd", project}, {"label", "apierr"}, {"restart", true}, {"verify", true}});
        hook("wapierr", {{"hook_event_name", "SessionStart"}, {"session_id", "apierr-1"}, {"source", "startup"}, {"transcript_path", errFile}});
        check(!waitSession(a, "wapierr", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "api error: session idle");
        a.send({{"type", "prompt"}, {"ref", 1301}, {"session", "wapierr"}, {"text", "eins"}});
        check(ew.next("type").value("text", "") == "eins", "api error: typed");
        ew.send({{"type", "typed"}, {"ok", true}});
        hook("wapierr", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "apierr-1"}, {"prompt", "eins"}});
        check(!waitSession(a, "wapierr", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "api error: busy");
        hook("wapierr", {{"hook_event_name", "StopFailure"}, {"session_id", "apierr-1"}, {"error", "server_error"}, {"last_assistant_message", "API Error: 500"}});
        check(!waitSession(a, "wapierr", [](const json &s) { return s.value("state", "") == "idle"; }).empty(),
              "StopFailure (server_error) ends the turn: idle without Esc");
        check(readFile(daemonLog).find("apierr: StopFailure (server_error)") != std::string::npos, "StopFailure is logged");
        // The transcript's error line alone (no hook).
        a.send({{"type", "prompt"}, {"ref", 1302}, {"session", "wapierr"}, {"text", "zwei"}});
        check(ew.next("type").value("text", "") == "zwei", "api error: typed again");
        ew.send({{"type", "typed"}, {"ok", true}});
        hook("wapierr", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "apierr-1"}, {"prompt", "zwei"}});
        check(!waitSession(a, "wapierr", [](const json &s) { return s.value("state", "") == "busy"; }).empty(), "api error: busy again");
        std::ofstream(errFile, std::ios::app) << R"({"type":"assistant","uuid":"e1","timestamp":")" << isoNow()
                                              << R"(","isApiErrorMessage":true,"error":"unknown","apiErrorStatus":529,"message":{"content":[{"type":"text","text":"API Error: Overloaded"}]}})" "\n";
        check(!waitSession(a, "wapierr", [](const json &s) { return s.value("state", "") == "idle"; }, 5000).empty(),
              "the API error line in the transcript ends the turn: idle without Esc");

        // An authentication failure: the login signal, the turn over, the prompt kept (no UserPromptSubmit came, as in the field).
        const std::string loginFile = home + "/elsewhere/loginerr.jsonl";
        writeFile(loginFile, R"({"type":"system","subtype":"turn_duration","isSidechain":false})" "\n");
        loginWrapper.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wlogin"}, {"cwd", project}, {"label", "login"}, {"restart", true}, {"verify", true}});
        hook("wlogin", {{"hook_event_name", "SessionStart"}, {"session_id", "login-1"}, {"source", "startup"}, {"transcript_path", loginFile}});
        check(!waitSession(a, "wlogin", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "login failure: session idle");
        a.drain();
        a.send({{"type", "prompt"}, {"ref", 1303}, {"session", "wlogin"}, {"text", "bitte"}});
        check(loginWrapper.next("type").value("text", "") == "bitte", "login failure: typed");
        loginWrapper.send({{"type", "typed"}, {"ok", true}});
        loginWrapper.send({{"type", "submitted"}, {"ok", true}});
        std::ofstream(loginFile, std::ios::app) << R"({"type":"assistant","uuid":"l1","timestamp":")" << isoNow()
                                                << R"(","error":"authentication_failed","isApiErrorMessage":true,"message":{"content":[{"type":"text","text":"Login reached its time limit \u00b7 Please run /login"}]}})" "\n";
        check(!a.next("attention", [](const json &m) { return m.value("session", "") == "wlogin" && m.value("kind", "") == "login"; }, 5000).empty(),
              "an authentication error without a status gives the login attention");
        check(!waitSession(a, "wlogin", [](const json &s) { return s.value("state", "") == "idle"; }, 5000).empty(),
              "login failure: the turn is over without Esc");
        hook("wlogin", {{"hook_event_name", "StopFailure"}, {"session_id", "login-1"}, {"error", "authentication_failed"}});
        check(waitSession(a, "wlogin", [](const json &s) { return s.value("state", "") != "idle" || s.value("queued", 0) != 0; }, 1000).empty(),
              "login failure: idle, nothing queued, not typed again");
        check(loginWrapper.next("type", {}, 800).empty(), "login failure: the prompt is not sent by itself");
        check(readFile(daemonLog).find("wlogin: login problem: Claude Code is not logged in, or its login has expired.") != std::string::npos,
              "the login problem is logged");
    }

    // Logins: Codex's device code; Claude Code's link and the code back.
    a.send({{"type", "login"}, {"ref", 38}, {"assistant", "codex"}});
    json login = a.next("login", [](const json &m) { return m.value("assistant", "") == "codex" && !m.value("code", json()).is_null(); });
    check(login.value("url", "") == "https://auth.openai.com/codex/device" && login.value("code", "") == "ABCD-12345"
              && login.value("state", "") == "waiting",
          "codex: the device link and code: " + login.dump());
    login = a.next("login", [](const json &m) { return m.value("assistant", "") == "codex" && m.value("state", "") != "waiting"; }, 5000);
    check(login.value("state", "") == "done", "and done once it went through: " + login.dump());
    check(!a.next("assistants", [](const json &m) {
              for (const auto &x : m.value("assistants", json::array()))
                  if (x.value("name", "") == "codex")
                      return x.value("loggedIn", json()) == true;
              return false;
          }).empty(),
          "codex loggedIn true from codex login status");
    a.send({{"type", "login"}, {"ref", 39}, {"assistant", "claude"}});
    login = a.next("login", [](const json &m) { return m.value("assistant", "") == "claude" && m.value("state", "") == "code-needed"; });
    check(login.value("url", "").rfind("https://claude.com/cai/oauth/authorize?", 0) == 0, "claude: the link, and it wants the code: " + login.dump());
    a.send({{"type", "login-code"}, {"ref", 40}, {"assistant", "claude"}, {"code", "good#s1"}});
    login = a.next("login", [](const json &m) { return m.value("assistant", "") == "claude" && m.value("state", "") == "done"; }, 5000);
    check(!login.empty(), "the code goes in, the login is done");
    {
        // The prompt whose turn failed on the login is offered now, behind the undelivered dialog, reason login.
        const json card = waitSession(a, "wlogin", [](const json &s) { return s.value("dialog", json()) == "undelivered"; }, 5000);
        check(!card.empty() && sub(card, "dialogInfo").value("reason", "") == "login" && sub(card, "dialogInfo").value("text", "") == "bitte"
                  && sub(card, "dialogInfo").value("message", "").rfind("Claude Code was not logged in; send it again?", 0) == 0,
              "after the login: the undelivered dialog with reason login: " + card.dump());
        check(loginWrapper.next("type", {}, 800).empty(), "still not sent by itself");
        a.send({{"type", "answer"}, {"ref", 1304}, {"session", "wlogin"}, {"choice", "send"}});
        const json again = loginWrapper.next("type");
        check(again.value("text", "") == "bitte" && !again.value("verify", true), "answer send types it: " + again.dump());
        hook("wlogin", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "login-1"}, {"prompt", "bitte"}});
        hook("wlogin", {{"hook_event_name", "Stop"}, {"session_id", "login-1"}, {"last_assistant_message", "Ok."}});
    }
    check(!a.next("assistants", [](const json &m) {
              const json list = m.value("assistants", json::array());
              return !list.empty() && list[0].value("loggedIn", json()) == true && list[0].value("account", json()) == "claude.user@example.com";
          }).empty(),
          "claude loggedIn true from claude auth status, account the email it reports");
    a.send({{"type", "login-code"}, {"ref", 41}, {"assistant", "claude"}, {"code", "x"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 41; }).value("reason", "") == "no-login",
          "a code without a login: no-login");

    // Logout: Claude Code's goes through, a second one meanwhile is busy.
    a.send({{"type", "logout"}, {"ref", 42}, {"assistant", "claude"}});
    json logout = a.next("logout", [](const json &m) { return m.value("assistant", "") == "claude" && m.value("state", "") == "running"; });
    check(!logout.empty(), "logout: running: " + logout.dump());
    a.send({{"type", "logout"}, {"ref", 43}, {"assistant", "claude"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 43; }).value("reason", "") == "busy", "a second logout meanwhile: busy");
    logout = a.next("logout", [](const json &m) { return m.value("assistant", "") == "claude" && m.value("state", "") != "running"; }, 5000);
    check(logout.value("state", "") == "done" && logout.value("text", "") == "Logged out" && logout.value("ref", 0) == 42,
          "logout: done with the last line: " + logout.dump());
    check(!a.next("assistants", [](const json &m) {
              const json list = m.value("assistants", json::array());
              return !list.empty() && list[0].value("loggedIn", json()) == false;
          }).empty(),
          "claude loggedIn false after the logout");
    a.send({{"type", "logout"}, {"ref", 44}, {"assistant", "claude"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 44; }).value("reason", "") == "not-logged-in",
          "logout without a login: not-logged-in");
    a.send({{"type", "logout"}, {"ref", 45}, {"assistant", "nobody"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 45; }).value("reason", "") == "unknown-assistant",
          "logout of an unknown assistant: unknown-assistant");
    a.send({{"type", "logout"}, {"ref", 46}, {"assistant", "kimi"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 46; }).value("reason", "") == "not-supported",
          "logout of Kimi: not-supported");
    // Codex's logout goes through the app server (account/logout, then account/read); no restart.
    a.send({{"type", "logout"}, {"ref", 47}, {"assistant", "codex"}});
    check(a.next("logout", [](const json &m) { return m.value("assistant", "") == "codex" && m.value("state", "") == "done"; }, 6000).value("state", "") == "done",
          "codex logout done");
    check(!codex.call("account/logout").is_null(), "account/logout went to the app server");
    check(readFile(bin + "/codex.calls").find("app-server daemon restart") == std::string::npos, "and the app server was not restarted");
    check(!a.next("assistants", [](const json &m) {
              for (const auto &x : m.value("assistants", json::array()))
                  if (x.value("name", "") == "codex")
                      return x.value("loggedIn", json()) == false && x.value("account", json("?")).is_null();
              return false;
          }, 6000).empty(),
          "assistants: codex loggedIn false, account null");
    a.send({{"type", "login"}, {"ref", 48}, {"assistant", "codex"}});
    check(!a.next("login", [](const json &m) { return m.value("assistant", "") == "codex" && m.value("state", "") == "done"; }, 6000).empty(), "logged in again");
    // A login the owner never completes can be cancelled; one the server refuses ends failed with its reason.
    codex.loginHold = true;
    a.send({{"type", "login"}, {"ref", 49}, {"assistant", "codex"}});
    check(!a.next("login", [](const json &m) { return m.value("ref", 0) == 49 && !m.value("code", json()).is_null(); }, 6000).empty(),
          "a held codex login waits with its code");
    a.send({{"type", "login"}, {"ref", 50}, {"assistant", "codex"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 50; }).value("reason", "") == "busy", "a second codex login: busy");
    a.send({{"type", "login-cancel"}, {"ref", 51}, {"assistant", "codex"}});
    const json cancelled = a.next("login", [](const json &m) { return m.value("ref", 0) == 49 && m.value("state", "") != "waiting"; }, 6000);
    check(cancelled.value("state", "") == "failed" && cancelled.value("error", "") == "cancelled", "login-cancel: failed, cancelled: " + cancelled.dump());
    check(!codex.call("account/login/cancel", [](const json &p) { return p.value("loginId", "") == "login-1"; }).is_null(),
          "account/login/cancel went to the app server");
    codex.loginHold = false;
    codex.loginFail = true;
    a.send({{"type", "logout"}, {"ref", 52}, {"assistant", "codex"}});
    a.next("logout", [](const json &m) { return m.value("ref", 0) == 52 && m.value("state", "") == "done"; }, 6000);
    a.send({{"type", "login"}, {"ref", 53}, {"assistant", "codex"}});
    const json refused = a.next("login", [](const json &m) { return m.value("ref", 0) == 53 && m.value("state", "") == "failed"; }, 6000);
    check(refused.value("error", "") == "the code expired", "a refused codex login: failed with the reason: " + refused.dump());
    codex.loginFail = false;
    a.send({{"type", "login"}, {"ref", 54}, {"assistant", "codex"}});
    check(!a.next("login", [](const json &m) { return m.value("ref", 0) == 54 && m.value("state", "") == "done"; }, 6000).empty(), "and logged in again");
    check(!fs::exists(bin + "/codex.cli-auth"), "the codex CLI was never asked to log in or out");

    // ---- Claude token login: the token is a fallback. The decision (account
    // login or not) comes from `auth status` without it; the marker file
    // tells `pvai run`; an inherited token is never touched. The tokens are
    // fake; no message below prints one.
    {
        const std::string tokenFile = configHome + "/pvai/claude-token";
        const std::string markerFile = configHome + "/pvai/claude-token-active";
        const std::string pattern = "abcdefghijklmnopqrstuvwxyz0123456789-_ABCDEFGHIJKLMNOPQRSTUVWXYZ";
        auto mk = [&](const std::string &tag) { return "sk-ant-oat01-" + tag + pattern + pattern.substr(0, 20); };
        const std::string tokSet = mk("SET"), tokNew = mk("NEW"), tokStandby = mk("STANDBY"), tokOk = mk("OK"), tokWrapped = mk("WRAP"),
                          tokFail = mk("FAIL");
        const std::string secretCode = "secretcode#s2";
        const std::string inherited = "sk-ant-oat01-inherited-from-the-environment";
        const std::string url = "https://claude.com/cai/oauth/authorize?code=true&client_id=00000000-1111-2222-3333-444444444444"
                                "&redirect_uri=https%3A%2F%2Fexample.invalid%2Foauth%2Fcode%2Fcallback&scope=user%3Ainference&state=s2";

        LineClient t;
        t.send(app());
        std::string seen; // everything the client heard, to prove what never came
        auto get = [&](const std::string &type, const std::function<bool(const json &)> &pred = {}, int ms = 5000) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
            for (;;) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
                if (left <= 0)
                    return json::object();
                const json m = t.next(static_cast<int>(left));
                if (m.empty())
                    return json::object();
                // A plain `claude auth login` reports its own first line ("Opening browser to sign in") as
                // progress text: that is no setup-token output. Which `get` reads it depends on timing.
                static const std::set<int> plainLogins = {214, 215, 2130, 2140, 2142};
                if (!(m.value("type", "") == "login" && plainLogins.count(m.value("ref", 0))))
                    seen += m.dump();
                if (m.value("type", "") == type && (!pred || pred(m)))
                    return m;
            }
        };
        auto refIs = [](int ref) { return [ref](const json &m) { return m.value("ref", 0) == ref; }; };
        auto lines = [&](const std::string &path) {
            std::vector<std::string> out;
            std::istringstream in(readFile(path));
            for (std::string line; std::getline(in, line);)
                out.push_back(line);
            return out;
        };
        auto waitLines = [&](const std::string &path, std::size_t count) {
            for (int i = 0; i < 60 && lines(path).size() < count; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            return lines(path);
        };
        auto claudeEntry = [](const json &message) {
            const json list = message.value("assistants", json::array());
            return list.empty() ? json::object() : list[0];
        };
        // The next `assistants` in which claude has that method and `loggedIn`.
        auto method = [&](const std::string &wanted, const json &loggedIn) {
            return get("assistants", [&](const json &m) {
                const json c = claudeEntry(m);
                return c.value("loginMethod", "") == wanted && c.value("loggedIn", json("?")) == loggedIn;
            });
        };
        auto gone = [&](const std::string &id) {
            t.send({{"type", "stop"}, {"ref", 299}, {"session", id}});
            return waitGone(id);
        };
        // `pvai run` as the owner starts it in a terminal, with an inherited login token; what claude saw.
        // `kind`: "claude" a program named claude, "other" a plain `sh`, "binary" a program with
        // another name that PVAI_CLAUDE names (the daemon's way of running it).
        writeFile(home + "/alt/claude", "#!/bin/sh\necho \"${CLAUDE_CODE_OAUTH_TOKEN-unset}\" > \"$1\"; exec sleep 20\n", true);
        writeFile(home + "/alt/agent", "#!/bin/sh\necho \"${CLAUDE_CODE_OAUTH_TOKEN-unset}\" > \"$1\"; exec sleep 20\n", true);
        auto wrapperSaw = [&](const std::string &id, const std::string &inheritedToken, const std::string &kind = "claude") {
            const std::string out = home + "/" + id + ".env";
            fs::remove(out);
            const std::string program = kind == "claude" ? "'" + home + "/alt/claude' '" + out + "'"
                                        : kind == "binary" ? "'" + home + "/alt/agent' '" + out + "'"
                                                           : "sh -c 'echo \"${CLAUDE_CODE_OAUTH_TOKEN-unset}\" > " + out + "; exec sleep 20'";
            (void)!std::system(("cd '" + project + "' && " + (kind == "binary" ? "PVAI_CLAUDE='" + home + "/alt/agent' " : std::string())
                               + (inheritedToken.empty() ? "" : "CLAUDE_CODE_OAUTH_TOKEN='" + inheritedToken + "' ") + g_pvai + " run --detached --id " + id
                               + " -- " + program + " >/dev/null 2>&1 &")
                                  .c_str());
            const auto seenLines = waitLines(out, 1);
            (void)gone(id);
            return seenLines.empty() ? std::string("(nothing)") : seenLines[0];
        };
        auto mode = [&](const std::string &path) {
            struct stat st {};
            return ::stat(path.c_str(), &st) == 0 ? static_cast<int>(st.st_mode & 0777) : -1;
        };
        auto startedSaw = [&](int ref) {
            fs::remove(bin + "/claude.env");
            t.send({{"type", "start"}, {"ref", ref}, {"assistant", "claude"}, {"cwd", project}});
            const std::string id = get("started", refIs(ref)).value("session", "");
            const auto env = waitLines(bin + "/claude.env", 1);
            return std::make_pair(id, env.empty() ? std::string("(nothing)") : env[0]);
        };

        // F: welcome. The account is not logged in and no token is stored.
        const json hello = get("welcome");
        check(hello.value("tokenLogin", false), "welcome.tokenLogin is true");
        check(claudeEntry(hello).value("loginMethod", "") == "none" && claudeEntry(hello).value("tokenStored", true) == false
                  && !hello["assistants"][1].contains("loginMethod"),
              "claude: loginMethod none, tokenStored false (no account login, no token)");

        // set-token: only the syntax is checked.
        int ref = 200;
        const std::vector<json> bad = {"", "has space", "tab\there", "line\nbreak", std::string(2000, 'x'), "bell\x07", 7, nullptr};
        bool allBad = true;
        for (const json &value : bad) {
            t.send({{"type", "set-token"}, {"ref", ++ref}, {"assistant", "claude"}, {"token", value}});
            allBad = get("rejected", refIs(ref)).value("reason", "") == "bad-token" && allBad;
        }
        t.send({{"type", "set-token"}, {"ref", ++ref}, {"assistant", "claude"}});
        allBad = get("rejected", refIs(ref)).value("reason", "") == "bad-token" && allBad;
        check(allBad && !fs::exists(tokenFile), "set-token rejects empty, spaces, control characters, too long, non-strings and none: bad-token, nothing stored");
        t.send({{"type", "set-token"}, {"ref", ++ref}, {"assistant", "codex"}, {"token", tokSet}});
        check(get("rejected", refIs(ref)).value("reason", "") == "not-supported", "set-token for Codex: not-supported");
        t.send({{"type", "set-token"}, {"ref", ++ref}, {"assistant", "nobody"}, {"token", tokSet}});
        check(get("rejected", refIs(ref)).value("reason", "") == "unknown-assistant", "set-token for an unknown assistant: unknown-assistant");

        // D, account missing: the token is stored, becomes the fallback, and
        // the status runs with it only; claude is not started before the file is.
        fs::remove(bin + "/claude.calls");
        fs::remove(bin + "/claude.statusenv");
        t.send({{"type", "set-token"}, {"ref", 210}, {"assistant", "claude"}, {"token", tokSet}});
        const json stored = get("token-set", refIs(210));
        check(stored.value("assistant", "") == "claude" && stored.size() == 3, "set-token answers token-set with the assistant and nothing else");
        check(mode(tokenFile) == 0600 && readFile(tokenFile) == tokSet + "\n", "the token file is claude-token, mode 0600, with the token");
        std::size_t leftovers = 0;
        for (const auto &entry : fs::directory_iterator(configHome + "/pvai"))
            if (entry.path().filename().string().rfind("claude-token.", 0) == 0)
                ++leftovers;
        check(leftovers == 0, "no temp file stays behind");
        const json entry = claudeEntry(method("token", true));
        check(!entry.empty() && entry.value("tokenStored", false), "account missing: the fallback is active (loginMethod token, loggedIn true, tokenStored)");
        check(entry.contains("account") && entry["account"].is_null(), "and with the token in effect there is no account name");
        check(mode(markerFile) == 0600 && readFile(markerFile).empty(), "the marker claude-token-active exists, empty, mode 0600");
        const auto statusEnv = waitLines(bin + "/claude.statusenv", 1);
        check(statusEnv.size() == 1 && statusEnv[0] == tokSet, "set-token ran the status once, and only with the token (no status without it)");
        const std::string calls = readFile(bin + "/claude.calls");
        check(!calls.empty() && calls.find("before") == std::string::npos,
              "set-token started no claude before the token was stored: every claude run after it saw the file");
        check(calls.find(tokSet) == std::string::npos, "the token is on no command line");

        // B, C: a session the app starts and one in a terminal get it while the fallback is active; a restart reads it again.
        auto [tokSession, started] = startedSaw(211);
        check(!tokSession.empty() && started == tokSet, "fallback active: a started session gets the token in its environment");
        hook(tokSession, {{"hook_event_name", "SessionStart"}, {"session_id", "tok-1"}, {"source", "startup"}});
        check(!waitSession(t, tokSession, [](const json &s) { return s.value("restartable", false) && s.value("state", "") == "idle"; }).empty(),
              "the session is restartable");
        t.send({{"type", "set-token"}, {"ref", 212}, {"assistant", "claude"}, {"token", tokNew}});
        check(!get("token-set", refIs(212)).empty(), "a second set-token replaces the file");
        check(readFile(tokenFile) == tokNew + "\n" && mode(tokenFile) == 0600, "with mode 0600 again");
        t.send({{"type", "restart"}, {"ref", 213}, {"session", tokSession}});
        check(!get("restarting", refIs(213)).empty(), "restarting");
        auto env = waitLines(bin + "/claude.env", 2);
        check(env.size() >= 2 && env[1] == tokNew, "the wrapper's relaunch reads the file again");
        check(gone(tokSession), "the session ends");
        check(wrapperSaw("wtok1", "") == tokNew, "pvai run in a terminal: claude gets the token (marker and file exist)");
        check(wrapperSaw("wtok1b", "", "binary") == tokNew, "pvai run: the program PVAI_CLAUDE names gets the token whatever its name");
        check(wrapperSaw("wtok1c", "", "other") == "unset", "pvai run -- another command: no token, though marker and file exist");
        // A: an inherited token is never replaced.
        check(wrapperSaw("wtok2", inherited) == inherited, "pvai run: an inherited CLAUDE_CODE_OAUTH_TOKEN is left alone, the file does not override it");
        // Prompt suggestions are off for Claude Code unless the owner exported a choice.
        {
            auto suggestionSaw = [&](const std::string &id, const std::string &inheritedValue, bool claude = true) {
                const std::string out = home + "/" + id + ".env";
                fs::remove(out);
                const std::string program = claude ? "'" + home + "/alt/claude' '" + out + "'"
                                                   : "sh -c 'echo \"${CLAUDE_CODE_ENABLE_PROMPT_SUGGESTION-unset}\" > " + out + "; exec sleep 20'";
                writeFile(home + "/alt/claude", "#!/bin/sh\necho \"${CLAUDE_CODE_ENABLE_PROMPT_SUGGESTION-unset}\" > \"$1\"; exec sleep 20\n", true);
                (void)!std::system(("cd '" + project + "' && "
                                   + (inheritedValue.empty() ? "" : "CLAUDE_CODE_ENABLE_PROMPT_SUGGESTION='" + inheritedValue + "' ") + g_pvai
                                   + " run --detached --id " + id + " -- " + program + " >/dev/null 2>&1 &")
                                      .c_str());
                const auto seenLines = waitLines(out, 1);
                (void)gone(id);
                return seenLines.empty() ? std::string("(nothing)") : seenLines[0];
            };
            check(suggestionSaw("wsug1", "") == "false", "pvai run: claude gets CLAUDE_CODE_ENABLE_PROMPT_SUGGESTION=false by default");
            check(suggestionSaw("wsug2", "true") == "true", "pvai run: an inherited CLAUDE_CODE_ENABLE_PROMPT_SUGGESTION is kept");
            check(suggestionSaw("wsug3", "", false) == "unset", "pvai run -- another command: no suggestion variable");
            writeFile(home + "/alt/claude", "#!/bin/sh\necho \"${CLAUDE_CODE_OAUTH_TOKEN-unset}\" > \"$1\"; exec sleep 20\n", true);
        }
        // C: no marker, no token.
        fs::remove(markerFile);
        check(wrapperSaw("wtok3", "") == "unset", "pvai run without the marker: no token, though the file exists");
        writeFile(markerFile, "");
        fs::permissions(markerFile, fs::perms::owner_read | fs::perms::owner_write);

        // A plain account login that prints its link and then waits with no more output reports the link anyway.
        writeFile(bin + "/login.linkonly", "");
        t.send({{"type", "login"}, {"ref", 2130}, {"assistant", "claude"}});
        const json linkOnly = get("login", [](const json &m) { return m.value("ref", 0) == 2130 && !m.value("url", json()).is_null(); });
        check(linkOnly.value("url", "") == "https://claude.com/cai/oauth/authorize?code=true&state=linkonly",
              "account login that prints its link and then waits: the link is reported");
        get("login", [](const json &m) { return m.value("ref", 0) == 2130 && m.value("state", "") == "failed"; }, 8000);
        check(logged("login of claude failed"), "a login that failed after output: none of it in the log");
        fs::remove(bin + "/login.linkonly");

        // A login cancelled while it waits for its code: the task ends as cancelled once the
        // process has gone (the daemon never waits for it), and the next login starts at once.
        t.send({{"type", "login"}, {"ref", 2140}, {"assistant", "claude"}});
        get("login", [](const json &m) { return m.value("ref", 0) == 2140 && m.value("state", "") == "code-needed"; });
        t.send({{"type", "login-cancel"}, {"ref", 2141}, {"assistant", "claude"}});
        const json cancelled = get("login", [](const json &m) { return m.value("ref", 0) == 2140 && m.value("state", "") == "failed"; }, 5000);
        check(cancelled.value("error", "") == "cancelled", "a cancelled login ends as cancelled: " + cancelled.dump());
        check(logged("login of claude cancelled"), "and the log calls it cancelled");
        t.send({{"type", "login"}, {"ref", 2142}, {"assistant", "claude"}});
        check(!get("login", [](const json &m) { return m.value("ref", 0) == 2142 && m.value("state", "") == "code-needed"; }).empty(),
              "and the next login starts");
        t.send({{"type", "login-cancel"}, {"ref", 2143}, {"assistant", "claude"}});
        get("login", [](const json &m) { return m.value("ref", 0) == 2142 && m.value("state", "") == "failed"; }, 5000);

        // The account logs in (a Claude login ends with a status without the token): the fallback goes inactive.
        t.send({{"type", "login"}, {"ref", 214}, {"assistant", "claude"}});
        get("login", [](const json &m) { return m.value("state", "") == "code-needed"; });
        t.send({{"type", "login-code"}, {"ref", 215}, {"assistant", "claude"}, {"code", "good#s1"}});
        check(!get("login", [](const json &m) { return m.value("state", "") == "done"; }, 8000).empty(), "an account login goes through");
        const json standby = claudeEntry(method("account", true));
        check(!standby.empty() && standby.value("tokenStored", false), "account logged in: loginMethod account, the token only stored (standby)");
        check(standby.value("account", json()) == "claude.user@example.com", "the account's name is shown while the token is on standby");
        check(!fs::exists(markerFile), "and the marker is gone");
        const auto afterLogin = lines(bin + "/claude.statusenv");
        check(!afterLogin.empty() && afterLogin.back() == "unset", "the check after the login ran without the token");
        const auto plain = startedSaw(216);
        check(plain.second == "unset", "account logged in: a started session gets no token");
        check(gone(plain.first), "it ends");
        check(wrapperSaw("wtok4", "") == "unset", "pvai run: no token without the marker, the standby token is not used");

        // D, account logged in: stored as standby, nothing runs.
        fs::remove(bin + "/claude.calls");
        fs::remove(bin + "/claude.statusenv");
        t.send({{"type", "set-token"}, {"ref", 217}, {"assistant", "claude"}, {"token", tokStandby}});
        check(!get("token-set", refIs(217)).empty(), "set-token with the account logged in");
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        check(readFile(tokenFile) == tokStandby + "\n" && !fs::exists(markerFile) && !fs::exists(bin + "/claude.calls") && !fs::exists(bin + "/claude.statusenv"),
              "stored on standby: no marker, and claude was not started at all");

        // The account logs out again; the check after a setup-token run turns the fallback on.
        fs::remove(bin + "/claude.in");
        writeFile(bin + "/setup-token.url", url + "\n");
        auto runSetup = [&](const std::string &mode, const std::string &tok, int loginRef) {
            writeFile(bin + "/setup-token.mode", mode + "\n");
            writeFile(bin + "/setup-token.tok", tok + "\n");
            t.send({{"type", "login"}, {"ref", loginRef}, {"assistant", "claude"}, {"method", "token"}});
            const json waiting = get("login", [&](const json &m) { return m.value("ref", 0) == loginRef && m.value("state", "") == "code-needed"; });
            check(waiting.value("url", "") == url, "setup-token (" + mode + "): the link comes whole, and it wants the code");
            t.send({{"type", "login-code"}, {"ref", loginRef + 1}, {"assistant", "claude"}, {"code", secretCode}});
            return get("login", [&](const json &m) { return m.value("ref", 0) == loginRef && (m.value("state", "") == "done" || m.value("state", "") == "failed"); }, 8000);
        };
        fs::remove(bin + "/claude.statusenv");
        json ended = runSetup("ok", tokOk, 220);
        check(ended.value("state", "") == "done", "setup-token with a printed token: done");
        check(readFile(tokenFile) == tokOk + "\n" && mode(tokenFile) == 0600, "the recognized token is stored, mode 0600");
        const std::string size = readFile(bin + "/setup-token.size");
        check(size.size() >= 5 && size.find(" 1000") != std::string::npos, "its terminal is very wide: " + size);
        check(!claudeEntry(method("token", true)).empty() && fs::exists(markerFile), "account missing after the login: the fallback is active, the marker is back");
        const auto decided = waitLines(bin + "/claude.statusenv", 2);
        check(decided.size() >= 2 && decided[0] == "unset" && decided[1] == tokOk, "that check ran without the token, then with it");
        ended = runSetup("wrapped", tokWrapped, 230);
        check(ended.value("state", "") == "done" && readFile(tokenFile) == tokWrapped + "\n", "a link and a token wrapped at 80 columns are put together");
        ended = runSetup("none", tokFail, 240);
        check(ended.value("state", "") == "failed" && ended.value("error", "") == "token-not-recognized",
              "setup-token without a recognizable token: failed token-not-recognized");
        check(logged("login of claude failed: token-not-recognized"), "the log names token-not-recognized");
        check(readFile(tokenFile) == tokWrapped + "\n", "and the stored token stays as it was");
        ended = runSetup("fail", tokFail, 250);
        check(ended.value("state", "") == "failed" && ended.value("error", "") == "setup-token failed", "a failing setup-token: failed, whatever it printed");
        check(logged("login of claude failed: setup-token failed"), "the log names a failed setup-token");
        check(readFile(tokenFile) == tokWrapped + "\n", "no token is taken from a failed run");
        t.send({{"type", "login"}, {"ref", 260}, {"assistant", "claude"}, {"method", "carrier-pigeon"}});
        check(get("rejected", refIs(260)).value("reason", "") == "bad-method", "an unknown login method: bad-method");

        // E: logout drops file, marker and decision even when `claude auth logout` fails.
        writeFile(bin + "/logout.fail", "");
        t.send({{"type", "logout"}, {"ref", 270}, {"assistant", "claude"}});
        ended = get("logout", [](const json &m) { return m.value("state", "") != "running"; });
        check(ended.value("state", "") == "failed", "the failing logout reports failed");
        check(!fs::exists(tokenFile) && !fs::exists(markerFile), "and the token file and the marker are gone");
        fs::remove(bin + "/logout.fail");
        const json none = claudeEntry(method("none", false));
        check(!none.empty() && none.value("tokenStored", true) == false, "assistants: none, loggedIn false, no token stored");
        check(wrapperSaw("wtok5", inherited) == inherited, "without a file an inherited token is left alone");
        check(wrapperSaw("wtok6", "") == "unset", "and without one claude gets none");

        // The token reached nothing but the file and claude's environment.
        std::string everything = seen + readFile(bin + "/claude.calls") + readFile(bin + "/claude.args") + readFile(daemonLog);
        bool leaked = false;
        for (const std::string &secret : {tokSet, tokNew, tokStandby, tokOk, tokWrapped, tokFail, secretCode, std::string("sk-ant-oat01-")})
            leaked = leaked || everything.find(secret) != std::string::npos;
        check(!leaked, "no token and no login code in any event, claude argument or the daemon's log");
        check(seen.find("Opening browser") == std::string::npos && seen.find("OAuth token") == std::string::npos && seen.find("Store this") == std::string::npos,
              "setup-token's raw output never went to an app");
        t.drain();
        a.drain();
        fs::remove(bin + "/claude.args"); // the sessions above are not the ones later tests count
        fs::remove(bin + "/claude.env");
    }


    daemon.stop();
    return finish();
}
