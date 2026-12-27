#include "pairing.h"
#include "files.h"
#include "text.h"

#include "sys.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <sstream>
#include <utility>

namespace pvai {

namespace {

std::string percentEncode(const std::string &text)
{
    static const char *hex = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.'
            || c == '_' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

} // namespace

std::string cleanName(std::string_view name)
{
    const std::string out = oneLine(name, kDeviceNameMax);
    return out.empty() ? "device" : out;
}

std::optional<PairRequest> parsePair(std::string_view line)
{
    if (line.size() > kPairLineMax)
        return std::nullopt;
    return parsePair(json::parse(line, nullptr, false));
}

std::optional<PairRequest> parsePair(const json &message)
{
    if (!message.is_object() || !message.contains("type") || message["type"] != "pair")
        return std::nullopt;
    if (!message.contains("name") || !message["name"].is_string() || !message.contains("proof")
        || !message["proof"].is_string())
        return std::nullopt;
    PairRequest request;
    request.proof = message["proof"].get<std::string>();
    if (!isLowerHex(request.proof, 64))
        return std::nullopt;
    request.name = cleanName(message["name"].get<std::string>());
    return request;
}

std::string base32(const unsigned char *data, std::size_t size)
{
    static const char *alphabet = "abcdefghijklmnopqrstuvwxyz234567";
    std::string out;
    unsigned buffer = 0;
    int bits = 0;
    for (std::size_t i = 0; i < size; ++i) {
        buffer = (buffer << 8) | data[i];
        bits += 8;
        while (bits >= 5) {
            out += alphabet[(buffer >> (bits - 5)) & 31];
            bits -= 5;
        }
    }
    if (bits > 0)
        out += alphabet[(buffer << (5 - bits)) & 31];
    return out;
}

std::optional<std::string> base32Decode(std::string_view text)
{
    std::string out;
    unsigned buffer = 0;
    int bits = 0;
    for (char c : text) {
        int value;
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a'); // upper case reads as lower case
        if (c >= 'a' && c <= 'z')
            value = c - 'a';
        else if (c >= '2' && c <= '7')
            value = c - '2' + 26;
        else
            return std::nullopt;
        buffer = (buffer << 5) | static_cast<unsigned>(value);
        bits += 5;
        if (bits >= 8) {
            out += static_cast<char>((buffer >> (bits - 8)) & 0xff);
            bits -= 8;
        }
    }
    if (bits >= 5 || (buffer & ((1u << bits) - 1)) != 0)
        return std::nullopt;
    return out;
}

std::string pairCode()
{
    unsigned char bytes[16];
    if (!randomBytes(bytes, sizeof bytes))
#ifdef _WIN32
        throw std::runtime_error("no random numbers (BCryptGenRandom)");
#else
        throw std::runtime_error("no /dev/urandom");
#endif
    return base32(bytes, sizeof bytes);
}

std::string pairLink(const std::string &host, int port, const std::string &fingerprint, const std::string &fingerprint2,
                     const std::string &code, const std::string &name)
{
    return "pvai://pair?host=" + percentEncode(host) + "&port=" + std::to_string(port) + "&fp=" + fingerprint
        + (fingerprint2.empty() ? "" : "&fp2=" + fingerprint2) + "&code=" + code + "&name=" + percentEncode(name);
}

std::string shareLink(const std::string &host, int port, const std::string &fingerprint, const std::string &fingerprint2,
                      const std::string &code, const std::string &name, const std::string &session)
{
    return "pvai://share?host=" + percentEncode(host) + "&port=" + std::to_string(port) + "&fp=" + fingerprint
        + (fingerprint2.empty() ? "" : "&fp2=" + fingerprint2) + "&code=" + code + "&name=" + percentEncode(name) + "&session=" + percentEncode(session);
}

bool sameSecret(const std::string &a, const std::string &b)
{
    unsigned char diff = a.size() == b.size() ? 0 : 1;
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i)
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}

std::string devicesPath()
{
    return configDir() + "/devices.json";
}

Devices::Devices(std::string path)
    : path_(std::move(path))
{
}

std::vector<Device> Devices::load(bool *ok) const
{
    std::vector<Device> out;
    if (ok)
        *ok = true;
    std::string text;
    if (!readWholeFile(path_, text))
        return out; // no file: no devices, nothing damaged
    try {
        if (trim(text).empty())
            return out; // an empty file holds no devices either
        const json list = json::parse(text, nullptr, false);
        if (!list.is_array()) {
            if (ok)
                *ok = false; // damaged: the caller must not write over it
            return out;
        }
        for (const auto &entry : list) {
            if (!entry.is_object() || !entry.contains("fingerprint") || !entry["fingerprint"].is_string())
                continue;
            Device device;
            device.fingerprint = entry["fingerprint"].get<std::string>();
            device.name = str(entry, "name");
            device.added = integer(entry, "added");
            device.lastSeen = integer(entry, "lastSeen");
            device.tls12 = flag(entry, "tls12");
            if (entry.contains("guest") && !entry["guest"].is_null()) {
                // A guest part that is no object is a damaged guest: no access, never an owner device.
                const json g = entry["guest"].is_object() ? entry["guest"] : json({{"state", "ended"}});
                Guest guest;
                guest.assistant = str(g, "assistant");
                guest.session = str(g, "session");
                guest.conversation = str(g, "conversation");
                guest.expires = g.contains("expires") && g["expires"].is_number_integer() ? g["expires"].get<long long>() : 0LL;
                guest.dialogs = flag(g, "dialogs");
                guest.state = !g.contains("state") ? "active" : g["state"].is_string() ? g["state"].get<std::string>() : "ended";
                if (guest.state != "active" && guest.state != "scope-moved" && guest.state != "ended")
                    guest.state = "ended"; // a state this version does not know: no access
                device.guest = guest;
            }
            out.push_back(device);
        }
    } catch (const std::exception &) {
        if (ok)
            *ok = false;
        out.clear();
    }
    return out;
}

bool Devices::save(const std::vector<Device> &devices) const
{
    json list = json::array();
    for (const auto &d : devices) {
        json entry = {{"fingerprint", d.fingerprint}, {"name", d.name}, {"added", d.added}, {"lastSeen", d.lastSeen}};
        if (d.tls12)
            entry["tls12"] = true;
        if (d.guest)
            entry["guest"] = {{"assistant", d.guest->assistant}, {"session", d.guest->session},
                              {"conversation", d.guest->conversation},
                              {"expires", d.guest->expires > 0 ? json(d.guest->expires) : json()},
                              {"dialogs", d.guest->dialogs}, {"state", d.guest->state}};
        list.push_back(std::move(entry));
    }
    return writeAtomically(path_, list.dump(2) + "\n") == Written::Ok;
}

std::optional<Device> Devices::find(const std::string &fingerprint) const
{
    for (const auto &device : load())
        if (device.fingerprint == fingerprint)
            return device;
    return std::nullopt;
}

bool Devices::add(const Device &device)
{
    bool readable = true;
    auto devices = load(&readable);
    if (!readable)
        return false; // never write over a file this version cannot read
    std::erase_if(devices, [&](const Device &d) { return d.fingerprint == device.fingerprint; });
    devices.push_back(device);
    return save(devices);
}

std::vector<Device> Devices::removeIf(const std::function<bool(const Device &)> &match, bool *saved)
{
    bool readable = true;
    auto devices = load(&readable);
    if (!readable) {
        if (saved)
            *saved = false;
        return {};
    }
    std::vector<Device> removed;
    std::erase_if(devices, [&](const Device &d) {
        const bool hit = match(d);
        if (hit)
            removed.push_back(d);
        return hit;
    });
    const bool written = removed.empty() || save(devices);
    if (saved)
        *saved = written;
    if (!written)
        removed.clear();
    return removed;
}

std::vector<Device> Devices::remove(const std::string &nameOrFingerprint, bool *saved)
{
    return removeIf([&](const Device &d) { return d.fingerprint == nameOrFingerprint || d.name == nameOrFingerprint; }, saved);
}

std::vector<Device> Devices::removeGuests(const std::string &nameOrFingerprint, bool *saved)
{
    return removeIf([&](const Device &d) { return d.guest && (d.fingerprint == nameOrFingerprint || d.name == nameOrFingerprint); },
                    saved);
}

bool Devices::setGuest(const std::string &fingerprint, const Guest &guest)
{
    bool readable = true;
    auto devices = load(&readable);
    if (!readable)
        return false;
    bool found = false;
    for (auto &d : devices)
        if (d.fingerprint == fingerprint) {
            d.guest = guest;
            found = true;
        }
    return found && save(devices);
}

void Devices::seen(const std::string &fingerprint, long long when)
{
    bool readable = true;
    auto devices = load(&readable);
    bool changed = false;
    for (auto &d : devices)
        if (d.fingerprint == fingerprint && d.lastSeen != when) {
            d.lastSeen = when;
            changed = true;
        }
    if (readable && changed)
        save(devices);
}

void Devices::dropTls12(const std::string &fingerprint)
{
    bool readable = true;
    auto devices = load(&readable);
    bool changed = false;
    for (auto &d : devices)
        if (d.fingerprint == fingerprint && d.tls12) {
            d.tls12 = false;
            changed = true;
        }
    if (readable && changed)
        save(devices);
}

std::string sourceKey(const std::string &address)
{
    in6_addr v6{};
    if (address.find(':') == std::string::npos || ::inet_pton(AF_INET6, address.c_str(), &v6) != 1)
        return address;
    if (IN6_IS_ADDR_V4MAPPED(&v6))
        return address;
    std::fill(v6.s6_addr + 8, v6.s6_addr + 16, static_cast<unsigned char>(0));
    char text[INET6_ADDRSTRLEN] = "";
    ::inet_ntop(AF_INET6, &v6, text, sizeof text);
    return std::string(text) + "/64";
}

bool Lockout::blocked(const std::string &source, Clock::time_point now) const
{
    const auto it = entries_.find(sourceKey(source));
    return it != entries_.end() && now < it->second.until;
}

std::size_t Lockout::blockedCount(Clock::time_point now) const
{
    std::size_t count = 0;
    for (const auto &[address, entry] : entries_)
        count += now < entry.until;
    return count;
}

bool Lockout::fail(const std::string &source, Clock::time_point now)
{
    const std::string address = sourceKey(source);
    if (entries_.size() >= kMaxEntries && !entries_.count(address)) {
        // Full: the quietest entry that blocks nobody goes (else the quietest).
        auto drop = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            const bool free = now >= it->second.until;
            const bool dropFree = drop != entries_.end() && now >= drop->second.until;
            if (drop == entries_.end() || (free && !dropFree) || (free == dropFree && it->second.last < drop->second.last))
                drop = it;
        }
        entries_.erase(drop);
    }
    Entry &entry = entries_[address];
    entry.last = now;
    entry.failures.push_back(now);
    while (!entry.failures.empty() && now - entry.failures.front() > std::chrono::minutes(1))
        entry.failures.pop_front();
    if (static_cast<int>(entry.failures.size()) < kFailures)
        return false;
    entry.failures.clear();
    entry.until = now + entry.next;
    entry.next = std::min<std::chrono::seconds>(entry.next * 2, std::chrono::hours(1));
    return true;
}

void Lockout::prune(Clock::time_point now)
{
    std::erase_if(entries_, [&](const auto &item) {
        return now - item.second.last > std::chrono::hours(1) && now >= item.second.until;
    });
}

void RevokedLately::add(const std::string &fingerprint, Clock::time_point now)
{
    std::erase_if(entries_, [&](const Entry &e) { return e.fingerprint == fingerprint || now - e.added >= kKept; });
    if (entries_.size() >= kMaxEntries)
        entries_.pop_front();
    entries_.push_back({fingerprint, now});
}

bool RevokedLately::contains(const std::string &fingerprint, Clock::time_point now) const
{
    return std::any_of(entries_.begin(), entries_.end(),
                       [&](const Entry &e) { return e.fingerprint == fingerprint && now - e.added < kKept; });
}

bool RevokedLately::note(const std::string &fingerprint, Clock::time_point now)
{
    for (Entry &e : entries_)
        if (e.fingerprint == fingerprint && now - e.added < kKept)
            return !std::exchange(e.noted, true);
    return false;
}

std::string defaultListenSpec(int appPort)
{
    const int port = appPort == kDefaultPort ? kDirectPort : appPort + 1;
    if (appPort <= 0 || port > 65535)
        return {};
    return "127.0.0.1:" + std::to_string(port);
}

ListenSetting parseListenSetting(std::string_view text)
{
    ListenSetting setting;
    const std::string line = trim(std::string(text.substr(0, text.find('\n'))));
    std::size_t at = 0;
    while (at < line.size()) {
        const auto end = std::min(line.find_first_of(" \t", at), line.size());
        const std::string word = line.substr(at, end - at);
        if (word == "no-announce")
            setting.announce = false;
        else if (word == "off")
            setting.off = true;
        else if (setting.spec.empty())
            setting.spec = word;
        at = line.find_first_not_of(" \t", end);
        if (at == std::string::npos)
            break;
    }
    if (!setting.spec.empty())
        setting.off = false;
    return setting;
}

std::string formatListenSetting(const ListenSetting &setting)
{
    const std::string spec = !setting.spec.empty() ? setting.spec : setting.off ? "off" : "";
    if (spec.empty())
        return setting.announce ? "" : "no-announce\n";
    return spec + (setting.announce ? "" : " no-announce") + "\n";
}

ListenSetting readListenSetting(const std::string &path)
{
    std::string text;
    readWholeFile(path, text);
    return parseListenSetting(text);
}

bool writeListenSetting(const std::string &path, const ListenSetting &setting)
{
    const std::string text = formatListenSetting(setting);
    if (text.empty()) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        return !ec;
    }
    return writeAtomically(path, text) == Written::Ok;
}

} // namespace pvai
