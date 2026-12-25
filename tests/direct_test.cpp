// Direct access against a real daemon: pairing, login, a wrong device, a
// revoked one, an expired and a used code, a bad proof, and the lockout.
// Runs in its own HOME and runtime directory; each case dials from its own
// loopback address so the lockout of one does not spill into the next.
// Where there are no such addresses (macOS has only 127.0.0.1 on lo0), the
// daemon is restarted instead, which forgets the lockout, and the one check
// that needs two addresses is skipped.
//
// usage: pvai-direct-test /path/to/pvai
#include "pairing.h"
#include "support.h"
#ifndef _WIN32
#include <sys/resource.h>
#endif
#include "files.h"
#include "tls.h"

#include <cctype>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>

#include "sys.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>

using namespace pvai;
using namespace pvai::test;

namespace {

std::string g_pvai;
int g_port = 0;
bool g_aliases = true; // 127.0.0.2 and up can be bound
DaemonProcess g_daemon;
std::string g_daemonLog;

// How often the daemon's log (stderr of the test) holds `text`.
int logCount(const std::string &text)
{
    const std::string log = readWholeFile(g_daemonLog);
    int count = 0;
    for (auto at = log.find(text); at != std::string::npos; at = log.find(text, at + 1))
        ++count;
    return count;
}

// PVAI_PREAUTH_MS: the time before a hello is 2 s here, to test it without waiting 10.
// The comparison cases restart it with extraEnv: loopback counts as a local
// address (PVAI_TEST_LOOPBACK_LOCAL, test only) and a request times out after 2.5 s.
std::vector<std::pair<std::string, std::string>> g_extraEnv; // what the daemon runs with now

void startDaemon(const std::vector<std::pair<std::string, std::string>> &extraEnv = {})
{
    g_extraEnv = extraEnv;
    std::vector<std::pair<std::string, std::string>> env = {{"PVAI_PREAUTH_MS", "2000"}};
    env.insert(env.end(), extraEnv.begin(), extraEnv.end());
    g_daemon.start(g_pvai, g_port + 1, 500, false, env);
}

void stopDaemon() { g_daemon.stop(); }

// Before a case that needs an address without failures behind it.
void freshAddress()
{
    if (g_aliases)
        return;
    stopDaemon();
    startDaemon(g_extraEnv); // the same environment: a case may need PVAI_TEST_LOOPBACK_LOCAL
}

bool canBind(unsigned source)
{
    const int fd = sys::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in from{};
    from.sin_family = AF_INET;
    from.sin_addr.s_addr = htonl(0x7f000000u | source);
    const bool ok = sys::bind(fd, reinterpret_cast<sockaddr *>(&from), sizeof from) == 0;
    sys::close(fd);
    return ok;
}

std::string run(const std::string &args) { return runPvai(g_pvai, args).out; }

struct Link {
    std::string fp, fp2, code;
    int port = 0;
};

Link parseLink(const std::string &link)
{
    Link out;
    auto field = [&](const std::string &key) {
        const auto at = link.find(key + "=");
        if (at == std::string::npos)
            return std::string();
        const auto end = link.find('&', at);
        return link.substr(at + key.size() + 1, end == std::string::npos ? std::string::npos : end - at - key.size() - 1);
    };
    out.fp = field("fp");
    out.fp2 = field("fp2");
    out.code = field("code");
    out.port = std::atoi(field("port").c_str());
    return out;
}

struct TestDevice {
    std::string key, cert, fingerprint;
};

TestDevice newDevice(const std::string &name, KeyType type = KeyType::Ed25519)
{
    TestDevice d;
    makeIdentity(name, d.key, d.cert, type);
    BIO *bio = BIO_new_mem_buf(d.cert.data(), static_cast<int>(d.cert.size()));
    X509 *x = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    d.fingerprint = fingerprint(x);
    X509_free(x);
    BIO_free(bio);
    return d;
}


// A TLS client connection from 127.0.0.<source>.
struct Client {
    int fd = -1;
    SSL_CTX *ctx = nullptr;
    SSL *ssl = nullptr;
    std::string serverFp;
    bool handshake = false;

    // `sigalgs`: a signature_algorithms list to restrict the client to (a client that cannot do Ed25519).
    Client(const TestDevice &device, int source, const char *sigalgs = nullptr)
    {
        ctx = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
        static const unsigned char alpn[] = {6, 'p', 'v', 'a', 'i', '/', '1'};
        SSL_CTX_set_alpn_protos(ctx, alpn, sizeof alpn);
        BIO *kb = BIO_new_mem_buf(device.key.data(), static_cast<int>(device.key.size()));
        BIO *cb = BIO_new_mem_buf(device.cert.data(), static_cast<int>(device.cert.size()));
        EVP_PKEY *key = PEM_read_bio_PrivateKey(kb, nullptr, nullptr, nullptr);
        X509 *cert = PEM_read_bio_X509(cb, nullptr, nullptr, nullptr);
        SSL_CTX_use_certificate(ctx, cert);
        SSL_CTX_use_PrivateKey(ctx, key);
        X509_free(cert);
        EVP_PKEY_free(key);
        BIO_free(kb);
        BIO_free(cb);

        fd = sys::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in from{};
        from.sin_family = AF_INET;
        from.sin_addr.s_addr = htonl(0x7f000000u | static_cast<unsigned>(g_aliases ? source : 1));
        sys::bind(fd, reinterpret_cast<sockaddr *>(&from), sizeof from);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(static_cast<uint16_t>(g_port));
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (sys::connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof to) != 0)
            return;
#ifdef _WIN32
        const DWORD limit = 3000; // milliseconds there
#else
        timeval limit{3, 0};
#endif
        sys::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
        ssl = SSL_new(ctx);
        SSL_set_fd(ssl, sys::sslFd(fd));
        if (sigalgs)
            SSL_set1_sigalgs_list(ssl, sigalgs);
        handshake = SSL_connect(ssl) == 1;
        if (handshake)
            serverFp = fingerprint(SSL_get0_peer_certificate(ssl));
        ERR_clear_error();
    }

    ~Client()
    {
        if (ssl)
            SSL_free(ssl);
        if (ctx)
            SSL_CTX_free(ctx);
        if (fd >= 0)
            sys::close(fd);
    }

    bool sendLine(const std::string &line)
    {
        const std::string data = line + "\n";
        std::size_t n = 0;
        return handshake && SSL_write_ex(ssl, data.data(), data.size(), &n) == 1;
    }

    // One line, or empty after 3 s, an alert or the end.
    std::string readLine()
    {
        std::string line;
        char c;
        std::size_t n = 0;
        while (handshake && SSL_read_ex(ssl, &c, 1, &n) == 1) {
            if (c == '\n')
                return line;
            line += c;
        }
        ERR_clear_error();
        return {};
    }

    // Logged in: hello is answered with welcome. `protocol` 0: a hello without
    // the field, as an app that speaks protocol 1 sends it.
    bool login(int protocol = 0)
    {
        json hello = {{"type", "hello"}, {"client", "test"}, {"version", "0"}};
        if (protocol)
            hello["protocol"] = protocol;
        if (!sendLine(hello.dump()))
            return false;
        const json answer = json::parse(readLine(), nullptr, false);
        if (!answer.is_object() || answer.value("type", "") != "welcome")
            return false;
        if (answer.value("user", "").empty()) // the user the daemon runs as
            return false;
        readLine(); // the session list and the proposals that follow
        readLine();
        return true;
    }

    std::string pair(const std::string &code, const std::string &name, bool spoil = false)
    {
        std::string proof = hmacHex(base32Decode(code).value_or(""), pairExporter(ssl));
        if (spoil)
            proof[0] = proof[0] == '0' ? '1' : '0';
        sendLine(json({{"type", "pair"}, {"name", name}, {"proof", proof}}).dump());
        return readLine();
    }
};

// The comparison code from the client's own exporter (RFC 8446 7.5).
std::string clientCompareCode(SSL *ssl)
{
    static const char label[] = "EXPORTER-pvai-compare";
    unsigned char out[32];
    if (SSL_export_keying_material(ssl, out, sizeof out, label, sizeof label - 1, nullptr, 0, 0) != 1)
        return {};
    const unsigned value = ((static_cast<unsigned>(out[0]) << 24) | (out[1] << 16) | (out[2] << 8) | out[3]) % 1000000u;
    char text[8];
    std::snprintf(text, sizeof text, "%06u", value);
    return text;
}

std::string typeOf(const std::string &line)
{
    const json message = json::parse(line, nullptr, false);
    return message.is_object() ? message.value("type", "") + (message.contains("reason") ? ":" + message.value("reason", "") : "")
                               : "(none)";
}

} // namespace

// Makes a directory unwritable (chattr +i as root, a mode otherwise); false when
// that did not take. unblockDirectory undoes it either way.
static bool blockDirectory(const std::string &dir)
{
    if (::geteuid() == 0)
        (void)!std::system(("chattr +i '" + dir + "' 2>/dev/null").c_str());
    else
        ::chmod(dir.c_str(), 0500);
    const std::string probe = dir + "/probe";
    const int fd = ::open(probe.c_str(), O_WRONLY | O_CREAT, 0600);
    if (fd < 0)
        return true;
    sys::close(fd);
    ::unlink(probe.c_str());
    return false;
}

static void unblockDirectory(const std::string &dir)
{
    if (::geteuid() == 0)
        (void)!std::system(("chattr -i '" + dir + "' 2>/dev/null").c_str());
    else
        ::chmod(dir.c_str(), 0700);
}

// A TCP connection to the daemon's port from 127.0.0.<source> that says nothing.
struct RawClient {
    int fd = sys::socket(AF_INET, SOCK_STREAM, 0);
    explicit RawClient(int source)
    {
        sockaddr_in from{};
        from.sin_family = AF_INET;
        from.sin_addr.s_addr = htonl(0x7f000000u | static_cast<unsigned>(g_aliases ? source : 1));
        sys::bind(fd, reinterpret_cast<sockaddr *>(&from), sizeof from);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(static_cast<uint16_t>(g_port));
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        check(sys::connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof to) == 0, "caps: connected");
    }
    ~RawClient() { sys::close(fd); }
    RawClient(const RawClient &) = delete;
    // Whether the daemon closed it (within `ms`).
    bool closed(int ms)
    {
        pvai::pollfd p{fd, POLLIN, 0};
        char byte;
        return ::poll(&p, 1, ms) > 0 && sys::read(fd, &byte, 1) <= 0;
    }
};

// Room for the 256 peers of the cap test (macOS starts with 256 descriptors).
void raiseDescriptors()
{
#ifndef _WIN32
    rlimit limit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur < 1024) {
        limit.rlim_cur = std::min<rlim_t>(1024, limit.rlim_max);
        (void)::setrlimit(RLIMIT_NOFILE, &limit);
    }
#endif
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s /path/to/pvai\n", argv[0]);
        return 2;
    }
    ::signal(SIGPIPE, SIG_IGN);
    g_pvai = std::filesystem::absolute(argv[1]).string();
    const TestHome testHome;
    const std::string home = testHome.path;
    g_port = freePortPair();
    // What the daemon says goes to a file: some cases read it.
    g_daemonLog = home + "/daemon-stderr.log";
    if (!std::freopen(g_daemonLog.c_str(), "a", stderr)) {
        std::printf("FAIL the daemon's output goes to %s\n", g_daemonLog.c_str());
        return 1;
    }
    // PVAI_TEST_NO_ALIASES=1 takes the macOS way on Linux too.
    g_aliases = canBind(2) && !std::getenv("PVAI_TEST_NO_ALIASES");
    if (!g_aliases)
        std::printf("note: no 127.0.0.N aliases; the daemon is restarted between cases\n");

    // The listen file: SPEC [no-announce], or off [no-announce].
    {
        auto parsed = [](const std::string &text) { return parseListenSetting(text); };
        check(parsed("").spec.empty() && parsed("").announce, "listen file: empty is off, announce");
        check(parsed("0.0.0.0:7471\n").spec == "0.0.0.0:7471" && parsed("0.0.0.0:7471\n").announce, "listen file: a spec alone announces");
        check(parsed("0.0.0.0:7471 no-announce\n").spec == "0.0.0.0:7471" && !parsed("0.0.0.0:7471 no-announce\n").announce,
              "listen file: spec and no-announce");
        check(parsed("[::1]:7471\tno-announce  \nsecond line\n").spec == "[::1]:7471" && !parsed("[::1]:7471\tno-announce  \n").announce,
              "listen file: tabs, spaces and later lines");
        check(parsed("off no-announce\n").spec.empty() && !parsed("off no-announce\n").announce, "listen file: off no-announce");
        check(parsed("off\n").spec.empty() && parsed("off\n").announce, "listen file: off");
        check(parsed("1.2.3.4:7471 whatever\n").spec == "1.2.3.4:7471" && parsed("1.2.3.4:7471 whatever\n").announce,
              "listen file: an unknown word is ignored");
        check(formatListenSetting({"", true}).empty() && formatListenSetting({"", false}) == "off no-announce\n"
                  && formatListenSetting({"1.2.3.4:7471", false}) == "1.2.3.4:7471 no-announce\n"
                  && formatListenSetting({"1.2.3.4:7471", true}) == "1.2.3.4:7471\n",
              "listen file: what is written");
    }

    // Lockout and the device list, in process.
    {
        Lockout lockout;
        const auto now = Lockout::Clock::now();
        for (int i = 0; i < Lockout::kFailures; ++i)
            lockout.fail("2001:db8:1:2:" + std::to_string(i + 1) + "::7", now);
        check(lockout.blocked("2001:db8:1:2:ffff::1", now), "IPv6 failures count per /64");
        check(!lockout.blocked("2001:db8:1:3::1", now), "another /64 is not blocked");
        for (int i = 0; i < 6000; ++i)
            lockout.fail("10." + std::to_string(i / 250) + "." + std::to_string(i % 250) + ".1", now);
        check(lockout.size() <= Lockout::kMaxEntries, "the lockout map is capped: " + std::to_string(lockout.size()));
        check(lockout.blocked("2001:db8:1:2::9", now), "an entry that blocks stays when the map is full");

        const std::string path = home + "/devices-unit.json";
        {
            std::ofstream out(path);
            out << R"([{"fingerprint":"aa","name":null,"added":"x","lastSeen":null,"guest":{"session":5,"dialogs":"yes","state":null}},{"fingerprint":"bb","name":"B"}])";
        }
        bool ok = false;
        const auto loaded = Devices(path).load(&ok);
        check(ok && loaded.size() == 2 && loaded[0].name.empty() && loaded[0].guest && loaded[0].guest->state == "ended" && loaded[1].name == "B",
              "wrong types in devices.json do not throw: no name, a damaged guest has no access");
        {
            std::ofstream out(path);
            out << "{ not a list";
        }
        Devices(path).load(&ok);
        check(!ok, "an unparsable devices.json is reported");
        check(!Devices(path).add({"cc", "C", 1, 0, std::nullopt}), "add refuses to overwrite an unparsable file");
        Devices(path).seen("cc", 5);
        std::ifstream in(path);
        std::stringstream all;
        all << in.rdbuf();
        check(all.str() == "{ not a list", "and seen leaves it alone");
        in.close(); // Windows removes no file that is still open
        std::filesystem::remove(path);
    }
    // An install from before the second key has only server.key and server.crt:
    // the P-256 pair is made, and the Ed25519 fingerprint stays.
    {
        std::string key, cert;
        makeIdentity("pvai old", key, cert);
        check(!std::filesystem::exists(configDir() + "/server-p256.key"), "no P-256 pair before the first start");
        {
            std::ofstream(configDir() + "/server.key") << key;
            std::ofstream(configDir() + "/server.crt") << cert;
        }
        BIO *bio = BIO_new_mem_buf(cert.data(), static_cast<int>(cert.size()));
        X509 *x = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
        const std::string before = fingerprint(x);
        X509_free(x);
        BIO_free(bio);
        const Identity identity = serverIdentity();
        check(identity.fingerprint == before && !identity.fingerprint.empty(), "the Ed25519 fingerprint stays");
        check(!identity.fingerprint2.empty() && identity.fingerprint2 != identity.fingerprint
                  && std::filesystem::exists(configDir() + "/server-p256.key") && std::filesystem::exists(configDir() + "/server-p256.crt"),
              "server-p256.key and .crt are made next to them");
        check(serverIdentity().fingerprint2 == identity.fingerprint2, "and kept on the next start");
#ifndef _WIN32
        struct stat st;
        check(::stat((configDir() + "/server-p256.key").c_str(), &st) == 0 && (st.st_mode & 0777) == 0600, "the P-256 key is 0600");
#endif
    }
    startDaemon();

    const std::string listen = run("listen 127.0.0.1:" + std::to_string(g_port));
    check(listen.find("direct access on") != std::string::npos, "listen: " + listen.substr(0, 40));

    // The announce switch: one stored setting, two ways to change it.
    {
        const std::string spec = "127.0.0.1:" + std::to_string(g_port), file = configDir() + "/listen";
        auto answer = [] {
            LineClient c;
            c.send({{"type", "listen"}});
            return c.next("listening");
        };
        check(listen.find("announce on") != std::string::npos && answer().value("announce", false), "listen announces by default: " + listen);
        check(logCount("announcing on the local network") == 1, "and the daemon starts the announcer");
        std::string out = run("announce off");
        check(out.find("announce off") != std::string::npos && readWholeFile(file) == spec + " no-announce\n", "announce off: " + out);
        check(logCount("mdns: announcing off") == 1 && answer().value("announce", true) == false, "the announcer stops (goodbye), the daemon says announce false");
        check(run("announce").find("announce off") != std::string::npos && run("listen").find("announce off") != std::string::npos
                  && run("listen").find("direct access on") != std::string::npos,
              "announce and listen show it");
        out = run("listen " + spec);
        check(out.find("announce off") != std::string::npos && readWholeFile(file) == spec + " no-announce\n" && logCount("announcing on the local network") == 1,
              "listen ADDR keeps the announce setting and does not announce: " + out);
        out = run("listen " + spec + " --announce");
        check(out.find("announce on") != std::string::npos && readWholeFile(file) == spec + "\n" && logCount("announcing on the local network") == 2,
              "listen ADDR --announce turns it on again: " + out);
        out = run("listen " + spec + " --no-announce");
        check(readWholeFile(file) == spec + " no-announce\n" && answer().value("announce", true) == false, "listen ADDR --no-announce: " + out);
        out = run("listen off");
        check(readWholeFile(file) == "off no-announce\n" && out.find("direct access is off") != std::string::npos && out.find("announce off") != std::string::npos,
              "listen off keeps no-announce in the file: " + out);
        check(run("announce on").find("announce on") != std::string::npos && !std::filesystem::exists(file), "announce on while off removes the file");
        check(run("announce off").find("announce off") != std::string::npos && readWholeFile(file) == "off no-announce\n", "announce off while off is stored");
        check(runPvai(g_pvai, "announce maybe").status == 2 && runPvai(g_pvai, "listen --bogus").status == 2, "bad arguments are refused");
        out = run("listen " + spec + " --announce");
        check(out.find("direct access on") != std::string::npos && out.find("announce on") != std::string::npos && logCount("announcing on the local network") == 3,
              "listening again with --announce: " + out);
    }

    // A device pairs; the link's fingerprint is the server's.
    const TestDevice a = newDevice("phone-a"), b = newDevice("phone-b"), c = newDevice("phone-c");
    Link link = parseLink(run("pair --link --name testhost"));
    check(link.code.size() == 26 && link.port == g_port, "pair --link gives a code and the port");
    {
        std::string upper = link.code;
        for (char &ch : upper)
            ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        check(base32Decode(link.code) && base32Decode(upper) == base32Decode(link.code),
              "an upper case code decodes like the lower case one");
        check(!base32Decode("0aaaaaaa") && !base32Decode("1aaaaaaa") && !base32Decode("aaaaaaa="),
              "0, 1 and = stay rejected");
    }
    {
        Client client(a, 2);
        check(client.handshake && client.serverFp == link.fp, "the server's fingerprint is the link's");
        check(typeOf(client.pair(link.code, "Phone A")) == "paired", "pairing with the right proof");
    }
    // The second identity: Ed25519 for a client that offers it, P-256 for one that does not.
    {
        check(link.fp2.size() > 40 && link.fp2 != link.fp, "the pair link carries fp2 after fp: " + link.fp2);
        Client plain(a, 2);
        check(plain.handshake && plain.serverFp == link.fp, "a client offering ed25519 gets the Ed25519 certificate");
        const TestDevice ec = newDevice("phone-ec", KeyType::P256);
        Client defaultEc(ec, 2);
        check(defaultEc.handshake && defaultEc.serverFp == link.fp, "a P-256 client certificate with default sigalgs still gets Ed25519");
        Link second = parseLink(run("pair --link --name testhost"));
        Client restricted(ec, 3, "ECDSA+SHA256:ECDSA+SHA384");
        check(restricted.handshake && restricted.serverFp == link.fp2, "a client restricted to ECDSA gets the P-256 certificate");
        check(typeOf(restricted.pair(second.code, "Phone EC")) == "paired", "the pairing proof works over the P-256 handshake");
        const auto devices = Devices(devicesPath()).load();
        bool seenEc = false;
        for (const auto &device : devices)
            seenEc = seenEc || device.fingerprint == ec.fingerprint;
        check(seenEc, "the P-256 client certificate's fingerprint is what admit saw");
        Client again(ec, 3, "ECDSA+SHA256:ECDSA+SHA384");
        check(again.login(), "the paired P-256 device logs in over the P-256 handshake");
        Client viaEd(ec, 3);
        check(viaEd.login() && viaEd.serverFp == link.fp, "and over the Ed25519 one");
        check(clientCompareCode(plain.ssl).size() == 6 && clientCompareCode(restricted.ssl).size() == 6
                  && pairExporter(plain.ssl).size() == 32 && pairExporter(restricted.ssl).size() == 32,
              "the exporters (pair and compare) work over both handshakes");
    }
    {
        Client client(a, 2);
        check(client.login(), "the paired device logs in without a token");
        // Agent messages come only from this host, never over TLS.
        client.sendLine(R"({"type":"propose","ref":1,"to":"x","text":"t"})");
        client.sendLine(R"({"type":"ping"})");
        const std::string answer = client.readLine();
        check(typeOf(answer) == "pong", "propose over TLS is ignored (" + typeOf(answer) + ")");
        // The hidden test hook of `pvai test-undelivered` is for the local socket only.
        client.sendLine(R"({"type":"testUndelivered","ref":2,"session":"x","reason":"no-box","inBox":false})");
        const std::string refused = client.readLine();
        check(typeOf(refused) == "rejected:not-local", "testUndelivered over TLS is refused (" + typeOf(refused) + ")");
    }
    check(run("devices").find("Phone A") != std::string::npos, "devices lists it");
    // A paired device that sends `pair` again is told so, not "hello first".
    {
        Client client(a, 2);
        check(typeOf(client.pair(link.code, "Phone A")) == "rejected:already-paired", "a paired device that pairs again is rejected as already-paired");
    }

    // The code is spent; another device with it gets nowhere.
    {
        Client client(b, 3);
        check(!client.login() && typeOf(client.pair(link.code, "B")) != "paired", "a used code does not pair again");
    }
    // An unknown device without a window fails in the handshake.
    {
        Client client(b, 4);
        check(!client.login(), "a device that is not paired is refused");
    }
    // A wrong proof does not close the window, the eighth does.
    freshAddress();
    link = parseLink(run("pair --link"));
    {
        Client client(b, 5);
        check(typeOf(client.pair(link.code, "B", true)) == "rejected:bad-proof", "a wrong proof is rejected");
    }
    if (g_aliases) {
        for (int i = 0; i < 7; ++i) {
            Client client(b, 150 + i);
            check(typeOf(client.pair(link.code, "B", true)) == "rejected:bad-proof", "wrong proof " + std::to_string(i + 2));
        }
        Client client(b, 157);
        check(typeOf(client.pair(link.code, "B")) != "paired", "the window is closed after eight wrong proofs");
    } else {
        std::printf("skip eight wrong proofs (no second loopback address)\n");
    }
    // A code that ran out.
    link = parseLink(run("pair --link --seconds 1"));
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    {
        Client client(c, 6);
        check(typeOf(client.pair(link.code, "C")) != "paired", "an expired code does not pair");
    }
    // Revoked: refused from now on, and an open connection ends.
    freshAddress();
    {
        Client open(a, 7);
        check(open.login(), "logged in before the revoke");
        check(run("revoke \"Phone A\"").find("revoked: Phone A") != std::string::npos, "revoke by name");
        open.sendLine(R"({"type":"ping"})");
        const std::string after = open.readLine();
        check(after.empty(), "the revoked device's connection is closed" + (after.empty() ? std::string() : " (got " + after + ")"));
        Client again(a, 8);
        check(!again.login(), "the revoked device is refused");
    }
    // A second paired device, for the cases below.
    freshAddress();
    link = parseLink(run("pair --link"));
    {
        Client client(c, 9);
        check(typeOf(client.pair(link.code, "C")) == "paired", "a second device pairs");
    }
    // A device list that cannot be written: revoke says so and revokes nothing.
    // The save writes a temp file of its own beside it and renames, so the
    // directory is made unwritable (chattr +i as root, a mode otherwise).
    {
        const std::string config = home + "/.config/pvai";
        const bool blocked = blockDirectory(config);
        if (blocked) {
            const std::string answer = run("revoke C 2>&1; echo status=$?");
            check(answer.find("could not write") != std::string::npos && answer.find("status=1") != std::string::npos
                      && answer.find("revoked:") == std::string::npos,
                  "revoke fails when the device list cannot be saved: " + answer);
        } else {
            std::printf("skip revoke with an unwritable device list (cannot make the directory unwritable here)\n");
        }
        unblockDirectory(config);
    }
    // Lockout: five failures from one address block it. A paired device behind
    // that address (a tunnel, a router) still logs in; an unknown one is refused,
    // also in a pairing window, and the log says no more about it.
    {
        const std::string from = g_aliases ? "127.0.0.50" : "127.0.0.1";
        const std::string rejected = from + ": rejected", blocked = from + ": blocked after repeated failures";
        const int rejectedBefore = logCount(rejected), blockedBefore = logCount(blocked);
        for (int i = 0; i < 5; ++i) {
            Client client(b, 50);
            client.login();
        }
        {
            Client client(c, 50);
            check(client.login(), "blocked address: a paired device logs in, hello without protocol");
        }
        {
            Client client(c, 50);
            check(client.login(2), "blocked address: a paired device logs in, protocol 2");
        }
        // The logins above are answered after the fifth failure was handled.
        check(logCount(rejected) == rejectedBefore + 5 && logCount(blocked) == blockedBefore + 1, "five refusals are logged, then the block");
        {
            Client client(b, 50);
            check(!client.login(), "blocked address: an unknown device is refused");
        }
        link = parseLink(run("pair --link"));
        const TestDevice knocking = newDevice("knocking"); // b stays unpaired for later cases
        const int attempts = logCount(from + ": pairing attempt");
        {
            Client client(knocking, 50);
            check(typeOf(client.pair(link.code, "K")) == "(none)", "blocked address: pairing fails in the handshake");
        }
        {
            Client client(c, 50);
            check(client.login(), "and the paired device still logs in while the window is open");
        }
        check(logCount(rejected) == rejectedBefore + 5 && logCount(blocked) == blockedBefore + 1,
              "a blocked address's refusals are not logged, the block once");
        check(logCount(from + ": pairing attempt") == attempts, "blocked address: no pairing attempt got through");
        if (g_aliases) {
            Client client(knocking, 51);
            check(typeOf(client.pair(link.code, "K")) == "paired", "the window is unspent: another address pairs with the same code");
        } else {
            std::printf("skip another address pairs with the same code (no second loopback address)\n");
        }
    }
    // Before login only one short line: a long one ends the connection.
    freshAddress();
    link = parseLink(run("pair --link"));
    {
        Client client(b, 60);
        client.sendLine(std::string(5000, 'x'));
        check(client.readLine().empty(), "an overlong line before login is dropped");
    }

    // In a pairing window every line that is no well-formed pair is a bad
    // proof, also JSON without a type or no object: the connection ends, the
    // window stays.
    {
        int index = 80;
        for (const char *line : {"{}", "[]", R"({"x":1})", "7", "not json"}) {
            freshAddress();
            link = parseLink(run("pair --link"));
            const TestDevice stranger = newDevice("garbage" + std::to_string(index));
            {
                Client client(stranger, index++);
                client.sendLine(line);
                check(typeOf(client.readLine()) == "rejected:bad-proof", std::string("a bad proof: ") + line);
                check(client.readLine().empty(), std::string("and the connection ends: ") + line);
            }
            Client later(stranger, index++);
            const std::string again = typeOf(later.pair(link.code, "B"));
            check(again == "paired", std::string("the window stays open after: ") + line + " (" + again + ")");
        }
    }

    // A device list that cannot be written: the pairing is no pairing.
    {
        freshAddress();
        link = parseLink(run("pair --link"));
        const std::string config = home + "/.config/pvai";
        const bool blocked = blockDirectory(config);
        const TestDevice unlucky = newDevice("unlucky");
        Client client(unlucky, 97);
        const std::string answer = client.pair(link.code, "Unlucky");
        unblockDirectory(config);
        if (!blocked) {
            std::printf("skip pairing with an unwritable device list (cannot make the directory unwritable here)\n");
        } else {
        check(typeOf(answer) == "error" && answer.find("save-failed") != std::string::npos, "pairing answers save-failed, not paired: " + answer);
        Client later(unlucky, 98);
        check(!later.login(), "and the device is not paired");
        }
    }
    // `pvai pair` waits for its device longer than the time before a hello (2 s here).
    {
        freshAddress();
        LineClient waiter;
        waiter.send({{"type", "pair-open"}, {"wait", true}, {"ttl", 30}});
        const json window = waiter.next("pair-window");
        check(!window.empty(), "pair-open with wait is answered: " + window.dump());
        std::this_thread::sleep_for(std::chrono::milliseconds(3500));
        check(!waiter.atEnd(), "the waiting `pvai pair` is still connected after the pre-login time");
        link = parseLink(window.value("link", ""));
        const TestDevice waited = newDevice("waited");
        Client client(waited, 95);
        check(typeOf(client.pair(link.code, "Waited")) == "paired", "the window is still open: the device pairs");
        check(waiter.next("pair-done").value("device", "") == "Waited", "and the waiter is told");
    }
    // --port puts the public port into the pair link; a bad one is refused.
    {
        freshAddress();
        LineClient tunnel;
        tunnel.send({{"type", "pair-open"}, {"host", "example.org"}, {"port", 7481}});
        const std::string tunnelLink = tunnel.next("pair-window").value("link", "");
        check(tunnelLink.find("host=example.org&port=7481&") != std::string::npos, "pair-open with port: the link carries it: " + tunnelLink);
        for (const json &bad : {json(0), json(65536), json("7481"), json(1.5)}) {
            LineClient c;
            c.send({{"type", "pair-open"}, {"port", bad}});
            const json answer = c.next("error");
            check(answer.value("code", "") == "bad-request", "pair-open with port " + bad.dump() + " is bad-request: " + answer.dump());
        }
    }
    // A logged-in device that sends no hello is dropped after that time too.
    {
        freshAddress();
        Client idle(c, 96);
        const auto start = std::chrono::steady_clock::now();
        const std::string line = idle.readLine();
        const auto waited = std::chrono::steady_clock::now() - start;
        check(line.empty() && waited < std::chrono::milliseconds(2800), "a logged-in device without a hello is dropped in time");
    }

    // Pairing by comparison code. A request from loopback is not local.
    {
        freshAddress();
        LineClient terminal;
        terminal.send({{"type", "pair-open"}, {"wait", true}, {"ttl", 30}});
        check(!terminal.next("pair-window").empty(), "comparison: a waiting window");
        const TestDevice d = newDevice("cmp-loopback");
        Client client(d, 110);
        client.sendLine(R"({"type":"pair-request","name":"Loop"})");
        check(typeOf(client.readLine()) == "rejected:not-local", "comparison: a request from loopback is not-local");
    }
    {
        freshAddress();
        link = parseLink(run("pair --link"));
        const TestDevice d = newDevice("cmp-nowindow");
        Client client(d, 111);
        client.sendLine(R"({"type":"pair-request","name":"NoTerminal"})");
        check(typeOf(client.readLine()) == "rejected:no-window", "comparison: a window without a waiting `pvai pair` is no-window");
    }
    stopDaemon();
    startDaemon({{"PVAI_TEST_LOOPBACK_LOCAL", "1"}, {"PVAI_PAIR_COMPARE_MS", "2500"}});
    run("listen 127.0.0.1:" + std::to_string(g_port));
    {
        // Both accept: the code is the client's own exporter value, the device is stored.
        freshAddress();
        LineClient terminal;
        terminal.send({{"type", "pair-open"}, {"wait", true}, {"ttl", 60}});
        check(!terminal.next("pair-window").empty(), "comparison: window for both-accept");
        const TestDevice d = newDevice("cmp-ok");
        Client client(d, 112);
        client.sendLine(std::string(R"({"type":"pair-request","name":"Cmp)") + "\\u0001" + R"( Phone"})");
        const json compare = json::parse(client.readLine(), nullptr, false);
        const std::string mine = clientCompareCode(client.ssl);
        check(compare.is_object() && compare.value("type", "") == "pair-compare" && compare.value("code", "") == mine && mine.size() == 6
                  && compare.value("seconds", 0) >= 1,
              "comparison: the daemon's code equals the client's exporter value: " + compare.dump() + " / " + mine);
        const json asked = terminal.next("pair-request");
        check(asked.value("code", "") == mine && asked.value("name", "") == "Cmp Phone" && asked.value("address", "").rfind("127.0.0.", 0) == 0,
              "comparison: the terminal sees name, code and address: " + asked.dump());
        client.sendLine(R"({"type":"pair-confirm"})");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        check(terminal.next(200).empty(), "comparison: the app's confirm alone pairs nothing");
        terminal.send({{"type", "pair-accept"}});
        check(typeOf(client.readLine()) == "paired", "comparison: both accepted, the device is paired");
        check(terminal.next("pair-done").value("device", "") == "Cmp Phone", "comparison: the terminal is told");
        check(run("devices").find("Cmp Phone") != std::string::npos, "comparison: the device is in the list");
        Client again(d, 112);
        check(again.login(), "comparison: the paired device logs in");
    }
    {
        // Deny in the terminal, cancel in the app, busy, timeout: the window stays.
        freshAddress();
        LineClient terminal;
        terminal.send({{"type", "pair-open"}, {"wait", true}, {"ttl", 60}});
        check(!terminal.next("pair-window").empty(), "comparison: window for refusals");
        {
            const TestDevice d = newDevice("cmp-deny");
            Client client(d, 113);
            client.sendLine(R"({"type":"pair-request","name":"Deny"})");
            check(typeOf(client.readLine()) == "pair-compare", "comparison: deny case gets a code");
            terminal.next("pair-request");
            client.sendLine(R"({"type":"pair-confirm"})");
            terminal.send({{"type", "pair-deny"}});
            check(typeOf(client.readLine()) == "rejected:denied", "comparison: a deny in the terminal is rejected:denied");
            check(terminal.next("pair-denied").value("reason", "") == "denied", "comparison: the terminal hears it");
        }
        {
            const TestDevice d = newDevice("cmp-cancel");
            Client client(d, 114);
            client.sendLine(R"({"type":"pair-request","name":"Cancel"})");
            check(typeOf(client.readLine()) == "pair-compare", "comparison: the window stays open after a deny");
            terminal.next("pair-request");
            client.sendLine(R"({"type":"pair-cancel"})");
            check(terminal.next("pair-denied").value("reason", "") == "cancelled", "comparison: an app cancel reaches the terminal");
        }
        {
            const TestDevice d1 = newDevice("cmp-busy1"), d2 = newDevice("cmp-busy2");
            Client first(d1, 115);
            first.sendLine(R"({"type":"pair-request","name":"First"})");
            check(typeOf(first.readLine()) == "pair-compare", "comparison: a request is pending");
            Client second(d2, 116);
            second.sendLine(R"({"type":"pair-request","name":"Second"})");
            check(typeOf(second.readLine()) == "rejected:busy", "comparison: a second request is busy");
            // Nobody answers: past the pre-login time (2 s) the connection lives, then times out.
            check(typeOf(first.readLine()) == "rejected:timeout", "comparison: no confirmation in time is rejected:timeout");
            check(terminal.next("pair-denied").value("reason", "") == "timeout", "comparison: the terminal hears the timeout");
        }
        // One address gets five requests in a window; another one still pairs.
        freshAddress();
        if (g_aliases) {
            for (int i = 0; i < 5; ++i) {
                const TestDevice d = newDevice("cmp-again" + std::to_string(i));
                Client client(d, 117);
                client.sendLine(R"({"type":"pair-request","name":"Again"})");
                check(typeOf(client.readLine()) == "pair-compare", "comparison: request " + std::to_string(i + 1) + " from one address");
                terminal.next("pair-request");
                client.sendLine(R"({"type":"pair-cancel"})");
                terminal.next("pair-denied");
            }
            const TestDevice d6 = newDevice("cmp-sixth"), other = newDevice("cmp-other");
            Client sixth(d6, 117);
            sixth.sendLine(R"({"type":"pair-request","name":"Sixth"})");
            check(typeOf(sixth.readLine()) == "rejected:no-window", "comparison: the sixth from one address is refused");
            Client owner(other, 118);
            owner.sendLine(R"({"type":"pair-request","name":"Owner"})");
            check(typeOf(owner.readLine()) == "pair-compare", "comparison: another address still gets a code");
            const json asked = terminal.next("pair-request");
            owner.sendLine(R"({"type":"pair-confirm"})");
            terminal.send({{"type", "pair-accept"}, {"code", "x"}});
            check(terminal.next(200).empty(), "comparison: an answer for another code is not taken");
            terminal.send({{"type", "pair-accept"}, {"code", asked.value("code", "")}});
            check(typeOf(owner.readLine()) == "paired", "comparison: the owner's device pairs after the refusals");
        }
    }

    // The caps on what strangers and slow readers may hold (daemon.cpp: 4 handshakes per
    // address, 32 in all, 256 peers, 4 MiB unsent per peer).
    {
        stopDaemon();
        raiseDescriptors(); // the daemon inherits the limit
        startDaemon();
        {
            // Silent connections are handshakes that go on until the pre-login time.
            std::vector<std::unique_ptr<RawClient>> held;
            auto connectFrom = [&](int source) { return std::make_unique<RawClient>(source); };
            for (int i = 0; i < 4; ++i)
                held.push_back(connectFrom(200));
            auto fifth = connectFrom(200);
            check(fifth->closed(700), "caps: a fifth handshake from one address is closed at once");
            check(std::all_of(held.begin(), held.end(), [](const auto &c) { return !c->closed(0); }), "caps: the four before it stay");
            if (g_aliases) {
                for (int source = 201; source <= 207; ++source)
                    for (int i = 0; i < 4; ++i)
                        held.push_back(connectFrom(source));
                auto more = connectFrom(208);
                check(more->closed(700), "caps: the 33rd handshake is closed at once, from a new address too");
                check(held.size() == 32 && std::all_of(held.begin(), held.end(), [](const auto &c) { return !c->closed(0); }),
                      "caps: the 32 before it stay");
            } else {
                std::printf("skip 32 handshakes in all (no second loopback address)\n");
            }
        }
        stopDaemon(); // forgets the failures of the handshakes above
        startDaemon();
        {
            std::vector<std::unique_ptr<LineClient>> peers;
            int welcomed = 0;
            for (int i = 0; i < 256; ++i) {
                peers.push_back(std::make_unique<LineClient>());
                peers.back()->send({{"type", "hello"}, {"client", "cli"}, {"protocol", 2}});
                welcomed += peers.back()->next("welcome").empty() ? 0 : 1;
            }
            check(welcomed == 256, "caps: 256 local peers are all served: " + std::to_string(welcomed));
            RawClient over(209);
            check(over.closed(700), "caps: with 256 peers a connection from the network is closed at once");
            peers.clear();
            std::this_thread::sleep_for(std::chrono::milliseconds(200)); // no condition to see: a probe would be one more handshake
            RawClient again(211);
            check(!again.closed(300), "caps: and taken once they are gone");
        }
        {
            LineClient app;
            app.send({{"type", "hello"}, {"client", "test-app"}, {"protocol", 2}});
            app.next("welcome");
            json list = json::array();
            for (int i = 0; i < 200; ++i)
                list.push_back({{"host", "h" + std::to_string(i)}, {"session", "s"}, {"label", std::string(100, 'l')}, {"cwd", "/" + std::string(200, 'c')}});
            app.send({{"type", "peers"}, {"self", "tf"}, {"peers", list}});
            LineClient slow; // asks and never reads
            slow.send({{"type", "hello"}, {"client", "cli"}, {"protocol", 2}});
            const int before = logCount("dropped, too much unsent");
            for (int i = 0; i < 400; ++i)
                slow.send({{"type", "listPeers"}});
            // It goes on asking: Windows takes what one flush offers as a whole, however
            // much, so only what comes after that stays unsent in the daemon.
            check(waitUntil([&] {
                      slow.send({{"type", "listPeers"}});
                      return logCount("dropped, too much unsent") == before + 1;
                  }),
                  "caps: a peer that does not read is dropped at 4 MiB unsent");
            app.send({{"type", "listPeers"}});
            check(!app.next("peerList").empty(), "caps: the others are served");
        }
    }

    // The P-256 key unreadable, garbage or not the certificate's, or the certificate unreadable or
    // garbage: the daemon starts, says so, and the Ed25519 identity still works.
    {
        stopDaemon();
        const std::string keyFile = configDir() + "/server-p256.key", kept = readWholeFile(keyFile);
        const std::string certFile = configDir() + "/server-p256.crt", keptCert = readWholeFile(certFile);
        std::string otherKey, otherCert;
        makeIdentity("pvai other", otherKey, otherCert, KeyType::P256);
        const std::string fp = serverIdentity().fingerprint;
        int source = 220;
        for (const std::string what : {"key unreadable", "key garbage", "key not matching its certificate", "certificate unreadable",
                                       "certificate garbage"}) {
            const std::string &broken = what.rfind("key", 0) == 0 ? keyFile : certFile;
            std::filesystem::remove_all(keyFile);
            std::filesystem::remove_all(certFile);
            std::ofstream(keyFile, std::ios::binary) << kept;
            std::ofstream(certFile, std::ios::binary) << keptCert;
            std::filesystem::remove(broken);
            if (what.ends_with("unreadable"))
                std::filesystem::create_directory(broken); // unreadable for root too
            else
                std::ofstream(broken, std::ios::binary) << (what == "key not matching its certificate" ? otherKey : std::string("not PEM\n"));
            const int before = logCount("the P-256 server identity cannot be loaded");
            const int none = logCount("P-256 fingerprint none");
            startDaemon();
            const Link served = parseLink(run("pair --link --name testhost"));
            check(logCount("the P-256 server identity cannot be loaded") == before + 1 && logCount("P-256 fingerprint none") == none + 1,
                  "P-256 " + what + ": the daemon starts and says so");
            check(served.fp == fp && served.fp2.empty(), "P-256 " + what + ": the link has the first fingerprint only");
            const TestDevice device = newDevice("phone-" + std::to_string(source));
            Client client(device, source++);
            check(client.handshake && client.serverFp == fp && typeOf(client.pair(served.code, "Phone")) == "paired",
                  "P-256 " + what + ": the Ed25519 identity serves and pairs");
            stopDaemon();
        }
        std::filesystem::remove_all(keyFile);
        std::filesystem::remove_all(certFile);
        std::ofstream(keyFile, std::ios::binary) << kept;
        std::ofstream(certFile, std::ios::binary) << keptCert;
    }

    // A handshake that throws is closed; the daemon goes on.
    {
        stopDaemon();
        startDaemon({{"PVAI_TEST_THROW", "handshake"}});
        const int fd = sys::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(static_cast<uint16_t>(g_port));
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        check(sys::connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof to) == 0, "throwing handshake: connected");
        (void)sys::write(fd, "x", 1);
        pvai::pollfd closed{fd, POLLIN, 0};
        char byte;
        check(::poll(&closed, 1, 3000) == 1 && sys::read(fd, &byte, 1) <= 0, "throwing handshake: its connection is closed");
        sys::close(fd);
        LineClient local;
        local.send({{"type", "hello"}, {"client", "cli"}, {"protocol", 2}});
        check(!local.next("welcome").empty(), "throwing handshake: the daemon still answers");
    }

    stopDaemon();
#ifdef _WIN32
    // The log file must be closed for the test home to go (Windows removes
    // no open file).
    std::freopen("NUL", "a", stderr);
#endif
    return finish();
}
