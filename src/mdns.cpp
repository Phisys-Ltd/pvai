#include "mdns.h"

#include "sys.h"
#ifndef _WIN32
#include <ifaddrs.h>
#include <net/if.h>
#endif

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>

// The library: one header, public domain. Its static functions are used
// where they are, only the sockets are opened here (see openSockets).
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "../third_party/mdns/mdns.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace pvai::mdns {

namespace {

constexpr std::size_t kLabelMax = 63;
constexpr std::size_t kPacketMax = 1400;
constexpr auto kScanEvery = std::chrono::seconds(30);

std::string label(std::string text)
{
    std::replace(text.begin(), text.end(), '.', '-');
    if (text.size() > kLabelMax)
        text.resize(kLabelMax);
    return text;
}

std::string lower(std::string text)
{
    for (char &c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

mdns_string_t str(const std::string &text)
{
    return {text.data(), text.size()};
}

bool linkLocal6(const std::array<std::uint8_t, 16> &a)
{
    return a[0] == 0xfe && (a[1] & 0xc0) == 0x80;
}

// The 12-byte header of an answer: id 0, response + authoritative, `answers` records.
void putHeader(std::vector<std::uint8_t> &out, unsigned answers)
{
    out.assign(12, 0);
    out[2] = 0x84;
    out[7] = static_cast<std::uint8_t>(answers);
    out[6] = static_cast<std::uint8_t>(answers >> 8);
}

// The records as one packet: everything in the answer section, TXT strings
// coalesced into one record. Empty when it does not fit.
std::vector<std::uint8_t> pack(const std::vector<mdns_record_t> &records, std::uint32_t ttl)
{
    alignas(8) std::uint8_t buffer[kPacketMax];
    std::memset(buffer, 0, sizeof buffer);
    mdns_string_table_t table = {{0}, 0, 0};
    void *data = buffer + sizeof(mdns_header_t);
    std::vector<mdns_record_t> all = records;
    for (auto &record : all) {
        record.rclass = 0;
        record.ttl = 0;
        mdns_record_update_rclass_ttl(&record, static_cast<std::uint16_t>(MDNS_CLASS_IN | MDNS_CACHE_FLUSH), ttl);
    }
    for (const auto &record : all)
        data = mdns_answer_add_record(buffer, sizeof buffer, data, record, &table);
    data = mdns_answer_add_txt_record(buffer, sizeof buffer, data, all.data(), all.size(), MDNS_CLASS_IN | MDNS_CACHE_FLUSH, ttl, &table);
    if (!data)
        return {};
    const std::size_t size = MDNS_POINTER_DIFF(data, buffer);
    std::vector<std::uint8_t> out;
    putHeader(out, mdns_answer_get_record_count(all.data(), all.size()));
    out.insert(out.end(), buffer + 12, buffer + size);
    return out;
}

mdns_record_t record(const std::string &name, mdns_record_type_t type)
{
    mdns_record_t r;
    std::memset(&r, 0, sizeof r);
    r.name = str(name);
    r.type = type;
    return r;
}

} // namespace

std::string instanceName(const std::string &host, int port)
{
    if (port == 7471)
        return label(host);
    const std::string suffix = " (" + std::to_string(port) + ")";
    std::string name = host;
    std::replace(name.begin(), name.end(), '.', '-');
    if (name.size() + suffix.size() > kLabelMax)
        name.resize(kLabelMax - suffix.size());
    return name + suffix;
}

std::string targetName(const std::string &host)
{
    return label("pvai-" + host) + ".local.";
}

Service makeService(const std::string &host, int port, const std::string &fingerprint, const std::string &fingerprint2, const std::string &version, bool pair)
{
    Service s;
    s.instance = instanceName(host, port);
    s.target = targetName(host);
    s.port = static_cast<std::uint16_t>(port);
    s.txt = {{"txtvers", "1"}, {"fp", fingerprint}, {"host", host}, {"v", version}};
    if (!fingerprint2.empty())
        s.txt.insert(s.txt.begin() + 2, {"fp2", fingerprint2});
    if (pair)
        s.txt.emplace_back("pair", "1");
    return s;
}

std::vector<IfAddr> readInterfaces()
{
    std::vector<IfAddr> out;
    ifaddrs *list = nullptr;
    if (::getifaddrs(&list) != 0)
        return out;
    for (ifaddrs *i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || !i->ifa_name)
            continue;
        IfAddr a;
        a.name = i->ifa_name;
        a.index = ::if_nametoindex(i->ifa_name);
        a.flags = i->ifa_flags;
        if (i->ifa_addr->sa_family == AF_INET) {
            a.v6 = false;
            std::memcpy(a.addr.data(), &reinterpret_cast<const sockaddr_in *>(i->ifa_addr)->sin_addr, 4);
        } else if (i->ifa_addr->sa_family == AF_INET6) {
            a.v6 = true;
            std::memcpy(a.addr.data(), &reinterpret_cast<const sockaddr_in6 *>(i->ifa_addr)->sin6_addr, 16);
        } else {
            continue;
        }
        out.push_back(a);
    }
    ::freeifaddrs(list);
    return out;
}

std::vector<Interface> selectInterfaces(const std::vector<IfAddr> &all, const std::string &bound)
{
    in_addr b4{};
    in6_addr b6{};
    const bool is4 = ::inet_pton(AF_INET, bound.c_str(), &b4) == 1;
    const bool is6 = !is4 && ::inet_pton(AF_INET6, bound.c_str(), &b6) == 1;
    const bool any4 = is4 && b4.s_addr == INADDR_ANY;
    const bool any6 = is6 && IN6_IS_ADDR_UNSPECIFIED(&b6);
    std::vector<Interface> out;
    if (!is4 && !is6)
        return out;
    for (const IfAddr &a : all) {
        if ((a.flags & IFF_UP) == 0 || (a.flags & IFF_MULTICAST) == 0 || (a.flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) != 0)
            continue;
        if (a.index == 0)
            continue;
        // Which addresses of the interface count.
        bool take = false;
        if (any4)
            take = !a.v6;
        else if (any6)
            take = true;
        else if (is4)
            take = !a.v6 && std::memcmp(a.addr.data(), &b4, 4) == 0;
        else
            take = a.v6 && std::memcmp(a.addr.data(), &b6, 16) == 0;
        if (!take)
            continue;
        auto it = std::find_if(out.begin(), out.end(), [&](const Interface &i) { return i.name == a.name && i.index == a.index; });
        if (it == out.end()) {
            out.push_back({});
            it = out.end() - 1;
            it->name = a.name;
            it->index = a.index;
        }
        if (!a.v6) {
            std::array<std::uint8_t, 4> v4;
            std::memcpy(v4.data(), a.addr.data(), 4);
            if (std::find(it->v4.begin(), it->v4.end(), v4) == it->v4.end())
                it->v4.push_back(v4);
        } else {
            it->anyV6 = true;
            if (!linkLocal6(a.addr) && std::find(it->v6.begin(), it->v6.end(), a.addr) == it->v6.end())
                it->v6.push_back(a.addr);
        }
    }
    // Nothing to publish on an interface without a usable address.
    out.erase(std::remove_if(out.begin(), out.end(), [](const Interface &i) { return i.v4.empty() && i.v6.empty(); }), out.end());
    return out;
}

std::vector<std::uint8_t> buildAnnouncement(const Service &service, const Interface &iface, std::uint32_t ttl)
{
    const std::string fqdn = service.fqdn();
    const std::string type = kServiceType;
    std::vector<mdns_record_t> records;
    mdns_record_t ptr = record(type, MDNS_RECORDTYPE_PTR);
    ptr.data.ptr.name = str(fqdn);
    records.push_back(ptr);
    mdns_record_t srv = record(fqdn, MDNS_RECORDTYPE_SRV);
    srv.data.srv.port = service.port;
    srv.data.srv.name = str(service.target);
    records.push_back(srv);
    for (const auto &[key, value] : service.txt) {
        mdns_record_t txt = record(fqdn, MDNS_RECORDTYPE_TXT);
        txt.data.txt.key = str(key);
        txt.data.txt.value = str(value);
        records.push_back(txt);
    }
    for (const auto &address : iface.v4) {
        mdns_record_t a = record(service.target, MDNS_RECORDTYPE_A);
        a.data.a.addr.sin_family = AF_INET;
        std::memcpy(&a.data.a.addr.sin_addr, address.data(), 4);
        records.push_back(a);
    }
    for (const auto &address : iface.v6) {
        mdns_record_t a = record(service.target, MDNS_RECORDTYPE_AAAA);
        a.data.aaaa.addr.sin6_family = AF_INET6;
        std::memcpy(&a.data.aaaa.addr.sin6_addr, address.data(), 16);
        records.push_back(a);
    }
    return pack(records, ttl);
}

std::vector<std::uint8_t> buildServicesAnswer(const Service &, std::uint32_t ttl)
{
    const std::string meta = kServicesMeta;
    const std::string type = kServiceType;
    mdns_record_t ptr = record(meta, MDNS_RECORDTYPE_PTR);
    ptr.data.ptr.name = str(type);
    return pack({ptr}, ttl);
}

Wanted classifyQuery(const std::uint8_t *data, std::size_t size, const Service &service)
{
    if (size < 12 || (data[2] & 0x80))
        return Wanted::Nothing; // too short, or an answer
    const unsigned questions = (static_cast<unsigned>(data[4]) << 8) | data[5];
    const std::string type = lower(kServiceType), meta = lower(kServicesMeta), instance = lower(service.fqdn()),
                      target = lower(service.target);
    Wanted wanted = Wanted::Nothing;
    std::size_t offset = 12;
    for (unsigned i = 0; i < questions; ++i) {
        char name[256];
        const std::size_t before = offset;
        const mdns_string_t got = mdns_string_extract(data, size, &offset, name, sizeof name);
        if (offset == before || got.length == 0 || offset + 4 > size)
            break;
        const std::string asked = lower(std::string(got.str, got.length));
        const unsigned cls = ((static_cast<unsigned>(data[offset + 2]) << 8) | data[offset + 3]) & 0x7fff;
        offset += 4;
        if (cls != MDNS_CLASS_IN && cls != MDNS_CLASS_ANY)
            continue;
        if (asked == type || asked == instance || asked == target)
            return Wanted::Service;
        if (asked == meta)
            wanted = Wanted::Services;
    }
    return wanted;
}

// ---- Announcer

Announcer::Announcer(Log log)
    : log_(std::move(log))
{
}

Announcer::~Announcer()
{
    stop();
}

std::string Announcer::interfaceNames() const
{
    std::string names;
    for (const auto &i : interfaces_)
        names += (names.empty() ? "" : ", ") + i.name;
    return names;
}

void Announcer::start(const Service &service, const std::string &bound)
{
    if (active_)
        stop();
    service_ = service;
    bound_ = bound;
    active_ = true;
    interfaces_.clear();
    announced_ = 0;
    nextAnnounce_.reset();
    warnedNone_ = false;
    nextScan_ = Clock::now();
    tick(Clock::now());
}

void Announcer::stop()
{
    if (!active_)
        return;
    if (fd4_ >= 0 || fd6_ >= 0)
        sendAll(true);
    closeSockets();
    active_ = false;
    interfaces_.clear();
    nextAnnounce_.reset();
}

void Announcer::closeSockets()
{
    for (int *fd : {&fd4_, &fd6_})
        if (*fd >= 0) {
            sys::close(*fd);
            *fd = -1;
        }
}

// One socket per family on port 5353, shared with avahi / mDNSResponder
// (SO_REUSEADDR + SO_REUSEPORT, as the library's own mdns_socket_open does),
// joined to the group on every interface we announce on. Answers always go
// out as multicast, so that the socket that happens to get a query is enough.
bool Announcer::openSockets()
{
    closeSockets();
    warnedSend_ = false;
    const int one = 1;
    auto open = [&](int family) {
        const int fd = sys::socket(family, SOCK_DGRAM, 0);
        if (fd < 0)
            return -1;
        sys::setCloseOnExec(fd);
        sys::setNonBlocking(fd);
        sys::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
        sys::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
        if (family == AF_INET) {
#ifdef _WIN32
            const DWORD ttl = 255; // a DWORD there; one byte fails and leaves TTL 1
#else
            const unsigned char ttl = 255;
#endif
            sys::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
            sys::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &one, sizeof one);
            sockaddr_in any{};
            any.sin_family = AF_INET;
#ifdef __APPLE__
            any.sin_len = sizeof any;
#endif
            any.sin_port = htons(MDNS_PORT);
            if (sys::bind(fd, reinterpret_cast<sockaddr *>(&any), sizeof any) != 0) {
                sys::close(fd);
                return -1;
            }
        } else {
            const int hops = 255;
            sys::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
            sys::setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof hops);
            sys::setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &one, sizeof one);
            sockaddr_in6 any{};
            any.sin6_family = AF_INET6;
#ifdef __APPLE__
            any.sin6_len = sizeof any;
#endif
            any.sin6_port = htons(MDNS_PORT);
            if (sys::bind(fd, reinterpret_cast<sockaddr *>(&any), sizeof any) != 0) {
                sys::close(fd);
                return -1;
            }
        }
        return fd;
    };
    int joined4 = 0, joined6 = 0;
    std::string failure;
    for (const auto &iface : interfaces_) {
        if (!iface.v4.empty()) {
            if (fd4_ < 0)
                fd4_ = open(AF_INET);
            if (fd4_ >= 0) {
                ip_mreq req{};
                req.imr_multiaddr.s_addr = htonl(0xE00000FBU);
                std::memcpy(&req.imr_interface, iface.v4.front().data(), 4);
                if (sys::setsockopt(fd4_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &req, sizeof req) == 0)
                    ++joined4;
                else
                    failure = iface.name + ": " + std::strerror(errno);
            } else {
                failure = std::string("socket: ") + std::strerror(errno);
            }
        }
        if (iface.anyV6) {
            if (fd6_ < 0)
                fd6_ = open(AF_INET6);
            if (fd6_ >= 0) {
                ipv6_mreq req{};
                req.ipv6mr_multiaddr.s6_addr[0] = 0xFF;
                req.ipv6mr_multiaddr.s6_addr[1] = 0x02;
                req.ipv6mr_multiaddr.s6_addr[15] = 0xFB;
                req.ipv6mr_interface = iface.index;
                if (sys::setsockopt(fd6_, IPPROTO_IPV6, IPV6_JOIN_GROUP, &req, sizeof req) == 0)
                    ++joined6;
                else
                    failure = iface.name + ": " + std::strerror(errno);
            } else {
                failure = std::string("socket: ") + std::strerror(errno);
            }
        }
    }
    if (joined4 == 0 && fd4_ >= 0) {
        sys::close(fd4_);
        fd4_ = -1;
    }
    if (joined6 == 0 && fd6_ >= 0) {
        sys::close(fd6_);
        fd6_ = -1;
    }
    if (fd4_ < 0 && fd6_ < 0) {
        log_("mdns: cannot open a multicast socket" + (failure.empty() ? "" : " (" + failure + ")"));
        return false;
    }
    if (!failure.empty())
        log_("mdns: not on every interface (" + failure + ")");
    return true;
}

std::vector<int> Announcer::fds() const
{
    std::vector<int> out;
    if (fd4_ >= 0)
        out.push_back(fd4_);
    if (fd6_ >= 0)
        out.push_back(fd6_);
    return out;
}

std::optional<Clock::time_point> Announcer::deadline() const
{
    if (!active_)
        return std::nullopt;
    return nextAnnounce_ && *nextAnnounce_ < nextScan_ ? *nextAnnounce_ : nextScan_;
}

void Announcer::send(const std::vector<std::uint8_t> &packet, const Interface &iface)
{
    if (packet.empty())
        return;
    auto failed = [&](const char *what) {
        if (!warnedSend_) {
            warnedSend_ = true;
            log_(std::string("mdns: cannot send on ") + iface.name + " (" + what + ": " + std::strerror(errno) + ")");
        }
    };
    if (fd4_ >= 0 && !iface.v4.empty()) {
        in_addr from{};
        std::memcpy(&from, iface.v4.front().data(), 4);
        sockaddr_in to{};
        to.sin_family = AF_INET;
#ifdef __APPLE__
        to.sin_len = sizeof to;
#endif
        to.sin_port = htons(MDNS_PORT);
        to.sin_addr.s_addr = htonl(0xE00000FBU);
        if (sys::setsockopt(fd4_, IPPROTO_IP, IP_MULTICAST_IF, &from, sizeof from) != 0)
            failed("IP_MULTICAST_IF");
        else if (sys::sendto(fd4_, packet.data(), packet.size(), 0, reinterpret_cast<sockaddr *>(&to), sizeof to) < 0)
            failed("sendto");
    }
    if (fd6_ >= 0 && iface.anyV6) {
        const unsigned index = iface.index;
        sockaddr_in6 to{};
        to.sin6_family = AF_INET6;
#ifdef __APPLE__
        to.sin6_len = sizeof to;
#endif
        to.sin6_port = htons(MDNS_PORT);
        to.sin6_addr.s6_addr[0] = 0xFF;
        to.sin6_addr.s6_addr[1] = 0x02;
        to.sin6_addr.s6_addr[15] = 0xFB;
        if (sys::setsockopt(fd6_, IPPROTO_IPV6, IPV6_MULTICAST_IF, &index, sizeof index) != 0)
            failed("IPV6_MULTICAST_IF");
        else if (sys::sendto(fd6_, packet.data(), packet.size(), 0, reinterpret_cast<sockaddr *>(&to), sizeof to) < 0)
            failed("sendto");
    }
}

void Announcer::sendAll(bool goodbye)
{
    for (const auto &iface : interfaces_)
        send(buildAnnouncement(service_, iface, goodbye ? 0 : kTtl), iface);
}

void Announcer::service()
{
    for (const int fd : fds()) {
        for (int n = 0; n < 16; ++n) {
            alignas(8) std::uint8_t buffer[2048];
            const ssize_t got = sys::recvfrom(fd, buffer, sizeof buffer, 0, nullptr, nullptr);
            if (got <= 0)
                break;
            const Wanted wanted = classifyQuery(buffer, static_cast<std::size_t>(got), service_);
            if (wanted == Wanted::Nothing)
                continue;
            const auto now = Clock::now();
            auto &last = lastAnswer_[wanted == Wanted::Service ? 0 : 1];
            if (last != Clock::time_point{} && now - last < std::chrono::seconds(1))
                continue;
            last = now;
            if (wanted == Wanted::Service)
                sendAll(false);
            else
                for (const auto &iface : interfaces_)
                    send(buildServicesAnswer(service_, kTtl), iface);
        }
    }
}

// Looks at the interfaces; on a change the sockets are opened again and
// the announcements start over. The cache-flush bit on the address records
// replaces what the neighbours cached before.
void Announcer::refresh(Clock::time_point now)
{
    nextScan_ = now + kScanEvery;
    std::vector<Interface> found = selectInterfaces(readInterfaces(), bound_);
    if (found == interfaces_ && (interfaces_.empty() ? warnedNone_ : (fd4_ >= 0 || fd6_ >= 0)))
        return;
    const std::string before = interfaceNames();
    interfaces_ = std::move(found);
    closeSockets();
    nextAnnounce_.reset();
    if (interfaces_.empty()) {
        if (!warnedNone_)
            log_("mdns: no interface to announce on" + (bound_.empty() ? "" : " (listening on " + bound_ + ")"));
        warnedNone_ = true;
        return;
    }
    warnedNone_ = false;
    if (!openSockets()) {
        interfaces_.clear(); // tried again at the next scan
        return;
    }
    log_("mdns: announcing " + service_.instance + "._pvai._tcp on " + interfaceNames()
         + (before.empty() ? "" : " (was " + before + ")"));
    announced_ = 0;
    nextAnnounce_ = now;
}

void Announcer::tick(Clock::time_point now)
{
    if (!active_)
        return;
    if (now >= nextScan_)
        refresh(now);
    if (nextAnnounce_ && now >= *nextAnnounce_) {
        sendAll(false);
        ++announced_;
        // RFC 6762 8.3: at least two, one second apart, then doubling.
        if (announced_ < 3)
            nextAnnounce_ = now + std::chrono::seconds(announced_ == 1 ? 1 : 2);
        else
            nextAnnounce_.reset();
    }
}

} // namespace pvai::mdns
