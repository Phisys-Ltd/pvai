// Text helpers shared by the backends, the screen reader and the pairing code.
#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pvai {

using json = nlohmann::json;

// The longest text and tool result a transcript entry carries.
constexpr std::size_t kMaxText = 64 * 1024;
constexpr std::size_t kMaxResult = 4 * 1024;
// A subagent's report and an edit's diff are read in full more often.
constexpr std::size_t kMaxLongResult = 32 * 1024;
// The result text one `history` answer carries in full, newest first; older
// results beyond it are cut to kMaxResult (the app's line stays small).
constexpr std::size_t kMaxHistoryResults = 1024 * 1024;

// The largest index <= `limit` that does not sit inside a UTF-8 character.
// `limit` must be below text.size().
inline std::size_t utf8Boundary(std::string_view text, std::size_t limit)
{
    while (limit > 0 && (static_cast<unsigned char>(text[limit]) & 0xC0) == 0x80)
        --limit;
    return limit;
}

// An id a session can have: [A-Za-z0-9._:-], a letter or digit first, at
// most 128 bytes. Ids end up in commands and file names, and the apps refuse
// any other.
bool goodSessionId(std::string_view id);
// `text` without leading and trailing characters of `set`.
std::string trim(const std::string &text, const char *set = " \t\r\n");
// Every byte through std::tolower: in the C locale, A to Z only.
std::string lower(std::string text);
// The lines of `text` without their '\n'; nothing after a last one.
std::vector<std::string> splitLines(const std::string &text);
// Cut to `limit` bytes at a character boundary, with … when cut.
std::string cut(std::string text, std::size_t limit);
// One line of at most `limit` bytes: line breaks and tabs become one space,
// other control characters are dropped (C1 and bidirectional controls too),
// trimmed.
std::string oneLine(std::string_view text, std::size_t limit);
// `text` without what changes how it is shown and is not seen itself: the C1
// controls (U+0080..U+009F) and the bidirectional controls (U+061C, U+200E,
// U+200F, U+202A..U+202E, U+2066..U+2069). Every other byte stays, also in a
// text that is no valid UTF-8.
std::string dropHidden(std::string_view text);
// `text` as it goes into a log line: every control character, a line break and
// ESC included, shows as an escape (\n, \x1b, \u202e).
std::string printableLine(std::string_view text);
// Whether the JSON text opens more than `limit` arrays and objects inside
// each other: copying or dumping such a value recurses once per level.
bool nestedDeeper(std::string_view text, std::size_t limit);
// Type-safe getters for data other programs wrote (transcripts, hook events,
// subagent files): json::value() throws on a null or a wrong type, these give
// the default instead. `object` need not be an object.
std::string str(const json &object, const char *key);
bool flag(const json &object, const char *key, bool fallback = false);
long long integer(const json &object, const char *key, long long fallback = 0);
// The member `key`, or null when there is none. A reference into `object` (or
// to a static null): copy it when `object` is a temporary or changes.
const json &member(const json &object, const char *key);
// Unix seconds of an ISO 8601 stamp ("2026-10-28T19:20:28.623Z"), 0 if it is none.
long long unixTime(const std::string &stamp);
// The same in milliseconds, with the fraction and an offset ("+02:00") taken
// into account; 0 if it is none.
long long unixMillis(const std::string &stamp);
// -1, 0 or 1: `a` before, equal to or after `b`, comparing dotted numbers
// part by part ("0.5.9" < "0.5.10"); a missing or non-numeric part is 0.
int compareVersions(std::string_view a, std::string_view b);
// The first of `keys` that holds a string in `object`, if it is an object.
std::optional<std::string> firstString(const json &object, std::initializer_list<const char *> keys);
// `text` with the paths of uploaded files after it: a blank line, then one
// path per line (quoted when it holds a space or a quote). A prompt of files
// only starts with the line "Attached:".
std::string withFiles(const std::string &text, const std::vector<std::string> &paths);
// A picture Codex takes as input (png, jpg, jpeg, gif, webp by extension).
bool isImagePath(const std::string &path);
// The "question" of every entry of `holder["questions"]`, one per line.
std::string questionOf(const json &holder);

} // namespace pvai
