// The support report (docs/PROTOCOL.md, "Support report"): the replacements,
// the journal detection, the `report` request against a real daemon (an owner,
// a guest, a second request while one runs, the time limit), `pvai report` with
// and without a daemon, and a daemon that logs to a journal (on Linux, with a
// stand-in for journalctl). Every name and value here is made up.
//
// usage: pvai-report-test /path/to/pvai
#include "support.h"

#include "pairing.h"
#include "report.h"
#include "text.h"
#include "tls.h"

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>

#ifndef _WIN32 // (sys.h has them on Windows)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/stat.h>
#endif

#include <fstream>

using namespace pvai;
using namespace pvai::test;
using pvai::test::binfile::readFile;
using pvai::test::textfile::writeFile;
namespace fs = std::filesystem;

namespace {

const std::string kPrint = "abcdefgh234567abcdefgh234567abcdefgh234567abcdefgh23"; // 52 of base32

void replacements()
{
    check(kPrint.size() == 52, "the made-up fingerprint has 52 characters");
    const std::vector<std::string> homes = {"/home/ann"};
    {
        // Claude Code writes one '-' for a character, not one for each byte of it.
        const std::vector<std::string> umlaut = {"/home/j\xc3\xbcrgen"};
        const std::string got = redact("/home/j\xc3\xbcrgen/.claude/projects/-home-j-rgen-proj/x.jsonl", umlaut);
        check(got == "~/.claude/projects/~-proj/x.jsonl", "a home folder with an umlaut -> \"" + got + "\"");
    }
    const std::string hex40 = "0123456789abcdef0123456789abcdef01234567";
    const struct {
        std::string in, out;
    } table[] = {
        // the home directory
        {"/home/ann", "~"},
        {"/home/ann/", "~/"},
        {"cwd /home/ann/proj, then \"/home/ann\".", "cwd ~/proj, then \"~\"."},
        {"file:///home/ann/a.txt", "file://~/a.txt"},
        {"/home/anna/proj /home/ann-old /home/ann.bak /srv/home/x", "/home/anna/proj /home/ann-old /home/ann.bak /srv/home/x"},
        {"/opt/tool/bin", "/opt/tool/bin"},
        {"/home/ann/.claude/projects/-home-ann-proj/x.jsonl", "~/.claude/projects/~-proj/x.jsonl"},
        {"/p/-home-anna-proj /p/-home-ann a -home-ann-x", "/p/-home-anna-proj /p/~ a -home-ann-x"},
        // fingerprints
        {"paired " + kPrint + ".", "paired abcdefgh…."},
        {"fp=" + kPrint + ",x", "fp=abcdefgh…,x"},
        {kPrint.substr(1), "<token>"}, // 51 characters are no fingerprint, but long and mixed
        // tokens and keys
        {"key sk-ant-api03-abc123 end", "key <token> end"},
        {"sk-proj0123456789abcdefgh", "<token>"},
        {"a task-force sk-ip", "a task-force sk-ip"},
        {"Authorization: Bearer abc.def-123_x=", "Authorization: Bearer <token>"},
        {"the bearer of it", "the bearer of it"},
        {"jwt eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxIn0.c2lnbmF0dXJl done", "jwt <token> done"},
        {"www.example.com a.b.c 1.2.3", "www.example.com a.b.c 1.2.3"},
        {"commit " + hex40, "commit <token>"},
        {"commit 01234abcdef", "commit 01234abcdef"},
        {std::string(48, 'a') + " " + std::string(48, '7'), std::string(48, 'a') + " " + std::string(48, '7')},
        {"an ordinary word", "an ordinary word"},
        {"0d9f3c2a-1b2c-4d5e-8f90-123456789abc", "0d9f3c2a-1b2c-4d5e-8f90-123456789abc"},
        // links
        {"open https://example.com/a/b?code=123&x=y now", "open https://example.com/a/b?… now"},
        {"https://example.com/cb#access=abc", "https://example.com/cb?…"},
        {"https://user:secret@example.com:8/p?q=1", "https://example.com:8/p?…"},
        {"see https://example.com/a/b.", "see https://example.com/a/b."},
        {"git https://user:secret@example.com/r.git end", "git https://example.com/r.git end"},
        {"link pvai://pair?host=h.example&code=abc&fp=" + kPrint + " end", "link <pairing link> end"},
        {"\"pvai://share?x=1\"", "\"<pairing link>\""},
        {"pvai:pair?code=1", "<pairing link>"},
        {"2026-01-01 pvai: session w1: ready, pvai::test", "2026-01-01 pvai: session w1: ready, pvai::test"},
    };
    for (const auto &row : table) {
        const std::string got = redact(row.in, homes);
        check(got == row.out, "redact \"" + row.in + "\" -> \"" + got + "\"");
    }
    check(redact("/x/y", {"/"}) == "/x/y", "\"/\" is nobody's home");
}

#ifdef _WIN32
// The profile folder in both spellings, in any case, and Claude Code's name
// for a project below it. The homes come from reportHomes(), as in the report.
void windowsReplacements()
{
    const char *h = std::getenv("HOME"), *p = std::getenv("USERPROFILE");
    const std::string home = h ? h : "", profile = p ? p : "";
    ::setenv("HOME", "C:\\Users\\x", 1);
    ::setenv("USERPROFILE", "C:\\Users\\x", 1);
    const std::vector<std::string> homes = reportHomes();
    ::setenv("HOME", home.c_str(), 1);
    ::setenv("USERPROFILE", profile.c_str(), 1);
    const struct {
        std::string in, out;
    } table[] = {
        {"C:\\Users\\x", "~"},
        {"C:/Users/x", "~"},
        {"c:\\users\\X\\proj", "~\\proj"},
        {"C:/USERS/X/proj", "~/proj"},
        {"cwd \"C:\\Users\\x\\a b\", C:/Users/x.", "cwd \"~\\a b\", ~."},
        {"C:\\Users\\xavier C:/Users/x-old D:\\Users\\x", "C:\\Users\\xavier C:/Users/x-old D:\\Users\\x"},
        {"C--Users-x-proj", "~-proj"},
        {"C:\\Users\\x\\.claude\\projects\\C--Users-x-proj\\a.jsonl", "~\\.claude\\projects\\~-proj\\a.jsonl"},
        {"C:/Users/x/.claude/projects/c--users-X-proj", "~/.claude/projects/~-proj"},
        {"/p/C--Users-xavier-proj", "/p/C--Users-xavier-proj"},
    };
    for (const auto &row : table) {
        const std::string got = redact(row.in, homes);
        check(got == row.out, "redact \"" + row.in + "\" -> \"" + got + "\"");
    }
    // Claude Code writes one '-' for a character, not one for each byte of it.
    const std::vector<std::string> umlaut = {"C:/Users/J\xc3\xbcrgen"};
    const std::string got = redact("C:/Users/J\xc3\xbcrgen/.claude/projects/C--Users-J-rgen-proj", umlaut);
    check(got == "~/.claude/projects/~-proj", "a profile folder with an umlaut -> \"" + got + "\"");
}
#endif

void detection()
{
    const std::string user = "0::/user.slice/user-7.slice/user@7.service/app.slice/pvai.service\n";
    auto unit = journalUnit("8:42", 8, 42, user);
    check(unit && unit->unit == "pvai.service" && unit->user, "a user unit");
    unit = journalUnit("8:42", 8, 42, "0::/system.slice/pvai-demo.service\n");
    check(unit && unit->unit == "pvai-demo.service" && !unit->user, "a system unit");
    unit = journalUnit("8:42", 8, 42, "12:pids:/x\n1:name=systemd:/system.slice/pvai.service\n");
    check(unit && unit->unit == "pvai.service" && !unit->user, "cgroup v1");
    check(!journalUnit("8:43", 8, 42, user), "stderr is another file");
    check(!journalUnit("", 8, 42, user), "no JOURNAL_STREAM");
    check(!journalUnit("8:42x", 8, 42, user), "a damaged JOURNAL_STREAM");
    check(!journalUnit("8:42", 8, 42, "0::/user.slice/user-7.slice/session-3.scope\n"), "no unit in the cgroup");
    check(!journalUnit("8:42", 8, 42, "0::/user.slice/user-7.slice/user@7.service/app.scope\n"), "the user manager is not the unit");
    const auto join = [](const std::vector<std::string> &argv) {
        std::string out;
        for (const auto &word : argv)
            out += (out.empty() ? "" : " ") + word;
        return out;
    };
    check(join(journalCommand({"pvai.service", true}, 501, false)) == "journalctl --user -u pvai.service -n 501 --no-pager --no-hostname -o short-iso",
          "the command of a user unit");
    check(join(journalCommand({"pvai.service", false}, 50, true)) == "journalctl -u pvai.service -n 50 --no-pager --no-hostname -o short-iso -f",
          "the command of a system unit, followed");
}

void limits()
{
    // A log that escaping makes six times as long: the answer stays under its limit.
    std::string log;
    for (int i = 0; i < 500; ++i)
        log += std::string(500, '\x01') + "\n";
    const json answer = reportAnswer(1, json::array({reportSection("system", "System", "a\x1b[31mb")}), log, {});
    check(Conn::line(answer).size() < kReportMaxLine, "an answer of much escaping is shortened");
    check(answer["sections"].back().value("text", "").rfind("(the last ", 0) == 0, "and says so");
    check(answer["sections"][0].value("text", "").find('\x1b') == std::string::npos, "no escape sequence in a section");
}

json sectionOf(const json &report, const std::string &id)
{
    for (const json &section : report.value("sections", json::array()))
        if (section.value("id", "") == id)
            return section;
    return json::object();
}

std::string textOf(const json &report, const std::string &id) { return sectionOf(report, id).value("text", ""); }

bool has(const std::string &text, const std::string &part) { return text.find(part) != std::string::npos; }

const char *kClosing = "This report was not sent anywhere. Read it before you share it: it can name folders, devices and hosts, "
                       "and it can hold the first words of prompts.\n"
                       "An issue on GitHub is public. Remove what should not be.\n"
                       "Report a problem with pvai: https://github.com/Phisys-Ltd/pvai/issues";

// A guest's `hello` and `report` over direct access; what came back, by type.
std::vector<json> guestTalk(int port, const std::string &key, const std::string &cert)
{
    std::vector<json> out;
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
    static const unsigned char alpn[] = {6, 'p', 'v', 'a', 'i', '/', '1'};
    SSL_CTX_set_alpn_protos(ctx, alpn, sizeof alpn);
    BIO *kb = BIO_new_mem_buf(key.data(), static_cast<int>(key.size()));
    BIO *cb = BIO_new_mem_buf(cert.data(), static_cast<int>(cert.size()));
    EVP_PKEY *pkey = PEM_read_bio_PrivateKey(kb, nullptr, nullptr, nullptr);
    X509 *x = PEM_read_bio_X509(cb, nullptr, nullptr, nullptr);
    SSL_CTX_use_certificate(ctx, x);
    SSL_CTX_use_PrivateKey(ctx, pkey);
    const int fd = cloexecSocket(AF_INET);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(static_cast<uint16_t>(port));
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#ifdef _WIN32
    const DWORD limit = 3000; // milliseconds there
#else
    timeval limit{3, 0};
#endif
    sys::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    SSL *ssl = SSL_new(ctx);
    if (sys::connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof to) == 0 && SSL_set_fd(ssl, sys::sslFd(fd)) == 1 && SSL_connect(ssl) == 1) {
        const std::string lines = json({{"type", "hello"}, {"client", "report-test"}, {"version", "0"}}).dump() + "\n"
            + json({{"type", "report"}, {"ref", 5}}).dump() + "\n";
        SSL_write(ssl, lines.data(), static_cast<int>(lines.size()));
        std::string buffer;
        char chunk[4096];
        for (bool done = false; !done;) {
            const int n = SSL_read(ssl, chunk, sizeof chunk);
            if (n <= 0)
                break;
            buffer.append(chunk, static_cast<std::size_t>(n));
            for (std::size_t end; (end = buffer.find('\n')) != std::string::npos; buffer.erase(0, end + 1)) {
                out.push_back(json::parse(buffer.substr(0, end), nullptr, false));
                done = done || out.back().value("type", "") == "rejected" || out.back().value("type", "") == "report";
            }
        }
    }
    ERR_clear_error();
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    X509_free(x);
    EVP_PKEY_free(pkey);
    BIO_free(kb);
    BIO_free(cb);
    sys::close(fd);
    return out;
}

std::string printOf(const std::string &cert)
{
    BIO *bio = BIO_new_mem_buf(cert.data(), static_cast<int>(cert.size()));
    X509 *x = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    const std::string print = fingerprint(x);
    X509_free(x);
    BIO_free(bio);
    return print;
}

json askReport(LineClient &app, int ref, int ms = 15000)
{
    app.send({{"type", "report"}, {"ref", ref}});
    return app.next("report", {}, ms);
}

void greet(LineClient &app, json *welcome = nullptr)
{
    app.send({{"type", "hello"}, {"client", "report-test"}, {"version", "0"}});
    const json got = app.next("welcome");
    if (welcome)
        *welcome = got;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s /path/to/pvai\n", argv[0]);
        return 2;
    }
#ifndef _WIN32
    ::signal(SIGPIPE, SIG_IGN);
#endif
    const std::string pvai = fs::absolute(argv[1]).string();
    replacements();
#ifdef _WIN32
    windowsReplacements();
#endif
    detection();
    limits();

    const TestHome home;
    ::unsetenv(kEnvId);
    ::unsetenv("JOURNAL_STREAM");
    const std::string proj = home.path + "/proj";
    fs::create_directories(proj);

    std::string guestKey, guestCert, ownerKey, ownerCert;
    makeIdentity("guest", guestKey, guestCert);
    makeIdentity("owner", ownerKey, ownerCert);
    const std::string ownerPrint = printOf(ownerCert), guestPrint = printOf(guestCert);
    Devices devices(devicesPath());
    devices.add({ownerPrint, "Test phone", 1700000000, 0, std::nullopt, false});
    devices.add({guestPrint, "Guest phone", 1700000000, 0, Guest{"claude", "wa", "", 0, false, "active"}, false});

    // Without a daemon and without a log.
    {
        const RunResult r = runPvai(pvai, "report");
        check(r.status == 0 && has(r.out, "Service\nthe daemon is not running") && has(r.out, kClosing),
              "pvai report without a daemon: a report and the closing lines, exit 0");
        check(has(r.out, "there is no daemon log at "), "and it says that there is no log");
        check(has(r.out, "\"Test phone\": owner") && has(r.out, "not known without the daemon"), "the devices come from the file");
        check(!has(r.out, home.path) && has(r.out, "~/"), "the home directory is ~");
#ifdef _WIN32
        std::string backslashed = home.path;
        std::replace(backslashed.begin(), backslashed.end(), '/', '\\');
        check(!has(r.out, backslashed), "with backslashes too");
#endif
        check(!has(r.out, ownerPrint) && has(r.out, ownerPrint.substr(0, 8) + "…"), "fingerprints are short");
        check(!fs::exists(daemonSocket()), "no daemon was started");
    }

    // A long log, part of it in the rotated file.
    {
        std::ofstream old(runtimeDir() + "/daemon.log.old");
        for (int i = 0; i < 400; ++i)
            old << "old line " << i << "\n";
        std::ofstream log(runtimeDir() + "/daemon.log");
        for (int i = 0; i < 300; ++i)
            log << "line " << i << " in " << home.path << "/proj\n";
#ifdef _WIN32
        // As Windows programs write it, and Claude Code's folder of the project.
        std::string upper = home.path, dashed = home.path;
        std::replace(upper.begin(), upper.end(), '/', '\\');
        for (char &c : upper)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        for (char &c : dashed)
            if (!std::isalnum(static_cast<unsigned char>(c)))
                c = '-';
        log << "windows " << upper << "\\PROJ and projects\\" << dashed << "-proj\n";
#endif
    }
    const int port = freePortPair();
    DaemonProcess daemon;
    const auto start = [&](std::vector<std::pair<std::string, std::string>> env) {
        env.emplace_back("PVAI_CODEX", "");
        env.emplace_back("PVAI_SHARE_GRACE", "600");
        daemon.start(pvai, port, 500, true, env);
    };
    start({});
    {
        LineClient wrapper;
        wrapper.send({{"type", "register"}, {"version", kVersion}, {"id", "wa"}, {"cwd", proj}, {"label", "secret title"}});
        LineClient app;
        json welcome;
        greet(app, &welcome);
        check(welcome.value("report", false), "an owner's welcome has report: true");
        check(welcome.value("home", "") == homeDir(), "an owner's welcome has home: " + welcome.value("home", "(none)"));
        const json report = askReport(app, 1);
        std::string ids;
        for (const json &section : report.value("sections", json::array()))
            ids += section.value("id", "") + " ";
        check(report.value("ref", 0) == 1 && report.value("version", 0) == 1 && ids == "system service assistants access log ",
              "the answer: ref, version 1, the five sections in order: " + ids);
        const std::string time = report.value("time", "");
        check(time.size() == 25 && time[10] == 'T' && (time[19] == '+' || time[19] == '-') && time[22] == ':' && unixMillis(time) > 0,
              "time is ISO 8601 with the offset: " + time);
        check(!has(report.dump(), home.path), "no home path anywhere");
        check(has(textOf(report, "system"), "host name: testhost") && has(textOf(report, "system"), std::string("pvai ") + kVersion),
              "system: version and host name");
        const std::string service = textOf(report, "service");
        check(has(service, "protocol version: 2") && has(service, "direct access on 127.0.0.1:" + std::to_string(port + 1))
                  && has(service, "wa  claude  ") && has(service, "~/proj") && !has(service, "secret title"),
              "service: port, direct access, the session without its title: " + service);
        check(has(textOf(report, "assistants"), "Codex: not installed"), "assistants: " + textOf(report, "assistants"));
        const std::string access = textOf(report, "access");
        check(has(access, "\"Test phone\": owner") && has(access, "guest of session wa") && has(access, ownerPrint.substr(0, 8) + "…")
                  && !has(access, ownerPrint) && has(access, "addresses blocked now: 0") && has(access, "pairing window open: no")
                  && has(access, "invitation open: no"),
              "access: the devices and what is open: " + access);
        const std::string log = textOf(report, "log");
#ifdef _WIN32
        // Where the test's home lies in the real profile (as on GitHub's runner), the
        // profile is what becomes ~ in the upper case path.
        std::string upperHome = home.path, profile = ::getenv("USERPROFILE") ? ::getenv("USERPROFILE") : "";
        for (std::string *path : {&upperHome, &profile}) {
            std::replace(path->begin(), path->end(), '/', '\\');
            for (char &c : *path)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        const std::string below = !profile.empty() && upperHome.rfind(profile + "\\", 0) == 0 ? upperHome.substr(profile.size()) : "";
        const auto logged = log.find("windows ");
        check(has(log, "windows ~" + below + "\\PROJ and projects\\~-proj"),
              "log: backslashes, upper case and the project's folder name: "
                  + (logged == std::string::npos ? std::string("no such line") : log.substr(logged, log.find('\n', logged) - logged)));
        check(has(service, "started: not by a service that can be told"), "service: not started by the task, no terminal: " + service);
#endif
        check(log.rfind("(the last 500 lines)\n", 0) == 0 && std::count(log.begin(), log.end(), '\n') == 500 && has(log, "old line 399")
                  && !has(log, "old line 199\n") && has(log, "line 299 in ~/proj"),
              "log: the last 500 lines of both files, and the note first");

        // Long lines: the size limit counts.
        {
            std::ofstream out(runtimeDir() + "/daemon.log");
            for (int i = 0; i < 400; ++i)
                out << "row " << i << " " << std::string(2000, '.') << "\n";
        }
        const std::string cut = textOf(askReport(app, 2), "log");
        check(cut.size() <= kReportLogBytes && cut.rfind("(the last ", 0) == 0 && has(cut, "\nrow 399 ") && !has(cut, "row 0 "),
              "log: at most 256 KiB, cut at the start of a line: " + std::to_string(cut.size()));
        check(cut.find("\nrow ") == cut.find('\n'), "the first line after the note is a whole one");

        const RunResult r = runPvai(pvai, "report");
        check(r.status == 0 && r.out.rfind("System\npvai ", 0) == 0 && has(r.out, "\n\nService\nthe daemon runs since ")
                  && has(r.out, "\n\nAssistants\n") && has(r.out, "\n\nAccess\n") && has(r.out, "\n\nLog\n") && has(r.out, kClosing)
                  && has(r.out, "row 399 "),
              "pvai report with a daemon prints the sections and the closing lines");

        // The guest of the session, while that runs.
        const std::vector<json> got = guestTalk(port + 1, guestKey, guestCert);
        json guestWelcome, rejected;
        bool answered = false;
        for (const json &m : got) {
            if (m.value("type", "") == "welcome")
                guestWelcome = m;
            if (m.value("type", "") == "rejected")
                rejected = m;
            answered = answered || m.value("type", "") == "report";
        }
        check(guestWelcome.is_object() && guestWelcome.contains("guest") && !guestWelcome.contains("report"), "a guest's welcome has no report");
        check(!guestWelcome.contains("home"), "a guest's welcome has no home");
        check(!guestWelcome.contains("installedBy"), "a guest's welcome has no installedBy");
        check(rejected.is_object() && rejected.value("reason", "") == "guest-denied" && rejected.value("ref", 0) == 5 && !answered,
              "a guest's report: guest-denied");
    }
    daemon.stop();

    // One at a time.
    start({{"PVAI_TEST_REPORT_DELAY_MS", "1500"}});
    {
        LineClient app, other;
        greet(app);
        greet(other);
        app.send({{"type", "report"}, {"ref", 1}});
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        other.send({{"type", "report"}, {"ref", 2}});
        const json busy = other.next("rejected", {}, 1000);
        check(busy.value("reason", "") == "busy" && busy.value("ref", 0) == 2, "a second request while one runs: busy");
        other.send({{"type", "ping"}});
        check(!other.next("pong", {}, 500).empty(), "and the daemon's loop goes on");
        check(!app.next("report", {}, 6000).empty(), "the first one is answered");
        check(!askReport(other, 3, 6000).empty(), "and then the next one");
    }
    daemon.stop();

    // A helper that does not finish: the answer comes all the same.
    start({{"PVAI_TEST_REPORT_DELAY_MS", "60000"}});
    {
        LineClient app;
        greet(app);
        const json report = askReport(app, 1);
        check(textOf(report, "log") == "the log could not be read in time" && !textOf(report, "system").empty(),
              "over the time limit: the other sections, and the log section says so");
    }
    daemon.stop();

#ifdef __linux__
    // A daemon that logs to a journal: JOURNAL_STREAM names its stderr (this
    // test's), the cgroup is given, journalctl is a stand-in.
    {
        const std::string bin = home.path + "/fakebin";
        fs::create_directories(bin);
        const auto journalctl = [&](const std::string &body) { writeFile(bin + "/journalctl", "#!/bin/sh\n" + body, true); };
        journalctl("echo \"$@\" > \"$HOME/journalctl.args\"\necho \"2026-01-01T10:00:00+01:00 testhost pvai[1]: from the journal $HOME/x\"\n");
        struct stat st{};
        ::fstat(2, &st);
        start({{"PATH", bin + ":/usr/bin:/bin"},
               {"JOURNAL_STREAM", std::to_string(st.st_dev) + ":" + std::to_string(st.st_ino)},
               {"PVAI_TEST_CGROUP", "0::/user.slice/user-7.slice/user@7.service/app.slice/pvai-test.service"}});
        LineClient app;
        greet(app);
        json report = askReport(app, 1);
        check(textOf(report, "log") == "2026-01-01T10:00:00+01:00 testhost pvai[1]: from the journal ~/x",
              "the log section comes from the journal: " + textOf(report, "log"));
        check(has(textOf(report, "service"), "started: systemd user unit pvai-test.service"), "service: the unit");
        check(readFile(home.path + "/journalctl.args").rfind("--user -u pvai-test.service -n 501 --no-pager --no-hostname -o short-iso", 0) == 0,
              "journalctl's arguments");
        const std::string env = "PATH=" + bin + ":/usr/bin:/bin";
        RunResult r = runPvai(pvai, "log", env);
        check(r.status == 0 && has(r.out, "from the journal") && has(r.out, "daemon.log holds other lines"), "pvai log reads the journal: " + r.out);
        check(readFile(home.path + "/journalctl.args").rfind("--user -u pvai-test.service --no-pager --no-hostname -o short-iso", 0) == 0,
              "pvai log: the whole log of the unit");
        r = runPvai(pvai, "log -f", env);
        check(r.status == 0 && readFile(home.path + "/journalctl.args").rfind("--user -u pvai-test.service -n 50 --no-pager --no-hostname -o short-iso -f", 0) == 0,
              "pvai log -f follows the journal");
        journalctl("exit 1\n");
        check(textOf(askReport(app, 2), "log") == "the journal could not be read: journalctl failed", "journalctl fails: the section says so");
        journalctl("echo '-- No entries --'\n");
        check(has(textOf(askReport(app, 3), "log"), "the journal holds no lines"), "an empty journal: the section says so");
        journalctl("exec sleep 30\n");
        check(textOf(askReport(app, 4), "log") == "the journal could not be read: journalctl did not answer in time",
              "journalctl hangs: the section says so");
        daemon.stop();
    }
#endif

    // `pvai log` with neither a file nor a journal.
    fs::remove(runtimeDir() + "/daemon.log");
    {
        const RunResult r = runPvai(pvai, "log");
        check(r.status == 1 && has(r.out, "no daemon log yet") && has(r.out, runtimeDir() + "/daemon.log"), "pvai log says where it would be: " + r.out);
    }
    return finish();
}
