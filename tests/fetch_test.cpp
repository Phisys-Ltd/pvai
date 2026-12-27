// `fetch` (docs/PROTOCOL.md, "Files") against a real daemon: a read-only copy
// of a file a session printed. Fake wrappers stand in for Claude Code sessions.
//
// usage: pvai-fetch-test /path/to/pvai
#include "support.h"

#include <openssl/evp.h>
#include <sys/stat.h>

#include <fstream>

using namespace pvai;
using namespace pvai::test;
using pvai::test::binfile::writeFile;
namespace fs = std::filesystem;

namespace {

json hello() { return {{"type", "hello"}, {"client", "test-fetch"}, {"version", "0"}}; }

// The first `fetch` or `rejected` line of a fetch connection; with a header, `body` gets its bytes.
json fetch(const json &request, std::string *body = nullptr)
{
    LineClient c;
    c.send(hello());
    c.send(request);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < until) {
        const json m = c.next(500);
        const std::string type = m.is_object() ? m.value("type", "") : "";
        if (type == "rejected")
            return m;
        if (type == "fetch") {
            const std::string bytes = c.readRaw(m.value("size", 0ull));
            if (body)
                *body = bytes;
            check(c.atEnd(), "the connection closes after the bytes");
            return m;
        }
    }
    return json::object();
}

json req(const std::string &session, const std::string &path, const std::string &ref = "f1")
{
    return {{"type", "fetch"}, {"ref", ref}, {"session", session}, {"path", path}};
}

std::string reason(const json &answer) { return answer.value("type", "") == "rejected" ? answer.value("reason", "") : "(" + answer.dump() + ")"; }

void startSession(const std::string &id, const std::string &cwd, const std::string &transcript = "")
{
    static std::vector<std::unique_ptr<LineClient>> wrappers; // they live to the end of the test
    auto *wrapper = wrappers.emplace_back(std::make_unique<LineClient>()).get();
    wrapper->send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", id}, {"cwd", cwd}, {"label", id}});
    json event = {{"hook_event_name", "SessionStart"}, {"session_id", "c-" + id}, {"source", "startup"}};
    if (!transcript.empty())
        event["transcript_path"] = transcript;
    LineClient hookClient;
    hookClient.send({{"type", "hook"}, {"claudePid", 4242}, {"id", id}, {"event", event}});
    hookClient.next(300);
}

} // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s /path/to/pvai\n", argv[0]);
        return 2;
    }
    ::signal(SIGPIPE, SIG_IGN);
    const std::string pvai = fs::absolute(argv[1]).string();
    const TestHome home;
    ::unsetenv(kEnvId);
    char realBuf[PATH_MAX];
    const std::string realHome = ::realpath(home.path.c_str(), realBuf) ? realBuf : home.path;

    const std::string proj = realHome + "/proj", outside = realHome + "/outside";
    static const char head[] = "line1\n{\"type\":\"shutdown\"}\n\0bin\xff";
    const std::string body = std::string(head, sizeof head - 1) + std::string(100000, 'x');
    writeFile(proj + "/src/manifest.ts", body);
    writeFile(proj + "/empty.txt", "");
    writeFile(outside + "/secret.txt", "outside the cwd");
    writeFile(outside + "/other.txt", "not mentioned");
    writeFile(realHome + "/.claude/.credentials.json", "{\"token\":\"x\"}");
    writeFile(realHome + "/.codex/auth.json", "{}");
    writeFile(realHome + "/.ssh/id_test", "key");
    writeFile(realHome + "/.config/phi-secrets/api.env", "KEY=1");
    writeFile(realHome + "/.config/pvai/devices.json", "[]");
    writeFile(realHome + "/homefile.txt", "in the home directory");
    writeFile(proj + "/big.bin", std::string(10 * 1024 * 1024 + 1, 'b')); // over the limit this daemon gets
    const bool links = makeSymlink(outside + "/secret.txt", proj + "/escape.txt");
#ifdef _WIN32
    if (!links)
        linksSkipped("the symlink checks");
#else
    check(links, "symlink made");
#endif
    if (links) {
        check(makeSymlink(realHome + "/.ssh/id_test", proj + "/ssh-link"), "symlink to a protected file");
        check(makeSymlink(proj, realHome + "/projlink"), "symlink to the cwd");
    }
    ::mkdir((proj + "/dir").c_str(), 0755);
    // A transcript in which the session printed two paths outside its cwd.
    writeFile(realHome + "/t.jsonl",
              "{\"type\":\"assistant\",\"uuid\":\"u1\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"See [Secret](" + outside
                  + "/secret.txt:3) and " + outside + "/oth for more.\"}]}}\n");

    const int port = freePortPair();
    DaemonProcess daemon;
    daemon.start(pvai, port, 500, false, {{"PVAI_CODEX", ""}, {"PVAI_INBOX_LIMITS", "10485760,1073741824"}});

    LineClient app;
    app.send(hello());
    const json welcome = app.next("welcome");
    check(welcome.value("fetch", json()) == json({{"maxFile", 10485760}}), "welcome.fetch: " + welcome.dump());

    startSession("wf", proj);
    startSession("wroot", "/", realHome + "/t.jsonl");
    startSession("whome", realHome, realHome + "/t.jsonl");
    startSession("wmen", outside + "/nowhere", realHome + "/t.jsonl");
    check(waitListed({"wf", "wroot", "whome", "wmen"}, "idle"), "the four sessions started");

    // ---- Success.
    std::string got;
    json h = fetch(req("wf", proj + "/src/manifest.ts"), &got);
    check(h.value("type", "") == "fetch" && h.value("ref", "") == "f1" && h.value("session", "") == "wf" && h.value("path", "") == proj + "/src/manifest.ts"
              && h.value("name", "") == "manifest.ts" && h.value("size", 0ull) == body.size() && h.value("sha256", "") == sha256(body)
              && h.value("mtime", 0ll) > 1000000000,
          "header: " + h.dump());
    check(got == body && sha256(got) == h.value("sha256", ""), "bytes and sha256 match");
    h = fetch(req("wf", proj + "/empty.txt"), &got);
    check(h.value("size", 1ull) == 0 && got.empty(), "an empty file: " + h.dump());
    if (links) {
        h = fetch(req("wf", realHome + "/projlink/src/manifest.ts"), &got);
        check(h.value("path", "") == proj + "/src/manifest.ts" && got == body, "path is the realpath: " + h.dump());
    }

    // ---- Rejections, in order.
    check(reason(fetch(req("nosuch", proj + "/src/manifest.ts"))) == "unknown-session", "unknown-session");
    check(reason(fetch({{"type", "fetch"}, {"ref", "f1"}, {"session", "wf"}})) == "bad-request", "no path: bad-request");
    check(reason(fetch({{"type", "fetch"}, {"ref", "f1"}, {"session", "wf"}, {"path", 5}})) == "bad-request", "path not a string");
    check(reason(fetch({{"type", "fetch"}, {"ref", "f1"}, {"path", "/x"}})) == "bad-request", "no session: bad-request");
    check(reason(fetch(req("wf", "src/manifest.ts"))) == "bad-request", "relative path");
    check(reason(fetch(req("wf", proj + "/nope.ts"))) == "not-found", "not-found");
    check(reason(fetch(req("wf", proj + "/dir"))) == "not-a-file", "a directory: not-a-file");
    check(reason(fetch(req("wf", proj + "/big.bin"))) == "too-large", "over the file limit: too-large");
    // The reply carries ref and session.
    h = fetch(req("wf", proj + "/nope.ts", "zz"));
    check(h.value("ref", "") == "zz" && h.value("session", "") == "wf", "rejected carries ref and session: " + h.dump());

    // ---- not-allowed.
    check(reason(fetch(req("wf", outside + "/other.txt"))) == "not-allowed", "outside the cwd, not mentioned");
    if (links)
        check(reason(fetch(req("wf", proj + "/escape.txt"))) == "not-allowed", "a symlink out of the cwd");
    check(reason(fetch(req("wf", realHome + "/.claude/.credentials.json"))) == "not-allowed", "credentials");
    check(reason(fetch(req("wf", realHome + "/.codex/auth.json"))) == "not-allowed", "codex auth");
    check(reason(fetch(req("wf", realHome + "/.ssh/id_test"))) == "not-allowed", "~/.ssh");
    check(reason(fetch(req("wf", realHome + "/.config/phi-secrets/api.env"))) == "not-allowed", "phi-secrets");
    check(reason(fetch(req("wf", realHome + "/.config/pvai/devices.json"))) == "not-allowed", "pvai config");
    if (links)
        check(reason(fetch(req("wf", proj + "/ssh-link"))) == "not-allowed", "a symlink to a protected file inside the cwd");
    // A hard link is the same file: a listed file stays protected under another name.
    {
        writeFile(realHome + "/.netrc", "machine x");
        std::error_code ec, ec2;
        fs::create_hard_link(realHome + "/.netrc", proj + "/netrc-link", ec);
        fs::create_hard_link(outside + "/other.txt", proj + "/other-link", ec2);
        check(!ec && !ec2, "hard links made");
        check(reason(fetch(req("wf", realHome + "/.netrc"))) == "not-allowed", "~/.netrc");
        check(reason(fetch(req("wf", proj + "/netrc-link"))) == "not-allowed", "a hard link to a protected file inside the cwd");
        h = fetch(req("wf", proj + "/other-link"), &got);
        check(h.value("type", "") == "fetch" && got == "not mentioned", "a hard link to an ordinary file is served: " + h.dump());
    }
#ifdef __APPLE__
    // /System/Volumes/Data is another spelling of the same files, which realpath keeps.
    {
        const std::string data = "/System/Volumes/Data" + realHome + "/.ssh/id_test";
        const std::string plain = "/System/Volumes/Data" + outside + "/secret.txt";
        if (!fs::exists(data) || !fs::exists(plain)) {
            std::printf("skip the data volume spelling (not on this machine)\n");
        } else {
            writeFile(realHome + "/t-data.jsonl",
                      "{\"type\":\"assistant\",\"uuid\":\"u1\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"See " + data
                          + " and " + plain + " here.\"}]}}\n");
            startSession("wdata", outside + "/nowhere", realHome + "/t-data.jsonl");
            check(waitListed({"wdata"}, "idle"), "the session with the data volume paths started");
            h = fetch(req("wdata", plain), &got);
            check(h.value("type", "") == "fetch" && got == "outside the cwd", "a mentioned data volume path is served: " + h.dump());
            check(reason(fetch(req("wdata", data))) == "not-allowed", "~/.ssh under /System/Volumes/Data");
        }
    }
#endif
    // A working directory of / or the home directory grants nothing.
    check(reason(fetch(req("wroot", proj + "/empty.txt"))) == "not-allowed", "cwd / grants nothing");
    check(reason(fetch(req("whome", realHome + "/homefile.txt"))) == "not-allowed", "cwd = home grants nothing");
    // Mentioned in the session's output, also with a ":3" suffix in the text, also when protected-free.
    h = fetch(req("wmen", outside + "/secret.txt"), &got);
    check(h.value("type", "") == "fetch" && got == "outside the cwd", "a path in the session's output is allowed: " + h.dump());
    h = fetch(req("wroot", outside + "/secret.txt"), &got);
    check(h.value("type", "") == "fetch", "mentioned: also with cwd /");
    check(reason(fetch(req("wmen", outside + "/other.txt"))) == "not-allowed", "a path that is only a prefix of a mention (/oth) or never named stays not-allowed");
    check(reason(fetch(req("wf", outside + "/secret.txt"))) == "not-allowed", "another session's mention does not count");
    // The inbox of the session.
    writeFile(realHome + "/.cache/pvai/inbox/wf/up.txt", "uploaded");
    h = fetch(req("wf", realHome + "/.cache/pvai/inbox/wf/up.txt"), &got);
    check(h.value("type", "") == "fetch" && got == "uploaded", "the session's inbox: " + h.dump());
    check(reason(fetch(req("wmen", realHome + "/.cache/pvai/inbox/wf/up.txt"))) == "not-allowed", "another session's inbox");

    // ---- Conn takes lines by an offset: many in one batch, a partial one kept, raw bytes after.
    {
        int pair[2];
        check(sys::socketPair(pair) == 0, "socketpair");
        Conn conn(pair[0]);
        std::string batch;
        for (int i = 0; i < 20000; ++i)
            batch += "{\"n\":" + std::to_string(i) + "}\n \t\n";
        batch += "{\"n\":-1}\nrest";
        std::thread writer([&] { writeAll(pair[1], batch); });
        std::vector<json> messages;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (messages.size() < 20001 && std::chrono::steady_clock::now() < until) {
            pvai::pollfd p{pair[0], POLLIN, 0};
            ::poll(&p, 1, 100);
            conn.readMessages(messages);
        }
        writer.join();
        check(messages.size() == 20001 && messages[19999].value("n", -9) == 19999 && messages[20000].value("n", 0) == -1,
              "20001 lines in order: " + std::to_string(messages.size()));
        check(conn.takeBuffered() == "rest", "the partial line stays buffered");
        sys::close(pair[1]);
    }

    // ---- At most four transfers at once for one device (here: the local side).
    {
        writeFile(proj + "/chunky.bin", std::string(8 * 1024 * 1024, 'c')); // more than the sockets take: stays open
        std::vector<std::unique_ptr<LineClient>> held;
        for (int i = 0; i < 4; ++i) {
            held.push_back(std::make_unique<LineClient>());
            held.back()->send(hello());
            held.back()->send(req("wf", proj + "/chunky.bin", "h" + std::to_string(i)));
            check(held.back()->next("fetch").value("size", 0ull) == 8ull * 1024 * 1024, "transfer " + std::to_string(i) + " is running");
        }
        const json fifth = fetch(req("wf", proj + "/chunky.bin", "h5"));
        check(reason(fifth) == "busy" && fifth.value("ref", "") == "h5" && fifth.value("session", "") == "wf", "a fifth transfer is busy: " + fifth.dump());
        held.clear();
        std::string again; // busy until the daemon has seen the four go
        (void)waitUntil([&] { return reason(h = fetch(req("wf", proj + "/chunky.bin"), &again)) != "busy"; });
        check(h.value("type", "") == "fetch" && again.size() == 8u * 1024 * 1024, "and the slots are free again: " + h.dump());
    }

    // ---- A peer that only sends garbage is cut off after 32 answers.
    {
        LineClient c;
        for (int i = 0; i < 40; ++i)
            c.send(json::array({i}));
        int errors = 0;
        for (json m = c.next(1000); m.is_object() && !m.empty(); m = c.next(1000))
            if (m.value("code", "") == "bad-message")
                ++errors;
        check(errors == 32 && c.atEnd(), "32 bad-message answers, then the connection closes: " + std::to_string(errors));
    }

    // ---- `wait` lines while a long hash runs: a daemon that says so every 200 ms and takes 60 ms a slice.
    {
        daemon.stop();
        daemon.start(pvai, freePortPair(), 500, false,
                     {{"PVAI_CODEX", ""}, {"PVAI_TEST_FETCH_WAIT_MS", "200"}, {"PVAI_TEST_HASH_DELAY_MS", "60"}});
        startSession("wslow", proj);
        check(waitListed({"wslow"}, "idle"), "the session of the slow daemon started");
        std::string large(20u * 1024 * 1024, 'h');
        for (std::size_t i = 0; i < large.size(); i += 4099)
            large[i] = static_cast<char>(i >> 8);
        writeFile(proj + "/large.bin", large);
        auto run = [&](const std::string &path, std::vector<json> &waits, std::string &bytes) {
            LineClient c;
            c.send(hello());
            c.send(req("wslow", path));
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (std::chrono::steady_clock::now() < until) {
                const json m = c.next(500);
                const std::string type = m.is_object() ? m.value("type", "") : "";
                if (type == "wait")
                    waits.push_back(m);
                if (type == "fetch") {
                    bytes = c.readRaw(m.value("size", 0ull));
                    return m;
                }
                if (type == "rejected")
                    return m;
            }
            return json::object();
        };
        std::vector<json> waits;
        std::string bytes;
        json answered = run(proj + "/large.bin", waits, bytes);
        check(answered.value("type", "") == "fetch" && bytes == large && answered.value("sha256", "") == sha256(large),
              "the header and the bytes come after the wait lines: " + answered.dump());
        check(!waits.empty(), "at least one wait line");
        unsigned long long before = 0;
        for (const auto &w : waits) {
            const unsigned long long hashed = w.value("hashed", 0ull);
            check(!w.contains("ref") && w.value("size", 0ull) == large.size() && hashed > before && hashed < large.size(),
                  "a wait line: no ref, hashed grows: " + w.dump());
            before = hashed;
        }
        waits.clear();
        answered = run(proj + "/src/manifest.ts", waits, bytes);
        check(answered.value("type", "") == "fetch" && bytes == body && waits.empty(), "a fast fetch has no wait line: " + answered.dump());
    }

    return finish();
}
