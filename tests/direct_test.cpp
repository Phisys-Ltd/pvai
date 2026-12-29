// Direct access against a real daemon: pairing, login, a wrong device, a
// revoked one, an expired and a used code, a bad proof, and the lockout.
// Runs in its own HOME and runtime directory; each case dials from its own
// loopback address so the lockout of one does not spill into the next.
// Where there are no such addresses (macOS has only 127.0.0.1 on lo0), the
// daemon is restarted instead, which forgets the lockout, and the one check
// that needs two addresses is skipped. Since 0.15.1 also: the default listen,
// the dialog on this computer (PVAI_TEST_CONFIRM stands in for it), the quiet
// probe, ALPN pvai-screen/1 and 127.0.0.1 beside a single address.
//
// usage: pvai-direct-test /path/to/pvai
#include "confirm.h"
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
int g_app = 0; // the daemon's app port; its default direct port is the next one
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

// The daemon writes its line after the alert or answer went out: waits for the
// expected count, and a little longer for one line too many.
bool logReaches(const std::string &text, int expected)
{
    waitUntil([&] { return logCount(text) >= expected; });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    return logCount(text) == expected;
}

// PVAI_PREAUTH_MS: the time before a hello is 2 s here, to test it without waiting 10.
// The comparison cases restart it with extraEnv: loopback counts as a local
// address (PVAI_TEST_LOOPBACK_LOCAL, test only) and a request times out after 2.5 s.
std::vector<std::pair<std::string, std::string>> g_extraEnv; // what the daemon runs with now

void startDaemon(const std::vector<std::pair<std::string, std::string>> &extraEnv = {})
{
    g_extraEnv = extraEnv;
    // No dialog unless a case brings its own stand-in: on a Mac the real one would show.
    std::vector<std::pair<std::string, std::string>> env = {{"PVAI_PREAUTH_MS", "2000"}, {"PVAI_TEST_CONFIRM", "none"}};
    env.insert(env.end(), extraEnv.begin(), extraEnv.end());
    g_daemon.start(g_pvai, g_app, 500, false, env);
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


// What a client offers where it is not today's app.
struct Offer {
    int min = TLS1_3_VERSION;
    int max = 0; // no limit
    std::uint64_t options = 0;
    const char *ciphers = nullptr; // TLS 1.2 and below
    const char *groups = nullptr;
    int securityLevel = -1;
    SSL_SESSION *session = nullptr; // offered for resumption
    std::string ticket = {};        // sent in the session_ticket extension
    bool leave = false;             // stops after the server's first flight
};
const Offer kTls12{TLS1_2_VERSION, TLS1_2_VERSION};

const std::string kPlainName = std::string("\x06") + "pvai/1";

// A TLS client connection from 127.0.0.<source>.
struct Client {
    int fd = -1;
    SSL_CTX *ctx = nullptr;
    SSL *ssl = nullptr;
    std::string serverFp;
    bool handshake = false;
    int alert = -1; // the last alert received, its number

    static void onAlert(const SSL *ssl, int where, int value)
    {
        if ((where & SSL_CB_READ_ALERT) == SSL_CB_READ_ALERT)
            static_cast<Client *>(SSL_get_app_data(ssl))->alert = value & 0xff;
    }

    // `sigalgs`: a signature_algorithms list to restrict the client to (a client that cannot do Ed25519).
    // A device without a certificate shows none (a probe). `alpn`: what is offered, in wire form.
    Client(const TestDevice &device, int source, const char *sigalgs = nullptr, const std::string &alpn = "\x06pvai/1",
           const Offer &offer = {})
    {
        ctx = SSL_CTX_new(TLS_client_method());
        if (offer.securityLevel >= 0)
            SSL_CTX_set_security_level(ctx, offer.securityLevel);
        SSL_CTX_set_min_proto_version(ctx, offer.min);
        SSL_CTX_set_max_proto_version(ctx, offer.max);
        SSL_CTX_set_options(ctx, offer.options);
        if (offer.ciphers)
            SSL_CTX_set_cipher_list(ctx, offer.ciphers);
        if (offer.groups)
            SSL_CTX_set1_groups_list(ctx, offer.groups);
        SSL_CTX_set_alpn_protos(ctx, reinterpret_cast<const unsigned char *>(alpn.data()), static_cast<unsigned>(alpn.size()));
        BIO *kb = BIO_new_mem_buf(device.key.data(), static_cast<int>(device.key.size()));
        BIO *cb = BIO_new_mem_buf(device.cert.data(), static_cast<int>(device.cert.size()));
        EVP_PKEY *key = PEM_read_bio_PrivateKey(kb, nullptr, nullptr, nullptr);
        X509 *cert = PEM_read_bio_X509(cb, nullptr, nullptr, nullptr);
        if (cert && key) {
            SSL_CTX_use_certificate(ctx, cert);
            SSL_CTX_use_PrivateKey(ctx, key);
        }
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
        SSL_set_app_data(ssl, this);
        SSL_set_info_callback(ssl, onAlert);
        if (sigalgs)
            SSL_set1_sigalgs_list(ssl, sigalgs);
        if (offer.session)
            SSL_set_session(ssl, offer.session);
        std::string ticket = offer.ticket;
        if (!ticket.empty())
            SSL_set_session_ticket_ext(ssl, ticket.data(), static_cast<int>(ticket.size()));
        if (offer.leave)
            connectAndStop();
        else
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

    // Sends the ClientHello, takes in what the server answers until there is
    // something to send back (or nothing more to do), and does not send that.
    void connectAndStop()
    {
        BIO *in = BIO_new(BIO_s_mem()), *out = BIO_new(BIO_s_mem());
        SSL_set_bio(ssl, in, out);
        bool sent = false;
        for (;;) {
            const int result = SSL_connect(ssl);
            char *data = nullptr;
            const long pending = BIO_get_mem_data(out, &data);
            if (result == 1 || (sent && pending > 0) || SSL_get_error(ssl, result) != SSL_ERROR_WANT_READ)
                break;
            if (pending > 0) {
                sent = sys::write(fd, data, static_cast<std::size_t>(pending)) == pending;
                (void)BIO_reset(out);
            }
            char buffer[4096];
            const auto n = sys::read(fd, buffer, sizeof buffer);
            if (n <= 0)
                break;
            BIO_write(in, buffer, static_cast<int>(n));
        }
    }

    // The ALPN name in the ServerHello, also of a handshake that then failed.
    std::string chosen() const
    {
        const unsigned char *name = nullptr;
        unsigned int length = 0;
        SSL_get0_alpn_selected(ssl, &name, &length);
        return name ? std::string(reinterpret_cast<const char *>(name), length) : std::string();
    }

    // The ALPN name the server chose.
    std::string protocol() const
    {
        const unsigned char *name = nullptr;
        unsigned int length = 0;
        if (handshake)
            SSL_get0_alpn_selected(ssl, &name, &length);
        return name ? std::string(reinterpret_cast<const char *>(name), length) : std::string();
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

    // `hello`, and the welcome itself (with what follows it read away).
    json welcome()
    {
        sendLine(R"({"type":"hello","client":"test","version":"0"})");
        const json answer = json::parse(readLine(), nullptr, false);
        readLine();
        readLine();
        return answer.is_object() ? answer : json::object();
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

// Since 0.16.0: TLS 1.2 for devices that cannot do 1.3, when a device here
// uses it or one may pair.
void tls12Cases()
{
    stopDaemon();
    std::filesystem::remove(devicesPath()); // no device with the mark
    startDaemon();
    run("listen 127.0.0.1:" + std::to_string(g_port));
    const TestDevice old = newDevice("win10", KeyType::P256), modern = newDevice("win11", KeyType::P256);
    auto tls12 = [](const TestDevice &device, int source, const Offer &offer = kTls12, const std::string &alpn = kPlainName) {
        return std::make_unique<Client>(device, source, nullptr, alpn, offer);
    };
    auto refusedWith = [](const Client &client, int alert) { return !client.handshake && client.alert == alert; };
    auto marked = [](const TestDevice &device) {
        const auto found = Devices(devicesPath()).find(device.fingerprint);
        return found && found->tls12;
    };
    auto window = [] {
        freshAddress();
        return parseLink(run("pair --link --name testhost"));
    };

    // Nobody to serve: refused at the hello, one line in the log, nothing counted.
    // From this computer itself the gate is open (the app probes it): without a
    // certificate the TLS 1.2 handshake completes, so that the app can read the
    // ALPN name, and the daemon closes; none of it counts.
    freshAddress();
    {
        const std::string names = std::string("\x0d") + "pvai-screen/1" + "\x0f" + "pvai-noscreen/1" + kPlainName;
        const TestDevice none{};
        auto probes = [&](const std::string &expected) {
            const int rejected = logCount("127.0.0.1: rejected");
            int right = 0;
            for (int i = 0; i < 10; ++i) {
                Client probe(none, 1, nullptr, names, kTls12);
                const bool speaks = i % 2; // every other one says hello: nothing answers it
                if (speaks)
                    probe.sendLine(R"({"type":"hello","client":"test","version":"0"})");
                const auto start = std::chrono::steady_clock::now();
                char byte;
                std::size_t n = 0;
                const bool nothing = probe.handshake && SSL_read_ex(probe.ssl, &byte, 1, &n) != 1
                    && SSL_get_error(probe.ssl, 0) == SSL_ERROR_ZERO_RETURN && probe.alert == SSL_AD_CLOSE_NOTIFY
                    && sys::read(probe.fd, &byte, 1) <= 0;
                ERR_clear_error();
                const bool soon = std::chrono::steady_clock::now() - start < std::chrono::milliseconds(800);
                right += probe.handshake && probe.protocol() == expected && nothing && soon ? 1 : 0;
            }
            check(right == 10, "TLS 1.2 probe: the handshake completes with " + expected + ", then close_notify and no byte: "
                      + std::to_string(right) + " of 10");
            Client modernProbe(none, 1, nullptr, names);
            modernProbe.readLine();
            check(modernProbe.alert == SSL_AD_CERTIFICATE_REQUIRED, "TLS 1.3 without certificate: certificate_required, as before");
            for (const Offer &version : {kTls12, Offer{}}) {
                Offer leaving = version;
                leaving.leave = true;
                int seen = 0;
                for (int i = 0; i < 10; ++i)
                    seen += Client(none, 1, nullptr, names, leaving).chosen() == expected ? 1 : 0;
                check(seen == 10, "a probe that leaves after the server's first flight reads " + expected + ": " + std::to_string(seen) + " of 10");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300)); // for the daemon to see them end
            check(logCount("127.0.0.1: rejected") == rejected, "probes from this computer write no rejected line");
        };
        probes("pvai-noscreen/1"); // no window, no invitation, no marked device
        if (g_aliases) {
            // Not this computer: a certificate is insisted on as ever.
            const Link open = parseLink(run("pair --link --name testhost"));
            const int rejected = logCount("127.0.0.244: rejected: no client certificate");
            Client outside(none, 244, nullptr, names, kTls12);
            check(!open.code.empty() && !outside.handshake && outside.alert == SSL_AD_HANDSHAKE_FAILURE,
                  "TLS 1.2 without certificate from another address: handshake_failure, " + std::to_string(outside.alert));
            check(logReaches("127.0.0.244: rejected: no client certificate", rejected + 1), "and counted");
            stopDaemon(); // forgets the window
            startDaemon();
        }
#ifndef _WIN32
        stopDaemon();
        startDaemon({{"PVAI_TEST_CONFIRM", "/bin/sh"}}); // it could ask; nothing here makes it
        probes("pvai-screen/1");
        stopDaemon();
        startDaemon();
#endif
        // Other failures without a certificate: said, not counted.
        const int said = logCount("127.0.0.1: rejected: handshake failed");
        for (int i = 0; i < 6; ++i)
            Client(none, 1, nullptr, "\x02h2", kTls12);
        check(logReaches("127.0.0.1: rejected: handshake failed", said + 6), "a wrong ALPN name from this computer is said");
        const Link link = parseLink(run("pair --link --name testhost"));
        Client after(newDevice("after-probes"), 1);
        check(typeOf(after.pair(link.code, "After probes")) == "paired", "and after all of it the address is not blocked");
    }
    std::filesystem::remove(devicesPath());

    // Nobody to serve: refused at the hello, one line in the log, nothing counted.
    // (Only an address that is not this computer: needs the aliases.)
    freshAddress();
    if (g_aliases) {
        const int notes = logCount("TLS 1.2 refused");
        int told = 0;
        for (int i = 0; i < 6; ++i)
            told += refusedWith(*tls12(old, 230), SSL_AD_UNKNOWN_CA) ? 1 : 0;
        check(told == 6, "TLS 1.2, gate closed: unknown_ca to the hello: " + std::to_string(told) + " of 6");
        check(logReaches("TLS 1.2 refused", notes + 1) && logCount("127.0.0.230: rejected") == 0,
              "TLS 1.2, gate closed: one log line and no rejected line");
        const Link link = parseLink(run("pair --link --name testhost"));
        Client client(modern, 230);
        check(typeOf(client.pair(link.code, "Win 11")) == "paired" && !marked(modern),
              "TLS 1.2, gate closed: the address is not blocked, it pairs over 1.3 (no mark)");
    } else {
        std::printf("skip the closed TLS 1.2 gate (no second loopback address)\n");
        const Link link = parseLink(run("pair --link --name testhost"));
        Client client(modern, 230);
        check(typeOf(client.pair(link.code, "Win 11")) == "paired", "a device pairs over 1.3");
    }
    // A window opens the gate. Below 1.2 nothing changes; what is not ours in 1.2 fails.
    {
        window();
        Offer offer = kTls12;
        offer.options = SSL_OP_NO_EXTENDED_MASTER_SECRET;
        check(refusedWith(*tls12(old, 231, offer), SSL_AD_HANDSHAKE_FAILURE), "TLS 1.2 without extended master secret: handshake_failure");
        check(waitUntil([] { return logCount("127.0.0." + std::string(g_aliases ? "231" : "1") + ": rejected: handshake failed") >= 1; }), "and counted");
        for (const char *suite : {"ECDHE-ECDSA-AES128-SHA256", "ECDHE-RSA-AES128-GCM-SHA256", "ECDHE-ECDSA-CHACHA20-POLY1305"}) {
            window();
            offer = kTls12;
            offer.ciphers = suite;
            check(refusedWith(*tls12(old, 232, offer), SSL_AD_HANDSHAKE_FAILURE), std::string("TLS 1.2 with only ") + suite + ": handshake_failure");
        }
        window();
        offer = kTls12;
        offer.groups = "P-384:X25519";
        check(refusedWith(*tls12(old, 233, offer), SSL_AD_HANDSHAKE_FAILURE), "TLS 1.2 without the group P-256: handshake_failure");
        window();
        offer = Offer{TLS1_1_VERSION, TLS1_1_VERSION};
        offer.securityLevel = 0;
        offer.ciphers = "DEFAULT@SECLEVEL=0";
        const auto ancient = tls12(old, 234, offer);
        if (ancient->alert < 0)
            std::printf("skip TLS 1.1 (this OpenSSL sends no such hello)\n");
        else
            check(refusedWith(*ancient, SSL_AD_PROTOCOL_VERSION), "TLS 1.1: protocol_version, " + std::to_string(ancient->alert));
    }
    // Pairing by code over 1.2: the P-256 certificate whatever is offered, and the mark.
    {
        const Link link = window();
        Client offersEd(old, 235, "ed25519:ECDSA+SHA256", kPlainName, kTls12);
        check(offersEd.handshake && offersEd.serverFp == link.fp2, "TLS 1.2: the P-256 certificate, also to a client that offers ed25519");
        const auto client = tls12(old, 235);
        check(client->handshake && SSL_version(client->ssl) == TLS1_2_VERSION && client->serverFp == link.fp2 && client->protocol() == "pvai/1",
              "TLS 1.2 with a window open: the handshake, with ALPN pvai/1");
        // The exporter has no context, which under 1.2 is not an empty one.
        unsigned char empty[32] = {};
        static const char label[] = "EXPORTER-pvai-pair";
        check(client->handshake && SSL_export_keying_material(client->ssl, empty, sizeof empty, label, sizeof label - 1, nullptr, 0, 1) == 1
                  && pairExporter(client->ssl) != std::string(reinterpret_cast<const char *>(empty), sizeof empty),
              "TLS 1.2: no context differs from an empty context");
        check(typeOf(client->pair(link.code, "Win 10")) == "paired" && marked(old), "pairing by code over TLS 1.2 stores tls12");
        check(readWholeFile(devicesPath()).find("\"tls12\": true") != std::string::npos, "devices.json says tls12: true");
        check(run("devices").find("TLS 1.2") != std::string::npos, "pvai devices shows TLS 1.2");
    }
    // The mark opens the gate without a window.
    freshAddress();
    {
        const int logins = logCount("login of \"Win 10\" (TLS 1.2)");
        for (int i = 0; i < 2; ++i) {
            const auto client = tls12(old, 236);
            check(client->login(), "the marked device logs in over TLS 1.2");
        }
        check(logReaches("login of \"Win 10\" (TLS 1.2)", logins + 2) && marked(old), "the login line says TLS 1.2, the mark stays");

        // A session id, a ticket, secure renegotiation: ignored, a full handshake.
        const auto first = tls12(old, 236);
        SSL_SESSION *session = first->handshake ? SSL_get1_session(first->ssl) : nullptr;
        unsigned char id[32];
        std::memset(id, 7, sizeof id);
        check(session && SSL_SESSION_set1_id(session, id, sizeof id) == 1, "a session to offer");
        Offer offer = kTls12;
        offer.session = session;
        offer.ticket = std::string(64, 't');
        const auto again = tls12(old, 236, offer);
        unsigned int given = 1;
        if (again->handshake)
            SSL_SESSION_get_id(SSL_get0_session(again->ssl), &given);
        check(again->handshake && !SSL_session_reused(again->ssl) && given == 0 && !SSL_SESSION_has_ticket(SSL_get0_session(again->ssl))
                  && again->login(),
              "an offered session and ticket: a full handshake, nothing to resume");
        SSL_SESSION_free(session);

        const auto renegotiating = tls12(old, 236);
        check(renegotiating->login(), "logged in before the renegotiation");
        SSL_renegotiate(renegotiating->ssl);
        const bool renegotiated = SSL_do_handshake(renegotiating->ssl) == 1 && !SSL_renegotiate_pending(renegotiating->ssl);
        ERR_clear_error();
        check(!renegotiated && renegotiating->alert == SSL_AD_NO_RENEGOTIATION,
              "no renegotiation: " + std::to_string(renegotiating->alert));

        check(refusedWith(*tls12(old, 237, kTls12, "\x02h2"), SSL_AD_NO_APPLICATION_PROTOCOL), "TLS 1.2 with another ALPN name: no_application_protocol");

        check(refusedWith(*tls12(old, 237, kTls12, ""), SSL_AD_NO_APPLICATION_PROTOCOL), "TLS 1.2 without ALPN: no_application_protocol");
    }
    // Paired over 1.3, no mark: refused over 1.2 although the gate is open; a stranger too.
    freshAddress();
    {
        const int before = logCount("known device over TLS 1.2 without the mark");
        check(refusedWith(*tls12(modern, 238), SSL_AD_UNKNOWN_CA), "a device without the mark over TLS 1.2: unknown_ca");
        check(logReaches("known device over TLS 1.2 without the mark", before + 1), "counted as an unknown device");
        const TestDevice stranger = newDevice("stranger12", KeyType::P256);
        const std::string source = g_aliases ? "239" : "1";
        const int rejected = logCount("127.0.0." + source + ": rejected: unknown device");
        const bool refused = refusedWith(*tls12(stranger, 239), SSL_AD_UNKNOWN_CA);
        check(refused && logReaches("127.0.0." + source + ": rejected: unknown device", rejected + 1),
              "a stranger over TLS 1.2 without a window: unknown_ca, counted");
    }
    // With a window open the device without the mark may pair again, and has it then.
    {
        const Link link = window();
        {
            const auto knocking = tls12(modern, 243);
            knocking->sendLine(R"({"type":"hello","client":"test","version":"0"})");
            check(typeOf(knocking->readLine()) == "rejected:unknown-device" && !marked(modern),
                  "a device without the mark over TLS 1.2 is no login: unknown-device to its hello");
        }
        const auto client = tls12(modern, 243);
        check(typeOf(client->pair(link.code, "Win 10 again")) == "paired" && marked(modern), "it pairs again over TLS 1.2 and has the mark");
        check(tls12(modern, 243)->login(), "and logs in over TLS 1.2");
        run("revoke \"Win 10 again\""); // the one marked device again for what follows
    }
    // One login over 1.3 takes the mark off for good.
    freshAddress();
    {
        Client upgraded(old, 240);
        check(upgraded.login(), "the marked device logs in over TLS 1.3");
        check(!marked(old) && readWholeFile(devicesPath()).find("tls12") == std::string::npos, "and loses the mark");
        check(run("devices").find("TLS 1.2") == std::string::npos, "pvai devices shows it no longer");
        check(refusedWith(*tls12(old, 241), SSL_AD_UNKNOWN_CA), "the next TLS 1.2 attempt: unknown_ca");
        const Link link = window();
        const auto client = tls12(old, 241);
        check(typeOf(client->pair(link.code, "Win 10")) == "paired" && marked(old), "with a window it pairs again over TLS 1.2: the mark is back");
        check(tls12(old, 241)->login(), "and logs in over TLS 1.2 again");
    }
    // Pairing by comparison code over 1.2.
    stopDaemon();
    startDaemon({{"PVAI_TEST_LOOPBACK_LOCAL", "1"}, {"PVAI_PAIR_COMPARE_MS", "2500"}});
    {
        LineClient terminal;
        terminal.send({{"type", "pair-open"}, {"wait", true}, {"ttl", 60}});
        check(!terminal.next("pair-window").empty(), "TLS 1.2 comparison: a waiting window");
        const TestDevice device = newDevice("win10-compare", KeyType::P256);
        const auto client = tls12(device, 242);
        client->sendLine(R"({"type":"pair-request","name":"Win 10 b"})");
        const json compare = json::parse(client->readLine(), nullptr, false);
        const std::string mine = clientCompareCode(client->ssl);
        check(compare.is_object() && compare.value("code", "") == mine && mine.size() == 6, "TLS 1.2 comparison: the same code on both sides");
        terminal.next("pair-request");
        client->sendLine(R"({"type":"pair-confirm"})");
        terminal.send({{"type", "pair-accept"}});
        check(typeOf(client->readLine()) == "paired" && marked(device), "TLS 1.2 comparison: paired, with the mark");
    }
    stopDaemon();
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

// The descriptors a process has open (Linux); 0 where that cannot be read.
std::size_t openDescriptors(pid_t pid)
{
    std::error_code ec;
    std::size_t count = 0;
    for (std::filesystem::directory_iterator it("/proc/" + std::to_string(pid) + "/fd", ec), end; !ec && it != end; it.increment(ec))
        ++count;
    return ec ? 0 : count;
}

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

namespace {

// The daemon's direct access as `pvai listen` shows it (all systems).
json listening()
{
    LineClient c;
    c.send({{"type", "listen"}});
    return c.next("listening");
}

// ---- Since 0.15.1 (POSIX: a sh script stands in for the dialog, a pseudo terminal for the owner's).
#ifndef _WIN32

// A socket holding 127.0.0.1:`port`, listening.
int holdPort(int port)
{
    const int fd = sys::socket(AF_INET, SOCK_STREAM, 0);
    const int one = 1;
    sys::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(static_cast<uint16_t>(port));
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (sys::bind(fd, reinterpret_cast<sockaddr *>(&to), sizeof to) != 0 || sys::listen(fd, 4) != 0) {
        sys::close(fd);
        return -1;
    }
    return fd;
}

bool connects(int host, int port)
{
    const int fd = sys::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(static_cast<uint16_t>(port));
    to.sin_addr.s_addr = htonl(0x7f000000u | static_cast<unsigned>(host));
    const bool ok = sys::connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof to) == 0;
    sys::close(fd);
    return ok;
}

// `pvai pair` on a terminal of its own, `answer` typed at the question; what it showed.
std::string pairOnTerminal(const std::string &answer, int &status, const std::vector<std::string> &options_ = {"--link"})
{
    int master = -1;
    ChildOptions options;
    options.argv = {g_pvai, "pair"};
    options.argv.insert(options.argv.end(), options_.begin(), options_.end());
    options.ptyRows = 24;
    options.ptyCols = 200;
    options.ptyMaster = &master;
    const pid_t pid = spawnChild(options);
    std::string seen;
    bool typed = false;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (pid > 0 && std::chrono::steady_clock::now() < until) {
        pvai::pollfd p{master, POLLIN, 0};
        if (::poll(&p, 1, 200) <= 0)
            continue;
        char chunk[4096];
        const ssize_t n = sys::read(master, chunk, sizeof chunk);
        if (n <= 0)
            break;
        seen.append(chunk, static_cast<std::size_t>(n));
        if (!typed && seen.find("n = cancel] ") != std::string::npos) {
            typed = true;
            (void)!sys::write(master, answer.data(), answer.size());
        }
    }
    status = -1;
    if (pid > 0)
        sys::waitpid(pid, &status, 0);
    status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    sys::close(master);
    return seen;
}

void defaultListenCases()
{
    const std::string file = configDir() + "/listen";
    g_port = g_app + 1;
    const std::string spec = "127.0.0.1:" + std::to_string(g_port);
    const TestDevice mine = newDevice("default-phone");
    stopDaemon();
    std::filesystem::remove(file);
    int announced = logCount("announcing on the local network");
    startDaemon();
    std::string out = run("listen");
    check(out.find("direct access on " + spec + " (default: this computer only)") != std::string::npos, "default listen: " + out);
    {
        // Nothing chosen: a plain `pvai pair` on a terminal asks who it is for. (2 opens the port to the network: not here.)
        const std::string question = "[1] an app on this computer or through an ssh tunnel (127.0.0.1)";
        int status = 0;
        std::string seen = pairOnTerminal("n\n", status, {"--seconds", "1"});
        check(seen.find(question) != std::string::npos && seen.find("nothing changed") != std::string::npos && status == 1
                  && seen.find("pvai://") == std::string::npos && !std::filesystem::exists(file),
              "default, on a terminal: n opens no window and stores nothing: " + seen);
        seen = run("pair --seconds 1 2>&1");
        check(seen.find(question) == std::string::npos && seen.find("this computer only; for another device first") != std::string::npos
                  && !std::filesystem::exists(file),
              "default, no terminal: link and hint, no question: " + seen);
        seen = pairOnTerminal("", status, {"--link"});
        check(seen.find(question) == std::string::npos && seen.find("pvai://") != std::string::npos && !std::filesystem::exists(file),
              "default, pair --link on a terminal: no question: " + seen);
        seen = pairOnTerminal("\n", status, {"--seconds", "1"});
        check(seen.find(question) != std::string::npos && seen.find("stored: pvai listen " + spec) != std::string::npos
                  && seen.find("pvai://") != std::string::npos && readWholeFile(file) == spec + "\n",
              "default, on a terminal: Enter stores this computer only and goes on: " + seen);
        seen = pairOnTerminal("", status, {"--seconds", "1"});
        check(seen.find(question) == std::string::npos && seen.find("this computer only; for another device first") != std::string::npos,
              "and is not asked again: " + seen);
        std::filesystem::remove(file);
        stopDaemon();
        startDaemon();
    }
    check(listening().value("default", false) && listening().value("spec", "") == spec && !std::filesystem::exists(file),
          "default listen: the answer says so, nothing is stored");
    check(logCount("announcing on the local network") == announced, "default listen: not announced");
    {
        const Link link = parseLink(run("pair --link"));
        Client client(mine, 1);
        check(link.port == g_port && typeOf(client.pair(link.code, "Default")) == "paired", "default listen: a device pairs by link");
    }

    // announce off with nothing set leaves the default.
    out = run("announce off");
    check(readWholeFile(file) == "no-announce\n", "announce off with nothing set: stored as no-announce: " + out);
    stopDaemon();
    startDaemon();
    out = run("listen");
    check(out.find("(default: this computer only)") != std::string::npos && out.find("announce off") != std::string::npos,
          "and the default listen stays: " + out);
    run("announce on");
    check(!std::filesystem::exists(file), "announce on with nothing set removes the file");

    // off is stored and survives a restart.
    out = run("listen off");
    check(readWholeFile(file) == "off\n" && out.find(kNotListening) != std::string::npos, "listen off is stored: " + out);
    check(!connects(1, g_port), "listen off: the port is closed");
    stopDaemon();
    startDaemon();
    check(!connects(1, g_port) && listening().value("spec", "x").empty() && !listening().contains("default"),
          "off stays off across a restart");
    out = run("pair 2>&1; echo status=$?");
    check(out.find(kNotListening) != std::string::npos && out.find("status=1") != std::string::npos && readWholeFile(file) == "off\n",
          "pvai pair without a terminal changes nothing and says what to do: " + out);
    {
        LineClient c;
        c.send({{"type", "pair-open"}});
        const json answer = c.next("error");
        check(answer.value("code", "") == "not-listening" && answer.value("text", "") == kNotListening,
              "pair-open: not-listening: " + answer.dump());
    }
    // (1 and 2 would bind port 7471: not here.)
    int status = 0;
    out = pairOnTerminal("n\n", status);
    check(out.find("[1] this computer only (127.0.0.1)") != std::string::npos && out.find("nothing changed") != std::string::npos
              && status == 1 && readWholeFile(file) == "off\n",
          "pvai pair on a terminal asks; n changes nothing: " + out);

    // The default port is another's: one line, no error.
    stopDaemon();
    std::filesystem::remove(file);
    const int held = holdPort(g_port);
    const std::string line = "direct access (default, this computer only): port " + std::to_string(g_port) + " on 127.0.0.1 is in use; not listening";
    const int before = logCount(line);
    announced = logCount("announcing on the local network");
    startDaemon();
    out = run("listen 2>&1; echo status=$?");
    const json answer = listening();
    check(held >= 0 && out.find("direct access is off: " + spec) != std::string::npos && out.find("status=0") != std::string::npos,
          "default port taken: listen says so: " + out);
    check(answer.value("ok", false) && answer.value("spec", "x").empty() && answer.value("defaultBusy", "") == spec && logCount(line) == before + 1,
          "default port taken: no error, logged once: " + answer.dump());
    sys::close(held);
}

// `pvai pair --to`: 127.0.0.2 counts as a network address, so the name is taken.
void pairToCases()
{
    const int port = g_app + 1;
    stopDaemon();
    startDaemon({{"PVAI_TEST_LOOPBACK_LOCAL", "1"}});
    for (const char *bad : {"pair --to M4 --link", "pair --to ''", "pair --to"})
        check(runPvai(g_pvai, bad).status == 2, std::string("usage error: ") + bad);
    run("listen 127.0.0.1:" + std::to_string(port));
    {
        const std::string out = run("pair --to M4 2>&1; echo status=$?");
        check(out.find(kLoopbackOnly) != std::string::npos && out.find("status=1") != std::string::npos,
              "pair --to on this computer only, no terminal: says what to run: " + out);
        LineClient plain;
        plain.send({{"type", "pair-open"}, {"wait", true}, {"ttl", 30}});
        check(plain.next("pair-window").value("thisComputerOnly", false), "a window on this computer only says so");
    }
#ifdef __linux__
    run("listen 127.0.0.2:" + std::to_string(port));
    {
        LineClient first;
        first.send({{"type", "pair-open"}, {"wait", true}, {"ttl", 30}, {"to", "M\n4" + std::string(100, 'x')}});
        const json window = first.next("pair-window");
        const std::string to = window.value("to", "");
        check(to.size() <= kDeviceNameMax && to.starts_with("M 4x") && !window.contains("thisComputerOnly"),
              "to is cleaned and cut like a device name: " + to);
        LineClient second;
        second.send({{"type", "pair-open"}, {"wait", true}, {"ttl", 30}, {"to", "M4"}});
        check(second.next("pair-window").value("to", "") == "M4" && first.next("pair-closed").value("reason", "") == "replaced",
              "a window replaces one with another name");
        const Link link = parseLink(run("pair --link"));
        const TestDevice plain = newDevice("to-plain");
        {
            Client client(plain, 1);
            check(typeOf(client.pair(link.code, "PhiVoice AI")) == "paired"
                      && run("devices").find("PhiVoice AI (") == std::string::npos,
                  "a window without --to keeps the name as sent");
        }
    }
    {
        LineClient terminal;
        terminal.send({{"type", "pair-open"}, {"wait", true}, {"ttl", 30}, {"to", "M4"}});
        const json window = terminal.next("pair-window");
        const TestDevice d = newDevice("to-link");
        Client client(d, 1);
        check(typeOf(client.pair(parseLink(window.value("link", "")).code, "PhiVoice AI")) == "paired"
                  && terminal.next("pair-done").value("device", "") == "PhiVoice AI (M4)",
              "--to window: the device is stored with the computer's name (link)");
    }
    {
        LineClient terminal;
        terminal.send({{"type", "pair-open"}, {"wait", true}, {"ttl", 30}, {"to", "Studio"}});
        check(!terminal.next("pair-window").empty(), "--to window for a comparison");
        const TestDevice d = newDevice("to-compare");
        Client client(d, 1);
        client.sendLine(R"({"type":"pair-request","name":"PhiVoice AI"})");
        check(typeOf(client.readLine()) == "pair-compare", "--to window: a comparison request");
        client.sendLine(R"({"type":"pair-confirm"})");
        terminal.send({{"type", "pair-accept"}});
        check(typeOf(client.readLine()) == "paired" && terminal.next("pair-done").value("device", "") == "PhiVoice AI (Studio)"
                  && run("devices").find("PhiVoice AI (Studio)") != std::string::npos,
              "--to window: the device is stored with the computer's name (comparison)");
    }
    run("listen off");
    {
        int status = 0;
        const std::string out = run("pair --to M4 2>&1; echo status=$?");
        check(out.find(kNotListening) != std::string::npos && out.find("status=1") != std::string::npos, "pair --to with direct access off: " + out);
    }
#endif
}

// The stand-in for the dialog: what it does is read from a file.
struct Confirmer {
    std::string script, mode, log;
    explicit Confirmer(const std::string &home)
        : script(home + "/confirm.sh")
        , mode(home + "/confirm.mode")
        , log(home + "/confirm.log")
    {
        textfile::writeFile(script, "#!/bin/sh\nprintf '%s|%s|%s|%s\\n' $$ \"$1\" \"$2\" \"$3\" >> '" + log + "'\n"
                                    "case \"$(cat '" + mode + "')\" in\nallow) exit 0 ;;\nslow) exec sleep 30 ;;\nesac\nexit 1\n",
                            true);
        set("deny");
    }
    void set(const std::string &what) const { textfile::writeFile(mode, what); }
    // The lines it wrote, one per start.
    std::vector<std::string> starts() const
    {
        std::vector<std::string> out;
        std::istringstream in(readWholeFile(log));
        for (std::string line; std::getline(in, line);)
            out.push_back(line);
        return out;
    }
    // Waits for start number `n`; its process.
    pid_t pid(std::size_t n) const
    {
        if (!waitUntil([&] { return starts().size() >= n; }))
            return -1;
        return static_cast<pid_t>(std::atol(starts()[n - 1].c_str()));
    }
    static bool gone(pid_t pid) { return pid > 0 && waitUntil([&] { return ::kill(pid, 0) != 0; }, 3000); }
};

const std::string kBothNames = std::string("\x0d") + "pvai-screen/1" + "\x06" + "pvai/1";

// What an app that knows of pvai-noscreen/1 offers.
const std::string kAllNames = std::string("\x0d") + "pvai-screen/1" + "\x0f" + "pvai-noscreen/1" + "\x06" + "pvai/1";

void screenCases(const std::string &home)
{
    const std::string file = configDir() + "/listen";
    const Confirmer dialog(home);
    const std::vector<std::pair<std::string, std::string>> env = {{"PVAI_TEST_CONFIRM", dialog.script}, {"PVAI_PAIR_COMPARE_MS", "2500"}};
    auto restart = [&] {
        stopDaemon();
        startDaemon(env);
    };
    auto request = [](Client &client, const std::string &name) {
        client.sendLine(json({{"type", "pair-request"}, {"name", name}}).dump());
        return client.readLine();
    };
    std::filesystem::remove(file);
    restart();
    {
        dialog.set("allow");
        const TestDevice d = newDevice("screen-ok");
        Client client(d, 1, nullptr, kBothNames);
        check(client.protocol() == "pvai-screen/1", "ALPN: this computer and a confirmer: pvai-screen/1: " + client.protocol());
        Client all({}, 1, nullptr, kAllNames);
        check(all.protocol() == "pvai-screen/1", "ALPN: a confirmer, all three offered: pvai-screen/1: " + all.protocol());
        const json compare = json::parse(request(client, "Screen Mac"), nullptr, false);
        const std::string mine = clientCompareCode(client.ssl);
        check(compare.is_object() && compare.value("type", "") == "pair-compare" && compare.value("code", "") == mine
                  && compare.value("seconds", 0) == 3 && compare.value("user", "") == userName() && !userName().empty(),
              "on screen: pair-compare with code, seconds and user: " + compare.dump());
        client.sendLine(R"({"type":"pair-confirm"})");
        check(typeOf(client.readLine()) == "paired", "on screen: allowed and confirmed: paired");
        const std::string started = dialog.starts().empty() ? "" : dialog.starts().back();
        check(started.ends_with("|Screen Mac|" + mine + "|3"), "on screen: the dialog gets name, code and seconds: " + started);
        check(run("devices").find("Screen Mac") != std::string::npos, "on screen: the device is in the list");
        Client again(d, 1, nullptr, kBothNames);
        check(again.login(), "on screen: and logs in");
    }
    {
        dialog.set("deny");
        const TestDevice d = newDevice("screen-deny");
        Client client(d, 1);
        check(client.protocol() == "pvai/1", "ALPN: a client that offers pvai/1 only gets it: " + client.protocol());
        check(typeOf(request(client, "Deny")) == "pair-compare" && typeOf(client.readLine()) == "rejected:denied", "on screen: Don't Allow is denied");
        check(run("devices").find("Deny") == std::string::npos, "on screen: nothing is paired");
    }
    {
        dialog.set("slow");
        const TestDevice d = newDevice("screen-slow");
        Client client(d, 1);
        check(typeOf(request(client, "Slow")) == "pair-compare", "on screen: a slow answer");
        client.sendLine(R"({"type":"pair-confirm"})");
        const pid_t child = dialog.pid(3);
        check(typeOf(client.readLine()) == "rejected:timeout", "on screen: no answer in time is timeout");
        check(Confirmer::gone(child), "on screen: the dialog's process is gone after the timeout");
    }
    {
        const TestDevice d = newDevice("screen-fourth");
        Client client(d, 1);
        check(typeOf(request(client, "Fourth")) == "rejected:too-many" && dialog.starts().size() == 3,
              "on screen: the fourth request in ten minutes is too-many, no dialog");
    }
    restart();
    {
        const TestDevice d = newDevice("screen-cancel"), other = newDevice("screen-busy");
        pid_t child = -1;
        {
            Client client(d, 1);
            check(typeOf(request(client, "Cancel")) == "pair-compare", "on screen: a request to cancel");
            child = dialog.pid(4);
            Client second(other, 1);
            check(typeOf(request(second, "Second")) == "rejected:busy", "on screen: a second request is busy");
            client.sendLine(R"({"type":"pair-cancel"})");
            check(Confirmer::gone(child), "on screen: a cancel by the app ends the dialog");
        }
        {
            Client client(d, 1);
            check(typeOf(request(client, "Closed")) == "pair-compare", "on screen: a request whose connection ends");
            child = dialog.pid(5);
        }
        check(Confirmer::gone(child), "on screen: the closed connection ends the dialog");
    }
#ifdef __linux__
    // A `pvai pair` that waits (here with --to, so beside a network address)
    // does not take this computer's request.
    stopDaemon();
    startDaemon({{"PVAI_TEST_CONFIRM", dialog.script}, {"PVAI_PAIR_COMPARE_MS", "2500"}, {"PVAI_TEST_LOOPBACK_LOCAL", "1"}});
    run("listen 127.0.0.2:" + std::to_string(g_port) + " --no-announce");
    {
        dialog.set("allow");
        LineClient terminal;
        terminal.send({{"type", "pair-open"}, {"wait", true}, {"ttl", 30}, {"to", "M4"}});
        check(terminal.next("pair-window").value("to", "") == "M4", "on screen: a waiting --to window");
        const std::size_t starts = dialog.starts().size();
        const TestDevice d = newDevice("screen-terminal"), other = newDevice("screen-terminal-other");
        Client client(d, 1);
        check(typeOf(request(client, "Own computer")) == "pair-compare", "on screen: asked although a `pvai pair` waits");
        client.sendLine(R"({"type":"pair-confirm"})");
        check(typeOf(client.readLine()) == "paired" && dialog.starts().size() == starts + 1, "on screen: paired by the dialog");
        const std::string devices = run("devices");
        check(devices.find("Own computer") != std::string::npos && devices.find("Own computer (M4)") == std::string::npos,
              "on screen: with the plain name, also inside a --to window: " + devices);
        check(terminal.next(300).empty(), "on screen: the waiting `pvai pair` is told nothing");
        Client second(other, 2);
        second.sendLine(R"({"type":"pair-request","name":"Phone"})");
        check(typeOf(second.readLine()) == "pair-compare" && terminal.next("pair-request").value("name", "") == "Phone",
              "and its window stays open: another device asks the terminal");
        second.sendLine(R"({"type":"pair-confirm"})");
        terminal.send({{"type", "pair-accept"}});
        check(typeOf(second.readLine()) == "paired" && terminal.next("pair-done").value("device", "") == "Phone (M4)",
              "and pairs through the window");
    }
    run("listen 127.0.0.1:" + std::to_string(g_port) + " --announce");
    std::filesystem::remove(file);
#endif
    restart();
    {
        // The dialog's request is no window's: the terminal cannot answer it, a window leaves it alone.
        dialog.set("slow");
        const TestDevice d = newDevice("screen-alone");
        Client client(d, 1);
        check(typeOf(request(client, "Alone")) == "pair-compare", "on screen: a pending request");
        client.sendLine(R"({"type":"pair-confirm"})");
        LineClient terminal;
        terminal.send({{"type", "pair-open"}, {"wait", true}, {"ttl", 30}});
        check(!terminal.next("pair-window").empty(), "on screen: a window opens meanwhile");
        terminal.send({{"type", "pair-accept"}});
        check(typeOf(client.readLine()) == "rejected:timeout", "on screen: the terminal does not answer it");
        check(terminal.next(300).empty(), "on screen: and is told nothing");
    }
    restart();
    {
        dialog.set("allow");
        const Link link = parseLink(run("pair --link"));
        const TestDevice d = newDevice("screen-window"), e = newDevice("screen-link");
        Client client(d, 1);
        check(typeOf(request(client, "Beside")) == "pair-compare", "on screen: beside a link window");
        client.sendLine(R"({"type":"pair-confirm"})");
        check(typeOf(client.readLine()) == "paired", "on screen: pairs");
        Client byLink(e, 1, nullptr, kBothNames);
        check(typeOf(byLink.pair(link.code, "By link")) == "paired", "and the link window is still open, also over pvai-screen/1");
    }
    if (g_aliases) {
        // 127.0.0.2 is not "this computer" for the dialog.
        const std::size_t starts = dialog.starts().size();
        const TestDevice d = newDevice("screen-elsewhere");
        {
            Client client(d, 2, nullptr, kBothNames);
            check(client.protocol() == "pvai/1", "ALPN: another address gets pvai/1");
            check(typeOf(request(client, "Elsewhere")) == "(none)", "another address without a window: refused in the handshake");
        }
        run("pair --link");
        Client client(d, 2);
        check(typeOf(request(client, "Elsewhere")) == "rejected:no-window" && dialog.starts().size() == starts,
              "another address without a waiting `pvai pair` is no-window");
    }
    restart();
    {
        // Anything but pair-request leads nowhere.
        const TestDevice d = newDevice("screen-hello");
        Client client(d, 1);
        const int counted = logCount("127.0.0.1: rejected: unknown device");
        client.sendLine(R"({"type":"hello","client":"test","version":"0"})");
        check(typeOf(client.readLine()) == "rejected:unknown-device", "an unpaired hello from this computer is unknown-device");
        check(waitUntil([&] { return logCount("127.0.0.1: rejected: unknown device") == counted + 1; }),
              "and with no window it counts as an unknown device");
    }
    restart();
    {
        // Five such hellos block that certificate, not the next app's.
        dialog.set("allow");
        const TestDevice d = newDevice("screen-knocking"), e = newDevice("screen-next");
        const int noteBefore = logCount("127.0.0.1: an unknown certificate is blocked");
        for (int i = 0; i < 5; ++i) {
            Client client(d, 1);
            client.sendLine(R"({"type":"hello","client":"test","version":"0"})");
            check(typeOf(client.readLine()) == "rejected:unknown-device", "knocking hello " + std::to_string(i + 1));
        }
        check(waitUntil([&] { return logCount("127.0.0.1: an unknown certificate is blocked") == noteBefore + 1; }),
              "five hellos block the certificate");
        {
            Client client(d, 1);
            check(typeOf(request(client, "Knocking")) == "(none)", "and it is not asked about on the screen");
        }
        Client client(e, 1);
        check(typeOf(request(client, "Next")) == "pair-compare", "another one is");
        client.sendLine(R"({"type":"pair-confirm"})");
        check(typeOf(client.readLine()) == "paired", "and pairs");
    }
    restart();
    {
        // The same from a device revoked lately: not counted.
        const Link link = parseLink(run("pair --link"));
        const TestDevice d = newDevice("screen-revoked");
        {
            Client client(d, 1);
            check(typeOf(client.pair(link.code, "Screen revoked")) == "paired", "a device to revoke");
        }
        run("revoke \"Screen revoked\"");
        const int counted = logCount("127.0.0.1: rejected: unknown device"), notes = logCount("127.0.0.1: revoked device, refused");
        Client client(d, 1);
        client.sendLine(R"({"type":"hello","client":"test","version":"0"})");
        check(typeOf(client.readLine()) == "rejected:unknown-device", "a revoked device's hello with no window: unknown-device");
        check(waitUntil([&] { return logCount("127.0.0.1: revoked device, refused") == notes + 1; })
                  && logCount("127.0.0.1: rejected: unknown device") == counted,
              "and it is not counted");
    }

    // The quiet probe: a handshake without a certificate from this computer.
    restart();
    {
        const int rejected = logCount("127.0.0.1: rejected"), blocked = logCount("127.0.0.1: blocked");
        for (int i = 0; i < 8; ++i) {
            Client probe({}, 1, nullptr, kBothNames);
            check(probe.protocol() == "pvai-screen/1", "probe " + std::to_string(i + 1) + " sees pvai-screen/1");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(logCount("127.0.0.1: rejected") == rejected && logCount("127.0.0.1: blocked") == blocked, "probes are not logged");
        dialog.set("allow");
        const TestDevice d = newDevice("screen-probed");
        Client client(d, 1);
        check(typeOf(request(client, "Probed")) == "pair-compare", "and the address is not blocked: a request is taken");
        client.sendLine(R"({"type":"pair-confirm"})");
        check(typeOf(client.readLine()) == "paired", "and pairs");
    }
    if (g_aliases) {
        const int blocked = logCount("127.0.0.90: blocked"), rejected = logCount("127.0.0.90: rejected: no client certificate");
        for (int i = 0; i < 5; ++i) {
            Client probe({}, 90);
            probe.readLine();
        }
        check(waitUntil([&] { return logCount("127.0.0.90: blocked") == blocked + 1; })
                  && logCount("127.0.0.90: rejected: no client certificate") == rejected + 5,
              "no certificate from another address is counted and blocks as before");
    }

    // A dialog ends with its daemon.
#ifdef __linux__
    restart();
    {
        dialog.set("slow");
        const std::size_t n = dialog.starts().size();
        const TestDevice d = newDevice("screen-shutdown");
        Client client(d, 1);
        check(typeOf(request(client, "Shutdown")) == "pair-compare", "on screen: a request at shutdown");
        const pid_t child = dialog.pid(n + 1);
        stopDaemon();
        check(Confirmer::gone(child), "on screen: the dialog ends with the daemon");
    }
#endif
    // A program that cannot start is a no.
    stopDaemon();
    startDaemon({{"PVAI_TEST_CONFIRM", home + "/no-such-program"}});
    {
        const TestDevice d = newDevice("screen-noprogram");
        Client client(d, 1);
        check(typeOf(request(client, "No program")) == "pair-compare" && typeOf(client.readLine()) == "rejected:denied",
              "on screen: a confirmer that cannot start is a no");
    }
    // No confirmer: as before.
    stopDaemon();
    startDaemon();
    {
        const TestDevice d = newDevice("noconfirmer");
        {
            Client client(d, 1, nullptr, kBothNames);
            check(client.protocol() == "pvai/1", "ALPN: no confirmer: pvai/1");
            check(typeOf(request(client, "None")) == "(none)", "no confirmer, no window: refused in the handshake");
        }
        const Link link = parseLink(run("pair --link"));
        Client client(d, 1);
        check(typeOf(request(client, "None")) == "rejected:no-window", "no confirmer: no-window");
        Client named(d, 1, nullptr, kAllNames);
        check(named.protocol() == "pvai-noscreen/1" && typeOf(request(named, "None")) == "rejected:no-window",
              "no confirmer: over pvai-noscreen/1 a pair-request is no-window too");
        const TestDevice paired = newDevice("noscreen-paired");
        Client byLink(paired, 1, nullptr, kAllNames);
        check(typeOf(byLink.pair(link.code, "No screen")) == "paired", "no confirmer: a link pairs over pvai-noscreen/1");
        Client again(paired, 1, nullptr, kAllNames);
        check(again.protocol() == "pvai-noscreen/1" && again.welcome().value("type", "") == "welcome",
              "no confirmer: a paired device is welcomed over pvai-noscreen/1");
    }
    {
        // The new name is chosen only when offered and only for this computer.
        const TestDevice d = newDevice("noscreen-names");
        {
            Client client(d, 1, nullptr, kAllNames);
            check(typeOf(request(client, "None")) == "(none)", "no confirmer, no window, pvai-noscreen/1: refused in the handshake");
        }
        check(Client({}, 1).protocol() == "pvai/1", "ALPN: no confirmer, only pvai/1 offered: pvai/1");
        if (g_aliases)
            check(Client({}, 2, nullptr, kAllNames).protocol() == "pvai/1", "ALPN: no confirmer, another address: pvai/1");
        stopDaemon();
        startDaemon();
        const int rejected = logCount("127.0.0.1: rejected"), blocked = logCount("127.0.0.1: blocked");
        for (int i = 0; i < 8; ++i) {
            Client probe({}, 1, nullptr, kAllNames);
            check(probe.protocol() == "pvai-noscreen/1", "probe " + std::to_string(i + 1) + " sees pvai-noscreen/1");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(logCount("127.0.0.1: rejected") == rejected && logCount("127.0.0.1: blocked") == blocked,
              "probes of a daemon without a screen are not logged");
        run("pair --link");
        Client after(d, 1, nullptr, kAllNames);
        check(typeOf(request(after, "None")) == "rejected:no-window", "and the address is not blocked");
    }
    {
        LineClient terminal;
        terminal.send({{"type", "pair-open"}, {"wait", true}, {"ttl", 30}});
        check(!terminal.next("pair-window").empty(), "no confirmer: a waiting window");
        const TestDevice d = newDevice("noconfirmer-waiting");
        Client client(d, 1);
        check(typeOf(request(client, "None")) == "rejected:not-local", "no confirmer: with a waiting `pvai pair` loopback is not-local");
    }
}

#ifdef __linux__
// 127.0.0.2 stands for a single LAN address: 127.0.0.1 is listened on beside it.
void besideCases()
{
    const int port = g_app + 1;
    const std::string spec = "127.0.0.2:" + std::to_string(port), warning = "direct access: cannot also listen on 127.0.0.1:" + std::to_string(port);
    stopDaemon();
    startDaemon();
    std::string out = run("listen " + spec + " --no-announce");
    check(out.find("direct access on " + spec + " and 127.0.0.1\n") != std::string::npos && listening().value("loopback", false)
              && listening().value("spec", "") == spec,
          "a single address: 127.0.0.1 too: " + out);
    check(run("listen").find(spec + " and 127.0.0.1") != std::string::npos, "pvai listen shows both");
    check(connects(1, port) && connects(2, port), "both answer");
    {
        const Link link = parseLink(run("pair --link"));
        const TestDevice d = newDevice("beside");
        Client client(d, 1);
        check(typeOf(client.pair(link.code, "Beside")) == "paired", "a device pairs over 127.0.0.1");
    }
    run("listen off");
    check(!connects(1, port) && !connects(2, port), "off closes both");
    const int held = holdPort(port);
    const int before = logCount(warning);
    out = run("listen " + spec);
    check(held >= 0 && out.find("direct access on " + spec + "\n") != std::string::npos && connects(2, port) && logCount(warning) == before + 1
              && !listening().contains("loopback"),
          "127.0.0.1 taken: one line, the address listens: " + out);
    sys::close(held);
    run("listen off");
}
#endif
#endif // !_WIN32

} // namespace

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
    g_app = g_port + 1;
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

    // The listen file: [SPEC] [no-announce], SPEC an address or off.
    {
        auto parsed = [](const std::string &text) { return parseListenSetting(text); };
        auto unset = [&](const std::string &text) { return parsed(text).spec.empty() && !parsed(text).off; };
        auto off = [&](const std::string &text) { return parsed(text).spec.empty() && parsed(text).off; };
        check(unset("") && parsed("").announce, "listen file: empty is not set, announce");
        check(parsed("0.0.0.0:7471\n").spec == "0.0.0.0:7471" && parsed("0.0.0.0:7471\n").announce && !parsed("0.0.0.0:7471\n").off,
              "listen file: a spec alone announces");
        check(parsed("0.0.0.0:7471 no-announce\n").spec == "0.0.0.0:7471" && !parsed("0.0.0.0:7471 no-announce\n").announce,
              "listen file: spec and no-announce");
        check(parsed("[::1]:7471\tno-announce  \nsecond line\n").spec == "[::1]:7471" && !parsed("[::1]:7471\tno-announce  \n").announce,
              "listen file: tabs, spaces and later lines");
        check(off("off no-announce\n") && !parsed("off no-announce\n").announce, "listen file: off no-announce");
        check(off("off\n") && parsed("off\n").announce, "listen file: off");
        check(unset("no-announce\n") && !parsed("no-announce\n").announce, "listen file: no-announce alone: not set");
        check(parsed("1.2.3.4:7471 whatever\n").spec == "1.2.3.4:7471" && parsed("1.2.3.4:7471 whatever\n").announce,
              "listen file: an unknown word is ignored");
        check(formatListenSetting({"", true}).empty() && formatListenSetting({"", false}) == "no-announce\n"
                  && formatListenSetting({"", true, true}) == "off\n" && formatListenSetting({"", false, true}) == "off no-announce\n"
                  && formatListenSetting({"1.2.3.4:7471", false}) == "1.2.3.4:7471 no-announce\n"
                  && formatListenSetting({"1.2.3.4:7471", true}) == "1.2.3.4:7471\n",
              "listen file: what is written");
        bool same = true;
        for (const char *line : {"off\n", "off no-announce\n", "no-announce\n", "1.2.3.4:7471\n", "1.2.3.4:7471 no-announce\n"})
            same = same && formatListenSetting(parsed(line)) == line;
        check(same, "listen file: what is read is written back");
        check(defaultListenSpec(7470) == "127.0.0.1:7471" && defaultListenSpec(7480) == "127.0.0.1:7481" && defaultListenSpec(65535).empty(),
              "the default listen: port 7471, or the moved app port + 1");
        check(confirmMessage(confirmText("xx"), "a {code} phone", "012345")
                  == "\"a {code} phone\" on this computer wants to pair with pvai.\n\nCode: 012 345\n\n"
                     "Allow only if PhiVoice AI shows the same code.",
              "the dialog's message: English by default, the name as it is");
        std::string languages;
        bool complete = true;
        for (const ConfirmText &text : confirmTexts()) {
            languages += std::string(text.language) + " ";
            const std::string message = text.message;
            auto once = [&](const std::string &what) {
                return message.find(what) != std::string::npos && message.find(what) == message.rfind(what);
            };
            const std::string filled = confirmMessage(text, "Phone", "012345");
            complete = complete && *text.header && *text.message && *text.deny && *text.allow && once("{name}") && once("{code}")
                       && filled.find_first_of("{}") == std::string::npos;
        }
        check(languages == "en de es fr it pl pt " && complete, "the dialog's words: seven languages, each complete: " + languages);
        auto chosen = [](const char *all, const char *messages, const char *lang) {
            for (const auto &[name, value] : {std::pair{"LC_ALL", all}, {"LC_MESSAGES", messages}, {"LANG", lang}})
                value ? ::setenv(name, value, 1) : ::unsetenv(name);
            return dialogLanguage();
        };
        ::setenv("PVAI_TEST_CONFIRM", "unused", 1); // the environment decides on every platform then
        const std::string saved = std::getenv("LANG") ? std::getenv("LANG") : "";
        check(chosen(nullptr, nullptr, "de_DE.UTF-8") == "de" && chosen(nullptr, "fr_FR", "de_DE") == "fr" && chosen("it.UTF-8", "fr_FR", "de_DE") == "it"
                  && chosen("", "", "es") == "es" && chosen(nullptr, nullptr, "pt_BR") == "pt" && chosen(nullptr, nullptr, "nl_NL") == "en" && chosen(nullptr, nullptr, "C.UTF-8") == "en"
                  && chosen(nullptr, nullptr, nullptr) == "en",
              "the dialog's language from LC_ALL, LC_MESSAGES, LANG; English for others");
        chosen(nullptr, nullptr, saved.empty() ? nullptr : saved.c_str());
        ::unsetenv("PVAI_TEST_CONFIRM");
    }

    // Lockout and the device list, in process.
    {
        Lockout lockout;
        const auto now = Lockout::Clock::now();
        for (int i = 0; i < Lockout::kFailures; ++i)
            lockout.fail("2001:db8:1:2:" + std::to_string(i + 1) + "::7", now);
        check(lockout.blocked("2001:db8:1:2:ffff::1", now), "IPv6 failures count per /64");
        check(!lockout.blocked("2001:db8:1:3::1", now), "another /64 is not blocked");
        // The handshake slots are counted by this key too.
        check(sourceKey("2001:db8:1:2::1") == sourceKey("2001:db8:1:2:ffff:ffff:ffff:ffff")
                  && sourceKey("2001:db8:1:2::1") != sourceKey("2001:db8:1:3::1"),
              "an IPv6 source is its /64");
        check(sourceKey("192.0.2.1") == "192.0.2.1" && sourceKey("::ffff:192.0.2.1") == "::ffff:192.0.2.1", "an IPv4 source is itself");
        for (int i = 0; i < 6000; ++i)
            lockout.fail("10." + std::to_string(i / 250) + "." + std::to_string(i % 250) + ".1", now);
        check(lockout.size() <= Lockout::kMaxEntries, "the lockout map is capped: " + std::to_string(lockout.size()));
        check(lockout.blocked("2001:db8:1:2::9", now), "an entry that blocks stays when the map is full");

        RevokedLately revoked;
        revoked.add("a", now);
        check(revoked.contains("a", now + RevokedLately::kKept - std::chrono::seconds(1)) && !revoked.contains("a", now + RevokedLately::kKept)
                  && !revoked.contains("b", now),
              "a revoked fingerprint is remembered for an hour");
        check(revoked.note("a", now) && !revoked.note("a", now) && !revoked.note("b", now), "noted once");
        revoked.add("a", now + std::chrono::minutes(30));
        check(revoked.contains("a", now + RevokedLately::kKept) && revoked.note("a", now + RevokedLately::kKept),
              "revoked again: the hour and the note start over");
        for (std::size_t i = 0; i < RevokedLately::kMaxEntries; ++i)
            revoked.add("x" + std::to_string(i), now + std::chrono::minutes(31));
        check(!revoked.contains("a", now + std::chrono::minutes(31)) && revoked.contains("x0", now + std::chrono::minutes(31)),
              "at the limit the oldest is dropped");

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
        // Loopback is not announced. 192.0.2.1 (TEST-NET) can be bound on Linux (IP_FREEBIND) and
        // is on no interface, so nothing goes out on the network.
#ifdef __linux__
        const bool announced = true;
        const std::string spec = "192.0.2.1:" + std::to_string(g_port);
#else
        const bool announced = false;
        const std::string spec = "127.0.0.1:" + std::to_string(g_port);
#endif
        const std::string file = configDir() + "/listen";
        auto count = [&](const std::string &text, int expected) { return !announced || logCount(text) == expected; };
        auto answer = [] {
            LineClient c;
            c.send({{"type", "listen"}});
            return c.next("listening");
        };
        check(listen.find("announce on") != std::string::npos && answer().value("announce", false), "listen announces by default: " + listen);
        check(logCount("announcing on the local network") == 0, "loopback is not announced");
        std::string out = run("listen " + spec);
        check(count("announcing on the local network", 1), "another address is: the daemon starts the announcer: " + out);
        out = run("announce off");
        check(out.find("announce off") != std::string::npos && readWholeFile(file) == spec + " no-announce\n", "announce off: " + out);
        check(count("mdns: announcing off", 1) && answer().value("announce", true) == false, "the announcer stops (goodbye), the daemon says announce false");
        check(run("announce").find("announce off") != std::string::npos && run("listen").find("announce off") != std::string::npos
                  && run("listen").find("direct access on") != std::string::npos,
              "announce and listen show it");
        out = run("listen " + spec);
        check(out.find("announce off") != std::string::npos && readWholeFile(file) == spec + " no-announce\n" && count("announcing on the local network", 1),
              "listen ADDR keeps the announce setting and does not announce: " + out);
        out = run("listen " + spec + " --announce");
        check(out.find("announce on") != std::string::npos && readWholeFile(file) == spec + "\n" && count("announcing on the local network", 2),
              "listen ADDR --announce turns it on again: " + out);
        out = run("listen " + spec + " --no-announce");
        check(readWholeFile(file) == spec + " no-announce\n" && answer().value("announce", true) == false, "listen ADDR --no-announce: " + out);
        out = run("listen off");
        check(readWholeFile(file) == "off no-announce\n" && out.find("direct access is off") != std::string::npos && out.find("announce off") != std::string::npos,
              "listen off keeps no-announce in the file: " + out);
        check(run("announce on").find("announce on") != std::string::npos && readWholeFile(file) == "off\n", "announce on while off keeps off");
        check(run("announce off").find("announce off") != std::string::npos && readWholeFile(file) == "off no-announce\n", "announce off while off is stored");
        check(runPvai(g_pvai, "announce maybe").status == 2 && runPvai(g_pvai, "listen --bogus").status == 2, "bad arguments are refused");
        out = run("listen " + spec + " --announce");
        check(out.find("direct access on") != std::string::npos && out.find("announce on") != std::string::npos && count("announcing on the local network", 3),
              "listening again with --announce: " + out);
        run("listen 127.0.0.1:" + std::to_string(g_port));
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
        // Both fingerprints in welcome over the direct port, nowhere else.
        const json known = listening();
        Client client(a, 2);
        const json welcome = client.welcome();
        check(welcome.value("type", "") == "welcome" && welcome.value("fp", "") == link.fp && welcome.value("fp2", "") == link.fp2
                  && welcome.value("fp", "") == known.value("fingerprint", "x") && welcome.value("fp2", "") == known.value("fingerprint2", "x"),
              "welcome over the direct port carries fp and fp2 as the link and `listen` do");
        auto bare = [](const json &w) { return w.value("type", "") == "welcome" && !w.contains("fp") && !w.contains("fp2"); };
        LineClient local;
        local.send({{"type", "hello"}, {"client", "cli"}, {"protocol", 2}});
        check(bare(local.next("welcome")), "welcome on the daemon's socket has neither");
        const int fd = sys::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(static_cast<uint16_t>(g_app));
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        std::string token = run("token");
        token.erase(token.find_last_not_of("\r\n") + 1);
        const std::string hello = json({{"type", "hello"}, {"client", "test"}, {"version", "0"}, {"token", token}}).dump() + "\n";
        std::string line;
        if (sys::connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof to) == 0 && sys::write(fd, hello.data(), hello.size()) > 0)
            for (char c = 0; sys::read(fd, &c, 1) == 1 && c != '\n';)
                line += c;
        sys::close(fd);
        const json overPort = json::parse(line, nullptr, false);
        check(overPort.is_object() && bare(overPort), "welcome over the app token port has neither");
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
    // A refused device reads the alert even with bytes of its own still unread
    // by the daemon (a socket closed over them is reset), and refused
    // connections leave nothing open behind them.
    freshAddress();
    {
        const TestDevice stranger = newDevice("stranger");
        {
            // The first refusal opens what stays open (the system log's socket).
            Client first(stranger, 4);
            first.readLine();
        }
        check(Client(a, 2).login(), "logged in once before counting descriptors");
        std::this_thread::sleep_for(std::chrono::milliseconds(500)); // until both are gone
        const std::size_t before = openDescriptors(g_daemon.pid());
        std::vector<std::unique_ptr<Client>> held;
        int told = 0;
        // More than the daemon keeps draining at once (64, each for 300 ms). Beyond
        // that it closes at once, and Windows drops an alert not yet read when the
        // reset comes: there one outside those limits may miss it, no other.
        int excused = 0;
        std::string missed;
        std::vector<std::chrono::steady_clock::time_point> began;
        for (int i = 0; i < 90; ++i) {
            began.push_back(std::chrono::steady_clock::now());
            held.push_back(std::make_unique<Client>(stranger, 4));
            Client &client = *held.back();
            client.sendLine(std::string(8000, 'x'));
            client.readLine();
            if (client.alert == SSL_AD_UNKNOWN_CA) {
                ++told;
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(now - began.back()).count();
            const auto recent = std::count_if(began.begin(), began.end(), [&](auto at) { return now - at < std::chrono::milliseconds(400); });
#ifdef _WIN32
            excused += took >= 250 || recent > 64 ? 1 : 0;
#endif
            missed += "; no. " + std::to_string(i + 1) + " missed it after " + std::to_string(took) + " ms, "
                + std::to_string(recent) + " in the last 400 ms";
        }
        check(told + excused == 90 && told >= 64, "a refused device reads the alert unknown_ca, all data sent: " + std::to_string(told) + " of 90" + missed);
        if (before) // Linux only
            check(waitUntil([&] { return openDescriptors(g_daemon.pid()) <= before; }),
                  "refused handshakes leave no descriptor open: " + std::to_string(openDescriptors(g_daemon.pid())) + " after "
                      + std::to_string(before));
        Client client(a, 2);
        check(client.login(), "and the daemon still takes connections");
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
            if (g_aliases) {
                Client client(b, 50);
                client.login();
            } else { // unknown devices on this computer do not block its address
                run("pair --link");
                Client client(newDevice("guess" + std::to_string(i)), 1);
                client.pair(std::string(26, 'A'), "Guess");
            }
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
    // On this computer an unknown device is counted by its certificate: one that
    // keeps knocking shuts out only itself, not the address all apps share.
    {
        stopDaemon();
        startDaemon();
        const TestDevice knocker = newDevice("here-knocker"), neighbour = newDevice("here-neighbour");
        const std::string rejected = "127.0.0.1: rejected", note = "127.0.0.1: an unknown certificate is blocked";
        const std::string address = "127.0.0.1: blocked after repeated failures";
        const int rejectedBefore = logCount(rejected), noteBefore = logCount(note), blockedBefore = logCount(address);
        for (int i = 0; i < 5; ++i) {
            Client client(knocker, 1);
            client.readLine();
        }
        check(waitUntil([&] { return logCount(note) == noteBefore + 1; }) && logCount(rejected) == rejectedBefore + 5,
              "here: five refusals of one certificate block it");
        link = parseLink(run("pair --link"));
        const int attempts = logCount("127.0.0.1: pairing attempt");
        {
            Client client(knocker, 1);
            check(typeOf(client.pair(link.code, "Knocker")) == "(none)", "here: the blocked certificate cannot pair");
        }
        {
            Client client(neighbour, 1); // answered after the knocker's was handled
            check(typeOf(client.pair(link.code, "Neighbour")) == "paired", "here: another certificate pairs with the window code");
        }
        {
            Client client(neighbour, 1);
            check(client.login(), "here: and a paired device logs in");
        }
        check(logCount(rejected) == rejectedBefore + 5 && logCount(note) == noteBefore + 1 && logCount(address) == blockedBefore
                  && logCount("127.0.0.1: pairing attempt") == attempts + 1,
              "here: nothing more is logged for it, and the address is not blocked");
        // Wrong codes are still the address's.
        link = parseLink(run("pair --link"));
        for (int i = 0; i < 5; ++i) {
            Client client(newDevice("here-guess" + std::to_string(i)), 1);
            check(typeOf(client.pair(std::string(26, 'A'), "Guess")) == "rejected:bad-proof", "here: a wrong code");
        }
        {
            Client client(newDevice("here-late"), 1);
            check(typeOf(client.pair(link.code, "Late")) == "(none)", "here: five wrong codes block the address");
        }
        check(logCount(address) == blockedBefore + 1, "here: and that is logged");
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
    // A revoked device keeps reconnecting: refused, not counted, so pairing it
    // again from the same address works.
    {
        freshAddress();
        link = parseLink(run("pair --link"));
        const TestDevice gone = newDevice("gone");
        {
            Client client(gone, 131);
            check(typeOf(client.pair(link.code, "Gone")) == "paired", "a device to revoke pairs");
        }
        check(run("revoke Gone").find("revoked: Gone") != std::string::npos, "and is revoked");
        const std::string note = "revoked device, refused (pair it again)";
        const int notes = logCount(note), unknown = logCount("rejected: unknown device"), blocked = logCount("blocked");
        for (int i = 0; i < 10; ++i) {
            Client client(gone, 131);
            check(!client.login(), "revoked device, attempt " + std::to_string(i + 1) + " is refused");
        }
        check(waitUntil([&] { return logCount(note) == notes + 1; }) && logCount("rejected: unknown device") == unknown
                  && logCount("blocked") == blocked,
              "its attempts are not counted and are logged once");
        link = parseLink(run("pair --link"));
        Client client(gone, 131);
        check(typeOf(client.pair(link.code, "Gone")) == "paired", "and it pairs again from the same address");
    }
    // A device this host does not know (revoked, say) says hello while a window
    // is open: told so, and it costs neither the window nor the address.
    {
        freshAddress();
        link = parseLink(run("pair --link"));
        const TestDevice stale = newDevice("stale");
        const std::string note = "unknown device (says hello while pairing is open; pair it again)";
        const int bad = logCount("rejected: bad proof"), blocked = logCount("blocked"), wrong = logCount("too many wrong proofs"),
                  notes = logCount(note);
        for (int i = 0; i < 10; ++i) {
            Client client(stale, 130);
            client.sendLine(R"({"type":"hello","client":"test","version":"0"})");
            check(typeOf(client.readLine()) == "rejected:unknown-device", "stale device " + std::to_string(i + 1) + ": unknown-device");
        }
        Client client(stale, 130);
        check(typeOf(client.pair(link.code, "Stale")) == "paired", "after its hellos the window is open and the address free: it pairs");
        check(logCount("rejected: bad proof") == bad && logCount("blocked") == blocked && logCount("too many wrong proofs") == wrong
                  && logCount(note) == notes + 3,
              "the hellos count as nothing and are logged three times");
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
    // address, 32 in all, 192 app and 192 direct peers, 4 MiB unsent per peer).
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
            // Local, app and direct connections each have their own count.
            const TestDevice device = newDevice("caps-device");
            const Link link = parseLink(run("pair --link"));
            {
                Client client(device, 209);
                check(typeOf(client.pair(link.code, "Caps")) == "paired", "caps: a paired device");
            }
            std::string token = run("token");
            token.erase(token.find_last_not_of("\r\n") + 1);
            auto hello = [&](LineClient &client) {
                client.send({{"type", "hello"}, {"client", "test-app"}, {"protocol", 2}, {"token", token}});
                return !client.next("welcome").empty();
            };
            {
                std::vector<std::unique_ptr<LineClient>> local, apps;
                int welcomed = 0;
                for (int i = 0; i < 256; ++i) {
                    local.push_back(std::make_unique<LineClient>());
                    welcomed += hello(*local.back()) ? 1 : 0;
                }
                check(welcomed == 256, "caps: 256 local peers are all served: " + std::to_string(welcomed));
                welcomed = 0;
                for (int i = 0; i < 192; ++i) {
                    apps.push_back(std::make_unique<LineClient>(appSocket()));
                    welcomed += hello(*apps.back()) ? 1 : 0;
                }
                check(welcomed == 192, "caps: 192 apps, beside the local peers: " + std::to_string(welcomed));
                LineClient over(appSocket());
                check(over.atEnd(), "caps: the next app is closed at once");
                Client client(device, 210);
                check(client.login(), "caps: a device logs in over direct access while the app budget is full");
            }
            std::vector<std::unique_ptr<Client>> direct;
            int logins = 0;
            for (int i = 0; i < 192; ++i) {
                direct.push_back(std::make_unique<Client>(device, 210));
                logins += direct.back()->login() ? 1 : 0;
            }
            check(logins == 192, "caps: 192 direct logins: " + std::to_string(logins));
            RawClient over(211);
            check(over.closed(700), "caps: with them a connection from the network is closed at once");
            LineClient app(appSocket());
            check(hello(app), "caps: and an app is still served");
            direct.clear();
            std::this_thread::sleep_for(std::chrono::milliseconds(200)); // no condition to see: a probe would be one more handshake
            RawClient again(212);
            check(!again.closed(300), "caps: taken again once they are gone");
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
            Client old(device, source, nullptr, kPlainName, kTls12);
            check(!old.handshake && old.alert == SSL_AD_UNKNOWN_CA, "P-256 " + what + ": no TLS 1.2, also with a window open");
            Client client(device, source++);
            check(client.handshake && client.serverFp == fp && typeOf(client.pair(served.code, "Phone")) == "paired",
                  "P-256 " + what + ": the Ed25519 identity serves and pairs");
            Client after(device, source - 1);
            const json welcome = after.welcome();
            check(welcome.value("fp", "") == fp && !welcome.contains("fp2"), "P-256 " + what + ": welcome has fp and no fp2");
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

    tls12Cases();
    startDaemon();

#ifndef _WIN32
    defaultListenCases();
    screenCases(home);
#ifdef __linux__
    besideCases();
#endif
    pairToCases();
#endif

    stopDaemon();
#ifdef _WIN32
    // The log file must be closed for the test home to go (Windows removes
    // no open file).
    std::freopen("NUL", "a", stderr);
#endif
    return finish();
}
