// Restoring sessions after a host reboot (PROTOCOL.md, "Restoring sessions
// after a reboot"): what the daemon keeps of its running sessions on disk, how
// a reboot is told from a daemon restart, and how a terminal is opened for a
// restored session. No daemon types in here; the daemon owns the protocol.
#pragma once

#include "common.h"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace pvai::restore {

// What identifies this boot of the host: Linux /proc/sys/kernel/random/boot_id,
// macOS kern.boottime (seconds), Windows "bootid-N logon-T": the OS loader's
// boot count (registry, PrefetchParameters\BootId) and the time of this
// session's sign-in. PVAI_TEST_BOOT_ID replaces it,
// for tests.
std::string bootId();
// Two boot identities of one boot. Equal text; for the numeric ones (macOS)
// a few seconds of drift are the same boot. Windows: a boot time in seconds,
// as pvai up to 0.14.0 stored it, matches this boot's "bootid-N" while it is
// within a few seconds of now minus the tick count.
bool sameBoot(const std::string &a, const std::string &b);

// The terminal program this process runs in, as one name: konsole,
// gnome-terminal, xfce4-terminal, xterm, kitty, alacritty, wezterm, foot,
// ghostty, apple-terminal, iterm2, windows-terminal, conhost, vscode; or
// empty when it cannot be told. From the environment (KONSOLE_VERSION,
// TERM_PROGRAM, __CFBundleIdentifier, WT_SESSION, ...) and the parent
// processes. `pvai run` and `pvai codex` report it when they register.
std::string detectTerminal();

// The arguments of a session worth carrying over to its restored one:
// --model, --permission-mode, --effort (with their values) and the plain
// switches below. Anything else (a prompt, --resume, --continue, paths) is left out.
std::vector<std::string> restorableArgs(const std::vector<std::string> &args);

// What the daemon keeps of one running session.
struct Record {
    std::string id;
    std::string assistant;
    std::string cwd;
    std::string label;
    std::string conversation; // what `start.resume` takes
    std::string ran;          // "detached", "terminal" (`pvai run`) or "tui" (`pvai codex`)
    std::string terminal;     // the terminal program it ran in (see detectTerminal), may be empty
    std::vector<std::string> args;
    long long since = 0;      // when the daemon first saw it (Unix time)
    long long endedAt = 0;    // it ended without being told to (a signal, a vanished wrapper); 0 while it runs
    bool restored = false;    // started by a restore, detached
    std::string resumedFrom;  // the conversation a restore started it with

    json toJson() const;
    static Record fromJson(const json &j);
    bool wasTerminal() const { return ran != "detached"; }
    bool operator==(const Record &) const = default;
};

struct Restorable {
    std::string token; // what the app names it by
    Record record;
    long long expires = 0;
    bool busy = false; // a restore is under way (not stored)
};

class Store {
public:
    static constexpr long long kVersion = 1;       // of the file; a higher one is not ours to write
    static constexpr long long kExpire = 7 * 86400; // restorables
    static constexpr long long kEndedKeep = 120;    // an unexplained end stays this long
    static constexpr long long kUnconfirmed = 120;  // a record of the last run waits this long for its session to come back

    Store(std::string path, std::string boot);

    // Reads the file. A different boot identity (the host rebooted): the
    // records of the last run become restorables, the list starts empty. The
    // same boot (the daemon restarted): the records wait for their sessions to
    // register again, and no restorable appears.
    void load(long long now);
    bool rebooted() const { return rebooted_; }

    // A running session (insert or update); keeps `since`, `restored` and `resumedFrom`.
    void sync(Record record, long long now);
    // It ended. `deliberate` (stopped, exited by itself): gone from the list.
    // Otherwise it stays, `endedAt` set (a reboot ends sessions that way).
    void ended(const std::string &id, bool deliberate, long long now);
    void drop(const std::string &id);
    const Record *find(const std::string &id) const;
    const std::map<std::string, Record> &records() const { return records_; }

    // Drops what is stale (unexplained ends, records that did not come back, expired
    // restorables); true when something changed.
    bool prune(long long now);
    // Unix time of the next prune that can do something, 0 for none.
    long long nextPrune() const;

    const std::vector<Restorable> &restorables() const { return restorables_; }
    Restorable *findRestorable(const std::string &token);
    std::optional<Restorable> take(const std::string &token);
    // All of them (empty `tokens`) or the named ones leave; returns how many did.
    std::size_t dismiss(const std::vector<std::string> &tokens);
    void setBusy(const std::string &token, bool busy);
    // A restorable the daemon filtered out (nothing to resume, already running).
    void removeIf(const std::function<bool(const Restorable &)> &gone);

    // Writes the file when something changed since the last write; without a
    // change since then, nothing is serialised.
    bool save();
    const std::string &boot() const { return boot_; }
    // Counts every change of the restorables, so that the daemon sees when to say so.
    unsigned version() const { return version_; }

private:
    json toJson() const;

    std::string path_;
    std::string boot_;
    std::map<std::string, Record> records_;
    std::vector<Restorable> restorables_;
    std::map<std::string, long long> unconfirmed_; // record id -> when it stops waiting
    bool rebooted_ = false;
    unsigned version_ = 0;
    std::string written_; // what the file holds
    bool foreign_ = false; // written by a newer version: never written over
    bool dirty_ = false;   // the file may differ from what is held
};

// ---- Opening a terminal for a restored session ----

struct Launch {
    std::vector<std::string> argv; // argv[0] is looked up in PATH
    std::vector<std::pair<std::string, std::string>> env;
    std::string cwd;
    std::string terminal; // the program that was chosen
#ifdef _WIN32
    bool newConsole = false; // argv is the program itself, in a console window of its own
#endif
};

// Whether the daemon's user has a graphical session that a terminal can be
// opened in, and the environment that reaches it. Never another user's: Linux
// takes the daemon's own DISPLAY/WAYLAND_DISPLAY, else a X11 or Wayland socket
// of the user's own runtime directory that this user owns. macOS: the console
// is this user's. Windows: always. PVAI_TEST_GUI=0 or 1 decides it for tests.
bool graphicalSession(std::vector<std::pair<std::string, std::string>> &env);

// The command that opens `terminal` (as detectTerminal names it; empty or
// unknown: the system's default terminal) in `cwd` running `command`; none
// (and `why`) when no graphical session is there or no terminal program
// is found. With PVAI_TEST_TERMINAL set it is `<that program> <terminal> <cwd> <command...>`
// instead and needs no graphical session.
std::optional<Launch> terminalLaunch(const std::string &terminal, const std::string &cwd, const std::vector<std::string> &command,
                                     std::string &why);

} // namespace pvai::restore
