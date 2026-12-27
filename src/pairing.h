// Direct access without the network in it: what a pairing client may send
// before it is known, the paired devices, and the lockout of addresses that
// keep failing. Kept apart so it can be fuzzed and tested on its own.
#pragma once

#include "common.h"

#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pvai {

constexpr std::size_t kPairLineMax = 4096;
constexpr std::size_t kDeviceNameMax = 64;

struct PairRequest {
    std::string name;  // cleaned: no control characters, at most kDeviceNameMax bytes
    std::string proof; // 64 lowercase hex digits
};

// The one line a client in a pairing window may send; nullopt for anything
// else (too long, not JSON, wrong type, missing or malformed fields).
std::optional<PairRequest> parsePair(std::string_view line);
std::optional<PairRequest> parsePair(const json &message);

// A device name as shown and stored: control characters dropped, cut to
// kDeviceNameMax bytes at a character boundary, "device" when empty.
std::string cleanName(std::string_view name);

// RFC 4648 base32, lowercase, without padding.
std::string base32(const unsigned char *data, std::size_t size);
// Its inverse; nullopt for a character outside the alphabet or leftover
// bits that are not zero.
std::optional<std::string> base32Decode(std::string_view text);

// 128 random bits in base32: the pairing code.
std::string pairCode();

// pvai://pair?host=...&port=...&fp=...&fp2=...&code=...&name=...
// fp2 is the P-256 fingerprint, left out when empty; old clients ignore it.
std::string pairLink(const std::string &host, int port, const std::string &fingerprint, const std::string &fingerprint2,
                     const std::string &code, const std::string &name);

// pvai://share?host=...&port=...&fp=...&fp2=...&code=...&name=...&session=...
// (since 0.7.0): the pair link of one invited guest, bound to one session.
std::string shareLink(const std::string &host, int port, const std::string &fingerprint, const std::string &fingerprint2,
                      const std::string &code, const std::string &name, const std::string &session);

// Equal without telling where they differ.
bool sameSecret(const std::string &a, const std::string &b);

// A guest's share (since 0.7.0, docs/PROTOCOL.md "Sharing a session"): the one
// session its device may work with. `conversation` is the assistant's own
// conversation id as captured when the share was granted or last confirmed.
struct Guest {
    std::string assistant;
    std::string session;
    std::string conversation;
    long long expires = 0; // Unix time, 0: never
    bool dialogs = false;
    std::string state = "active"; // active | scope-moved | ended
};

struct Device {
    std::string fingerprint;
    std::string name;
    long long added = 0;    // Unix time
    long long lastSeen = 0; // Unix time, 0 before the first login
    std::optional<Guest> guest; // set: a guest's device, no owner device
    bool tls12 = false; // paired over TLS 1.2, and may connect with it
};

// ~/.config/pvai/devices.json, read on every use so a `pvai revoke` from
// anywhere counts at once.
class Devices {
public:
    explicit Devices(std::string path);
    // `ok` (if given): false when the file exists but cannot be read as a
    // device list (damaged); the result is then empty and no write may build on it.
    // A missing file is fine (no devices).
    std::vector<Device> load(bool *ok = nullptr) const;
    bool save(const std::vector<Device> &devices) const;
    std::optional<Device> find(const std::string &fingerprint) const;
    // False when the file could not be read (it is not overwritten) or written.
    bool add(const Device &device);
    // By name or fingerprint; returns the removed devices.
    // `saved` (if given) tells whether the file was written; false: nothing is revoked.
    std::vector<Device> remove(const std::string &nameOrFingerprint, bool *saved = nullptr);
    void seen(const std::string &fingerprint, long long when);
    // Takes the TLS 1.2 mark off a device (it has shown TLS 1.3).
    void dropTls12(const std::string &fingerprint);
    // Replaces the guest part of a device; false when there is no such
    // device or the file could not be written.
    bool setGuest(const std::string &fingerprint, const Guest &guest);
    // Only the guests, by name or fingerprint (an owner device with that name
    // stays); returns the removed ones; `saved` as in remove().
    std::vector<Device> removeGuests(const std::string &nameOrFingerprint, bool *saved = nullptr);

private:
    // Removes the devices `match` selects and saves; the result and `saved` as in remove().
    std::vector<Device> removeIf(const std::function<bool(const Device &)> &match, bool *saved);

    std::string path_;
};

std::string devicesPath();

// The port of direct access when none is given.
constexpr int kDirectPort = 7471;

// What `not-listening` says.
constexpr const char *kNotListening = "direct access is off; turn it on with: pvai listen 127.0.0.1 (this computer only) "
                                      "or pvai listen 0.0.0.0 (also other devices)";

// What `pair-open` with `to` says while only this computer reaches direct access.
constexpr const char *kLoopbackOnly = "direct access is on for this computer only; for another device first: pvai listen 0.0.0.0";

// Where a daemon with no stored setting listens: this computer only, on
// kDirectPort, or on the app port + 1 when that was moved (--port, PVAI_PORT).
// Empty when there is no such port.
std::string defaultListenSpec(int appPort);

// ~/.config/pvai/listen: the direct access setting and whether the host
// announces itself on the local network (docs/PROTOCOL.md, "Direct access").
// One line, `[SPEC] [no-announce]`: SPEC is ADDR:PORT (IPv6 as [ADDR]:PORT) or
// `off`; no SPEC: nothing was chosen, the default applies. `no-announce` is the
// only flag, absent means announce. The file is absent when nothing was chosen
// and announcing is on.
struct ListenSetting {
    std::string spec; // empty: `off`, or not set
    bool announce = true;
    bool off = false; // turned off; only with an empty spec
};
// The first line of `text`; an unknown word is ignored.
ListenSetting parseListenSetting(std::string_view text);
// What the file holds ("" when there is nothing to store: the file is removed).
std::string formatListenSetting(const ListenSetting &setting);
// A missing or unreadable file is the default (not set, announce).
ListenSetting readListenSetting(const std::string &path);
bool writeListenSetting(const std::string &path, const ListenSetting &setting);

// What a source address is counted as: an IPv4 address as it is, an IPv6 one
// by its /64 (a host holds a whole /64 of addresses to rotate through).
// Anything that is no address stays as it is.
std::string sourceKey(const std::string &address);

// Failed handshakes and proofs per source address: after kFailures within
// a minute the address is blocked for 60 s, doubling up to an hour. The daemon
// then admits only paired devices from it (several devices may share one
// address) and says nothing about its refusals. An IPv6 source counts as its
// /64. (The daemon also keeps one for certificates, see directFailure.)
class Lockout {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr int kFailures = 5;
    static constexpr std::size_t kMaxEntries = 4096; // addresses remembered; the quietest go first

    bool blocked(const std::string &address, Clock::time_point now) const;
    std::size_t blockedCount(Clock::time_point now) const; // addresses blocked at `now`
    // Counts a failure; true when the address is now blocked.
    bool fail(const std::string &address, Clock::time_point now);
    // Forgets addresses that have been quiet for an hour.
    void prune(Clock::time_point now);
    std::size_t size() const { return entries_.size(); }

private:
    struct Entry {
        std::deque<Clock::time_point> failures;
        Clock::time_point until{};
        std::chrono::seconds next{60};
        Clock::time_point last{};
    };
    std::map<std::string, Entry> entries_;
};

// Fingerprints removed a short while ago (revoked, or a share that ran out), so
// that their own reconnects do not count as a stranger's failures (they are
// refused all the same). In memory only: a restart forgets them.
class RevokedLately {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::hours kKept{1};
    static constexpr std::size_t kMaxEntries = 64; // the oldest go first

    // A fingerprint added again starts over.
    void add(const std::string &fingerprint, Clock::time_point now);
    bool contains(const std::string &fingerprint, Clock::time_point now) const;
    // True the first time for an entry that is there (one log line each).
    bool note(const std::string &fingerprint, Clock::time_point now);

private:
    struct Entry {
        std::string fingerprint;
        Clock::time_point added;
        bool noted = false;
    };
    std::deque<Entry> entries_; // the oldest first
};

} // namespace pvai
