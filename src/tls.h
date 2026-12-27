// Direct access over TLS 1.3, and TLS 1.2 for paired devices that cannot do it (docs/PROTOCOL.md, "Direct access"): the
// daemon's identity, fingerprints, the server context that checks client
// certificates in the handshake, and the stream a finished handshake hands
// on. OpenSSL 3.
#pragma once

#include "common.h"

#include <functional>
#include <memory>
#include <string>

typedef struct ssl_st SSL;
typedef struct ssl_ctx_st SSL_CTX;
typedef struct x509_st X509;
typedef struct evp_pkey_st EVP_PKEY;
typedef struct x509_store_ctx_st X509_STORE_CTX;

namespace pvai {

// The SHA-256 of a certificate's SubjectPublicKeyInfo (DER), in base32.
std::string fingerprint(X509 *certificate);

// The daemon's Ed25519 key and self-signed certificate in ~/.config/pvai,
// made on first use, and next to them an ECDSA P-256 pair (server-p256.*) for
// clients that cannot do Ed25519. Empty fingerprint when the Ed25519 pair
// cannot be made; empty fingerprint2 when the P-256 pair cannot be.
struct Identity {
    std::string keyPath;
    std::string certPath;
    std::string fingerprint;
    std::string keyPath2;
    std::string certPath2;
    std::string fingerprint2;
};
Identity serverIdentity();

enum class KeyType { Ed25519, P256 };

// Makes a fresh key and self-signed certificate as PEM (for tests and for the
// server identity).
bool makeIdentity(const std::string &commonName, std::string &keyPem, std::string &certPem,
                  KeyType type = KeyType::Ed25519);

class TlsStream : public Stream {
public:
    TlsStream(int fd, SSL *ssl); // takes both
    ~TlsStream() override;
    int fd() const override { return fd_; }
    long read(char *buffer, std::size_t size) override;
    long write(const char *data, std::size_t size) override;
    SSL *ssl() const { return ssl_; }

private:
    int fd_;
    SSL *ssl_;
};

struct AlpnList;

// What the context's callbacks know of one handshake (the SSL's app data).
struct HandshakeState {
    const AlpnList *alpn = nullptr; // what is offered back; null: pvai/1 alone
    bool tls12 = false;             // a ClientHello without TLS 1.3 that was let through
    bool gated = false;             // refused: TLS 1.2 is not possible here now
    bool certificate = false;       // the client has shown one
    bool local = false;             // from this computer (not on a demo host)
};

// What a handshake of an accepted socket comes to.
class TlsAccept {
public:
    // Probe: a finished TLS 1.2 handshake of this computer's without a client
    // certificate. No login and no peer: closeNotify, then release.
    enum class Step { Again, Done, Probe, Failed };

    TlsAccept(SSL_CTX *context, int fd); // takes the fd
    ~TlsAccept();
    int fd() const { return fd_; }
    // Poll events the handshake waits for.
    short events() const { return events_; }
    // Before the first step: a client that offers ALPN pvai-screen/1 gets it
    // (the same protocol as pvai/1; it says that this daemon can ask on its
    // screen whether that client may pair).
    void offerScreen();
    // Instead of it: pvai-noscreen/1 (the same protocol again), for a daemon
    // that would ask there but cannot now.
    void offerNoScreen();
    // Before the first step: the client is this computer (and this no demo
    // host). Under TLS 1.2 it then may show no certificate (Step::Probe).
    void fromThisComputer() { state_.local = true; }
    Step step();
    const std::string &error() const { return error_; }
    // After Failed: frees the TLS session and hands the socket over, so that the
    // alert it has sent can still be read before the socket is closed; -1
    // without one.
    int release();
    // After Probe: says close_notify, once and without waiting.
    void closeNotify();
    // After Done: it is a TLS 1.2 handshake.
    bool tls12() const { return state_.tls12; }
    // After Failed: a TLS 1.2 ClientHello refused because no device here uses
    // TLS 1.2 and none may pair now (no failure of the address's).
    bool gated() const { return state_.gated; }
    // After Failed: whether the client had shown a certificate, and whether it
    // failed because the client closed or reset the connection.
    bool sawCertificate() const { return state_.certificate; }
    bool clientLeft() const { return left_; }
    // After Done: the client's fingerprint, and the stream (taken once).
    const std::string &peerFingerprint() const { return peer_; }
    std::unique_ptr<TlsStream> take();

private:
    int fd_;
    SSL *ssl_;
    short events_;
    std::string peer_;
    std::string error_;
    HandshakeState state_;
    bool left_ = false;
};

// The server side: ALPN pvai/1 (see offerScreen and offerNoScreen), a client certificate required. TLS 1.3, and
// TLS 1.2 (one fixed set of parameters, the P-256 identity) for a client that offers no 1.3, when `gate12` says so.
// `admit` decides in the handshake whether a client fingerprint may connect.
class TlsServer {
public:
    // `gate12`: whether TLS 1.2 is possible at all now; asked for a ClientHello without TLS 1.3 only.
    TlsServer(std::function<bool(const std::string &fingerprint, bool tls12)> admit, std::function<bool()> gate12);
    ~TlsServer();
    TlsServer(const TlsServer &) = delete;
    TlsServer &operator=(const TlsServer &) = delete;

    bool ready() const { return context_ != nullptr; }
    const std::string &fingerprint() const { return identity_.fingerprint; }
    // The P-256 identity's fingerprint; empty when that identity is not served.
    const std::string &fingerprint2() const { return identity_.fingerprint2; }
    SSL_CTX *context() const { return context_; }

private:
    static int verify(int ok, X509_STORE_CTX *store);
    static int chooseCertificate(SSL *ssl, void *arg);
    static int clientHello(SSL *ssl, int *alert, void *arg);

    Identity identity_;
    SSL_CTX *context_ = nullptr;
    X509 *cert2_ = nullptr; // the P-256 pair, when served
    EVP_PKEY *key2_ = nullptr;
    X509 *cert1_ = nullptr; // the Ed25519 pair
    EVP_PKEY *key1_ = nullptr;
    std::function<bool(const std::string &, bool)> admit_;
    std::function<bool()> gate12_;
};

// Exporter output for pairing: 32 bytes, label EXPORTER-pvai-pair, no context
// (RFC 8446 7.5; under TLS 1.2 RFC 5705). Empty on failure.
std::string pairExporter(SSL *ssl);
// The 6 digits both sides show in pairing by comparison (docs/PROTOCOL.md): the
// first 4 bytes of the exporter output labelled EXPORTER-pvai-compare, big
// endian, modulo 1000000; empty when the exporter fails.
std::string pairCompareCode(SSL *ssl);
// HMAC-SHA256 over `message` with `key`, as lowercase hex.
std::string hmacHex(const std::string &key, const std::string &message);

} // namespace pvai
