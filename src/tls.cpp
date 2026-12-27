#include "tls.h"

#include "files.h"
#include "pairing.h"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "sys.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <utility>

namespace pvai {

namespace {

const unsigned char kAlpn[] = {6, 'p', 'v', 'a', 'i', '/', '1'};
// In the order of preference: pvai-screen/1, then pvai/1.
const unsigned char kAlpnScreen[] = {13, 'p', 'v', 'a', 'i', '-', 's', 'c', 'r', 'e', 'e', 'n', '/', '1',
                                     6,  'p', 'v', 'a', 'i', '/', '1'};
// The same for a daemon that knows that path but cannot ask now.
const unsigned char kAlpnNoScreen[] = {15, 'p', 'v', 'a', 'i', '-', 'n', 'o', 's', 'c', 'r', 'e', 'e', 'n', '/', '1',
                                       6,  'p', 'v', 'a', 'i', '/', '1'};
} // namespace

struct AlpnList {
    const unsigned char *names;
    unsigned int length;
};

namespace {

AlpnList kOfferScreen{kAlpnScreen, sizeof kAlpnScreen};
AlpnList kOfferNoScreen{kAlpnNoScreen, sizeof kAlpnNoScreen};
const char *kPairLabel = "EXPORTER-pvai-pair";

std::string lastError()
{
    char text[256];
    const unsigned long code = ERR_get_error();
    if (code == 0)
        return "unknown";
    ERR_error_string_n(code, text, sizeof text);
    ERR_clear_error();
    return text;
}

bool writeSecret(const std::string &path, const std::string &data, mode_t mode)
{
    AtomicOptions options;
    options.mode = mode;
    return writeAtomically(path, data, options) == Written::Ok;
}

X509 *certFromPem(const std::string &pem)
{
    BIO *bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    X509 *cert = bio ? PEM_read_bio_X509(bio, nullptr, nullptr, nullptr) : nullptr;
    BIO_free(bio);
    return cert;
}

int selectAlpn(SSL *ssl, const unsigned char **out, unsigned char *outLength, const unsigned char *in,
               unsigned int inLength, void *)
{
    unsigned char *chosen = nullptr;
    const auto *state = static_cast<const HandshakeState *>(SSL_get_app_data(ssl));
    const AlpnList *list = state ? state->alpn : nullptr; // TlsAccept::offerScreen, offerNoScreen
    // The first name of our list that the client offers too.
    if (SSL_select_next_proto(&chosen, outLength, list ? list->names : kAlpn, list ? list->length : sizeof kAlpn, in, inLength)
        != OPENSSL_NPN_NEGOTIATED)
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    *out = chosen;
    return SSL_TLSEXT_ERR_OK;
}

} // namespace

std::string fingerprint(X509 *certificate)
{
    if (!certificate)
        return {};
    unsigned char *der = nullptr;
    const int length = i2d_PUBKEY(X509_get0_pubkey(certificate), &der);
    if (length <= 0)
        return {};
    unsigned char digest[32];
    unsigned int digestLength = 0;
    const bool ok = EVP_Digest(der, static_cast<std::size_t>(length), digest, &digestLength, EVP_sha256(), nullptr);
    OPENSSL_free(der);
    return ok ? base32(digest, digestLength) : std::string();
}

bool makeIdentity(const std::string &commonName, std::string &keyPem, std::string &certPem, KeyType type)
{
    EVP_PKEY *key = type == KeyType::P256 ? EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256")
                                          : EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519");
    X509 *cert = X509_new();
    bool ok = key && cert;
    if (ok) {
        unsigned char serial[16];
        RAND_bytes(serial, sizeof serial);
        serial[0] &= 0x7f;
        BIGNUM *number = BN_bin2bn(serial, sizeof serial, nullptr);
        ok = X509_set_version(cert, 2) && number && BN_to_ASN1_INTEGER(number, X509_get_serialNumber(cert))
            && X509_gmtime_adj(X509_getm_notBefore(cert), -86400)
            // 100 years as days: in seconds it does not fit a 32-bit long (Windows).
            && X509_time_adj_ex(X509_getm_notAfter(cert), 100 * 365, 0, nullptr);
        BN_free(number);
        // A name of its own, set as subject and issuer: OpenSSL 4 hands out the
        // certificate's subject name as const.
        X509_NAME *name = X509_NAME_new();
        ok = ok && name
            && X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_UTF8,
                                          reinterpret_cast<const unsigned char *>(commonName.c_str()), -1, -1, 0)
            && X509_set_subject_name(cert, name) && X509_set_issuer_name(cert, name) && X509_set_pubkey(cert, key)
            && X509_sign(cert, key, type == KeyType::P256 ? EVP_sha256() : nullptr) > 0;
        X509_NAME_free(name);
    }
    if (ok) {
        BIO *k = BIO_new(BIO_s_mem()), *c = BIO_new(BIO_s_mem());
        ok = k && c && PEM_write_bio_PrivateKey(k, key, nullptr, nullptr, 0, nullptr, nullptr)
            && PEM_write_bio_X509(c, cert);
        if (ok) {
            char *data = nullptr;
            long n = BIO_get_mem_data(k, &data);
            keyPem.assign(data, static_cast<std::size_t>(n));
            n = BIO_get_mem_data(c, &data);
            certPem.assign(data, static_cast<std::size_t>(n));
        }
        BIO_free(k);
        BIO_free(c);
    }
    X509_free(cert);
    EVP_PKEY_free(key);
    return ok;
}

Identity serverIdentity()
{
    Identity identity{configDir() + "/server.key", configDir() + "/server.crt", {},
                      configDir() + "/server-p256.key", configDir() + "/server-p256.crt", {}};
    struct stat st;
    if (::stat(identity.keyPath.c_str(), &st) != 0 || ::stat(identity.certPath.c_str(), &st) != 0) {
        std::string key, cert;
        if (!makeIdentity("pvai " + hostName(), key, cert) || !writeSecret(identity.keyPath, key, 0600)
            || !writeSecret(identity.certPath, cert, 0644))
            return identity;
    }
    X509 *cert = certFromPem(readWholeFile(identity.certPath));
    identity.fingerprint = fingerprint(cert);
    X509_free(cert);
    // The P-256 pair: made on the first start after an upgrade. Without it the
    // daemon serves Ed25519 only.
    if (::stat(identity.keyPath2.c_str(), &st) != 0 || ::stat(identity.certPath2.c_str(), &st) != 0) {
        std::string key, cert2;
        if (!makeIdentity("pvai " + hostName(), key, cert2, KeyType::P256) || !writeSecret(identity.keyPath2, key, 0600)
            || !writeSecret(identity.certPath2, cert2, 0644))
            return identity;
    }
    X509 *cert2 = certFromPem(readWholeFile(identity.certPath2));
    identity.fingerprint2 = fingerprint(cert2);
    X509_free(cert2);
    return identity;
}

TlsStream::TlsStream(int fd, SSL *ssl)
    : fd_(fd)
    , ssl_(ssl)
{
}

TlsStream::~TlsStream()
{
    SSL_shutdown(ssl_); // a close_notify if it fits; no waiting for the answer
    SSL_free(ssl_);
    ERR_clear_error(); // a failed shutdown leaves entries in the thread's queue: not for the next connection to read
    sys::close(fd_);
}

long TlsStream::read(char *buffer, std::size_t size)
{
    std::size_t n = 0;
    ERR_clear_error(); // SSL_get_error reads the thread's whole queue: stale entries of another connection would be this one's
    if (SSL_read_ex(ssl_, buffer, size, &n) == 1)
        return static_cast<long>(n);
    switch (SSL_get_error(ssl_, 0)) {
    case SSL_ERROR_WANT_READ:
    case SSL_ERROR_WANT_WRITE:
        return kWouldBlock;
    case SSL_ERROR_ZERO_RETURN:
        return 0;
    default:
        ERR_clear_error();
        return kError;
    }
}

long TlsStream::write(const char *data, std::size_t size)
{
    std::size_t n = 0;
    ERR_clear_error();
    if (SSL_write_ex(ssl_, data, size, &n) == 1)
        return static_cast<long>(n);
    switch (SSL_get_error(ssl_, 0)) {
    case SSL_ERROR_WANT_READ:
    case SSL_ERROR_WANT_WRITE:
        return kWouldBlock;
    default:
        ERR_clear_error();
        return kError;
    }
}

TlsAccept::TlsAccept(SSL_CTX *context, int fd)
    : fd_(fd)
    , ssl_(SSL_new(context))
    , events_(POLLIN)
{
    setNonBlocking(fd_);
    setCloseOnExec(fd_);
    if (ssl_) {
        SSL_set_fd(ssl_, sys::sslFd(fd_));
        SSL_set_app_data(ssl_, &state_);
    }
}

TlsAccept::~TlsAccept()
{
    if (ssl_)
        SSL_free(ssl_);
    if (fd_ >= 0)
        sys::close(fd_);
}

void TlsAccept::offerScreen()
{
    state_.alpn = &kOfferScreen;
}

void TlsAccept::offerNoScreen()
{
    state_.alpn = &kOfferNoScreen;
}

TlsAccept::Step TlsAccept::step()
{
    if (!ssl_) {
        error_ = "no TLS session";
        return Step::Failed;
    }
    const int result = SSL_accept(ssl_);
    if (result == 1) {
        // Below 1.3 only what clientHello let through. Under 1.2 the ALPN name is
        // required, and the exporter is bound to this handshake only with the
        // extended master secret.
        if (SSL_version(ssl_) != TLS1_3_VERSION) {
            const unsigned char *name = nullptr;
            unsigned int length = 0;
            SSL_get0_alpn_selected(ssl_, &name, &length);
            if (!state_.tls12 || length == 0 || SSL_get_extms_support(ssl_) != 1) {
                error_ = "TLS 1.2 without ALPN or extended master secret";
                return Step::Failed;
            }
        }
        // Only clientHello lets a client finish without a certificate.
        if (!SSL_get0_peer_certificate(ssl_) && state_.tls12 && state_.local)
            return Step::Probe;
        peer_ = fingerprint(SSL_get0_peer_certificate(ssl_));
        if (peer_.empty()) {
            error_ = "no client certificate";
            return Step::Failed;
        }
        return Step::Done;
    }
    const int kind = SSL_get_error(ssl_, result);
    switch (kind) {
    case SSL_ERROR_WANT_READ:
        events_ = POLLIN;
        return Step::Again;
    case SSL_ERROR_WANT_WRITE:
        events_ = POLLOUT;
        return Step::Again;
    default:
        // Gone: close_notify, an error of the socket (a reset), or its end,
        // which OpenSSL 3 reports as an error of its own.
        left_ = kind == SSL_ERROR_ZERO_RETURN || kind == SSL_ERROR_SYSCALL
            || (kind == SSL_ERROR_SSL && ERR_GET_REASON(ERR_peek_error()) == SSL_R_UNEXPECTED_EOF_WHILE_READING);
        error_ = lastError();
        return Step::Failed;
    }
}

void TlsAccept::closeNotify()
{
    if (ssl_)
        SSL_shutdown(ssl_);
    ERR_clear_error();
}

int TlsAccept::release()
{
    if (ssl_)
        SSL_free(ssl_); // the socket stays: the BIO does not own it
    ssl_ = nullptr;
    return std::exchange(fd_, -1);
}

std::unique_ptr<TlsStream> TlsAccept::take()
{
    SSL_set_app_data(ssl_, nullptr); // the stream outlives this object and its state
    auto stream = std::make_unique<TlsStream>(fd_, ssl_);
    fd_ = -1;
    ssl_ = nullptr;
    return stream;
}

TlsServer::TlsServer(std::function<bool(const std::string &, bool)> admit, std::function<bool()> gate12)
    : identity_(serverIdentity())
    , admit_(std::move(admit))
    , gate12_(std::move(gate12))
{
    if (identity_.fingerprint.empty())
        return;
    SSL_CTX *context = SSL_CTX_new(TLS_server_method());
    if (!context)
        return;
    // The cipher list is for TLS 1.2 only; the 1.3 suites stay OpenSSL's.
    const bool ok = SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION)
        && SSL_CTX_set_max_proto_version(context, TLS1_3_VERSION)
        && SSL_CTX_set_cipher_list(context, "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-ECDSA-AES128-GCM-SHA256") == 1
        && SSL_CTX_use_certificate_chain_file(context, identity_.certPath.c_str()) == 1
        && SSL_CTX_use_PrivateKey_file(context, identity_.keyPath.c_str(), SSL_FILETYPE_PEM) == 1
        && SSL_CTX_check_private_key(context) == 1;
    if (!ok) {
        SSL_CTX_free(context);
        return;
    }
    // The second identity, P-256, for clients that cannot do Ed25519. Both pairs
    // are kept for the certificate callback; the context's own pair is Ed25519.
    cert1_ = SSL_CTX_get0_certificate(context);
    key1_ = SSL_CTX_get0_privatekey(context);
    if (cert1_)
        X509_up_ref(cert1_);
    if (key1_)
        EVP_PKEY_up_ref(key1_);
    // Also with a certificate that is there and gives no fingerprint: that is said too.
    struct stat st;
    if (!identity_.fingerprint2.empty() || ::stat(identity_.certPath2.c_str(), &st) == 0) {
        cert2_ = certFromPem(readWholeFile(identity_.certPath2));
        BIO *bio = BIO_new_file(identity_.keyPath2.c_str(), "r");
        key2_ = bio ? PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr) : nullptr;
        BIO_free(bio);
        if (cert2_ && key2_ && X509_check_private_key(cert2_, key2_) == 1) {
            SSL_CTX_set_cert_cb(context, chooseCertificate, this);
        } else {
            std::fprintf(stderr, "pvai: the P-256 server identity cannot be loaded, serving Ed25519 only\n");
            X509_free(cert2_);
            EVP_PKEY_free(key2_);
            cert2_ = nullptr;
            key2_ = nullptr;
            identity_.fingerprint2.clear();
        }
    }
    // No resumption: every connection shows its certificate again.
    // The send buffer moves between retries, and a short write is fine.
    SSL_CTX_set_mode(context, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_ENABLE_PARTIAL_WRITE);
    SSL_CTX_set_num_tickets(context, 0);
    SSL_CTX_set_session_cache_mode(context, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_client_hello_cb(context, clientHello, this);
    SSL_CTX_set_alpn_select_cb(context, selectAlpn, nullptr);
    SSL_CTX_set_verify(context, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, verify);
    SSL_CTX_set_app_data(context, this);
    context_ = context;
}

TlsServer::~TlsServer()
{
    if (context_)
        SSL_CTX_free(context_);
    X509_free(cert1_);
    EVP_PKEY_free(key1_);
    X509_free(cert2_);
    EVP_PKEY_free(key2_);
}

// A ClientHello with TLS 1.3 goes on unchanged. One without it (TLS 1.2 at
// most) is let through only when TLS 1.2 is possible here, and then with one
// set of parameters; what a client offers beyond them (a session id, a ticket,
// secure renegotiation) is ignored.
int TlsServer::clientHello(SSL *ssl, int *alert, void *arg)
{
    const auto *server = static_cast<TlsServer *>(arg);
    auto *state = static_cast<HandshakeState *>(SSL_get_app_data(ssl));
    auto refuse = [&](int description) {
        *alert = description;
        return SSL_CLIENT_HELLO_ERROR;
    };
    if (!state)
        return refuse(SSL_AD_INTERNAL_ERROR);
    // The versions: supported_versions when sent, else the legacy field's.
    bool offers13 = false, offers12 = false;
    const unsigned char *data = nullptr;
    std::size_t length = 0;
    if (SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_supported_versions, &data, &length)) {
        for (std::size_t i = 1; i + 1 < length; i += 2) {
            const unsigned version = static_cast<unsigned>(data[i]) << 8 | data[i + 1];
            offers13 = offers13 || version == TLS1_3_VERSION;
            offers12 = offers12 || version == TLS1_2_VERSION;
        }
    } else {
        offers12 = SSL_client_hello_get0_legacy_version(ssl) >= TLS1_2_VERSION;
    }
    if (offers13 || !offers12)
        return SSL_CLIENT_HELLO_SUCCESS; // below 1.2: OpenSSL says protocol_version
    if (!server->cert2_ || !server->gate12_()) {
        state->gated = true;
        return refuse(SSL_AD_UNKNOWN_CA);
    }
    if (!SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_extended_master_secret, &data, &length))
        return refuse(SSL_AD_HANDSHAKE_FAILURE);
    // selectAlpn is not called for a hello that offers no name at all.
    if (!SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_application_layer_protocol_negotiation, &data, &length))
        return refuse(SSL_AD_NO_APPLICATION_PROTOCOL);
    state->tls12 = true;
    // On this connection only: server preference would change the suite TLS 1.3 picks.
    SSL_set_options(ssl, SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION | SSL_OP_CIPHER_SERVER_PREFERENCE);
    // The signature algorithms hold for both certificates: a device's key is P-256 too.
    if (SSL_set1_groups_list(ssl, "P-256") != 1 || SSL_set1_sigalgs_list(ssl, "ECDSA+SHA256") != 1
        || SSL_set1_client_sigalgs_list(ssl, "ECDSA+SHA256") != 1)
        return refuse(SSL_AD_INTERNAL_ERROR);
    // An app on this computer probes without a certificate and reads the ALPN
    // name, which Schannel gives out of a finished handshake only: none is
    // insisted on. One that is shown is checked as always.
    if (state->local)
        SSL_set_verify(ssl, SSL_VERIFY_PEER, verify);
    return SSL_CLIENT_HELLO_SUCCESS;
}

// A client that offers Ed25519 in signature_algorithms gets the Ed25519
// certificate (what every paired client pinned); one that does not (Apple's
// Network.framework) gets P-256. OpenSSL alone would hand P-256 to anyone who
// offers both. Under TLS 1.2 it is always P-256.
int TlsServer::chooseCertificate(SSL *ssl, void *arg)
{
    const auto *server = static_cast<TlsServer *>(arg);
    const int n = SSL_get_sigalgs(ssl, -1, nullptr, nullptr, nullptr, nullptr, nullptr);
    bool ed = false;
    for (int i = 0; i < n; ++i) {
        int sign = 0, hash = 0, signHash = 0;
        unsigned char rsig = 0, rhash = 0;
        SSL_get_sigalgs(ssl, i, &sign, &hash, &signHash, &rsig, &rhash);
        if (sign == NID_ED25519 || (rhash == 0x08 && rsig == 0x07))
            ed = true;
    }
    const auto *state = static_cast<const HandshakeState *>(SSL_get_app_data(ssl));
    if (state && state->tls12)
        ed = false;
    X509 *cert = ed ? server->cert1_ : server->cert2_;
    EVP_PKEY *key = ed ? server->key1_ : server->key2_;
    return SSL_use_certificate(ssl, cert) == 1 && SSL_use_PrivateKey(ssl, key) == 1 ? 1 : 0;
}

// Client certificates are self-signed: what counts is only whether the
// leaf's key is one the daemon knows (or a pairing window is open).
int TlsServer::verify(int, X509_STORE_CTX *store)
{
    if (X509_STORE_CTX_get_error_depth(store) > 0)
        return 1;
    SSL *ssl = static_cast<SSL *>(X509_STORE_CTX_get_ex_data(store, SSL_get_ex_data_X509_STORE_CTX_idx()));
    const auto *server = ssl ? static_cast<TlsServer *>(SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl))) : nullptr;
    const std::string print = pvai::fingerprint(X509_STORE_CTX_get_current_cert(store));
    auto *state = ssl ? static_cast<HandshakeState *>(SSL_get_app_data(ssl)) : nullptr;
    if (state)
        state->certificate = true;
    const bool tls12 = state && state->tls12;
    if (server && !print.empty() && server->admit_(print, tls12))
        return 1;
    if (tls12) // alert unknown_ca, whatever else the chain check found
        X509_STORE_CTX_set_error(store, X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT);
    return 0;
}

std::string pairExporter(SSL *ssl)
{
    unsigned char out[32];
    if (SSL_export_keying_material(ssl, out, sizeof out, kPairLabel, std::strlen(kPairLabel), nullptr, 0, 0) != 1)
        return {};
    return std::string(reinterpret_cast<const char *>(out), sizeof out);
}

std::string pairCompareCode(SSL *ssl)
{
    static const char kLabel[] = "EXPORTER-pvai-compare";
    unsigned char out[32];
    if (SSL_export_keying_material(ssl, out, sizeof out, kLabel, sizeof kLabel - 1, nullptr, 0, 0) != 1)
        return {};
    const std::uint32_t value = (std::uint32_t{out[0]} << 24 | std::uint32_t{out[1]} << 16 | std::uint32_t{out[2]} << 8 | out[3]) % 1000000u;
    char text[8];
    std::snprintf(text, sizeof text, "%06u", value);
    return text;
}

std::string hmacHex(const std::string &key, const std::string &message)
{
    unsigned char out[32];
    std::size_t length = 0;
    if (!EVP_Q_mac(nullptr, "HMAC", nullptr, "SHA256", nullptr, key.data(), key.size(),
                   reinterpret_cast<const unsigned char *>(message.data()), message.size(), out, sizeof out, &length))
        return {};
    return hexEncode(out, length);
}

} // namespace pvai
