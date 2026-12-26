// mDNS announcement: the packets round-trip through the library's parser, the
// names follow the rules, the interface filter keeps VPNs and loopback out,
// and queries are classified. Nothing is sent on the network.
#include "mdns.h"
#include "support.h"

#include "sys.h"
#ifndef _WIN32
#include <net/if.h>
#endif

#include <cstring>

#include "../third_party/mdns/mdns.h" // the library; "mdns.h" alone is the daemon's src/mdns.h

using namespace pvai;
using namespace pvai::test;

namespace {

struct Seen {
    std::vector<std::string> ptr; // "owner -> target"
    std::string srvOwner, srvTarget;
    int srvPort = 0;
    std::vector<std::pair<std::string, std::string>> txt;
    std::vector<std::string> a, aaaa; // "owner address"
    std::vector<unsigned> ttls;
    std::vector<unsigned> classes;
};

int collect(int, const sockaddr *, size_t, mdns_entry_type_t entry, uint16_t, uint16_t rtype, uint16_t rclass, uint32_t ttl,
            const void *data, size_t size, size_t nameOffset, size_t, size_t recordOffset, size_t recordLength, void *user)
{
    Seen &seen = *static_cast<Seen *>(user);
    if (entry != MDNS_ENTRYTYPE_ANSWER)
        return 0;
    char name[256], target[256];
    size_t at = nameOffset;
    const mdns_string_t owner = mdns_string_extract(data, size, &at, name, sizeof name);
    const std::string ownerText(owner.str, owner.length);
    seen.ttls.push_back(ttl);
    seen.classes.push_back(rclass);
    if (rtype == MDNS_RECORDTYPE_PTR) {
        const mdns_string_t t = mdns_record_parse_ptr(data, size, recordOffset, recordLength, target, sizeof target);
        seen.ptr.push_back(ownerText + " -> " + std::string(t.str, t.length));
    } else if (rtype == MDNS_RECORDTYPE_SRV) {
        const mdns_record_srv_t srv = mdns_record_parse_srv(data, size, recordOffset, recordLength, target, sizeof target);
        seen.srvOwner = ownerText;
        seen.srvTarget = std::string(srv.name.str, srv.name.length);
        seen.srvPort = srv.port;
    } else if (rtype == MDNS_RECORDTYPE_TXT) {
        mdns_record_txt_t parts[16];
        const size_t n = mdns_record_parse_txt(data, size, recordOffset, recordLength, parts, 16);
        for (size_t i = 0; i < n; ++i)
            seen.txt.push_back({std::string(parts[i].key.str, parts[i].key.length), std::string(parts[i].value.str, parts[i].value.length)});
    } else if (rtype == MDNS_RECORDTYPE_A) {
        sockaddr_in addr;
        mdns_record_parse_a(data, size, recordOffset, recordLength, &addr);
        char text[64];
        ::inet_ntop(AF_INET, &addr.sin_addr, text, sizeof text);
        seen.a.push_back(ownerText + " " + text);
    } else if (rtype == MDNS_RECORDTYPE_AAAA) {
        sockaddr_in6 addr;
        mdns_record_parse_aaaa(data, size, recordOffset, recordLength, &addr);
        char text[64];
        ::inet_ntop(AF_INET6, &addr.sin6_addr, text, sizeof text);
        seen.aaaa.push_back(ownerText + " " + text);
    }
    return 0;
}

// Feeds a packet to the library's record parser, as a socket read would.
Seen parse(const std::vector<std::uint8_t> &packet)
{
    Seen seen;
    const std::uint8_t *d = packet.data();
    const unsigned answers = (d[6] << 8) | d[7];
    size_t offset = 12;
    mdns_records_parse(-1, nullptr, 0, packet.data(), packet.size(), &offset, MDNS_ENTRYTYPE_ANSWER, 0, answers, collect, &seen);
    return seen;
}

mdns::IfAddr addr4(const std::string &name, unsigned index, unsigned flags, const char *text)
{
    mdns::IfAddr a;
    a.name = name;
    a.index = index;
    a.flags = flags;
    in_addr v;
    ::inet_pton(AF_INET, text, &v);
    std::memcpy(a.addr.data(), &v, 4);
    return a;
}

mdns::IfAddr addr6(const std::string &name, unsigned index, unsigned flags, const char *text)
{
    mdns::IfAddr a = addr4(name, index, flags, "0.0.0.0");
    a.v6 = true;
    in6_addr v;
    ::inet_pton(AF_INET6, text, &v);
    std::memcpy(a.addr.data(), &v, 16);
    return a;
}

std::vector<std::uint8_t> query(const std::string &name, bool response = false)
{
    std::vector<std::uint8_t> p(12, 0);
    p[5] = 1; // one question
    if (response)
        p[2] = 0x84;
    std::size_t from = 0;
    while (from < name.size()) {
        std::size_t dot = name.find('.', from);
        if (dot == std::string::npos)
            dot = name.size();
        p.push_back(static_cast<std::uint8_t>(dot - from));
        p.insert(p.end(), name.begin() + from, name.begin() + dot);
        from = dot + 1;
    }
    p.push_back(0);
    p.insert(p.end(), {0, 12, 0x80, 1}); // PTR, QU + IN
    return p;
}

} // namespace

int main()
{
    // Names.
    check(mdns::instanceName("taifun", 7471) == "taifun", "instance name on the default port is the host name");
    check(mdns::instanceName("taifun", 7472) == "taifun (7472)", "instance name with another port carries it");
    check(mdns::targetName("taifun") == "pvai-taifun.local.", "target is our own name, not <host>.local");
    check(mdns::instanceName(std::string(100, 'h'), 7472).size() <= 63, "instance label stays within 63 bytes");
    check(mdns::instanceName("a.b", 7471) == "a-b", "a dot never splits the label");

    const mdns::Service service = mdns::makeService("taifun", 7471, "ABCDEFGH23456723", "KLMNPQRS23456723", "0.9.0");
    check(service.port == 7471 && service.fqdn() == "taifun._pvai._tcp.local.", "service fqdn");
    {
        auto has = [](const mdns::Service &s) {
            for (const auto &kv : s.txt)
                if (kv.first == "pair" && kv.second == "1")
                    return true;
            return false;
        };
        check(!has(service) && has(mdns::makeService("taifun", 7471, "ABCDEFGH23456723", "", "0.9.6", true)), "TXT pair=1 only when asked");
        auto to = [](const mdns::Service &s) {
            for (const auto &kv : s.txt)
                if (kv.first == "to")
                    return kv.second;
            return std::string("(none)");
        };
        check(to(mdns::makeService("taifun", 7471, "ABCDEFGH23456723", "", "0.15.1", true, "M4")) == "M4"
                  && to(mdns::makeService("taifun", 7471, "ABCDEFGH23456723", "", "0.15.1", true)) == "(none)"
                  && to(mdns::makeService("taifun", 7471, "ABCDEFGH23456723", "", "0.15.1", false, "M4")) == "(none)",
              "TXT to= only with pair=1 and a name");
    }

    // The announcement, parsed back.
    mdns::Interface iface;
    iface.name = "eth0";
    iface.index = 2;
    iface.v4 = {{192, 168, 1, 25}, {10, 0, 0, 7}};
    in6_addr six;
    ::inet_pton(AF_INET6, "2001:db8::25", &six);
    std::array<std::uint8_t, 16> six16;
    std::memcpy(six16.data(), &six, 16);
    iface.v6 = {six16};
    iface.anyV6 = true;
    const auto packet = mdns::buildAnnouncement(service, iface, 120);
    check(packet.size() > 12 && packet[2] == 0x84 && packet[3] == 0, "announcement is an authoritative response");
    const Seen seen = parse(packet);
    check(seen.ptr == std::vector<std::string>{"_pvai._tcp.local. -> taifun._pvai._tcp.local."}, "PTR points at the instance");
    check(seen.srvOwner == "taifun._pvai._tcp.local." && seen.srvTarget == "pvai-taifun.local." && seen.srvPort == 7471,
          "SRV: owner, target and port");
    const std::vector<std::pair<std::string, std::string>> wantTxt = {
        {"txtvers", "1"}, {"fp", "ABCDEFGH23456723"}, {"fp2", "KLMNPQRS23456723"}, {"host", "taifun"}, {"v", "0.9.0"}};
    check(seen.txt == wantTxt, "TXT keys txtvers, fp, fp2, host, v");
    {
        const mdns::Service none = mdns::makeService("taifun", 7471, "ABCDEFGH23456723", "", "0.9.0");
        bool has2 = false;
        for (const auto &kv : none.txt)
            has2 = has2 || kv.first == "fp2";
        check(!has2, "no fp2 in the TXT when there is no second identity");
    }
    check(seen.a == std::vector<std::string>{"pvai-taifun.local. 192.168.1.25", "pvai-taifun.local. 10.0.0.7"}, "A records of the interface");
    check(seen.aaaa == std::vector<std::string>{"pvai-taifun.local. 2001:db8::25"}, "AAAA record of the interface");
    bool ttl = !seen.ttls.empty();
    for (unsigned t : seen.ttls)
        ttl = ttl && t == 120;
    check(ttl && seen.ttls.size() == 6, "six records (TXT in one), ttl 120");
    // Cache-flush on the unique records, never on the shared PTR.
    check(seen.classes[0] == 1 && (seen.classes[1] & 0x8000) && (seen.classes.back() & 0x8000), "cache-flush on SRV/TXT/A, not on PTR");

    // Records in packet order: PTR, SRV, TXT, A, A, AAAA.
    bool flushed = seen.classes.size() == 6;
    for (std::size_t i = 1; flushed && i < seen.classes.size(); ++i)
        flushed = seen.classes[i] == (0x8000 | 1);
    check(seen.classes.size() == 6 && seen.classes[0] == 1 && flushed, "PTR is class 1 without cache-flush; SRV, TXT, A, AAAA have it");

    const Seen bye = parse(mdns::buildAnnouncement(service, iface, 0));
    bool zero = !bye.ttls.empty();
    for (unsigned t : bye.ttls)
        zero = zero && t == 0;
    check(bye.classes.size() == 6 && bye.classes[0] == 1, "goodbye PTR has no cache-flush");
    check(zero && bye.srvPort == 7471 && bye.ptr == seen.ptr, "goodbye: same records, ttl 0");

    const Seen meta = parse(mdns::buildServicesAnswer(service, 120));
    check(meta.classes.size() == 1 && meta.classes[0] == 1, "enumeration PTR has no cache-flush");
    check(meta.ptr == std::vector<std::string>{"_services._dns-sd._udp.local. -> _pvai._tcp.local."}, "service enumeration PTR");

    // Queries.
    using W = mdns::Wanted;
    check(mdns::classifyQuery(query("_pvai._tcp.local").data(), query("_pvai._tcp.local").size(), service) == W::Service, "query for the type");
    check(mdns::classifyQuery(query("TAIFUN._pvai._tcp.local").data(), query("TAIFUN._pvai._tcp.local").size(), service) == W::Service,
          "query for the instance, any case");
    check(mdns::classifyQuery(query("pvai-taifun.local").data(), query("pvai-taifun.local").size(), service) == W::Service, "query for the target");
    check(mdns::classifyQuery(query("_services._dns-sd._udp.local").data(), query("_services._dns-sd._udp.local").size(), service) == W::Services,
          "query for the enumeration");
    check(mdns::classifyQuery(query("taifun.local").data(), query("taifun.local").size(), service) == W::Nothing,
          "the system's own host name is not ours");
    check(mdns::classifyQuery(query("_http._tcp.local").data(), query("_http._tcp.local").size(), service) == W::Nothing, "other types");
    check(mdns::classifyQuery(query("_pvai._tcp.local", true).data(), query("_pvai._tcp.local", true).size(), service) == W::Nothing,
          "a response is no query");
    const std::uint8_t junk[] = {0, 0, 0, 0, 0, 5, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    check(mdns::classifyQuery(junk, sizeof junk, service) == W::Nothing, "malformed packet");

    // The interface filter.
    const unsigned up = IFF_UP | IFF_MULTICAST | IFF_RUNNING;
    const std::vector<mdns::IfAddr> all = {
        addr4("lo", 1, IFF_UP | IFF_LOOPBACK | IFF_MULTICAST, "127.0.0.1"),
        addr4("eth0", 2, up | IFF_BROADCAST, "192.168.1.25"),
        addr4("eth0", 2, up, "192.168.1.26"),
        addr6("eth0", 2, up, "fe80::1"),
        addr6("eth0", 2, up, "2001:db8::25"),
        addr4("wg0", 3, IFF_UP | IFF_POINTOPOINT | IFF_MULTICAST, "10.9.0.2"),
        addr4("tun0", 4, IFF_UP | IFF_POINTOPOINT, "10.8.0.2"),
        addr4("wlan0", 5, IFF_UP | IFF_BROADCAST, "192.168.2.5"), // no multicast
        addr4("down0", 6, IFF_MULTICAST, "192.168.3.5"),          // not up
        addr4("eth1", 7, up, "172.16.0.9"),
        addr6("eth2", 8, up, "fe80::2"), // link-local only: nothing to publish
    };
    auto names = [](const std::vector<mdns::Interface> &v) {
        std::string s;
        for (const auto &i : v)
            s += (s.empty() ? "" : ",") + i.name;
        return s;
    };
    const auto wild4 = mdns::selectInterfaces(all, "0.0.0.0");
    check(names(wild4) == "eth0,eth1", "0.0.0.0: up, multicast, not loopback, not point-to-point");
    check(wild4[0].v4.size() == 2 && wild4[0].v6.empty(), "0.0.0.0: IPv4 addresses only");
    const auto wild6 = mdns::selectInterfaces(all, "::");
    check(names(wild6) == "eth0,eth1", "::: link-local-only interface left out");
    check(wild6[0].v4.size() == 2 && wild6[0].v6.size() == 1 && wild6[0].anyV6, "::: all addresses, link-local not published");
    const auto one = mdns::selectInterfaces(all, "172.16.0.9");
    check(one.size() == 1 && one[0].name == "eth1" && one[0].v4.size() == 1, "a bound address: its interface, only that address");
    const auto second = mdns::selectInterfaces(all, "192.168.1.26");
    check(second.size() == 1 && second[0].v4.size() == 1 && second[0].v4[0][3] == 26, "a second address of an interface stays alone");
    check(mdns::selectInterfaces(all, "127.0.0.1").empty(), "bound to loopback: nothing");
    check(mdns::selectInterfaces(all, "10.9.0.2").empty(), "bound to a VPN address: nothing");
    check(mdns::selectInterfaces(all, "not an address").empty(), "unparsable address: nothing");
    check(mdns::selectInterfaces(all, "2001:db8::25").size() == 1, "a bound IPv6 address");
    check(wild4 == mdns::selectInterfaces(all, "0.0.0.0"), "a changed address set compares different, the same compares equal");
    auto changed = all;
    changed[1] = addr4("eth0", 2, up, "192.168.1.99");
    check(!(mdns::selectInterfaces(changed, "0.0.0.0") == wild4), "an address change is noticed");

    return finish();
}
