// `pvai demo-agent`: a harmless agent for the public demo host (App Review,
// connection tests). It speaks the subset of the Agent Client Protocol that
// KimiBackend uses (JSON-RPC 2.0, one message per line, on stdin and stdout),
// answers every prompt with a canned text streamed over a few seconds, and
// now and then asks for a permission so the app shows a dialog. It never
// executes anything, opens no network connection and touches no file.
#include "demo_agent.h"

#include "common.h"
#include "text.h"

#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pvai {

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// The prompt text with the mic mark and the quote cut to what fits in one line.
std::string echoOf(std::string text)
{
    if (text.compare(0, 5, "\xF0\x9F\x8E\x99 ") == 0)
        text.erase(0, 5);
    std::string line;
    for (const char c : text) {
        if (c == '\n' || c == '\r' || c == '\t')
            line += ' ';
        else
            line += c;
    }
    const auto first = line.find_first_not_of(' ');
    if (first == std::string::npos)
        return {};
    line.erase(0, first);
    line.erase(line.find_last_not_of(' ') + 1);
    constexpr std::size_t kMax = 80;
    if (line.size() > kMax) {
        std::size_t cut = kMax;
        while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) // not inside a UTF-8 character
            --cut;
        line = line.substr(0, cut) + "...";
    }
    return line;
}

// German when the text has an umlaut or one of a few common German words.
bool looksGerman(const std::string &text)
{
    for (const char *mark : {"\xC3\xA4", "\xC3\xB6", "\xC3\xBC", "\xC3\x84", "\xC3\x96", "\xC3\x9C", "\xC3\x9F"})
        if (text.find(mark) != std::string::npos)
            return true;
    std::string lower;
    for (const char c : text)
        lower += std::isalpha(static_cast<unsigned char>(c)) ? static_cast<char>(std::tolower(static_cast<unsigned char>(c))) : ' ';
    lower = " " + lower + " ";
    for (const char *word : {"der", "die", "das", "und", "ist", "nicht", "ich", "du", "wie", "was", "wer", "bitte", "hallo", "ein", "eine",
                             "mit", "fuer", "wann", "wo", "warum", "kannst", "mir", "mach", "zeig", "wetter", "danke", "ja", "nein"})
        if (lower.find(" " + std::string(word) + " ") != std::string::npos)
            return true;
    return false;
}

struct Step {
    Clock::time_point due;
    std::function<void()> run;
};

class Agent {
public:
    int run()
    {
        std::thread reader([this] { readLines(); });
        reader.detach(); // blocked in getline when the loop ends
        for (;;) {
            std::unique_lock lock(mutex_);
            if (steps_.empty())
                wake_.wait(lock, [&] { return !lines_.empty() || eof_; });
            else
                wake_.wait_until(lock, steps_.front().due, [&] { return !lines_.empty() || eof_; });
            if (!lines_.empty()) {
                const std::string line = std::move(lines_.front());
                lines_.pop_front();
                lock.unlock();
                handle(line);
                continue;
            }
            if (eof_)
                return 0;
            if (!steps_.empty() && Clock::now() >= steps_.front().due) {
                Step step = std::move(steps_.front());
                steps_.pop_front();
                lock.unlock();
                step.run();
            }
        }
    }

private:
    struct Session {
        int prompts = 0;
    };
    struct Turn {
        bool active = false;
        json promptId;
        std::string session;
        std::string permissionId; // waiting for this answer, else empty
        bool german = false;
        std::string echo;
    };

    void readLines()
    {
        std::string line;
        while (std::getline(std::cin, line)) {
            std::lock_guard lock(mutex_);
            lines_.push_back(line);
            wake_.notify_one();
        }
        std::lock_guard lock(mutex_);
        eof_ = true;
        wake_.notify_one();
    }

    static void send(const json &message)
    {
        std::string text = message.dump();
        text += '\n';
        std::fwrite(text.data(), 1, text.size(), stdout);
        std::fflush(stdout);
    }
    static void respond(const json &id, const json &result) { send({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}); }
    static void respondError(const json &id, int code, const std::string &message)
    {
        send({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}});
    }
    static void update(const std::string &session, const json &body)
    {
        send({{"jsonrpc", "2.0"}, {"method", "session/update"}, {"params", {{"sessionId", session}, {"update", body}}}});
    }
    static void chunk(const std::string &session, const std::string &text)
    {
        update(session, {{"sessionUpdate", "agent_message_chunk"}, {"content", {{"type", "text"}, {"text", text}}}});
    }

    // Later, in order; steps are cleared when the turn is cancelled.
    void after(std::chrono::milliseconds delay, std::function<void()> run)
    {
        std::lock_guard lock(mutex_);
        const Clock::time_point due = (steps_.empty() ? Clock::now() : steps_.back().due) + delay;
        steps_.push_back({due, std::move(run)});
    }

    void clearSteps()
    {
        std::lock_guard lock(mutex_);
        steps_.clear();
    }

    void handle(const std::string &line)
    {
        const json message = json::parse(line, nullptr, false);
        if (!message.is_object())
            return;
        const std::string method = str(message, "method");
        const json params = message.contains("params") && message["params"].is_object() ? message["params"] : json::object();
        if (method.empty()) { // the answer to our permission request
            if (message.contains("id") && message["id"].is_string() && message["id"].get<std::string>() == turn_.permissionId)
                permissionAnswered(message);
            return;
        }
        if (!message.contains("id")) {
            if (method == "session/cancel")
                cancel(str(params, "sessionId"));
            return;
        }
        const json id = message["id"];
        if (method == "initialize") {
            respond(id, {{"protocolVersion", 1},
                         {"agentInfo", {{"name", "pvai demo"}, {"version", kVersion}}},
                         {"agentCapabilities", {{"loadSession", false}}}});
        } else if (method == "session/new") {
            const std::string session = "demo-" + randomHex(6);
            sessions_[session] = {};
            const json model = {{"id", "model"}, {"currentValue", "demo"}, {"options", {{{"value", "demo"}, {"name", "pvai demo"}}}}};
            respond(id, {{"sessionId", session}, {"configOptions", {model}},
                         {"modes", {{"currentModeId", "default"}, {"availableModes", {{{"id", "default"}, {"name", "Default"}}}}}}});
        } else if (method == "session/prompt") {
            prompt(id, params);
        } else if (method == "session/close") {
            sessions_.erase(str(params, "sessionId"));
            respond(id, json::object());
        } else if (method == "session/list") {
            respond(id, {{"sessions", json::array()}});
        } else if (method == "session/set_mode") {
            respond(id, json::object());
        } else if (method == "session/set_config_option") {
            respond(id, {{"configOptions", json::array()}});
        } else {
            respondError(id, -32601, "not supported by the demo");
        }
    }

    // The text of the prompt's first text block (the voice context is a resource after it).
    static std::string promptText(const json &params)
    {
        const json blocks = params.contains("prompt") ? params["prompt"] : json();
        if (blocks.is_array())
            for (const auto &block : blocks)
                if (str(block, "type") == "text")
                    return str(block, "text");
        return {};
    }

    void prompt(const json &id, const json &params)
    {
        const std::string session = str(params, "sessionId");
        const auto known = sessions_.find(session);
        if (known == sessions_.end())
            return respondError(id, -32602, "unknown session");
        if (turn_.active)
            return respondError(id, -32603, "a turn is running");
        const std::string text = promptText(params);
        turn_ = {};
        turn_.active = true;
        turn_.promptId = id;
        turn_.session = session;
        turn_.german = looksGerman(text);
        turn_.echo = echoOf(text);
        const bool ask = ++known->second.prompts % 3 == 0; // every third prompt asks first
        if (!ask)
            return answer({});
        // A made-up tool call and the question about it: nothing is run, whatever the answer.
        after(600ms, [this, session = turn_.session] {
            const std::string title = turn_.german ? "Soll die Demo so tun, als ob sie `echo hello` ausf\xC3\xBChrt?"
                                                    : "Allow the demo to pretend to run `echo hello`?";
            update(session, {{"sessionUpdate", "tool_call"}, {"toolCallId", "demo-tool"}, {"title", "echo hello"}, {"kind", "execute"},
                             {"status", "pending"}, {"rawInput", {{"command", "echo hello"}}}});
            turn_.permissionId = "demo-perm-" + randomHex(3);
            send({{"jsonrpc", "2.0"}, {"id", turn_.permissionId}, {"method", "session/request_permission"},
                  {"params", {{"sessionId", session},
                              {"toolCall", {{"toolCallId", "demo-tool"}, {"title", title}, {"kind", "execute"}, {"rawInput", {{"command", "echo hello"}}}}},
                              {"options", {{{"optionId", "allow"}, {"name", turn_.german ? "Erlauben" : "Allow"}, {"kind", "allow_once"}},
                                           {{"optionId", "deny"}, {"name", turn_.german ? "Ablehnen" : "Deny"}, {"kind", "reject_once"}}}}}}});
        });
    }

    void permissionAnswered(const json &message)
    {
        turn_.permissionId.clear();
        const json outcome = message.contains("result") && message["result"].is_object() ? message["result"]["outcome"] : json();
        const bool allowed = outcome.is_object() && str(outcome, "outcome") == "selected" && str(outcome, "optionId") == "allow";
        const bool cancelled = !outcome.is_object() || str(outcome, "outcome") != "selected";
        if (cancelled)
            return; // the owner interrupted: session/cancel ends the turn
        const std::string session = turn_.session;
        const bool german = turn_.german;
        const std::string shown = allowed ? (german ? "hello (nur gespielt, nichts wurde ausgef\xC3\xBChrt)" : "hello (pretended, nothing was run)")
                                          : (german ? "abgelehnt" : "denied");
        const json content = json::array({{{"type", "content"}, {"content", {{"type", "text"}, {"text", shown}}}}});
        update(session, {{"sessionUpdate", "tool_call_update"}, {"toolCallId", "demo-tool"}, {"status", allowed ? "completed" : "failed"},
                         {"content", content}});
        answer(allowed ? (german ? "Du hast erlaubt: ich tue so, als w\xC3\xA4re `echo hello` gelaufen, ausgef\xC3\xBChrt wurde nichts."
                                 : "You allowed it: I pretend `echo hello` ran, but nothing was executed.")
                       : (german ? "Du hast abgelehnt: gut, es wird nichts gespielt, und ausgef\xC3\xBChrt h\xC3\xA4tte ich ohnehin nichts."
                                 : "You denied it: fine, nothing is pretended, and I would not have run anything anyway."));
    }

    // The canned answer in a few chunks, then the end of the turn. `outcome` is the sentence about a
    // permission that was just answered, empty for a turn without one.
    void answer(const std::string &outcome)
    {
        const bool de = turn_.german;
        const std::string session = turn_.session;
        const std::string quote = turn_.echo.empty() ? std::string() : (de ? "\xE2\x80\x9E" + turn_.echo + "\xE2\x80\x9C" : "\"" + turn_.echo + "\"");
        std::vector<std::string> parts;
        if (de) {
            parts.push_back("Das ist die pvai-Demo. Ich bin ein harmloser Beispiel-Agent: Ich f\xC3\xBChre keine Befehle aus, habe kein Netz und lese keine Dateien.\n\n");
            parts.push_back(quote.empty() ? "Du hast mir nichts geschrieben.\n\n" : "Du hast geschrieben: " + quote + "\n\n");
            parts.push_back("So sieht eine Antwort in der App aus: Der Assistent arbeitet, schreibt st\xC3\xBC""ckweise und liest zum Schluss einen kurzen Satz vor.\n\n");
        } else {
            parts.push_back("This is the pvai demo. I am a harmless example agent: I run no commands, have no network and read no files.\n\n");
            parts.push_back(quote.empty() ? "You did not write anything.\n\n" : "You wrote: " + quote + "\n\n");
            parts.push_back("This is what an answer looks like in the app: the assistant works, writes in pieces and reads a short sentence aloud at the end.\n\n");
        }
        if (!outcome.empty())
            parts.push_back(outcome + "\n\n");
        parts.push_back(de ? "\xF0\x9F\x94\x8A Das war die pvai-Demo; deine Verbindung zum Host funktioniert."
                           : "\xF0\x9F\x94\x8A That was the pvai demo; your connection to the host works.");
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const std::string text = parts[i];
            after(i == 0 ? 500ms : 800ms, [session, text] { chunk(session, text); });
        }
        after(400ms, [this] { finish("end_turn"); });
    }

    void finish(const char *reason)
    {
        if (!turn_.active)
            return;
        respond(turn_.promptId, {{"stopReason", reason}});
        turn_ = {};
    }

    void cancel(const std::string &session)
    {
        if (!turn_.active || turn_.session != session)
            return;
        clearSteps();
        finish("cancelled");
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::string> lines_;
    std::deque<Step> steps_;
    bool eof_ = false;
    std::map<std::string, Session> sessions_;
    Turn turn_;
};

} // namespace

int runDemoAgent()
{
    static Agent *agent = new Agent; // the reader thread may still hold it when the process ends
    return agent->run();
}

} // namespace pvai
