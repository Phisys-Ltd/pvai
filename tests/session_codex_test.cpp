// Codex sessions through a fake app server: adopted TUI threads, new threads, models, modes, effort, reset
// credits, failed turns, subagents, approvals, questions, resume, stop, and a thread that stays detached
// across a restart of the daemon.
//
// usage: pvai-session-codex-test /path/to/pvai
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

    // ---- Codex: a TUI's thread is adopted, with its history and version.
    json tui = waitSession(a, "t-tui", [](const json &) { return true; });
    check(tui.value("assistant", "") == "codex" && !tui.value("detached", true), "a loaded thread becomes a session: " + tui.dump());
    check(sub(tui, "usage").value("version", json()) == "7.7.7", "usage.version is the app server's");
    {
        const json limits = sub(tui, "usage");
        check(limits.value("fiveHour", json()) == json({{"percent", 100}, {"resetsAt", 1797113492}})
                  && limits.value("sevenDay", json()) == json({{"percent", 47}, {"resetsAt", 1797663949}}),
              "usage.fiveHour/sevenDay from primary/secondary: " + limits.dump());
        check(limits.value("resets", json()) == json({{"available", 2},
                                                      {"credits", {{{"id", "RateLimitResetCredit_a"}, {"title", "Full reset (Weekly + 5 hr)"}, {"expiresAt", 1797112552}, {"status", "available"}},
                                                                   {{"id", "RateLimitResetCredit_b"}, {"title", "Full reset (Weekly + 5 hr)"}, {"expiresAt", nullptr}, {"status", "available"}}}}}),
              "usage.resets lists the credits: " + limits.dump());
    }
    a.send({{"type", "subscribe"}, {"session", "t-tui"}});
    json history = a.next("history");
    const json entries = history.value("entries", json::array());
    check(entries.size() == 1 && entries[0].value("text", "") == "earlier answer",
          "its history comes from thread/items/list");
    check(tui.value("stoppable", false), "a thread no pvai codex holds can be stopped");

    // Not logged in (`codex login status` said so): the start is refused before anything goes to the app server;
    // after the login it goes through, and the account's name (account/read, an email) is in assistants.
    {
        auto codexEntry = [](const json &message) {
            for (const auto &x : message.value("assistants", json::array()))
                if (x.value("name", "") == "codex")
                    return x;
            return json::object();
        };
        for (int i = 0; i < 40; ++i) {
            LineClient probe;
            probe.send(app());
            if (codexEntry(probe.next("welcome")).value("loggedIn", json()) == false)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        a.send({{"type", "start"}, {"ref", 1100}, {"assistant", "codex"}, {"cwd", project}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 1100; }).value("reason", "") == "not-logged-in",
              "codex without a login: rejected not-logged-in");
        check(codex.call("thread/start", {}, 300).is_null(), "and no thread/start went to the app server");
        // The login runs in the app server: a link and code from account/login/start, done after
        // account/login/completed and an account/read that shows the account.
        a.send({{"type", "login"}, {"ref", 1101}, {"assistant", "codex"}});
        const json waiting = a.next("login", [](const json &m) { return m.value("ref", 0) == 1101 && !m.value("code", json()).is_null(); }, 6000);
        check(waiting.value("state", "") == "waiting" && waiting.value("url", "") == "https://auth.openai.com/codex/device"
                  && waiting.value("code", "") == "ABCD-12345",
              "codex login: link and code from the app server: " + waiting.dump());
        check(!codex.call("account/login/start", [](const json &p) { return p.value("type", "") == "chatgptDeviceCode"; }).is_null(),
              "account/login/start with chatgptDeviceCode");
        check(a.next("login", [](const json &m) { return m.value("ref", 0) == 1101 && m.value("state", "") == "done"; }, 6000).value("state", "") == "done",
              "the codex login goes through");
        const json named = a.next("assistants", [&](const json &m) {
            const json c = codexEntry(m);
            return c.value("loggedIn", json()) == true && c.value("account", json()) == "codex.user@example.com";
        }, 6000);
        check(!named.empty(), "assistants: codex loggedIn true, account the email from account/read");
        check(!codexEntry(named).dump().empty() && codexEntry(named).dump().find("token") == std::string::npos, "and no token in it");
    }

    // A new thread: prompt, turn, spoken answer.
    a.send({{"type", "start"}, {"ref", 2}, {"assistant", "codex"}, {"cwd", project}, {"label", "neu"}, {"args", {"-m", "gpt-test"}}});
    json started = a.next("started");
    check(started.value("session", "") == "t-new", "codex start: " + started.dump());
    check(!codex.call("thread/start", [](const json &p) { return p.value("model", "") == "gpt-test"; }).is_null(), "the model goes to thread/start");
    json fresh = waitSession(a, "t-new", [](const json &s) { return s.value("label", "") == "neu"; });
    check(fresh.value("detached", false), "a started thread is detached and labelled");
    check(fresh.value("mode", "") == "auto" && sub(fresh, "usage").value("model", "") == "gpt-test",
          "on-request with a workspace-write sandbox is Auto, the model from thread/start: " + fresh.dump());
    a.send({{"type", "mode"}, {"ref", 59}, {"session", "t-new"}, {"mode", "never"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 59; }).value("reason", "") == "unknown-mode",
          "the old approval-only modes are gone");
    a.send({{"type", "mode"}, {"ref", 60}, {"session", "t-new"}, {"mode", "full-access"}});
    const json codexMode = a.next("mode", [](const json &m) { return m.value("ref", 0) == 60; });
    check(codexMode.value("state", "") == "done" && codexMode.value("mode", "") == "full-access", "a Codex mode is set: " + codexMode.dump());
    a.send({{"type", "model"}, {"ref", 61}, {"session", "t-new"}, {"model", "gpt-other"}});
    const json codexModel = a.next("model", [](const json &m) { return m.value("ref", 0) == 61; });
    check(codexModel.value("state", "") == "done" && codexModel.value("model", "") == "gpt-other", "a Codex model is set: " + codexModel.dump());
    a.send({{"type", "model"}, {"ref", 62}, {"session", "t-new"}, {"model", "gpt other; rm"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 62; }).value("reason", "") == "bad-model", "a bad model name");
    check(fresh.value("effort", json()) == "medium", "Session.effort from thread/start: " + fresh.dump());
    a.send({{"type", "effort"}, {"ref", 63}, {"session", "t-new"}, {"effort", "high"}});
    const json codexEffort = a.next("effort", [](const json &m) { return m.value("ref", 0) == 63; });
    check(codexEffort.value("state", "") == "done" && codexEffort.value("effort", "") == "high", "a Codex effort is set: " + codexEffort.dump());
    check(!waitSession(a, "t-new", [](const json &s) { return s.value("effort", json()) == "high"; }).empty(), "and Session.effort follows");
    a.send({{"type", "effort"}, {"ref", 64}, {"session", "t-new"}, {"effort", "max"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 64; }).value("reason", "") == "bad-effort", "an effort Codex does not list");
    // Redeem a reset credit: consume with a key, the outcome, then the limits are read again.
    check(welcome.value("usageReset", false), "welcome.usageReset");
    a.send({{"type", "usageReset"}, {"ref", 65}, {"session", "t-new"}, {"creditId", "RateLimitResetCredit_a"}});
    const json after = a.next("usage", [](const json &m) {
        const json resets = sub(sub(m, "usage"), "resets");
        return m.value("session", "") == "t-new" && resets.value("available", 0) == 1;
    });
    check(sub(sub(after, "usage"), "fiveHour").value("percent", -1) == 0 && sub(sub(after, "usage"), "sevenDay").value("percent", -1) == 0
              && sub(sub(after, "usage"), "resets").value("credits", json::array()).size() == 1,
          "the limits are read again, a usage update follows; windows go by length: " + after.dump());
    const json redeemed = a.next("usageReset", [](const json &m) { return m.value("ref", 0) == 65; });
    check(redeemed.value("state", "") == "done" && redeemed.value("outcome", "") == "reset", "a redeem reports reset: " + redeemed.dump());
    check(!codex.call("account/rateLimitResetCredit/consume", [](const json &p) {
              return p.value("creditId", "") == "RateLimitResetCredit_a" && p.value("idempotencyKey", "").size() == 36;
          }).is_null(),
          "as consume with the credit and a uuid key");
    codex.consumeOutcome = "noCredit";
    a.send({{"type", "usageReset"}, {"ref", 66}, {"session", "t-new"}});
    const json none = a.next("usageReset", [](const json &m) { return m.value("ref", 0) == 66; });
    check(none.value("state", "") == "done" && none.value("outcome", "") == "noCredit", "noCredit is passed through: " + none.dump());
    a.send({{"type", "usageReset"}, {"ref", 67}, {"session", "no-such"}});
    check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 67; }).value("reason", "") == "unknown-session", "an unknown session");
    a.send({{"type", "prompt"}, {"ref", 3}, {"session", "t-new"}, {"text", "hello"}});
    check(a.next("accepted").value("delivery", "") == "typed", "the prompt goes in");
    check(!codex.call("turn/start", [](const json &p) {
              return p.dump().find("hello") != std::string::npos && p.value("approvalPolicy", "") == "never"
                  && p.value("sandboxPolicy", json()) == json({{"type", "dangerFullAccess"}}) && p.value("model", "") == "gpt-other"
                  && p.value("effort", "") == "high";
          }).is_null(),
          "as turn/start, with approval policy and sandbox of the mode, the model and the effort");
    codex.send({{"method", "model/rerouted"},
                {"params", {{"threadId", "t-new"}, {"turnId", "u1"}, {"fromModel", "gpt-other"}, {"toModel", "gpt-small"}, {"reason", "highRiskCyberActivity"}}}});
    const json rerouted = a.next("attention", [](const json &m) { return m.value("kind", "") == "model"; });
    check(rerouted.value("text", "").find("gpt-small") != std::string::npos, "Codex rerouting the model is an attention: " + rerouted.dump());
    check(!waitSession(a, "t-new", [](const json &s) { return sub(s, "usage").value("model", "") == "gpt-small"; }).empty(), "and usage.model follows");
    codex.send({{"method", "thread/settings/updated"},
                {"params", {{"threadId", "t-new"}, {"threadSettings", {{"approvalPolicy", "on-request"}, {"sandboxPolicy", {{"type", "readOnly"}}}, {"model", "gpt-small"}, {"effort", "low"}}}}}});
    check(!waitSession(a, "t-new", [](const json &s) { return s.value("mode", "") == "read-only" && s.value("effort", json()) == "low"; }).empty(),
          "settings updates move the mode and the effort");
    codex.send({{"method", "turn/started"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u1"}}}}}});
    codex.send({{"method", "item/completed"},
                {"params", {{"threadId", "t-new"}, {"item", {{"type", "agentMessage"}, {"id", "i2"}, {"text", "Answer.\n\xF0\x9F\x94\x8A Spoken."}}}}}});
    codex.send({{"method", "turn/completed"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u1"}, {"status", "completed"}}}}}});
    json say = a.next("say", [](const json &m) { return m.value("session", "") == "t-new"; });
    check(say.value("text", "") == "Spoken." && say.value("voice", false), "the turn's 🔊 line is said, voice=true though the prompt was typed: " + say.dump());

    // Uploaded files (PROTOCOL.md, "Files"): a picture goes in as a localImage item, any other file as a path
    // after the text; only files of the session's own inbox are taken.
    {
        const std::string inbox = realHome + "/.cache/pvai/inbox/t-new";
        writeFile(inbox + "/20261116-101530-shot.PNG", "png");
        writeFile(inbox + "/20261116-101530-notes.txt", "notes");
        a.drain();
        a.send({{"type", "prompt"}, {"ref", 300}, {"session", "t-new"}, {"text", "see"},
                {"files", {inbox + "/20261116-101530-shot.PNG", inbox + "/20261116-101530-notes.txt"}}});
        check(a.next("accepted", [](const json &m) { return m.value("ref", 0) == 300; }).value("delivery", "") == "typed",
              "codex: a prompt with files is accepted");
        const json turn = codex.call("turn/start", [&](const json &p) { return p.dump().find("localImage") != std::string::npos; });
        const json input = turn.value("params", json::object()).value("input", json::array());
        check(input == json::array({{{"type", "text"}, {"text", "see\n\n" + inbox + "/20261116-101530-notes.txt"}, {"text_elements", json::array()}},
                                    {{"type", "localImage"}, {"path", inbox + "/20261116-101530-shot.PNG"}}}),
              "codex: turn/start has the text with the other file's path and a localImage item: " + input.dump());
        codex.send({{"method", "turn/started"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u9"}}}}}});
        codex.send({{"method", "turn/completed"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u9"}, {"status", "completed"}}}}}});
        check(!waitSession(a, "t-new", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "codex: idle again after it");
        a.send({{"type", "prompt"}, {"ref", 301}, {"session", "t-new"}, {"text", "x"}, {"files", {"/etc/passwd"}}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 301; }).value("reason", "") == "bad-file",
              "codex: a file outside the inbox is bad-file");
    }

    // Failed turns are visible: a text entry, `say`, and for a login problem the "login" attention, once per incident.
    {
        a.drain();
        const std::string modelText = "Codex: The 'gpt-6.1-sol' model is not supported when using Codex with a ChatGPT account.";
        auto textsOf = [&]() {
            a.send({{"type", "subscribe"}, {"session", "t-new"}});
            const json h = a.next("history", [](const json &m) { return m.value("session", "") == "t-new"; });
            std::vector<std::string> out;
            for (const auto &e : h.value("entries", json::array()))
                if (e.value("kind", "") == "text" || e.value("kind", "") == "prompt")
                    out.push_back(e.value("kind", "") + ":" + e.value("text", ""));
            return out;
        };
        auto count = [&](const std::vector<std::string> &all, const std::string &what) { return std::count(all.begin(), all.end(), what); };
        auto prompt = [&](int ref, const std::string &text) {
            a.send({{"type", "prompt"}, {"ref", ref}, {"session", "t-new"}, {"text", text}});
            return !a.next("accepted", [&](const json &m) { return m.value("ref", 0) == ref; }).empty();
        };
        // Everything the app hears about t-new for `ms`: the says and the login attentions among it.
        struct Heard {
            std::vector<std::string> says;
            int logins = 0;
            std::string state; // the last state of the session in a `sessions` list
            json retry = "unseen"; // its last `retry` there
        };
        auto gather = [&](int ms) {
            Heard heard;
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
            for (;;) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
                if (left <= 0)
                    return heard;
                const json m = a.next(static_cast<int>(left));
                if (m.empty())
                    return heard;
                if (m.value("type", "") == "sessions") {
                    if (const json s = sessionIn(m, "t-new"); !s.empty())
                    {
                        heard.state = s.value("state", "");
                        heard.retry = s.contains("retry") ? s["retry"] : json("missing");
                    }
                    continue;
                }
                if (m.value("session", "") != "t-new")
                    continue;
                if (m.value("type", "") == "say")
                    heard.says.push_back(m.value("text", ""));
                else if (m.value("type", "") == "attention" && m.value("kind", "") == "login")
                    ++heard.logins;
            }
        };
        const std::string loginText = "Codex is not logged in.";

        // A turn/start the app server refuses: the prompt and the reason are in the history, an ordinary error.
        codex.rejectTurn = 1;
        check(prompt(300, "model refused"), "a prompt goes to turn/start");
        Heard heard = gather(1200);
        check(heard.says == std::vector<std::string>{modelText}, "a rejected turn/start is said, whole: " + (heard.says.empty() ? "" : heard.says[0]));
        check(heard.logins == 0, "a model the account may not use is no login problem");
        check(heard.state == "idle", "and the session is idle again, not stuck: " + heard.state);
        auto texts = textsOf();
        check(count(texts, "prompt:model refused") == 1 && count(texts, "text:" + modelText) == 1, "prompt and reason are in the history");
        codex.rejectTurn = 0;

        // turn/completed with an error and no answer: the same, one entry.
        check(prompt(301, "fails at the end"), "next prompt");
        codex.send({{"method", "turn/started"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u20"}}}}}});
        codex.send({{"method", "turn/completed"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u20"}, {"status", "failed"},
                    {"error", {{"message", "The 'gpt-6.1-sol' model is not supported when using Codex with a ChatGPT account."},
                               {"codexErrorInfo", "modelNotFound"}}}}}}}});
        heard = gather(1200);
        check(heard.says == std::vector<std::string>{modelText} && heard.logins == 0, "turn/completed with an error: said, not a login problem");
        check(heard.state == "idle", "and idle: " + heard.state);
        texts = textsOf();
        check(count(texts, "text:" + modelText) == 2, "one more entry in the history");

        // An `error` that is a retry says nothing; the last one ends the turn (no turn/completed follows), a
        // login problem: entry, say, attention. The turn/completed that may follow adds nothing.
        const json authInfo = {{"httpConnectionFailed", {{"httpStatusCode", 401}}}};
        check(prompt(3020, "retry me"), "a prompt to retry");
        codex.send({{"method", "turn/started"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u20r"}}}}}});
        codex.send({{"method", "error"}, {"params", {{"threadId", "t-new"}, {"turnId", "u20r"}, {"willRetry", true},
                    {"error", {{"message", "Reconnecting... 2/5"}, {"codexErrorInfo", {{"responseStreamDisconnected", {{"httpStatusCode", 401}}}}}}}}}});
        heard = gather(500);
        check(heard.retry == json({{"attempt", 2}, {"of", 5}, {"status", 401}, {"text", "Reconnecting... 2/5"}}),
              "a retrying error sets retry (no `at`: Codex sends no delay): " + heard.retry.dump());
        // An answer delta ends it; a second retry sets it again, turn/completed ends that.
        codex.send({{"method", "item/agentMessage/delta"}, {"params", {{"threadId", "t-new"}, {"turnId", "u20r"}, {"itemId", "i1"}, {"delta", "x"}}}});
        heard = gather(500);
        check(heard.retry.is_null(), "an answer delta clears retry: " + heard.retry.dump());
        codex.send({{"method", "error"}, {"params", {{"threadId", "t-new"}, {"turnId", "u20r"}, {"willRetry", true},
                    {"error", {{"message", "Reconnecting... 3/5"}, {"additionalDetails", "exceeded retry limit, last status: 429 Too Many Requests"},
                               {"codexErrorInfo", {{"responseStreamDisconnected", {{"httpStatusCode", 429}}}}}}}}}});
        heard = gather(500);
        check(heard.retry == json({{"attempt", 3}, {"of", 5}, {"status", 429}, {"text", "exceeded retry limit, last status: 429 Too Many Requests"}}),
              "retry again, with the provider's text: " + heard.retry.dump());
        codex.send({{"method", "turn/completed"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u20r"}, {"status", "interrupted"}}}}}});
        heard = gather(600);
        check(heard.retry.is_null(), "turn/completed clears retry: " + heard.retry.dump());
        check(prompt(302, "login lost"), "next prompt");
        codex.send({{"method", "turn/started"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u21"}}}}}});
        codex.send({{"method", "error"}, {"params", {{"threadId", "t-new"}, {"turnId", "u21"}, {"willRetry", true},
                    {"error", {{"message", "Reconnecting... 2/5"}, {"codexErrorInfo", {{"responseStreamDisconnected", {{"httpStatusCode", 401}}}}}}}}}});
        heard = gather(500);
        check(heard.says.empty() && heard.logins == 0, "a retrying error says nothing");
        codex.send({{"method", "error"}, {"params", {{"threadId", "t-new"}, {"turnId", "u21"}, {"willRetry", false},
                    {"error", {{"message", "unexpected status 401 Unauthorized: Missing bearer"}, {"codexErrorInfo", authInfo}}}}}});
        heard = gather(1000);
        check(heard.says == std::vector<std::string>{loginText} && heard.logins == 1, "the last error is said, and it is the login attention (a 401)");
        check(heard.state == "idle", "the turn is over without a turn/completed: " + heard.state);
        codex.send({{"method", "turn/completed"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u21"}, {"status", "failed"},
                    {"error", {{"message", "unexpected status 401 Unauthorized: Missing bearer"}, {"codexErrorInfo", authInfo}}}}}}}});
        heard = gather(600);
        check(heard.says.empty() && heard.logins == 0, "the turn/completed after it adds no second say");
        texts = textsOf();
        check(count(texts, "text:" + loginText) == 1, "nor a second entry");

        // The same incident again: no second attention. A turn that works re-arms it.
        check(prompt(303, "still lost"), "again");
        codex.send({{"method", "turn/started"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u22"}}}}}});
        codex.send({{"method", "turn/completed"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u22"}, {"status", "failed"},
                    {"error", {{"message", "401"}, {"codexErrorInfo", "unauthorized"}}}}}}}});
        heard = gather(1000);
        check(heard.says == std::vector<std::string>{loginText} && heard.logins == 0, "the same incident: said again, no second attention");
        check(heard.state == "idle", "idle: " + heard.state);
        check(prompt(304, "works"), "a working turn");
        codex.send({{"method", "turn/started"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u23"}}}}}});
        codex.send({{"method", "item/completed"}, {"params", {{"threadId", "t-new"}, {"item", {{"type", "agentMessage"}, {"id", "i23"}, {"text", "Fine."}}}}}});
        codex.send({{"method", "turn/completed"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u23"}, {"status", "completed"}}}}}});
        heard = gather(800);
        check(heard.says == std::vector<std::string>{"Fine."} && heard.state == "idle", "it is said as usual: " + heard.state);
        codex.rejectTurn = 2;
        check(prompt(305, "lost again"), "and the login is lost again");
        heard = gather(1000);
        check(heard.logins == 1 && heard.says == std::vector<std::string>{loginText}, "a rejected turn/start with a 401: login attention again, after the working turn");
        check(heard.state == "idle", "idle: " + heard.state);
        codex.rejectTurn = 0;
        a.drain();

        // A turn/start swallowed by a turn that ended: the answer names the ended turn, no turn/started comes.
        codex.turnAnswerId = "u30";
        codex.answerWithTurn = true;
        check(prompt(310, "limit"), "swallow: a prompt");
        codex.send({{"method", "turn/started"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u30"}}}}}});
        codex.send({{"method", "error"}, {"params", {{"threadId", "t-new"}, {"turnId", "u30"}, {"willRetry", false},
                    {"error", {{"message", "usage limit"}}}}}});
        heard = gather(500);
        check(heard.state == "idle", "swallow: the failed turn is over: " + heard.state);
        check(prompt(311, "into the ended turn"), "swallow: the next prompt goes in");
        heard = gather(800);
        check(heard.state == "idle", "swallow: its turn/start answered with the ended turn, no turn/started: idle again: " + heard.state);
        codex.answerWithTurn = false;
        a.drain();

        // An idle status after the answered turn/start clears busy.
        check(prompt(312, "answered but idle"), "idle status: a prompt");
        heard = gather(400);
        check(heard.state == "busy", "idle status: busy while the turn runs on: " + heard.state);
        codex.send({{"method", "thread/status/changed"}, {"params", {{"threadId", "t-new"}, {"status", {{"type", "idle"}}}}}});
        heard = gather(600);
        check(heard.state == "idle", "idle status: Codex says idle after the answer, so the session is: " + heard.state);

        // The stop button with nothing to stop but a busy state.
        codex.holdTurn = true;
        check(prompt(313, "never answered"), "interrupt: a prompt whose turn/start is never answered");
        heard = gather(300);
        check(heard.state == "busy", "interrupt: busy: " + heard.state);
        a.send({{"type", "interrupt"}, {"ref", 314}, {"session", "t-new"}});
        heard = gather(600);
        check(heard.state == "idle", "interrupt: no turn id, the stop button unsticks it: " + heard.state);
        codex.holdTurn = false;
        a.drain();
    }

    // A subagent thread of it: listed while active, gone when idle.
    codex.kidActive = true;
    codex.send({{"method", "thread/started"}, {"params", {{"thread", codex.kid()}}}});
    auto agents = [](const json &s) {
        return s.contains("subagents") && s["subagents"].is_array() ? s["subagents"] : json(nullptr);
    };
    fresh = waitSession(a, "t-new", [&](const json &s) { return agents(s).size() == 1; });
    check(!fresh.empty() && agents(fresh)[0] == json({{"id", "t-kid"}, {"type", "explorer"}, {"description", "Look around the repo"},
                                                       {"name", "Hume"}, {"background", true}, {"startedAt", 1793000000}, {"state", "running"}}),
          "an active subagent thread is listed under its parent: " + fresh.dump());
    check(waitSession(a, "t-kid", [](const json &) { return true; }, 500).empty(), "and is no session of its own");
    codex.kidActive = false;
    codex.send({{"method", "thread/status/changed"}, {"params", {{"threadId", "t-kid"}, {"status", {{"type", "idle"}}}}}});
    check(!waitSession(a, "t-new", [&](const json &s) { return agents(s).size() == 1 && agents(s)[0].value("state", "") == "finished"; }).empty(),
          "an idle one stays listed as finished");

    // Subagent results while the parent is idle: pvai starts one turn for them ("[pvai] ..." input, origin pvai).
    // The rule (CodexSession::childDone): finished while a turn runs = consumed, nothing starts; finished while idle
    // = one turn for all finished children; the continuation's own end starts nothing.
    auto pvaiStarts = [&]() {
        std::set<std::string> texts;
        codex.received([&](const json &m) {
            if (m.value("method", "") == "turn/start" && m.value("params", json()).value("threadId", "") == "t-new") {
                const json input = m["params"].value("input", json::array());
                if (input.is_array() && !input.empty() && input[0].value("text", "").rfind("[pvai] ", 0) == 0)
                    texts.insert(input[0].value("text", ""));
            }
            return false;
        }, 60);
        return texts;
    };
    auto kidStart = [&](const std::string &id, const std::string &name) {
        json kid = codex.kid();
        kid["id"] = id;
        kid["agentNickname"] = name;
        kid["status"] = {{"type", "active"}};
        codex.send({{"method", "thread/started"}, {"params", {{"thread", kid}}}});
    };
    auto kidIdle = [&](const std::string &id) {
        codex.send({{"method", "thread/status/changed"}, {"params", {{"threadId", id}, {"status", {{"type", "idle"}}}}}});
    };
    auto runTurn = [&](const std::string &turn, const std::string &userText) {
        codex.send({{"method", "turn/started"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", turn}}}}}});
        if (!userText.empty())
            codex.send({{"method", "item/completed"}, {"params", {{"threadId", "t-new"}, {"item", {{"type", "userMessage"}, {"id", turn + "m"},
                         {"content", json::array({{{"type", "text"}, {"text", userText}}})}}}}}});
    };
    auto endTurn = [&](const std::string &turn) {
        codex.send({{"method", "turn/completed"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", turn}, {"status", "completed"}}}}}});
    };
    {
        // The first finish (t-kid, Hume) already started one turn.
        std::set<std::string> seen;
        for (int i = 0; i < 40 && seen.empty(); ++i)
            seen = pvaiStarts();
        check(seen == std::set<std::string>{"[pvai] Subagent Hume finished. Its result is in your context; continue with it."},
              "a child finished while the parent is idle: exactly one continuation turn/start");
        runTurn("c1", "[pvai] Subagent Hume finished. Its result is in your context; continue with it.");
        json hist;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        a.drain();
        a.send({{"type", "subscribe"}, {"session", "t-new"}});
        hist = a.next("history");
        bool origin = false;
        for (const auto &e : hist.value("entries", json::array()))
            if (e.value("kind", "") == "prompt" && e.value("text", "").rfind("[pvai] ", 0) == 0 && e.value("from", "") == "pvai")
                origin = true;
        check(origin, "the continuation's prompt entry carries from: pvai: " + hist.dump());
        endTurn("c1");
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        check(pvaiStarts() == seen, "the continuation's own end starts no further turn");

        // A child that finishes while a turn of the parent runs is consumed by it: nothing starts later.
        kidStart("t-k2", "Ada");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        runTurn("o1", "owner prompt");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        kidIdle("t-k2");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        endTurn("o1");
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        check(pvaiStarts() == seen, "a child that finished during a running turn is consumed by it: no extra turn");

        // Two children finish while the parent is idle but shows an async question (no turn may start under an
        // open dialog): when the owner closes the card, one turn names both.
        kidStart("t-k4", "Cy");
        kidStart("t-k5", "Di");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        codex.send({{"method", "item/completed"},
                    {"params", {{"threadId", "t-new"}, {"item", {{"type", "agentMessage"}, {"id", "mq"}, {"phase", "final_answer"}, {"delivery", "async"},
                                {"text", "Which?"}, {"questions", json::array({{{"title", "Which?"}, {"options", json::array({"a", "b"})}}})}}}}}});
        check(a.next("attention").value("kind", "") == "question", "the async question card is open");
        kidIdle("t-k4");
        kidIdle("t-k5");
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        check(pvaiStarts() == seen, "no continuation under an open dialog");
        a.send({{"type", "answer"}, {"ref", 3900}, {"session", "t-new"}, {"choice", "deny"}});
        std::set<std::string> after = seen;
        for (int i = 0; i < 40 && after == seen; ++i)
            after = pvaiStarts();
        std::string both;
        for (const auto &t : after)
            if (!seen.count(t))
                both = t;
        check(after.size() == 2 && both == "[pvai] Subagents Cy, Di finished. Their results are in your context; continue with them.",
              "two children finished while idle: one turn for both: " + both);
        runTurn("c2", both);
        endTurn("c2");
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        check(pvaiStarts().size() == 2, "and the end of that turn starts no third");
        // Children listed finished leave the list when the parent's next turn ended.
        json left = "unseen";
        for (int i = 0; i < 20 && left != json::array(); ++i) {
            LineClient b;
            b.send(app());
            left = agents(sessionIn(b.next("sessions", {}, 1000), "t-new"));
            if (left != json::array())
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        check(left == json::array(), "finished subagents leave the list after the parent's turn ended: " + left.dump());
    }

    // v2 children come in no thread/started: a later rescan finds them, or the parent's spawnAgent item names them.
    {
        auto count = [&](const std::string &name) {
            int n = 0;
            const std::string want = "[pvai] Subagent " + name + " finished.";
            for (const auto &t : pvaiStarts())
                if (t.rfind(want, 0) == 0)
                    ++n;
            return n;
        };
        auto waitStart = [&](const std::string &name) {
            for (int i = 0; i < 100 && !count(name); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            return count(name);
        };
        auto settle = [&](const std::string &turn, const std::string &name) {
            runTurn(turn, "[pvai] Subagent " + name + " finished. Its result is in your context; continue with it.");
            endTurn(turn);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
        };
        // Spawn item: the parent's turn names the child; it finishes after the turn ended: one continuation.
        codex.loadKid("t-v2s", "Sam", true, false);
        runTurn("sp1", "spawn");
        const json spawn = {{"type", "collabAgentToolCall"}, {"id", "sp"}, {"tool", "spawnAgent"}, {"status", "inProgress"}, {"prompt", "Find the bug."},
                            {"senderThreadId", "t-new"}, {"receiverThreadIds", json::array()}, {"agentsStates", json::object()}};
        codex.send({{"method", "item/started"}, {"params", {{"threadId", "t-new"}, {"item", spawn}}}});
        json done = spawn;
        done["status"] = "completed";
        done["receiverThreadIds"] = json::array({"t-v2s"});
        done["agentsStates"] = {{"t-v2s", {{"status", "running"}, {"message", nullptr}}}};
        codex.send({{"method", "item/completed"}, {"params", {{"threadId", "t-new"}, {"item", done}}}});
        check(!codex.call("thread/resume", [](const json &p) { return p.value("threadId", "") == "t-v2s"; }).empty(),
              "a spawnAgent item: the child thread is resumed (subscribed)");
        {
            // In the history like Claude Code's Agent tool: the task, then the answers a wait reports.
            const json wait = {{"type", "collabAgentToolCall"}, {"id", "wt"}, {"tool", "wait"}, {"status", "completed"},
                               {"senderThreadId", "t-new"}, {"receiverThreadIds", json::array({"t-v2s", "t-v2x"})},
                               {"agentsStates", {{"t-v2s", {{"status", "completed"}, {"message", "It is in a.cpp."}}},
                                                 {"t-v2x", {{"status", "running"}, {"message", nullptr}}}}}};
            codex.send({{"method", "item/completed"}, {"params", {{"threadId", "t-new"}, {"item", wait}}}});
            std::string seen;
            json calls;
            for (int i = 0; i < 20 && seen.find("result:Agent") == std::string::npos; ++i) {
                LineClient b;
                b.send(app());
                b.send({{"type", "subscribe"}, {"session", "t-new"}});
                seen.clear();
                calls = json::array();
                for (const auto &e : b.next("history", [](const json &m) { return m.value("session", "") == "t-new"; }).value("entries", json::array()))
                    if (e.value("id", "") == "sp" || e.value("id", "") == "wt" || e.value("id", "") == "wt:result") {
                        seen += e.value("kind", "") + ":" + e.value("tool", "") + ":" + e.value("text", "") + "|";
                        calls.push_back(e.value("call", ""));
                    }
                if (seen.find("result:Agent") == std::string::npos)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            check(seen == "tool:Agent:Find the bug.|tool:Agent:wait|result:Agent:It is in a.cpp.|",
                  "a subagent's task and answer are in the history: " + seen);
            check(calls == json({"sp", "wt", "wt"}), "tool and result share the item's id as call: " + calls.dump());
        }
        endTurn("sp1");
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        check(count("Sam") == 0, "a running child starts nothing");
        codex.setKidActive("t-v2s", false);
        kidIdle("t-v2s");
        check(waitStart("Sam") == 1, "spawn item: the child finishes while the parent is idle: one continuation");
        settle("c3", "Sam");
        check(count("Sam") == 1, "and no second one");
        codex.unload("t-v2s");

        // A rescan finds children no thread/started told of: one that is finished already, one still working.
        codex.loadKid("t-v2f", "Fox", false);
        codex.loadKid("t-v2a", "Eve", true);
        check(waitStart("Fox") == 1, "rescan: a new child found finished while the parent is idle: one continuation");
        check(count("Eve") == 0, "rescan: a child found working starts nothing yet");
        settle("c4", "Fox");
        codex.setKidActive("t-v2a", false);
        kidIdle("t-v2a");
        check(waitStart("Eve") == 1, "rescan: the child found working finishes while idle: one continuation");
        settle("c5", "Eve");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(count("Fox") == 1 && count("Eve") == 1 && count("Sam") == 1, "no double triggers");
        codex.unload("t-v2f");
        codex.unload("t-v2a");
    }

    // An approval, answered from the app; then an interrupt.
    codex.send({{"id", 99}, {"method", "item/commandExecution/requestApproval"}, {"params", {{"threadId", "t-new"}, {"command", "ls"}}}});
    json attention = a.next("attention");
    check(attention.value("kind", "") == "permission" && attention.value("text", "") == "ls", "an approval asks the owner");
    check(!waitSession(a, "t-new", [](const json &s) {
              return s.value("dialogInfo", json()) == json({{"tool", "shell"}, {"text", "ls"}, {"message", nullptr}});
          }).empty(), "dialogInfo names the command");
    a.send({{"type", "answer"}, {"ref", 4}, {"session", "t-new"}, {"choice", "allow"}});
    check(!a.next("answered").empty(), "answered");
    check(!codex.received([](const json &m) { return m.value("id", json()) == 99 && m.value("result", json()).value("decision", "") == "accept"; }).is_null(),
          "allow is accept");
    // Several approvals at once: shown one at a time, none lost; a request
    // nobody here can answer gets an error reply at once.
    codex.send({{"id", 97}, {"method", "item/commandExecution/requestApproval"}, {"params", {{"threadId", "t-new"}, {"command", "pwd"}}}});
    check(a.next("attention").value("text", "") == "pwd", "a second approval round: the first is shown");
    codex.send({{"id", 96}, {"method", "item/commandExecution/requestApproval"}, {"params", {{"threadId", "t-new"}, {"command", "whoami"}}}});
    codex.send({{"id", 95}, {"method", "item/commandExecution/requestApproval"}, {"params", {{"threadId", "t-new"}, {"command", "date"}}}});
    codex.send({{"id", 94}, {"method", "item/tool/call"}, {"params", {{"threadId", "t-new"}, {"tool", "x"}}}});
    check(!codex.received([](const json &m) { return m.value("id", json()) == 94 && m.value("error", json()).value("code", 0) == -32601; }).is_null(),
          "a request of an unknown method is answered with -32601");
    check(codex.received([](const json &m) { return m.value("id", json()) == 96 && m.contains("result"); }, 400).is_null(),
          "a waiting approval is not answered yet");
    a.send({{"type", "answer"}, {"ref", 40}, {"session", "t-new"}, {"choice", "allow"}});
    check(a.next("attention").value("text", "") == "whoami", "the next waiting one comes up when the first is answered");
    check(!codex.received([](const json &m) { return m.value("id", json()) == 97 && m.value("result", json()).value("decision", "") == "accept"; }).is_null(),
          "the first is answered accept");
    codex.send({{"method", "serverRequest/resolved"}, {"params", {{"threadId", "t-new"}, {"requestId", 95}}}});
    a.send({{"type", "answer"}, {"ref", 42}, {"session", "t-new"}, {"choice", "allow"}});
    check(!codex.received([](const json &m) { return m.value("id", json()) == 96 && m.value("result", json()).value("decision", "") == "accept"; }).is_null(),
          "the second is answered accept");
    check(!waitSession(a, "t-new", [](const json &s) { return s.value("state", "") == "busy"; }).empty(),
          "one resolved elsewhere while it waited is gone: the session is busy again");
    a.drain();
    codex.send({{"method", "item/started"},
                {"params", {{"threadId", "t-new"}, {"item", {{"type", "fileChange"}, {"id", "f1"}, {"changes", {{{"path", "/tmp/a.txt"}}, {{"path", "/tmp/b.txt"}}}}}}}}});
    codex.send({{"id", 98}, {"method", "item/fileChange/requestApproval"},
                {"params", {{"threadId", "t-new"}, {"itemId", "f1"}, {"reason", "needs write access"}}}});
    check(!waitSession(a, "t-new", [](const json &s) {
              return s.value("dialogInfo", json()) == json({{"tool", "edit"}, {"text", "/tmp/a.txt\n/tmp/b.txt"}, {"message", "needs write access"}});
          }).empty(), "a patch's dialogInfo names its files");
    a.send({{"type", "answer"}, {"ref", 41}, {"session", "t-new"}, {"choice", "allow"}});
    check(!a.next("answered").empty(), "answered too");

    // Questions of the model. Blocking: option picks and own text by question id.
    {
        auto asked = [](const json &q) {
            return json{{"threadId", "t-new"}, {"itemId", "q1"}, {"isBlocking", true}, {"turnId", "u1"}, {"questions", q}};
        };
        const json two = {{{"id", "city"}, {"header", "City"}, {"question", "Which city?"}, {"isOther", false},
                           {"options", {{{"label", "Bern"}, {"description", "capital"}}, {{"label", "Zurich"}, {"description", ""}}}}},
                          {{"id", "fruit"}, {"header", "Fruit"}, {"question", "Which fruit?"}, {"isOther", true},
                           {"options", {{{"label", "Apple"}, {"description", "red"}}, {{"label", "Kiwi"}, {"description", "green"}}}}}};
        auto answered = [&](int id) {
            return codex.received([id](const json &m) { return m.value("id", json()) == id && m.contains("result"); });
        };
        codex.send({{"id", 201}, {"method", "item/tool/requestUserInput"}, {"params", asked(two)}});
        check(a.next("attention").value("kind", "") == "question", "a blocking question raises attention");
        json card = waitSession(a, "t-new", [](const json &s) { return s.value("dialog", json()) == "question" && s.value("state", "") == "waiting"; });
        const json info = card.value("dialogInfo", json());
        check(!card.empty() && info.value("current", -1) == 0 && info["questions"].size() == 2 && !info.contains("async")
                  && info["questions"][0]["question"] == "Which city?" && info["questions"][0]["header"] == "City"
                  && info["questions"][0]["multiSelect"] == false
                  && info["questions"][0]["options"][0] == json({{"label", "Bern"}, {"description", "capital"}}),
              "a blocking question's dialogInfo has Claude's shape: " + info.dump());
        a.send({{"type", "answer"}, {"ref", 210}, {"session", "t-new"}, {"choice", "option:3"}});
        check(a.next("rejected").value("reason", "") == "bad-choice", "an option out of range is bad-choice");
        a.send({{"type", "answer"}, {"ref", 211}, {"session", "t-new"}, {"choice", "text:Basel"}});
        check(a.next("rejected").value("reason", "") == "not-supported", "own text where the schema has no isOther is not-supported");
        a.send({{"type", "answer"}, {"ref", 212}, {"session", "t-new"}, {"choice", "option:2"}});
        check(waitSession(a, "t-new", [](const json &s) { return s.value("dialogInfo", json()).value("current", -1) == 1; }).size() > 0,
              "the next question comes up");
        check(answered(201).is_null() == true, "nothing is sent before the last answer");
        a.send({{"type", "answer"}, {"ref", 213}, {"session", "t-new"}, {"choice", "option:1"}});
        const json reply = answered(201);
        check(!reply.is_null() && reply["result"] == json({{"answers", {{"city", {{"answers", {"Zurich"}}}}, {"fruit", {{"answers", {"Apple"}}}}}}}),
              "both answers by id: " + reply.dump());
        a.drain();

        codex.send({{"id", 202}, {"method", "item/tool/requestUserInput"}, {"params", asked(two)}});
        a.next("attention");
        a.send({{"type", "answer"}, {"ref", 214}, {"session", "t-new"}, {"choice", "option:1"}});
        a.send({{"type", "answer"}, {"ref", 215}, {"session", "t-new"}, {"choice", "text:Mango"}});
        const json own = answered(202);
        check(!own.is_null() && own["result"] == json({{"answers", {{"city", {{"answers", {"Bern"}}}}, {"fruit", {{"answers", {"Mango"}}}}}}}),
              "own text answers an isOther question: " + own.dump());
        a.drain();

        codex.send({{"id", 203}, {"method", "item/tool/requestUserInput"}, {"params", asked(two)}});
        a.next("attention");
        a.send({{"type", "answer"}, {"ref", 216}, {"session", "t-new"}, {"choice", "allow"}});
        const json first = answered(203);
        check(!first.is_null() && first["result"] == json({{"answers", {{"city", {{"answers", {"Bern"}}}}, {"fruit", {{"answers", {"Apple"}}}}}}}),
              "allow is the first option of each: " + first.dump());
        a.drain();
    }

    // An async question: Codex does not wait. A card with async: true, no
    // waiting state; the answer goes to the thread as a prompt.
    {
        auto settle = [&](const std::string &turn) {
            codex.send({{"method", "turn/started"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", turn}}}}}});
            codex.send({{"method", "turn/completed"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", turn}, {"status", "completed"}}}}}});
            codex.send({{"method", "thread/status/changed"}, {"params", {{"threadId", "t-new"}, {"status", {{"type", "idle"}}}}}});
        };
        // Prompts queued by the tests above go in as the turns end: settle until the queue is empty.
        bool idle = false;
        for (int i = 0; i < 8 && !idle; ++i) {
            settle("u30-" + std::to_string(i));
            idle = !waitSession(a, "t-new", [](const json &s) { return s.value("state", "") == "idle" && s.value("queued", 1) == 0; }, 700).empty();
        }
        check(idle, "async: idle first");
        a.drain();
        auto ask = [&](const std::string &title) {
            codex.send({{"method", "item/completed"},
                        {"params", {{"threadId", "t-new"}, {"item", {{"type", "agentMessage"}, {"id", "m" + title}, {"phase", "final_answer"}, {"delivery", "async"},
                                                                       {"text", title + "\n- Yes, go\n- No"},
                                                                       {"questions", {{{"title", title}, {"options", {"Yes, go", "No"}}}}}}}}}});
        };
        ask("Use cheap agents?");
        check(a.next("attention").value("kind", "") == "question", "an async question raises the question attention");
        json card = waitSession(a, "t-new", [](const json &s) { return s.value("dialog", json()) == "question"; });
        check(!card.empty() && card.value("state", "") == "idle" && card["dialogInfo"].value("async", false)
                  && card["dialogInfo"]["questions"][0]["question"] == "Use cheap agents?"
                  && card["dialogInfo"]["questions"][0]["options"][1] == json({{"label", "No"}, {"description", ""}}),
              "async card, state not waiting: " + card.dump());
        ask("Translate everything?");
        card = waitSession(a, "t-new", [](const json &s) { return s.value("dialogInfo", json()).value("text", "") == "Translate everything?"; });
        check(!card.empty(), "a new async question replaces the open one");
        a.send({{"type", "answer"}, {"ref", 220}, {"session", "t-new"}, {"choice", "option:1"}});
        json turn = codex.call("turn/start", [](const json &p) {
            return p.contains("input") && p["input"][0].value("text", "") == "Answer to your question \"Translate everything?\": Yes, go";
        });
        check(!turn.is_null(), "option:1 starts a user turn with the label");
        check(!waitSession(a, "t-new", [](const json &s) { return s.value("dialog", json()).is_null(); }).empty(), "the card is closed");
        settle("u31");
        waitSession(a, "t-new", [](const json &s) { return s.value("state", "") == "idle"; });
        a.drain();
        ask("Third?");
        a.next("attention");
        settle("u32");
        check(!waitSession(a, "t-new", [](const json &s) { return s.value("dialog", json()) == "question" && s.value("state", "") == "idle"; }).empty(),
              "a turn end does not close it");
        a.send({{"type", "answer"}, {"ref", 221}, {"session", "t-new"}, {"choice", "deny"}});
        check(!waitSession(a, "t-new", [](const json &s) { return s.value("dialog", json()).is_null(); }).empty(), "deny closes it");
        a.drain();
        ask("Fourth?");
        a.next("attention");
        a.send({{"type", "answer"}, {"ref", 222}, {"session", "t-new"}, {"choice", "text:later"}});
        check(!codex.call("turn/start", [](const json &p) { return p["input"][0].value("text", "") == "Answer to your question \"Fourth?\": later"; }).is_null(),
              "own text goes back as a prompt");
        settle("u33");
        waitSession(a, "t-new", [](const json &s) { return s.value("state", "") == "idle"; });
        a.drain();
    }
    codex.send({{"method", "turn/started"}, {"params", {{"threadId", "t-new"}, {"turn", {{"id", "u2"}}}}}});
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    a.send({{"type", "interrupt"}, {"ref", 5}, {"session", "t-new"}});
    check(!a.next("interrupting").empty(), "interrupting");
    check(!codex.call("turn/interrupt", [](const json &p) { return p.value("turnId", "") == "u2"; }).is_null(), "as turn/interrupt");

    // Ended threads of the folder: archived too, without loaded ones and
    // subagents, newest first.
    a.send({{"type", "conversations"}, {"assistant", "codex"}, {"cwd", project}});
    json list = a.next("conversations");
    check(list.value("assistant", "") == "codex" && list.value("cwd", "") == project, "conversations echoes assistant and cwd");
    check(list.value("conversations", json()) == json({{{"id", "t-arch"}, {"title", "archived one"}, {"at", 200}},
                                                       {{"id", "t-old"}, {"title", "old prompt"}, {"at", 100}}}),
          "codex conversations: " + list.value("conversations", json()).dump());

    a.send({{"type", "start"}, {"ref", 6}, {"assistant", "codex"}, {"cwd", project}, {"resume", "t-arch"}});
    started = a.next("started");
    check(started.value("session", "") == "t-arch", "resume an archived thread: " + started.dump());
    check(!codex.call("thread/unarchive", [](const json &p) { return p.value("threadId", "") == "t-arch"; }).is_null(), "it is unarchived first");
    check(!waitSession(a, "t-arch", [](const json &s) { return s.value("detached", false); }).empty(), "and a detached session");
    a.send({{"type", "start"}, {"ref", 7}, {"assistant", "codex"}, {"cwd", project}, {"resume", "t-missing"}});
    check(a.next("rejected").value("reason", "") == "unknown-conversation", "an unknown thread is unknown-conversation");

    // Restart in place: the wrapper ends claude and starts it again with
    // --resume, the session keeps its id.
    a.send({{"type", "restart"}, {"ref", 18}, {"session", "t-arch"}});
    check(a.next("rejected").value("reason", "") == "not-restartable", "a Codex thread is not restartable");

        a.send({{"type", "stop"}, {"ref", 78}, {"session", "t-arch"}, {"force", true}});
        check(a.next("rejected").value("reason", "") == "not-supported", "force on a detached Codex thread: not-supported");

    a.send({{"type", "stop"}, {"ref", 8}, {"session", "t-new"}});
    check(!a.next("stopping").empty(), "stopping a started thread");
    check(!codex.call("thread/archive", [](const json &p) { return p.value("threadId", "") == "t-new"; }).is_null(), "archives it");
    check(!waitSession(a, "t-arch", [](const json &) { return true; }).empty(), "the others stay");

    // ---- A TUI started by pvai codex: its threads leave when it ends.
    {
        LineClient tui;
        tui.send({{"type", "attach"}, {"assistant", "codex"}, {"cwd", "/tmp"}, {"resume", "t-tui"}, {"pid", 1}});
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        codex.send({{"method", "thread/started"}, {"params", {{"thread", {{"id", "t-tui2"}, {"parentThreadId", nullptr}}}}}});
        check(!waitSession(a, "t-tui2", [](const json &s) { return !s.value("detached", true) && !s.value("stoppable", true); }).empty(),
              "a new thread in the TUI's folder is the TUI's");
        a.send({{"type", "stop"}, {"ref", 1}, {"session", "t-tui"}});
        check(a.next("rejected").value("reason", "") == "not-detached", "a thread a TUI holds cannot be stopped");
    }
    json gone = a.next("sessions", [](const json &m) { return sessionIn(m, "t-tui").empty() && sessionIn(m, "t-tui2").empty(); });
    check(!gone.empty(), "the TUI ended: its resumed and its new thread leave the list");
    check(!sessionIn(gone, "t-arch").empty(), "a detached thread in the same folder stays");
    check(!codex.call("thread/unsubscribe", [](const json &p) { return p.value("threadId", "") == "t-tui"; }).empty()
              && !codex.call("thread/unsubscribe", [](const json &p) { return p.value("threadId", "") == "t-tui2"; }).is_null(),
          "both are unsubscribed");
    check(a.next("sessions", [](const json &m) { return !sessionIn(m, "t-tui").empty(); }, 17000).empty(),
          "and not taken on again while still loaded (one rescan later)");

    // Another client's thread that no TUI holds: stop lets go of it.
    codex.send({{"method", "thread/started"}, {"params", {{"thread", {{"id", "t-free"}, {"parentThreadId", nullptr}}}}}});
    check(!waitSession(a, "t-free", [](const json &s) { return s.value("stoppable", false) && !s.value("detached", true); }).empty(),
          "a thread no TUI holds is stoppable");
    a.send({{"type", "rename"}, {"ref", 93}, {"session", "t-free"}, {"label", "Frei"}});
    check(a.next("renamed", [](const json &m) { return m.value("ref", 0) == 93; }).value("label", "") == "Frei", "codex: renamed");
    a.send({{"type", "stop"}, {"ref", 9}, {"session", "t-free"}});
    check(!a.next("stopping").empty(), "and stops");
    check(!codex.call("thread/unsubscribe", [](const json &p) { return p.value("threadId", "") == "t-free"; }).is_null(), "by unsubscribing");
    check(codex.call("thread/archive", [](const json &p) { return p.value("threadId", "") == "t-free"; }, 300).is_null(),
          "not by archiving");
    // The thread comes back (a rebuilt session): the kept name is on it again.
    a.next("sessions", [](const json &m) { return sessionIn(m, "t-free").empty(); });
    a.send({{"type", "start"}, {"ref", 94}, {"assistant", "codex"}, {"cwd", project}, {"resume", "t-free"}, {"label", "Anders"}});
    check(a.next("started", [](const json &m) { return m.value("ref", 0) == 94; }).value("session", "") == "t-free", "codex: resumed again");
    check(!waitSession(a, "t-free", [](const json &s) { return s.value("label", "") == "Frei"; }).empty(),
          "codex: a recreated session carries the kept rename");
    check(json::parse(readFile(configHome + "/pvai/labels.json"), nullptr, false).value("codex/t-free", "") == "Frei",
          "codex: the rename is in labels.json");


    // ---- Codex: a thread the daemon started stays detached across a restart of the daemon.
    {
        const std::string ownFile = configHome + "/pvai/codex-threads.json";
        auto ownIds = [&] { return json::parse(readFile(ownFile), nullptr, false).value("threads", json::array()); };
        auto has = [&](const std::string &id) {
            const json ids = ownIds();
            return std::find(ids.begin(), ids.end(), id) != ids.end();
        };
        check(has("t-arch") && has("t-free") && !has("t-new") && !has("t-tui"),
              "codex-threads.json holds the resumed threads, not the stopped one nor a TUI's: " + ownIds().dump());
        a.send({{"type", "start"}, {"ref", 3100}, {"assistant", "codex"}, {"cwd", project}});
        check(a.next("started", [](const json &m) { return m.value("ref", 0) == 3100; }).value("session", "") == "t-new", "codex: a thread started again");
        check(has("t-new"), "and its id is kept: " + ownIds().dump());
        codex.load("t-new");
        codex.loadKid("t-zv2", "Zed", true); // sorts after t-new: its parent is a session when its answer comes
        // The daemon ends and a new one finds the thread loaded.
        daemon.stop();
        codex.clearReceived();
        daemon.start(g_pvai, appPort, 1200, true);
        LineClient b;
        b.send(app());
        b.next("welcome");
        const json both = b.next("sessions", [](const json &m) {
            return !sessionIn(m, "t-new").empty() && !sessionIn(m, "t-tui").empty();
        }, 6000);
        const json again = sessionIn(both, "t-new"), other = sessionIn(both, "t-tui");
        check(again.value("detached", false) && again.value("stoppable", false), "after a restart the thread is still detached and stoppable: " + again.dump());
        check(!other.empty() && !other.value("detached", true), "while a thread pvai did not start is not detached: " + other.dump());
        check(!has("t-arch") && !has("t-free") && has("t-new"), "the ids of threads that are not loaded are pruned: " + ownIds().dump());
        // The first scan after the connect finds a working child of the live parent: none is waited for.
        codex.setKidActive("t-zv2", false);
        codex.send({{"method", "thread/status/changed"}, {"params", {{"threadId", "t-zv2"}, {"status", {{"type", "idle"}}}}}});
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        check(codex.call("turn/start", [](const json &p) { return p.value("threadId", "") == "t-new"; }, 300).is_null(),
              "the first scan after a connect: a child found there starts no continuation");
        b.send({{"type", "stop"}, {"ref", 3101}, {"session", "t-new"}});
        check(!b.next("stopping").empty(), "the restarted daemon stops it");
        check(!codex.call("thread/archive", [](const json &p) { return p.value("threadId", "") == "t-new"; }).is_null(), "by archiving it");
        check(codex.call("thread/unsubscribe", [](const json &p) { return p.value("threadId", "") == "t-new"; }, 300).is_null(), "not by unsubscribing");
        check(!b.next("sessions", [](const json &m) { return sessionIn(m, "t-new").empty(); }).empty(), "it leaves the sessions");
        check(!has("t-new"), "and its id leaves codex-threads.json: " + ownIds().dump());
    }

    // ---- An app server that is slow to answer the upgrade is waited for, and holds nothing up.
    {
        daemon.stop();
        codex.clearReceived();
        codex.upgradeDelayMs = 1500;
        daemon.start(g_pvai, appPort, 0, true);
        const auto asked = std::chrono::steady_clock::now();
        LineClient b;
        b.send(app());
        check(!b.next("welcome").empty(), "codex: welcome while the upgrade is pending");
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - asked).count();
        check(took < 350, "codex: and at once: " + std::to_string(took) + " ms");
        check(!codex.call("initialize", {}, 6000).is_null(), "codex: a server that takes 1.5 s is connected to");
        codex.upgradeDelayMs = 0;
    }


    daemon.stop();
    return finish();
}
