// The support report (docs/PROTOCOL.md, "Support report"): its sections, the
// four replacements every text goes through, and the daemon's log, read from
// its file or from the systemd journal. The daemon builds the report for the
// `report` request, `pvai report` also without a daemon. Also tells whether
// the daemon logs to the journal, which `pvai log` asks for.
#pragma once

#include "common.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pvai {

constexpr std::size_t kReportLogLines = 500;
constexpr std::size_t kReportLogBytes = 256 * 1024;
constexpr std::size_t kReportMaxLine = 512 * 1024; // the whole `report` answer stays under it

// ---- The journal

// A systemd unit the daemon logs to; `user`: a unit of the user's manager.
struct JournalUnit {
    std::string unit;
    bool user = true;
};
// Whether a process logs to the journal, and as which unit: `journalStream` is
// $JOURNAL_STREAM ("device:inode"), `device` and `inode` those of its stderr,
// `cgroup` the text of /proc/self/cgroup. nullopt when stderr is not that
// stream or no unit can be told.
std::optional<JournalUnit> journalUnit(const std::string &journalStream, unsigned long long device, unsigned long long inode,
                                       const std::string &cgroup);
// journalUnit() of this process; nullopt anywhere but on Linux.
std::optional<JournalUnit> ownJournalUnit();
// The unit that is installed for the daemon of this runtime directory, for when
// no daemon can tell; nullopt when there is none (and anywhere but on Linux).
std::optional<JournalUnit> installedJournalUnit();
// The journalctl command for `unit`'s last `lines` lines (0: all of them).
std::vector<std::string> journalCommand(const JournalUnit &unit, std::size_t lines, bool follow);

// ---- The replacements

// The home directories the report writes as `~`: $HOME, on Windows the
// profile folder too, each also with the other slashes there.
std::vector<std::string> reportHomes();
// `text` with the home directory as `~`, fingerprints cut to 8 characters,
// tokens and keys as `<token>`, a URL's query and fragment as `?…` and a
// pairing link as `<pairing link>`.
std::string redact(std::string_view text, const std::vector<std::string> &homes);

// ---- The sections

struct ReportSession {
    std::string id, assistant, state, cwd;
};

struct ReportService {
    bool running = false;
    std::string problem;        // not running: the sentence that says so
    long long since = 0;        // Unix time
    std::string startedBy;
    int protocol = 0;
    std::string appPort;        // what `app port:` says
    std::string direct;         // what `pvai listen` shows
    std::string installed;      // another version on disk, else empty
    std::vector<ReportSession> sessions;
};

struct ReportAssistant {
    std::string title;
    bool installed = false;
    std::string version, program; // empty: not known
    json loggedIn;                // true, false, or null: not known
};

struct ReportAccess {
    // From a running daemon only.
    std::optional<std::size_t> blocked;
    std::optional<bool> pairing, invitation;
};

std::string systemText(const std::string &exe);
std::string serviceText(const ReportService &service);
std::string assistantsText(const std::vector<ReportAssistant> &assistants);
std::string accessText(const ReportAccess &access); // reads the device list

// The end of the daemon's log, replacements made and cut to the limits: from
// the journal of `unit`, else from daemon.log (and daemon.log.old) in the
// runtime directory. `fileIfEmpty`: daemon.log when the journal gives nothing.
// Takes up to some seconds (journalctl): not for the daemon's loop.
std::string logText(const std::optional<JournalUnit> &unit, const std::vector<std::string> &homes, bool fileIfEmpty = false);

// {"id", "title", "text"} of one section; `text` as it is.
json reportSection(const std::string &id, const std::string &title, const std::string &text);
// The `report` answer: `sections` get the replacements (not `log`, which
// logText() made), then the log section is appended and shortened as far as
// the answer's size limit needs.
json reportAnswer(const json &ref, const json &sections, const std::string &log, const std::vector<std::string> &homes);

// The `text` of every section with its title, as `pvai report` prints it.
std::string reportPlainText(const json &answer);

// Windows: this daemon was started by the logon task.
void noteStartedByTask();
bool startedByTask();

} // namespace pvai
