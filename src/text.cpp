#include "text.h"
#include "sys.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>

namespace pvai {

bool goodSessionId(std::string_view id)
{
    auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    return !id.empty() && id.size() <= 128 && alnum(id.front())
        && std::all_of(id.begin(), id.end(), [&](char c) { return alnum(c) || c == '.' || c == '_' || c == ':' || c == '-'; });
}

std::string trim(const std::string &text, const char *set)
{
    const auto a = text.find_first_not_of(set);
    if (a == std::string::npos)
        return {};
    const auto b = text.find_last_not_of(set);
    return text.substr(a, b - a + 1);
}

std::string lower(std::string text)
{
    for (char &c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

std::vector<std::string> splitLines(const std::string &text)
{
    std::vector<std::string> lines;
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t nl = std::min(text.find('\n', at), text.size());
        lines.push_back(text.substr(at, nl - at));
        at = nl + 1;
    }
    return lines;
}

std::string cut(std::string text, std::size_t limit)
{
    if (text.size() <= limit)
        return text;
    text.resize(utf8Boundary(text, limit));
    return text + "\xE2\x80\xA6"; // …
}

namespace {

// The C1 or bidirectional control whose UTF-8 bytes start at `text[at]`: its
// length (0: none there) and `code`, its code point.
std::size_t hiddenAt(std::string_view text, std::size_t at, unsigned &code)
{
    const auto byte = [&](std::size_t i) { return at + i < text.size() ? static_cast<unsigned char>(text[at + i]) : 0u; };
    const unsigned a = byte(0), b = byte(1), c = byte(2);
    if (a == 0xC2 && b >= 0x80 && b <= 0x9F) {
        code = b;
        return 2;
    }
    if (a == 0xD8 && b == 0x9C) {
        code = 0x061C;
        return 2;
    }
    if (a == 0xE2 && ((b == 0x80 && (c == 0x8E || c == 0x8F || (c >= 0xAA && c <= 0xAE))) || (b == 0x81 && c >= 0xA6 && c <= 0xA9))) {
        code = 0x2000 + ((b - 0x80) << 6) + (c - 0x80);
        return 3;
    }
    return 0;
}

} // namespace

std::string dropHidden(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        out += c;
        // Looked for at the end of what is kept, so that taking one out cannot
        // leave another one put together from the bytes around it.
        unsigned code = 0;
        for (const std::size_t length : {std::size_t(2), std::size_t(3)})
            if (out.size() >= length && hiddenAt(out, out.size() - length, code) == length) {
                out.resize(out.size() - length);
                break;
            }
    }
    return out;
}

std::string printableLine(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    char escape[8];
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        unsigned code = 0;
        if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20 || c == 0x7f) {
            std::snprintf(escape, sizeof escape, "\\x%02x", c);
            out += escape;
        } else if (const std::size_t length = hiddenAt(text, i, code)) {
            std::snprintf(escape, sizeof escape, "\\u%04x", code);
            out += escape;
            i += length - 1;
        } else {
            out += static_cast<char>(c);
        }
    }
    return out;
}

std::string oneLine(std::string_view text, std::size_t limit)
{
    const std::string shown = dropHidden(text);
    std::string out;
    bool broke = false; // the space at the end of `out` stands for a line break or tab
    for (const char c : shown) {
        if (c == '\n' || c == '\r' || c == '\t') {
            // Words on two lines must not run together.
            if (out.empty() || out.back() != ' ')
                out += ' ';
            broke = true;
        } else if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7f && !(broke && c == ' ')) {
            out += c;
            broke = false;
        }
    }
    if (out.size() > limit)
        out.resize(utf8Boundary(out, limit));
    return trim(out);
}

bool nestedDeeper(std::string_view text, std::size_t limit)
{
    std::size_t depth = 0;
    bool quoted = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (quoted) {
            if (c == '\\')
                ++i;
            else if (c == '"')
                quoted = false;
        } else if (c == '"') {
            quoted = true;
        } else if (c == '[' || c == '{') {
            if (++depth > limit)
                return true;
        } else if ((c == ']' || c == '}') && depth > 0) {
            --depth;
        }
    }
    return false;
}

std::string str(const json &object, const char *key)
{
    return object.is_object() && object.contains(key) && object[key].is_string() ? object[key].get<std::string>()
                                                                                 : std::string();
}

bool flag(const json &object, const char *key, bool fallback)
{
    return object.is_object() && object.contains(key) && object[key].is_boolean() ? object[key].get<bool>() : fallback;
}

long long integer(const json &object, const char *key, long long fallback)
{
    if (!object.is_object() || !object.contains(key))
        return fallback;
    const json &value = object[key];
    if (value.is_number_integer())
        return value.get<long long>();
    if (value.is_number_float() && value.get<double>() > -9e18 && value.get<double>() < 9e18)
        return static_cast<long long>(value.get<double>());
    return fallback;
}

const json &member(const json &object, const char *key)
{
    static const json none;
    if (!object.is_object())
        return none;
    const auto it = object.find(key);
    return it == object.end() ? none : *it;
}

long long unixTime(const std::string &stamp)
{
    std::tm tm{};
    if (std::sscanf(stamp.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min,
                    &tm.tm_sec) != 6)
        return 0;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    return static_cast<long long>(timegm(&tm));
}

std::optional<std::string> firstString(const json &object, std::initializer_list<const char *> keys)
{
    if (!object.is_object())
        return std::nullopt;
    for (const char *key : keys)
        if (object.contains(key) && object[key].is_string())
            return object[key].get<std::string>();
    return std::nullopt;
}

std::string questionOf(const json &holder)
{
    std::string text;
    if (holder.is_object() && holder.contains("questions") && holder["questions"].is_array())
        for (const auto &question : holder["questions"])
            if (const std::string q = str(question, "question"); !q.empty())
                text += (text.empty() ? "" : "\n") + q;
    return text;
}

long long unixMillis(const std::string &stamp)
{
    const long long seconds = unixTime(stamp);
    if (seconds == 0 || stamp.size() < 19)
        return 0;
    std::size_t at = 19;
    long long millis = 0;
    if (at < stamp.size() && stamp[at] == '.') {
        int scale = 100;
        for (++at; at < stamp.size() && stamp[at] >= '0' && stamp[at] <= '9'; ++at, scale /= 10)
            millis += (stamp[at] - '0') * scale;
    }
    long long offset = 0;
    int hours = 0, minutes = 0, used = 0;
    if (at < stamp.size() && (stamp[at] == '+' || stamp[at] == '-') && std::sscanf(stamp.c_str() + at + 1, "%2d%n", &hours, &used) == 1) {
        const char *rest = stamp.c_str() + at + 1 + used; // ":30", "30" or nothing
        std::sscanf(*rest == ':' ? rest + 1 : rest, "%2d", &minutes);
        offset = (stamp[at] == '+' ? 1 : -1) * (hours * 3600LL + minutes * 60);
    }
    return (seconds - offset) * 1000 + millis;
}

int compareVersions(std::string_view a, std::string_view b)
{
    auto next = [](std::string_view &v) {
        long n = 0;
        std::size_t i = 0;
        while (i < v.size() && v[i] >= '0' && v[i] <= '9' && n < 100000000)
            n = n * 10 + (v[i++] - '0');
        const std::size_t dot = v.find('.');
        v = dot == std::string_view::npos ? std::string_view() : v.substr(dot + 1);
        return n;
    };
    // "0.14.0-alpha.1": the part after the first '-' is a pre-release, which
    // sorts before the same number without it (semver); two of them compare as text.
    auto split = [](std::string_view v, std::string_view &pre) {
        const std::size_t dash = v.find('-');
        pre = dash == std::string_view::npos ? std::string_view() : v.substr(dash + 1);
        return dash == std::string_view::npos ? v : v.substr(0, dash);
    };
    std::string_view preA, preB;
    a = split(a, preA);
    b = split(b, preB);
    while (!a.empty() || !b.empty()) {
        const long x = next(a), y = next(b);
        if (x != y)
            return x < y ? -1 : 1;
    }
    if (preA.empty() != preB.empty())
        return preA.empty() ? 1 : -1;
    return preA < preB ? -1 : preA > preB ? 1 : 0;
}

std::string withFiles(const std::string &text, const std::vector<std::string> &paths)
{
    if (paths.empty())
        return text;
    // Without a text a short lead keeps a path from starting the prompt (a
    // leading / would read as a slash command).
    std::string out = text.empty() ? "Attached:\n" : text + "\n\n";
    for (std::size_t i = 0; i < paths.size(); ++i) {
        const std::string &path = paths[i];
        const bool quote = path.find_first_of(" \t\"'\\") != std::string::npos;
        if (quote) {
            out += '"';
            for (const char c : path) {
                if (c == '"' || c == '\\')
                    out += '\\';
                out += c;
            }
            out += '"';
        } else {
            out += path;
        }
        if (i + 1 < paths.size())
            out += '\n';
    }
    return out;
}

bool isImagePath(const std::string &path)
{
    const auto dot = path.rfind('.');
    if (dot == std::string::npos)
        return false;
    std::string extension = path.substr(dot + 1);
    for (char &c : extension)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return extension == "png" || extension == "jpg" || extension == "jpeg" || extension == "gif" || extension == "webp";
}

} // namespace pvai
