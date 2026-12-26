// Local discovery: while direct access listens, the daemon announces itself
// as `NAME._pvai._tcp.local.` over mDNS/DNS-SD (RFC 6762, 6763), so the app
// finds the host again after its address changed. PROTOCOL.md, "Local
// discovery". The library is third_party/mdns (mjansson); this file owns the
// policy: names, interfaces, the announce/goodbye schedule.
#pragma once

#include "sys.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pvai::mdns {

using Clock = std::chrono::steady_clock;

constexpr const char *kServiceType = "_pvai._tcp.local.";
constexpr const char *kServicesMeta = "_services._dns-sd._udp.local.";
constexpr std::uint32_t kTtl = 120; // seconds, like a host record (RFC 6762 10)

// The instance name: the host name, with the port in parentheses when it is
// not the default one, so two users' daemons on one host do not collide.
std::string instanceName(const std::string &host, int port);
// The SRV target: our own name, never the system's `<host>.local`, so the
// host records of avahi / mDNSResponder are not touched.
std::string targetName(const std::string &host);

struct Service {
    std::string instance;                               // label, without the type
    std::string target;                                 // FQDN with the trailing dot
    std::uint16_t port = 0;
    std::vector<std::pair<std::string, std::string>> txt; // key, value
    std::string fqdn() const { return instance + "." + kServiceType; }
};

// The service for a host: names by the two rules above, and the TXT keys
// `txtvers=1`, `fp` (the TLS fingerprint as pairing shows it), `fp2` (the P-256 one, left out
// when there is none), `host`, `v`.
// `pair` adds the flag `pair=1`: a `pvai pair` waits for a device that picks this host.
// With it, `to` (`pvai pair --to`, at most 252 bytes) adds `to=NAME`: the computer
// whose app is asked to pair.
Service makeService(const std::string &host, int port, const std::string &fingerprint, const std::string &fingerprint2, const std::string &version,
                    bool pair = false, const std::string &to = {});

// What getifaddrs() reports, one entry per address.
struct IfAddr {
    std::string name;
    unsigned index = 0;
    unsigned flags = 0; // IFF_*
    bool v6 = false;
    std::array<std::uint8_t, 16> addr{}; // IPv4: the first 4 bytes
};

// An interface we announce on, with the addresses we publish for it.
struct Interface {
    std::string name;
    unsigned index = 0;
    std::vector<std::array<std::uint8_t, 4>> v4;
    std::vector<std::array<std::uint8_t, 16>> v6; // no link-local: unusable without a scope
    bool anyV6 = false;                           // has IPv6 at all (link-local too)
    bool operator==(const Interface &) const = default;
};

std::vector<IfAddr> readInterfaces(); // getifaddrs
// The interfaces to announce on. `bound` is the address direct access listens
// on: "0.0.0.0" (IPv4 addresses of every eligible interface), "::" (all
// addresses of every eligible interface), or one address (only the interface
// holding it, only that address). Eligible: up, multicast-capable, not
// loopback, not point-to-point (VPN and tunnels are left out).
std::vector<Interface> selectInterfaces(const std::vector<IfAddr> &all, const std::string &bound);

// The packet announcing the service on one interface (ttl 0: the goodbye).
std::vector<std::uint8_t> buildAnnouncement(const Service &service, const Interface &iface, std::uint32_t ttl);
// The answer to a question for `_services._dns-sd._udp.local`.
std::vector<std::uint8_t> buildServicesAnswer(const Service &service, std::uint32_t ttl);

enum class Wanted { Nothing, Service, Services };
// What a received packet asks of us: a question for the type, the instance or
// the target gets the full announcement, one for the service enumeration the
// meta answer. Answers and malformed packets want nothing.
Wanted classifyQuery(const std::uint8_t *data, std::size_t size, const Service &service);

class Announcer {
public:
    using Log = std::function<void(const std::string &)>;
    explicit Announcer(Log log);
    ~Announcer();
    Announcer(const Announcer &) = delete;
    Announcer &operator=(const Announcer &) = delete;

    // Direct access listens: announce. Calling it again replaces the service.
    void start(const Service &service, const std::string &bound);
    // Direct access is off or the daemon ends: goodbye, close.
    void stop();
    bool active() const { return active_; }

    // The loop: descriptors to poll for reading, the next time something is
    // due, and the two steps.
    std::vector<int> fds() const;
    std::optional<Clock::time_point> deadline() const;
    void service();                // read what arrived and answer
    void tick(Clock::time_point now); // schedule: announcements, re-enumeration

private:
    bool openSockets();
    void closeSockets();
    void send(const std::vector<std::uint8_t> &packet, const Interface &iface);
    void sendAll(bool goodbye);
    void refresh(Clock::time_point now);
    std::string interfaceNames() const;

    Log log_;
    bool active_ = false;
    Service service_;
    std::string bound_;
    std::vector<Interface> interfaces_;
    int fd4_ = -1;
    int fd6_ = -1;
    int announced_ = 0; // unsolicited announcements sent in this round
    std::optional<Clock::time_point> nextAnnounce_;
    Clock::time_point nextScan_;
    Clock::time_point lastAnswer_[2]{}; // per kind: at most one multicast answer a second (RFC 6762 6)
    bool warnedSend_ = false;
    bool warnedNone_ = false;
};

} // namespace pvai::mdns
