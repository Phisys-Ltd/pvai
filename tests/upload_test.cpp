// File upload (docs/PROTOCOL.md, "Files") against a real daemon: the upload
// connection, the inbox, `files` in a prompt, cleanup. A fake wrapper stands
// in for a Claude Code session.
//
// usage: pvai-upload-test /path/to/pvai
#include "support.h"

#include "inbox.h"

#include <climits>

#include <openssl/evp.h>
#include <sys/stat.h>

#include <fstream>

using namespace pvai;
using namespace pvai::test;
using pvai::test::binfile::readFile;
using pvai::test::binfile::writeFile;
using pvai::test::pid4242::hook;
namespace fs = std::filesystem;

namespace {

std::string g_pvai;

// A file of `size` bytes with line ends and JSON in it: after the `upload`
// line none of it may be read as lines.
std::string content(std::size_t size, unsigned seed = 1)
{
    std::string data = "\n{\"type\":\"shutdown\",\"force\":true}\n\n";
    unsigned x = seed;
    while (data.size() < size) {
        x = x * 1103515245u + 12345u;
        data += static_cast<char>(x >> 16);
    }
    data.resize(size);
    return data;
}

json hello()
{
    return {{"type", "hello"}, {"client", "test-upload"}, {"version", "0"}};
}

json uploadLine(const std::string &session, const std::string &name, const std::string &data, const std::string &ref = "r1")
{
    return {{"type", "upload"}, {"ref", ref}, {"session", session}, {"name", name}, {"size", data.size()}, {"sha256", sha256(data)}};
}

// The answer of an upload connection: `uploaded` or `rejected`.
json answer(LineClient &c, int ms = 5000)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until) {
        const json m = c.next(500);
        const std::string type = m.is_object() ? m.value("type", "") : "";
        if (type == "uploaded" || type == "rejected")
            return m;
    }
    return json::object();
}

// One whole upload on a connection of its own, the line and the bytes in one write.
json upload(const std::string &session, const std::string &name, const std::string &data, bool oneWrite = true)
{
    LineClient c;
    c.send(hello());
    const std::string line = uploadLine(session, name, data).dump() + "\n";
    if (oneWrite) {
        c.sendRaw(line + data);
    } else {
        c.sendRaw(line);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        c.sendRaw(data);
    }
    return answer(c);
}

std::vector<std::string> listing(const std::string &dir)
{
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(dir, ec))
        names.push_back(entry.path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}

void ageMinutes(const std::string &path, int minutes)
{
    fs::last_write_time(path, fs::file_time_type::clock::now() - std::chrono::minutes(minutes));
}

void ageFile(const std::string &path, int hours)
{
    ageMinutes(path, hours * 60);
}

bool gone(const std::string &path, int ms = 6000)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until) {
        if (!fs::exists(path))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

// A full inbox makes room: a daemon whose inbox holds 3000 bytes and takes files of up to 4000.
void makingRoom(const std::string &pvai, const std::string &inbox, const std::string &logPath)
{
    DaemonProcess daemon;
    const int saved = ::dup(STDERR_FILENO); // the daemon's log
    const int logFd = ::open(logPath.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    ::dup2(logFd, STDERR_FILENO);
    sys::close(logFd);
    daemon.start(pvai, freePortPair(), 500, false, {{"PVAI_INBOX_LIMITS", "4000,3000"}, {"PVAI_CODEX", ""}});
    ::dup2(saved, STDERR_FILENO);
    sys::close(saved);

    LineClient app;
    app.send(hello());
    const json welcome = app.next("welcome");
    check(welcome.value("upload", json()).value("maxSession", 0) == 3000 && welcome.value("fetch", json()).value("maxFile", 0) == 4000,
          "the lowered limits are announced: " + welcome.dump());
    LineClient wrapper;
    wrapper.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wr"}, {"cwd", "/x"}, {"label", "r"}, {"verify", true}});
    hook("wr", {{"hook_event_name", "SessionStart"}, {"session_id", "c-r"}, {"source", "startup"}});
    auto idle = [&](const std::string &state) {
        return !app.next("sessions", [&](const json &m) {
            for (const auto &s : m.value("sessions", json::array()))
                if (s.value("id", "") == "wr" && s.value("state", "") == state)
                    return true;
            return false;
        }).empty();
    };
    check(idle("idle"), "the session is idle");

    const std::string dir = inbox + "/wr";
    // Each file is made old at once, a later one less than an earlier one: fresh files never go.
    int age = 600;
    auto put = [&](const std::string &name, std::size_t size = 1000) {
        const json r = upload("wr", name, std::string(size, name[0]));
        check(r.value("type", "") == "uploaded", name + " is stored: " + r.dump());
        const std::string path = r.value("path", "");
        if (!path.empty())
            ageMinutes(path, age -= 10);
        return path;
    };
    auto holds = [&](std::initializer_list<std::string> paths, const std::string &what) {
        std::vector<std::string> want;
        for (const auto &p : paths)
            want.push_back(fs::path(p).filename().string());
        std::sort(want.begin(), want.end());
        std::string got;
        for (const auto &n : listing(dir))
            got += " " + n;
        check(listing(dir) == want, what + ":" + got);
    };

    // The oldest goes.
    const std::string a = put("a.txt"), b = put("b.txt"), c = put("c.txt");
    holds({a, b, c}, "three files fill the inbox");
    // A failed upload deletes nothing, and neither does one that can never fit.
    {
        LineClient bad;
        bad.send(hello());
        bad.sendRaw(uploadLine("wr", "bad.txt", std::string(1000, 'x')).dump() + "\n" + std::string(1000, 'y'));
        check(answer(bad).value("reason", "") == "checksum", "a wrong checksum on a full inbox");
    }
    check(upload("wr", "huge.txt", std::string(3500, 'h')).value("reason", "") == "quota", "more than the whole inbox: quota");
    check(upload("wr", "huger.txt", std::string(4500, 'h')).value("reason", "") == "too-large", "more than one file may have: too-large");
    holds({a, b, c}, "nothing went for them");
    const std::string d = put("d.txt");
    holds({b, c, d}, "the oldest went");

    // A queued prompt names b, the oldest: the next oldest goes.
    hook("wr", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "work"}});
    check(idle("busy"), "the session is busy");
    app.send({{"type", "prompt"}, {"ref", 1}, {"session", "wr"}, {"text", "look"}, {"files", {b}}});
    check(app.next("accepted").value("delivery", "") == "queued", "the prompt with b waits");
    const std::string e = put("e.txt");
    holds({b, d, e}, "b is kept for the queued prompt, c went");

    // Typed and not confirmed yet: the path is in the text only.
    wrapper.drain();
    hook("wr", {{"hook_event_name", "Stop"}, {"last_assistant_message", "ok"}});
    const std::string typed = wrapper.next("type").value("text", "");
    check(typed.find(fs::path(b).filename().string()) != std::string::npos, "the prompt is typed with its path: " + typed);
    const std::string f = put("f.txt");
    holds({b, e, f}, "b is kept while the typed prompt is not confirmed, d went");

    // Only protected files left: quota, and nothing goes.
    app.send({{"type", "prompt"}, {"ref", 2}, {"session", "wr"}, {"text", "more"}, {"files", {e, f}}});
    check(app.next("accepted").value("ref", 0) == 2, "a second prompt with e and f waits");
    check(upload("wr", "g.txt", std::string(1000, 'g')).value("reason", "") == "quota", "only protected files: quota");
    holds({b, e, f}, "and nothing was deleted");

    // Confirmed: b is free, e and f are still waiting.
    hook("wr", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", typed}});
    check(idle("busy"), "the first prompt went in");
    const std::string g = put("g.txt");
    holds({e, f, g}, "a delivered prompt's file may go");

    // An upload still being received keeps its .part.
    LineClient slow;
    slow.send(hello());
    const std::string half(1000, 's');
    slow.sendRaw(uploadLine("wr", "s.txt", half).dump() + "\n" + half.substr(0, 400));
    check(waitUntil([&] { return listing(dir).size() == 4; }), "the first bytes are in a .part");
    const std::string i = put("i.txt", 600);
    slow.sendRaw(half.substr(400));
    check(answer(slow).value("type", "") == "uploaded", "the running upload is not disturbed");
    check(listing(dir).size() == 3 && !fs::exists(g), "the unprotected file went, the queued prompt's stayed");

    // Only fresh files in a full inbox: none of them goes, one of 9 minutes neither, one of 11 does.
    LineClient other;
    other.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wn"}, {"cwd", "/x"}, {"label", "n"}});
    other.next(300);
    std::vector<std::string> fresh;
    for (const char *name : {"j.txt", "k.txt", "l.txt"})
        fresh.push_back(upload("wn", name, std::string(1000, 'n')).value("path", ""));
    check(upload("wn", "m.txt", std::string(1000, 'm')).value("reason", "") == "quota", "only fresh files: quota");
    check(listing(inbox + "/wn").size() == 3, "and nothing was deleted");
    ageMinutes(fresh[1], 9);
    check(upload("wn", "m.txt", std::string(1000, 'm')).value("reason", "") == "quota", "9 minutes old is still fresh");
    ageMinutes(fresh[1], 11);
    check(upload("wn", "m.txt", std::string(1000, 'm')).value("type", "") == "uploaded" && !fs::exists(fresh[1])
              && fs::exists(fresh[0]) && fs::exists(fresh[2]),
          "11 minutes old goes");

    daemon.stop();
    const std::string log = readFile(logPath);
    check(log.find("inbox of wr: made room, removed 1 file(s), 1000 bytes") != std::string::npos && log.find("a.txt") == std::string::npos,
          "one log line per making of room, without names");
}

} // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s /path/to/pvai\n", argv[0]);
        return 2;
    }
    ::signal(SIGPIPE, SIG_IGN);
    g_pvai = fs::absolute(argv[1]).string();
    const TestHome home;
    ::unsetenv(kEnvId);
    // HOME behind a symlink (macOS: /tmp -> /private/tmp): the inbox, uploaded.path and the
    // paths of a prompt must all be the canonical ones.
    const std::string homeLink = home.path + "-link";
    ::unlink(homeLink.c_str());
    const bool linkedHome = makeSymlink(home.path, homeLink);
#ifdef _WIN32
    if (!linkedHome)
        linksSkipped("HOME behind a symlink");
#else
    check(linkedHome, "HOME as a symlink");
#endif
    if (linkedHome)
        ::setenv("HOME", homeLink.c_str(), 1);
    char realBuf[PATH_MAX];
    const std::string realHome = ::realpath(home.path.c_str(), realBuf) ? realBuf : home.path;
    const std::string inbox = realHome + "/.cache/pvai/inbox";
    check(inboxRoot() == inbox, "inboxRoot is canonical behind a symlinked HOME: " + inboxRoot());

    // ---- The name, without a daemon.
    check(sanitizeUploadName("report.pdf") == "report.pdf", "a plain name stays");
    check(sanitizeUploadName("../../etc/passwd") == "passwd", "../ is cut off: basename only");
    check(sanitizeUploadName("C:\\dir\\file.txt") == "file.txt", "a backslash path too");
    check(sanitizeUploadName("a\x01" "b\x07\x7f.txt") == "ab.txt", "control characters go");
    check(sanitizeUploadName(".hidden") == "hidden" && sanitizeUploadName("...x") == "x", "no leading dot");
    check(sanitizeUploadName("a..b.txt") == "a.b.txt", "no ..");
    check(sanitizeUploadName("..").empty() && sanitizeUploadName("").empty() && sanitizeUploadName("a/").empty()
              && sanitizeUploadName("\x01\x02").empty() && sanitizeUploadName("   ").empty(),
          "nothing left: empty");
    check(sanitizeUploadName("my file (1).txt") == "my file (1).txt", "spaces stay");
    {
        const std::string longName = std::string(300, 'a') + ".pdf";
        const std::string cut = sanitizeUploadName(longName);
        check(cut.size() == kMaxUploadName && cut.substr(cut.size() - 4) == ".pdf", "a long name is cut, the extension kept");
        std::string utf8;
        for (int i = 0; i < 100; ++i)
            utf8 += "\xC3\xA4"; // 200 bytes of two-byte characters
        const std::string cutUtf8 = sanitizeUploadName(utf8);
        check(cutUtf8.size() <= kMaxUploadName && cutUtf8.size() % 2 == 0, "and never in the middle of a character");
    }

    // An inbox left by an earlier run: an old file, an empty directory, a fresh file of an unknown session.
    writeFile(inbox + "/wold/old.txt", "old");
    ageFile(inbox + "/wold/old.txt", 25);
    fs::create_directories(inbox + "/wempty");
    writeFile(inbox + "/wghost/new.txt", "new");

    const int port = freePortPair();
    DaemonProcess daemon;
    daemon.start(g_pvai, port, 500, false, {{"PVAI_UPLOAD_IDLE", "2"}, {"PVAI_INBOX_SWEEP", "3"}, {"PVAI_CODEX", ""}});
    check(!fs::exists(inbox + "/wold") && !fs::exists(inbox + "/wempty"), "at the start: old files and empty directories are gone");
    check(fs::exists(inbox + "/wghost/new.txt"), "a fresh file of a session not known yet stays at the start");

    LineClient app;
    app.send(hello());
    const json welcome = app.next("welcome");
    check(welcome.value("upload", json()) == json({{"maxFile", 524288000}, {"maxSession", 1073741824}, {"maxProposal", 524288000}, {"maxOutbox", 1073741824}}), "welcome.upload: " + welcome.dump());
    check(welcome.value("fetch", json()) == json({{"maxFile", 524288000}}), "welcome.fetch by default: " + welcome.dump());

    auto wrapper = std::make_unique<LineClient>();
    wrapper->send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wup"}, {"cwd", "/x"}, {"label", "up"}});
    hook("wup", {{"hook_event_name", "SessionStart"}, {"session_id", "c-1"}, {"source", "startup"}});
    app.next("sessions", [](const json &m) {
        for (const auto &s : m.value("sessions", json::array()))
            if (s.value("id", "") == "wup" && s.value("state", "") == "idle")
                return true;
        return false;
    });
    const std::string dir = inbox + "/wup";

    // ---- A good upload: the line and the bytes in one write; the bytes hold newlines and JSON.
    const std::string data = content(100000);
    json done;
    {
        LineClient c;
        c.send(hello());
        c.sendRaw(uploadLine("wup", "report.txt", data, "u1").dump() + "\n" + data);
        done = answer(c);
        check(done.value("type", "") == "uploaded" && done.value("ref", "") == "u1" && done.value("session", "") == "wup"
                  && done.value("size", 0) == 100000,
              "uploaded: " + done.dump());
        check(c.next("uploaded", {}, 300).empty(), "once on the upload connection");
    }
    const std::string path = done.value("path", "");
    const std::string name = done.value("name", "");
    check(path == dir + "/" + name && name.size() > 16 && name[8] == '-' && name[15] == '-' && name.substr(16) == "report.txt",
          "the path is absolute, the name has a timestamp: " + path);
    check(readFile(path) == data, "the stored bytes are the sent ones");
    check(privateMode(path, 0600) && privateMode(dir, 0700), "file 0600, directory 0700");
    check(listing(dir).size() == 1, "no .part is left");
    const json heard = app.next("uploaded");
    check(heard.value("path", "") == path && heard.value("ref", "") == "u1", "every app hears it on its main connection");
    check(app.next("uploaded", {}, 300).empty(), "once");

    // The line first, the bytes later.
    const json later = upload("wup", "later.bin", content(5000, 2), false);
    check(later.value("type", "") == "uploaded" && readFile(later.value("path", "")) == content(5000, 2), "the bytes may follow the line later");
    // An empty file.
    const json empty = upload("wup", "empty.txt", "");
    check(empty.value("type", "") == "uploaded" && readFile(empty.value("path", "")).empty(), "an empty file is fine");

    // ---- Refusals.
    {
        app.drain();
        const std::size_t before = listing(dir).size();
        std::string bad = uploadLine("wup", "x.txt", data).dump();
        LineClient c;
        c.send(hello());
        c.sendRaw(bad + "\n" + std::string(data.size(), 'z'));
        json r = answer(c);
        check(r.value("type", "") == "rejected" && r.value("reason", "") == "checksum" && r.value("ref", "") == "r1" && r.value("session", "") == "wup",
              "a wrong checksum: " + r.dump());
        check(listing(dir).size() == before, "and nothing is left, no .part either");
        check(app.next("uploaded", {}, 300).empty(), "no app hears of it");

        json line = uploadLine("wup", "x.txt", data);
        line["size"] = kMaxUploadFile + 1;
        LineClient big;
        big.send(hello());
        big.send(line);
        r = answer(big);
        check(r.value("reason", "") == "too-large", "more than 500 MiB: too-large: " + r.dump());

        LineClient unknown;
        unknown.send(hello());
        unknown.sendRaw(uploadLine("nosuch", "x.txt", data).dump() + "\n" + data);
        check(answer(unknown).value("reason", "") == "unknown-session", "an unknown session");
        check(upload("../x", "x.txt", data).value("reason", "") == "unknown-session", "a session id that is a path: unknown-session");

        LineClient noSha;
        noSha.send(hello());
        noSha.send({{"type", "upload"}, {"ref", 1}, {"session", "wup"}, {"name", "x"}, {"size", 3}, {"sha256", "nope"}});
        check(answer(noSha).value("reason", "") == "bad-request", "a malformed line: bad-request");

        for (const char *badName : {"", "..", "///", "\x01"}) {
            const json n = upload("wup", badName, "abc");
            check(n.value("reason", "") == "bad-name", std::string("a name with nothing left: bad-name for '") + (badName[0] == 1 ? "\\x01" : badName) + "'");
        }

        // Truncated: the connection ends before `size` bytes.
        LineClient shortClient;
        shortClient.send(hello());
        shortClient.sendRaw(uploadLine("wup", "short.txt", data).dump() + "\n" + data.substr(0, 400));
        shortClient.shutdownWrite();
        r = answer(shortClient);
        check(r.value("reason", "") == "short", "the connection ends early: short: " + r.dump());
        // Silent: no bytes for 2 s (PVAI_UPLOAD_IDLE in this test).
        LineClient idle;
        idle.send(hello());
        idle.sendRaw(uploadLine("wup", "idle.txt", data).dump() + "\n" + data.substr(0, 400));
        r = answer(idle, 6000);
        check(r.value("reason", "") == "short", "no bytes for the idle time: short: " + r.dump());
        for (const auto &file : listing(dir))
            check(file.size() < 5 || file.substr(file.size() - 5) != ".part", "no .part after a short upload: " + file);
        check(listing(dir).size() == before, "the inbox is as it was");
        // The daemon is alive and the main connection too.
        app.send({{"type", "ping"}});
        check(!app.next("pong").empty(), "the daemon goes on");
    }

    // ---- Names: sanitised, stamped, never overwritten.
    {
        const json up = upload("wup", "../../etc/passwd", "root");
        check(up.value("type", "") == "uploaded" && fs::path(up.value("path", "")).parent_path() == dir
                  && up.value("name", "").substr(16) == "passwd",
              "../../etc/passwd lands in the inbox as passwd: " + up.dump());
        const json control = upload("wup", "a\x01" "b\x07.txt", "x");
        check(control.value("name", "").substr(16) == "ab.txt", "control characters are dropped");
        std::set<std::string> names;
        for (int i = 0; i < 4; ++i) {
            const json same = upload("wup", "same.txt", "v" + std::to_string(i));
            names.insert(same.value("name", ""));
            check(readFile(same.value("path", "")) == "v" + std::to_string(i), "collision " + std::to_string(i) + ": its own bytes");
        }
        check(names.size() == 4, "four uploads of one name: four files");
        bool counter = false;
        for (const auto &n : names)
            counter = counter || n.find("same-2.txt") != std::string::npos;
        check(counter, "the counter goes before the extension");
        std::string longName(300, 'q');
        const json lng = upload("wup", longName + ".pdf", "x");
        check(lng.value("name", "").size() <= 16 + kMaxUploadName && lng.value("name", "").substr(lng.value("name", "").size() - 4) == ".pdf",
              "a long name is cut");
    }

    // ---- A second session with files of its own.
    LineClient quotaWrapper; // stays until the end: its session keeps its directory
    {
        quotaWrapper.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wq"}, {"cwd", "/x"}, {"label", "q"}});
        quotaWrapper.next(200);
        check(upload("wq", "a.bin", "a").value("type", "") == "uploaded", "a file for the other session");
        check(upload("wq", "b.bin", "b").value("type", "") == "uploaded", "and a second");
    }

    // ---- Files in a prompt.
    {
        const json two = upload("wup", "my file.txt", "spaced");
        const json plain = upload("wup", "plain.txt", "plain");
        const std::string spaced = two.value("path", ""), simple = plain.value("path", "");
        check(simple.compare(0, inbox.size(), inbox) == 0, "uploaded.path is canonical: " + simple);
        app.drain();
        app.send({{"type", "prompt"}, {"ref", 1}, {"session", "wup"}, {"text", "look"}, {"files", {simple}}});
        check(app.next("accepted").value("delivery", "") == "typed", "a prompt with files is accepted");
        check(wrapper->next("type").value("text", "") == "look\n\n" + simple, "Claude Code: the path after a blank line");
        hook("wup", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", "look"}});
        hook("wup", {{"hook_event_name", "Stop"}, {"last_assistant_message", "ok"}});
        wrapper->drain();
        app.send({{"type", "prompt"}, {"ref", 2}, {"session", "wup"}, {"text", ""}, {"files", {spaced, simple}}});
        check(app.next("accepted").value("ref", 0) == 2, "only files, no text: accepted");
        const std::string typed = wrapper->next("type").value("text", "");
        check(typed == "Attached:\n\"" + spaced + "\"\n" + simple, "one path per line, one with a space quoted: " + typed);
        hook("wup", {{"hook_event_name", "UserPromptSubmit"}, {"prompt", typed}});
        hook("wup", {{"hook_event_name", "Stop"}, {"last_assistant_message", "ok"}});
        wrapper->drain();

        auto refused = [&](const json &files, const std::string &why) {
            app.send({{"type", "prompt"}, {"ref", 3}, {"session", "wup"}, {"text", "x"}, {"files", files}});
            const json r = app.next("rejected");
            check(r.value("reason", "") == "bad-file" && r.value("ref", 0) == 3, "bad-file for " + why + ": " + r.dump());
        };
        refused({"/etc/passwd"}, "a file outside the inbox");
        refused({dir + "/../wq/a.bin"}, "a path that climbs out and into another session's inbox");
        if (makeSymlink("/etc/passwd", dir + "/link"))
            refused({dir + "/link"}, "a symlink out of the inbox");
        else
            linksSkipped("a symlink out of the inbox");
        refused({dir}, "the directory itself");
        refused({dir + "/nosuch"}, "a missing file");
        refused({"relative.txt"}, "a relative path");
        refused(json(5), "files that is no array");
        refused({5}, "an entry that is no string");
        refused({std::string(inbox + "/wq/" + listing(inbox + "/wq")[0])}, "a file of another session");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        check(wrapper->next("type", {}, 300).empty(), "nothing of it was typed");
        app.send({{"type", "prompt"}, {"ref", 4}, {"session", "wup"}, {"text", ""}});
        check(app.next("rejected").value("reason", "") == "empty", "no text and no files is still empty");
    }

    // ---- The CLI.
    {
        writeFile(home.path + "/cli.txt", "from the cli");
        RunResult r = runPvai(g_pvai, "upload wup " + home.path + "/cli.txt");
        const json answered = json::parse(r.out, nullptr, false);
        check(r.status == 0 && answered.value("type", "") == "uploaded" && readFile(answered.value("path", "")) == "from the cli",
              "pvai upload: " + r.out);
        r = runPvai(g_pvai, "upload nosuch " + home.path + "/cli.txt");
        check(r.status == 1 && r.out.find("unknown-session") != std::string::npos, "pvai upload to an unknown session fails: " + r.out);
    }

    // ---- Cleanup: the periodic pass (every 3 s here) and the end of a session.
    {
        writeFile(dir + "/stale.txt", "stale");
        ageFile(dir + "/stale.txt", 25);
        check(gone(dir + "/stale.txt"), "the sweep removes a file older than 24 h");
        check(fs::exists(dir), "and keeps the session's directory with its newer files");
        std::this_thread::sleep_for(std::chrono::seconds(4));
        check(fs::exists(inbox + "/wghost/new.txt"), "the sweep keeps a fresh file of a session that does not exist");
        ageFile(inbox + "/wghost/new.txt", 25);
        check(gone(inbox + "/wghost"), "and removes the directory of a session that does not exist once its files are old");
        fs::create_directories(inbox + "/wnone");
        check(gone(inbox + "/wnone"), "and an empty one");
        wrapper->drain();
        wrapper.reset();
    }
    app.next("sessions", [](const json &m) {
        for (const auto &s : m.value("sessions", json::array()))
            if (s.value("id", "") == "wup")
                return false;
        return true;
    });
    check(gone(dir), "when the session ends its inbox directory goes");
    check(fs::exists(inbox + "/wq"), "another session's directory stays");

    daemon.stop();
    makingRoom(g_pvai, inbox, home.path + "/room.log");
    ::unlink(homeLink.c_str());
    return finish();
}
