#include "screen.h"
#include "text.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <array>

namespace pvai {

namespace {

// Unicode Emoji_Presentation=Yes ranges, merged and sorted, generated from
// emoji-data.txt of Unicode 18.0.0 (unicode.org/Public/UCD/latest/ucd/emoji).
// Claude Code (Bun.stringWidth) gives exactly these two columns; emoji that
// only have text presentation by default (U+1F399, U+2600, U+1F6E0) take one.
struct Range {
    char32_t first, last;
};
constexpr Range kEmojiPresentation[] = {
    {0x231a, 0x231b},
    {0x23e9, 0x23ec},
    {0x23f0, 0x23f0},
    {0x23f3, 0x23f3},
    {0x25fd, 0x25fe},
    {0x2614, 0x2615},
    {0x2648, 0x2653},
    {0x267f, 0x267f},
    {0x2693, 0x2693},
    {0x26a1, 0x26a1},
    {0x26aa, 0x26ab},
    {0x26bd, 0x26be},
    {0x26c4, 0x26c5},
    {0x26ce, 0x26ce},
    {0x26d4, 0x26d4},
    {0x26ea, 0x26ea},
    {0x26f2, 0x26f3},
    {0x26f5, 0x26f5},
    {0x26fa, 0x26fa},
    {0x26fd, 0x26fd},
    {0x2705, 0x2705},
    {0x270a, 0x270b},
    {0x2728, 0x2728},
    {0x274c, 0x274c},
    {0x274e, 0x274e},
    {0x2753, 0x2755},
    {0x2757, 0x2757},
    {0x2795, 0x2797},
    {0x27b0, 0x27b0},
    {0x27bf, 0x27bf},
    {0x2b1b, 0x2b1c},
    {0x2b50, 0x2b50},
    {0x2b55, 0x2b55},
    {0x1f004, 0x1f004},
    {0x1f0cf, 0x1f0cf},
    {0x1f18e, 0x1f18e},
    {0x1f191, 0x1f19a},
    {0x1f1e6, 0x1f1ff},
    {0x1f201, 0x1f201},
    {0x1f21a, 0x1f21a},
    {0x1f22f, 0x1f22f},
    {0x1f232, 0x1f236},
    {0x1f238, 0x1f23a},
    {0x1f250, 0x1f251},
    {0x1f300, 0x1f320},
    {0x1f32d, 0x1f335},
    {0x1f337, 0x1f37c},
    {0x1f37e, 0x1f393},
    {0x1f3a0, 0x1f3ca},
    {0x1f3cf, 0x1f3d3},
    {0x1f3e0, 0x1f3f0},
    {0x1f3f4, 0x1f3f4},
    {0x1f3f8, 0x1f43e},
    {0x1f440, 0x1f440},
    {0x1f442, 0x1f4fc},
    {0x1f4ff, 0x1f53d},
    {0x1f54b, 0x1f54e},
    {0x1f550, 0x1f567},
    {0x1f57a, 0x1f57a},
    {0x1f595, 0x1f596},
    {0x1f5a4, 0x1f5a4},
    {0x1f5fb, 0x1f64f},
    {0x1f680, 0x1f6c5},
    {0x1f6cc, 0x1f6cc},
    {0x1f6d0, 0x1f6d2},
    {0x1f6d5, 0x1f6d9},
    {0x1f6dc, 0x1f6df},
    {0x1f6eb, 0x1f6ec},
    {0x1f6f4, 0x1f6fc},
    {0x1f7e0, 0x1f7eb},
    {0x1f7f0, 0x1f7f0},
    {0x1f90c, 0x1f93a},
    {0x1f93c, 0x1f945},
    {0x1f947, 0x1f9ff},
    {0x1fa70, 0x1fa7c},
    {0x1fa80, 0x1fac6},
    {0x1fac8, 0x1fac8},
    {0x1facc, 0x1fadd},
    {0x1fadf, 0x1faeb},
    {0x1faef, 0x1fafa},
};

bool emojiPresentation(char32_t cp)
{
    std::size_t lo = 0, hi = std::size(kEmojiPresentation);
    while (lo < hi) {
        const std::size_t mid = (lo + hi) / 2;
        if (cp < kEmojiPresentation[mid].first)
            hi = mid;
        else if (cp > kEmojiPresentation[mid].last)
            lo = mid + 1;
        else
            return true;
    }
    return false;
}

// Columns a character takes: 0 for combining marks and joiners, 2 for wide
// East Asian characters and emoji with Emoji_Presentation, 1 otherwise. An
// approximation of wcwidth that is good enough to keep the columns of a
// dialog in place.
int width(char32_t cp)
{
    if ((cp >= 0x300 && cp <= 0x36f) || cp == 0x200b || cp == 0x200c || cp == 0x200d || (cp >= 0xfe00 && cp <= 0xfe0f)
        || (cp >= 0x1f3fb && cp <= 0x1f3ff) || (cp >= 0xe0020 && cp <= 0xe007f) || (cp >= 0x483 && cp <= 0x489)
        || (cp >= 0x1ab0 && cp <= 0x1aff) || (cp >= 0x1dc0 && cp <= 0x1dff) || (cp >= 0x20d0 && cp <= 0x20ff)
        || (cp >= 0xfe20 && cp <= 0xfe2f))
        return 0;
    if ((cp >= 0x1100 && cp <= 0x115f) || (cp >= 0x2e80 && cp <= 0xa4cf && cp != 0x303f) || (cp >= 0xac00 && cp <= 0xd7a3)
        || (cp >= 0xf900 && cp <= 0xfaff) || (cp >= 0xfe30 && cp <= 0xfe4f) || (cp >= 0xff00 && cp <= 0xff60)
        || (cp >= 0xffe0 && cp <= 0xffe6) || (cp >= 0x20000 && cp <= 0x3fffd) || emojiPresentation(cp))
        return 2;
    return 1;
}

bool regionalIndicator(char32_t cp)
{
    return cp >= 0x1f1e6 && cp <= 0x1f1ff;
}

char32_t decode(const std::string &s)
{
    const unsigned char b = static_cast<unsigned char>(s[0]);
    char32_t cp = s.size() == 1 ? b : s.size() == 2 ? b & 0x1f : s.size() == 3 ? b & 0x0f : b & 0x07;
    for (std::size_t i = 1; i < s.size(); ++i)
        cp = (cp << 6) | (static_cast<unsigned char>(s[i]) & 0x3f);
    return cp;
}

// A box-drawing character that runs horizontally: "─", "━", "┄"-"┋", "╌"-"╏"
// is excluded below because ╎ ╏ are vertical, "═", and the block rules "▔" "▁".
bool horizontalRuleChar(char32_t cp)
{
    return cp == 0x2500 || cp == 0x2501 || (cp >= 0x2504 && cp <= 0x2505) || (cp >= 0x2508 && cp <= 0x2509)
        || cp == 0x254c || cp == 0x254d || cp == 0x2550 || cp == 0x2594 || cp == 0x2581;
}

bool verticalBarChar(char32_t cp)
{
    return cp == 0x2502 || cp == 0x2503 || cp == 0x2506 || cp == 0x2507 || cp == 0x250a || cp == 0x250b || cp == 0x254e
        || cp == 0x254f || cp == 0x2551;
}

// A row that is only a rule or a box edge: "────", "▔▔▔▔", "╭───╮", "╰───╯".
// It needs at least one horizontal stroke and no vertical bar: the blank
// padded rows of a side-bordered dialog ("│      │") are not rules.
bool isRule(const std::string &row)
{
    const std::string t = trim(row, " ");
    if (t.empty())
        return false;
    bool horizontal = false;
    for (std::size_t i = 0; i < t.size();) {
        const unsigned char b = static_cast<unsigned char>(t[i]);
        const std::size_t n = b < 0x80 ? 1 : b < 0xe0 ? 2 : b < 0xf0 ? 3 : 4;
        const char32_t cp = decode(t.substr(i, n));
        if (verticalBarChar(cp))
            return false;
        if (horizontalRuleChar(cp))
            horizontal = true;
        else if (!(cp >= 0x2500 && cp <= 0x259f) && cp != ' ' && cp != '-' && cp != '=')
            return false;
        i += n;
    }
    return horizontal;
}

// Leading and trailing box edges ("│ text │") off a row; its indent stays.
std::string unbox(std::string row)
{
    static const std::string bar = "\xE2\x94\x82"; // │
    if (const auto from = row.find_first_not_of(' '); from != std::string::npos && row.compare(from, bar.size(), bar) == 0)
        row.replace(from, bar.size(), " ");
    if (row.size() >= bar.size() && row.compare(row.size() - bar.size(), bar.size(), bar) == 0)
        row.resize(row.size() - bar.size());
    const auto end = row.find_last_not_of(' ');
    return end == std::string::npos ? std::string() : row.substr(0, end + 1);
}

// Lines collected bottom up, as text top down: blank lines at the ends
// dropped, the indent all lines share removed (options keep theirs), cut
// to 2000 bytes.
std::string joinLines(std::vector<std::string> lines)
{
    while (!lines.empty() && lines.back().empty())
        lines.pop_back();
    while (!lines.empty() && lines.front().empty())
        lines.erase(lines.begin());
    std::size_t indent = std::string::npos;
    for (const auto &line : lines)
        if (!line.empty())
            indent = std::min(indent, line.find_first_not_of(' '));
    std::string out;
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        if (!out.empty())
            out += "\n";
        out += it->empty() ? *it : it->substr(indent);
    }
    if (out.size() > 2000) {
        out.resize(utf8Boundary(out, 2000));
    }
    return out;
}

} // namespace

void Screen::resize(int rows, int cols)
{
    rows_ = std::max(rows, 1);
    cols_ = std::max(cols, 2);
    main_.assign(rows_, std::vector<std::string>(cols_));
    alt_ = main_;
    r_ = c_ = savedR_ = savedC_ = 0;
    top_ = 0;
    bottom_ = rows_ - 1;
    wrapPending_ = false;
    lastR_ = lastC_ = -1;
    joinNext_ = riOpen_ = false;
    sync_ = false;
}

std::string Screen::row(int r) const
{
    if (r < 0 || r >= rows_)
        return {};
    std::string out;
    for (const auto &cell : grid()[r])
        out += cell.empty() ? " " : cell == "\x01" ? "" : cell; // \x01: the right half of a wide character
    const auto end = out.find_last_not_of(' ');
    return end == std::string::npos ? std::string() : out.substr(0, end + 1);
}

void Screen::eraseCells(int r, int from, int to)
{
    auto &line = grid()[r];
    for (int c = std::max(from, 0); c < std::min(to, cols_); ++c)
        line[c].clear();
}

void Screen::scrollUp(int top, int bottom, int n)
{
    auto &g = grid();
    for (int i = 0; i < n; ++i) {
        g.erase(g.begin() + top);
        g.insert(g.begin() + bottom, std::vector<std::string>(cols_));
    }
}

void Screen::scrollDown(int top, int bottom, int n)
{
    auto &g = grid();
    for (int i = 0; i < n; ++i) {
        g.erase(g.begin() + bottom);
        g.insert(g.begin() + top, std::vector<std::string>(cols_));
    }
}

void Screen::lineFeed()
{
    wrapPending_ = false;
    if (r_ == bottom_)
        scrollUp(top_, bottom_, 1);
    else if (r_ < rows_ - 1)
        ++r_;
}

void Screen::put(const std::string &ch, int w)
{
    // Claude Code counts a joined sequence as one character of its first
    // width: a family (emoji, joiner, emoji, ...) is two columns, a flag (two
    // regional indicators) is two, not four.
    if (w > 0 && lastR_ >= 0 && (joinNext_ || (riOpen_ && regionalIndicator(decode(ch))))) {
        grid()[lastR_][lastC_] += ch;
        joinNext_ = riOpen_ = false;
        return;
    }
    joinNext_ = riOpen_ = false;
    if (w == 0) {
        if (lastR_ < 0)
            return;
        joinNext_ = ch == "\xE2\x80\x8D"; // zero width joiner
        auto &cell = grid()[lastR_][lastC_];
        // Variation selector 16 makes a text-style symbol two columns wide,
        // as Claude Code draws it.
        if (ch == "\xEF\xB8\x8F" && lastR_ == r_ && c_ == lastC_ + 1 && c_ + 1 < cols_ && !wrapPending_
            && (grid()[r_][c_].empty() || grid()[r_][c_] == " ")) {
            grid()[r_][c_] = "\x01";
            ++c_;
        }
        cell += ch;
        return;
    }
    if (wrapPending_ || c_ + w > cols_) {
        c_ = 0;
        lineFeed();
    }
    auto &line = grid()[r_];
    line[c_] = ch;
    lastR_ = r_;
    lastC_ = c_;
    riOpen_ = regionalIndicator(decode(ch));
    if (w == 2 && c_ + 1 < cols_)
        line[c_ + 1] = "\x01";
    c_ += w;
    if (c_ >= cols_) {
        c_ = cols_ - 1;
        wrapPending_ = true;
    }
}

int Screen::param(std::size_t i, int fallback) const
{
    std::size_t start = 0;
    for (std::size_t k = 0; k < i; ++k) {
        start = params_.find(';', start);
        if (start == std::string::npos)
            return fallback;
        ++start;
    }
    const std::size_t end = params_.find(';', start);
    const std::string p = params_.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (p.empty() || p.find_first_not_of("0123456789") != std::string::npos)
        return fallback;
    return std::min(std::stoi(p.substr(0, 6)), 100000);
}

void Screen::csi(char final)
{
    const int n = std::max(param(0, 1), 1);
    auto clampCursor = [&] {
        r_ = std::clamp(r_, 0, rows_ - 1);
        c_ = std::clamp(c_, 0, cols_ - 1);
        wrapPending_ = false;
    };
    if (private_) {
        if (final == 'h' || final == 'l') {
            const int mode = param(0, 0);
            if (mode == 2026)
                sync_ = final == 'h';
            if (mode == 1049 || mode == 1047 || mode == 47) {
                const bool on = final == 'h';
                if (on && !alternate_) {
                    savedR_ = r_;
                    savedC_ = c_;
                    alt_.assign(rows_, std::vector<std::string>(cols_));
                } else if (!on && alternate_) {
                    r_ = savedR_;
                    c_ = savedC_;
                }
                alternate_ = on;
                lastR_ = -1;
            }
        }
        return;
    }
    switch (final) {
    case 'A': r_ -= n; clampCursor(); break;
    case 'B': case 'e': r_ += n; clampCursor(); break;
    case 'C': case 'a': c_ += n; clampCursor(); break;
    case 'D': c_ -= n; clampCursor(); break;
    case 'E': r_ += n; c_ = 0; clampCursor(); break;
    case 'F': r_ -= n; c_ = 0; clampCursor(); break;
    case 'G': case '`': c_ = n - 1; clampCursor(); break;
    case 'd': r_ = n - 1; clampCursor(); break;
    case 'H': case 'f':
        r_ = std::max(param(0, 1), 1) - 1;
        c_ = std::max(param(1, 1), 1) - 1;
        clampCursor();
        break;
    case 'J': {
        const int mode = param(0, 0);
        if (mode == 0) {
            eraseCells(r_, c_, cols_);
            for (int r = r_ + 1; r < rows_; ++r)
                eraseCells(r, 0, cols_);
        } else if (mode == 1) {
            for (int r = 0; r < r_; ++r)
                eraseCells(r, 0, cols_);
            eraseCells(r_, 0, c_ + 1);
        } else {
            for (int r = 0; r < rows_; ++r)
                eraseCells(r, 0, cols_);
        }
        break;
    }
    case 'K': {
        const int mode = param(0, 0);
        eraseCells(r_, mode == 0 ? c_ : 0, mode == 1 ? c_ + 1 : cols_);
        break;
    }
    case 'X': eraseCells(r_, c_, c_ + n); break;
    case '@': {
        auto &line = grid()[r_];
        for (int i = 0; i < n && c_ < cols_; ++i) {
            line.insert(line.begin() + c_, std::string());
            line.pop_back();
        }
        break;
    }
    case 'P': {
        auto &line = grid()[r_];
        for (int i = 0; i < n && c_ < cols_; ++i) {
            line.erase(line.begin() + c_);
            line.emplace_back();
        }
        break;
    }
    case 'L': if (r_ >= top_ && r_ <= bottom_) scrollDown(r_, bottom_, std::min(n, bottom_ - r_ + 1)); break;
    case 'M': if (r_ >= top_ && r_ <= bottom_) scrollUp(r_, bottom_, std::min(n, bottom_ - r_ + 1)); break;
    case 'S': scrollUp(top_, bottom_, std::min(n, bottom_ - top_ + 1)); break;
    case 'T': scrollDown(top_, bottom_, std::min(n, bottom_ - top_ + 1)); break;
    case 'r': {
        const int top = std::max(param(0, 1), 1) - 1, bottom = std::min(param(1, rows_), rows_) - 1;
        if (top < bottom) {
            top_ = top;
            bottom_ = bottom;
        }
        r_ = c_ = 0;
        wrapPending_ = false;
        break;
    }
    case 's': savedR_ = r_; savedC_ = c_; break;
    case 'u': r_ = savedR_; c_ = savedC_; clampCursor(); break;
    default: break; // m (colours) and the rest change no text
    }
}

void Screen::feed(const char *data, std::size_t n)
{
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned char b = static_cast<unsigned char>(data[i]);
        switch (state_) {
        case State::Text:
            if (utf8Need_ > 0) {
                if ((b & 0xc0) == 0x80) {
                    utf8_ += static_cast<char>(b);
                    if (--utf8Need_ == 0)
                        put(utf8_, width(decode(utf8_)));
                    break;
                }
                utf8Need_ = 0; // a broken sequence: drop it, read this byte afresh
            }
            if (b < 0x20)
                joinNext_ = riOpen_ = false;
            if (b == 0x1b) {
                state_ = State::Escape;
            } else if (b == '\r') {
                c_ = 0;
                wrapPending_ = false;
            } else if (b == '\n' || b == 0x0b || b == 0x0c) {
                lineFeed();
            } else if (b == '\b') {
                if (c_ > 0)
                    --c_;
                wrapPending_ = false;
            } else if (b == '\t') {
                c_ = std::min((c_ / 8 + 1) * 8, cols_ - 1);
            } else if (b >= 0x20 && b < 0x7f) {
                put(std::string(1, static_cast<char>(b)), 1);
            } else if (b >= 0xc0 && b < 0xf8) {
                utf8_ = std::string(1, static_cast<char>(b));
                utf8Need_ = b < 0xe0 ? 1 : b < 0xf0 ? 2 : 3;
            }
            break;
        case State::Escape:
            state_ = State::Text;
            if (b == '[') {
                state_ = State::Csi;
                params_.clear();
                private_ = false;
            } else if (b == ']') {
                state_ = State::Osc;
            } else if (b == 'P' || b == '_' || b == '^' || b == 'X') {
                state_ = State::String;
            } else if (b == '(' || b == ')' || b == '*' || b == '+' || b == '#' || b == '%') {
                state_ = State::EscapeSkip;
            } else if (b == '7') {
                savedR_ = r_;
                savedC_ = c_;
            } else if (b == '8') {
                r_ = savedR_;
                c_ = savedC_;
                wrapPending_ = false;
            } else if (b == 'D') {
                lineFeed();
            } else if (b == 'E') {
                c_ = 0;
                lineFeed();
            } else if (b == 'M') {
                wrapPending_ = false;
                if (r_ == top_)
                    scrollDown(top_, bottom_, 1);
                else if (r_ > 0)
                    --r_;
            } else if (b == 'c') {
                reset();
            }
            break;
        case State::EscapeSkip:
            state_ = State::Text;
            break;
        case State::Csi:
            if (b >= 0x40 && b <= 0x7e) {
                state_ = State::Text;
                csi(static_cast<char>(b));
            } else if (b == '?' || b == '>' || b == '<' || b == '=') {
                private_ = true;
            } else if (b == 0x1b) {
                state_ = State::Escape;
            } else if (params_.size() < 64) {
                params_ += static_cast<char>(b);
            }
            break;
        case State::Osc:
        case State::String:
            if (b == 0x07)
                state_ = State::Text;
            else if (b == 0x1b)
                state_ = State::OscEscape;
            break;
        case State::OscEscape:
            state_ = b == '\\' ? State::Text : State::Osc;
            break;
        }
    }
}

namespace {

const std::array<const char *, 4> kSurveyQuestions = {
    "How is Claude doing this session?", "How was Claude's recollection?", "How well did Claude use its memory?",
    "Can Anthropic look at your session transcript",
};

// One option as Claude Code draws it: "1: Bad", "y: Yes", at the start of a
// row or after a space.
bool optionAt(const std::string &s, std::size_t i)
{
    return i + 2 < s.size() && std::isalnum(static_cast<unsigned char>(s[i])) && s[i + 1] == ':' && s[i + 2] == ' '
        && (i == 0 || s[i - 1] == ' ');
}

bool optionsRow(const std::string &row)
{
    const std::string t = trim(row, " ");
    return !t.empty() && optionAt(t, 0);
}

// The survey standing directly above the prompt box whose top rule is row
// `top`: the question, then (maybe) its link, then the options; nothing else
// between it and the rule. Question and options as one text.
std::string surveyAbove(const Screen &screen, int top)
{
    int question = -1;
    for (int r = top - 1; r >= 0 && top - r <= 7; --r) {
        const std::string row = screen.row(r);
        for (const char *q : kSurveyQuestions)
            if (row.find(q) != std::string::npos)
                question = r;
        if (question >= 0)
            break;
    }
    if (question < 0)
        return {};
    std::vector<std::string> down{unbox(screen.row(question))}; // top down
    bool options = false, body = false;
    int wrapped = 0;
    // The question may wrap onto a second row; after that only the link and
    // option rows (which may wrap too) follow.
    for (int r = question + 1; r < top; ++r) {
        const std::string row = screen.row(r);
        if (trim(row, " ").empty())
            continue;
        if (row.find("code.claude.com") != std::string::npos) {
            body = true;
        } else if (optionsRow(row)) {
            body = options = true;
            down.push_back(unbox(row));
        } else if (body || ++wrapped > 1) {
            return {};
        } else {
            down.push_back(unbox(row));
        }
    }
    if (!options)
        return {};
    return joinLines(std::vector<std::string>(down.rbegin(), down.rend()));
}


// The mark of the prompt box and of a focused select row: ❯.
const std::string kPromptMark = "\xE2\x9D\xAF";

} // namespace

std::size_t pointerLen(const std::string &row, std::size_t from)
{
    if (row.compare(from, kPromptMark.size(), kPromptMark) == 0)
        return kPromptMark.size();
    if (row.compare(from, 2, "> ") == 0 || row.compare(from, 3, ">\xC2\xA0") == 0)
        return 1;
    return 0;
}

std::string lowerLetters(const std::string &text)
{
    std::string out;
    for (const char c : text)
        if (std::isalpha(static_cast<unsigned char>(c)))
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

namespace {

// Claude Code draws a no-break space after the mark: `text` with each as a space.
std::string spaceNbsp(std::string text)
{
    for (std::size_t at; (at = text.find("\xC2\xA0")) != std::string::npos;)
        text.replace(at, 2, " ");
    return text;
}

const std::array<const char *, 8> kFooters = {
    "Enter to confirm", "Enter to continue", "Enter to select", "Enter to submit",
    "Esc to cancel",    "Esc to exit",       "Esc to go back",  "Esc to close",
};

bool footerRow(const std::string &row)
{
    for (const char *marker : kFooters)
        if (row.find(marker) != std::string::npos)
            return true;
    // By structure, for wordings not listed: a hint line that names a key and
    // what it does ("Enter to ...", "Esc to ...", "... to confirm").
    for (const char *marker : {"Enter to ", "Esc to ", "esc to ", "enter to ", " to confirm", " to cancel", " to select", " to go back"})
        if (row.find(marker) != std::string::npos)
            return true;
    return false;
}

// One row of a numbered list as Claude Code's select draws it: "1. Yes", the
// focused one behind a "❯". `id` is the number (one or two digits, each a key
// of its own), `label` the rest.
bool numberedRow(const std::string &row, std::string *id = nullptr, std::string *label = nullptr)
{
    std::string t = trim(row, " ");
    if (const std::size_t mark = pointerLen(t); mark > 0)
        t = trim(t.substr(mark), " ");
    std::size_t digits = 0;
    while (digits < t.size() && digits < 3 && std::isdigit(static_cast<unsigned char>(t[digits])))
        ++digits;
    if (digits == 0 || digits > 2 || t.size() < digits + 3 || t[digits] != '.' || t[digits + 1] != ' ')
        return false;
    if (id)
        *id = t.substr(0, digits);
    if (label)
        *label = trim(t.substr(digits + 2), " ");
    return true;
}

// An option's row remainder split as Claude Code's pickers draw it: name,
// an optional check mark, then a description after a run of two or more
// spaces. Rows without such a run keep the whole remainder as the label.
void splitOption(const std::string &rest, std::string &label, std::string &description, bool &selected)
{
    std::string head = rest;
    description.clear();
    if (const std::size_t gap = rest.find("  "); gap != std::string::npos) {
        head = rest.substr(0, gap);
        description = trim(rest.substr(gap), " ");
    }
    selected = false;
    for (const char *mark : {"\xE2\x9C\x94", "\xE2\x9C\x93"}) {
        const std::size_t n = std::strlen(mark);
        const std::string t = trim(head, " ");
        if (t.size() >= n && t.compare(t.size() - n, n, mark) == 0) {
            head = t.substr(0, t.size() - n);
            selected = true;
            break;
        }
    }
    label = trim(head, " ");
}

// A dialog's rows from `footer` upwards to the rule or box edge above it
// (not past row `bottom`), at most 30, bottom up as screenDialog joins them.
// `borderTitle`: a title may sit in the dialog's top border. numbered: how
// many rows are numbered options.
struct Collected {
    std::vector<std::string> lines;
    int numbered = 0;
};

Collected collectUp(const Screen &screen, int footer, int bottom, bool borderTitle)
{
    Collected out;
    int blanks = 0;
    for (int r = footer; r > bottom && footer - r < 30; --r) {
        const std::string row = screen.row(r);
        if (isRule(row)) {
            if (r != footer && !out.lines.empty())
                break;
            continue;
        }
        std::string text = unbox(row);
        if (borderTitle) {
            const auto from = text.find_first_not_of(" \xE2\x94\x80");
            if (from != std::string::npos && text.compare(0, 3, "\xE2\x94\x80") == 0)
                text = std::string(" ") + text.substr(from);
        }
        if (text.empty()) {
            if (++blanks >= 3)
                break;
            if (!out.lines.empty() && !out.lines.back().empty())
                out.lines.push_back({});
            continue;
        }
        blanks = 0;
        out.numbered += numberedRow(text) ? 1 : 0;
        out.lines.push_back(text);
    }
    return out;
}

// An ask drawn under the prompt box, which stays (Claude Code's offers and
// consent questions: "Teach auto mode about your environment?" with
// "1. Yes / 2. Not now / 3. Don't show again", then "Enter to confirm · Esc
// to cancel"): its select takes Return and the digits, so what is typed for
// the box would answer it. Numbered options and a footer in the last two
// lines with text, nothing but the dialog's own rows between the box's
// bottom rule and them. A menu under the box has neither.
std::string askBelow(const Screen &screen, int top)
{
    int bottom = -1;
    for (int r = top + 1; r < screen.rows() && bottom < 0; ++r)
        if (isRule(screen.row(r)))
            bottom = r;
    if (bottom < 0)
        return {};
    int footer = -1, seen = 0;
    for (int r = screen.rows() - 1; r > bottom && seen < 2 && footer < 0; --r) {
        const std::string row = screen.row(r);
        if (trim(row, " ").empty())
            continue;
        ++seen;
        if (footerRow(row))
            footer = r;
    }
    if (footer < 0)
        return {};
    const auto [lines, numbered] = collectUp(screen, footer, bottom, true);
    return numbered >= 2 ? joinLines(lines) : std::string();
}

// A select list drawn ABOVE a prompt box that stays visible (Claude Code
// 2.1.337 at the end of a turn: "Teach auto mode ..." with the empty box
// still under it): the list has the input focus and takes every paste.
// An open selection list is two or more numbered rows, one behind the
// pointer ("\xE2\x9D\xAF" or ">" on Windows), and a footer row ("Enter to
// confirm ...") as the nearest text above the box's top rule `top`.
std::string askAbove(const Screen &screen, int top)
{
    int footer = -1;
    for (int r = top - 1; r >= 0 && footer < 0; --r) {
        const std::string row = screen.row(r);
        if (trim(row, " \xC2\xA0").empty())
            continue;
        if (!footerRow(row))
            return {};
        footer = r;
    }
    if (footer < 0)
        return {};
    const auto [lines, numbered] = collectUp(screen, footer, -1, true);
    if (numbered < 2)
        return {};
    bool pointer = false;
    for (const auto &line : lines) {
        const std::string t = trim(line, " ");
        pointer = pointer || (pointerLen(t) > 0 && numberedRow(line));
    }
    return pointer ? joinLines(lines) : std::string();
}

} // namespace

namespace {

// The text of an option row of the add-dir dialog, numbered ("1. Yes, add it",
// Claude Code before 2.1.333) or not ("Yes, add it", since 2.1.333, where
// "No" comes first and stands preselected): after the pointer and the
// indentation it starts with the word "Yes" or "No".
bool dialogOption(const std::string &row, std::string &label)
{
    if (numberedRow(row, nullptr, &label))
        return label.compare(0, 3, "Yes") == 0 || label.compare(0, 2, "No") == 0;
    std::string t = trim(row, " ");
    if (const std::size_t mark = pointerLen(t); mark > 0)
        t = trim(t.substr(mark), " ");
    t = trim(t, "\xC2\xA0 ");
    for (const char *word : {"Yes", "No"}) {
        const std::size_t n = std::strlen(word);
        if (t.compare(0, n, word) == 0 && (t.size() == n || !std::isalpha(static_cast<unsigned char>(t[n])))) {
            label = t;
            return true;
        }
    }
    return false;
}

// The option rows of an unnumbered dialog (Claude Code 2.1.333 and later): the
// last run of consecutive Yes/No rows with at least two; `labels` are their
// texts, `cursor` the index of the one behind the pointer (-1: none).
std::vector<std::string> unnumberedRows(const std::string &text, int &cursor)
{
    std::vector<std::string> best, run;
    int bestCursor = -1, runCursor = -1;
    auto close = [&] {
        if (run.size() >= 2) {
            best = run;
            bestCursor = runCursor;
        }
        run.clear();
        runCursor = -1;
    };
    std::size_t from = 0;
    while (from <= text.size()) {
        std::size_t end = text.find('\n', from);
        if (end == std::string::npos)
            end = text.size();
        const std::string row = text.substr(from, end - from);
        from = end + 1;
        if (std::string label; dialogOption(row, label) && !numberedRow(row)) {
            if (pointerLen(trim(row, " ")) > 0)
                runCursor = static_cast<int>(run.size());
            run.push_back(label);
        } else
            close();
        if (end == text.size())
            break;
    }
    close();
    cursor = bestCursor;
    return best;
}

} // namespace

std::vector<ScreenOption> screenOptions(const std::string &text)
{
    std::vector<ScreenOption> out;
    bool survey = false;
    for (const char *q : kSurveyQuestions)
        survey = survey || text.find(q) != std::string::npos;
    if (!survey) {
        std::size_t from = 0;
        while (from < text.size()) {
            std::size_t end = text.find('\n', from);
            if (end == std::string::npos)
                end = text.size();
            if (std::string id, rest; numberedRow(text.substr(from, end - from), &id, &rest)) {
                ScreenOption option;
                option.id = id;
                option.cursor = pointerLen(trim(text.substr(from, end - from), " ")) > 0;
                splitOption(rest, option.label, option.description, option.selected);
                out.push_back(std::move(option));
            }
            from = end + 1;
        }
        if (out.size() < 2) {
            out.clear();
            int cursor = -1;
            const auto rows = unnumberedRows(text, cursor);
            for (std::size_t i = 0; i < rows.size(); ++i) {
                ScreenOption option;
                option.id = std::to_string(i + 1);
                option.cursor = static_cast<int>(i) == cursor;
                splitOption(rows[i], option.label, option.description, option.selected);
                out.push_back(std::move(option));
            }
        }
        return out;
    }
    std::size_t line = 0;
    while (line < text.size()) {
        std::size_t end = text.find('\n', line);
        if (end == std::string::npos)
            end = text.size();
        const std::string row = trim(text.substr(line, end - line), " ");
        line = end + 1;
        if (!optionsRow(row))
            continue;
        std::vector<std::size_t> starts;
        for (std::size_t i = 0; i < row.size(); ++i)
            if (optionAt(row, i))
                starts.push_back(i);
        for (std::size_t k = 0; k < starts.size(); ++k) {
            const std::size_t to = k + 1 < starts.size() ? starts[k + 1] : row.size();
            out.push_back({row.substr(starts[k], 1), trim(row.substr(starts[k] + 3, to - starts[k] - 3), " "), "", false, false});
        }
    }
    return out;
}

bool screenUnnumbered(const std::string &text)
{
    int cursor = -1;
    return !unnumberedRows(text, cursor).empty();
}

std::optional<std::vector<std::string>> screenMoveTo(const std::string &text, const std::string &id)
{
    std::vector<std::string> ids;
    int cursor = -1, target = -1;
    std::size_t from = 0;
    while (from < text.size()) {
        std::size_t end = text.find('\n', from);
        if (end == std::string::npos)
            end = text.size();
        const std::string row = text.substr(from, end - from);
        from = end + 1;
        std::string rowId;
        if (!numberedRow(row, &rowId))
            continue;
        const std::string t = trim(row, " ");
        if (pointerLen(t) > 0)
            cursor = static_cast<int>(ids.size());
        if (rowId == id)
            target = static_cast<int>(ids.size());
        ids.push_back(rowId);
    }
    if (ids.empty()) {
        // Unnumbered options: the ids are their positions, 1 up.
        const auto rows = unnumberedRows(text, cursor);
        if (cursor >= 0 && std::isdigit(static_cast<unsigned char>(id[0])) && id.size() <= 2)
            target = std::atoi(id.c_str()) - 1;
        if (target >= static_cast<int>(rows.size()))
            target = -1;
    }
    if (cursor < 0 || target < 0)
        return std::nullopt;
    std::vector<std::string> keys(static_cast<std::size_t>(std::abs(target - cursor)), target > cursor ? "down" : "up");
    keys.push_back("enter");
    return keys;
}

std::vector<std::pair<std::string, std::string>> surveyOptions(const std::string &text)
{
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto &option : screenOptions(text))
        out.push_back({option.id, option.label});
    return out;
}

AddDirAction addDirAction(const Screen &screen, const std::string &dir)
{
    const std::string want = lowerLetters(dir);
    std::string all;
    int yesRow = -1;
    for (int r = 0; r < screen.rows(); ++r) {
        const std::string row = screen.row(r);
        all += lowerLetters(row);
        // Only rows below the "Adding a new directory" head are options.
        if (all.find("addinganewdirectory") != std::string::npos)
            if (std::string label; dialogOption(row, label) && label.compare(0, 3, "Yes") == 0)
                yesRow = r;
    }
    static const std::string head = "addinganewdirectory", repo = "partoftherepository";
    const auto at = all.find(head);
    if (want.empty() || at == std::string::npos)
        return AddDirAction::Gone;
    // Only the exact inbox path counts; the words after it are ignored (they
    // change with Claude Code's versions).
    if (all.compare(at + head.size(), want.size(), want) != 0)
        return AddDirAction::Gone;
    // The variant that says the directory is part of a repository would
    // trust the whole repository: never answered by pvai (Gone), the owner
    // sees it as a screen dialog.
    if (all.find(repo, at + head.size()) != std::string::npos)
        return AddDirAction::Gone;
    if (yesRow >= 0) {
        const std::string row = screen.row(yesRow);
        const auto from = row.find_first_not_of(' ');
        if (from != std::string::npos && pointerLen(row, from) > 0)
            return AddDirAction::Enter;
    }
    return AddDirAction::Down;
}

std::string screenDialog(const Screen &screen)
{
    // A dialog always takes the prompt box's place: while the box shows,
    // whatever stands above it is conversation (and a slash or @ menu
    // stands below it), never a dialog.
    int top = -1;
    if (std::string box; promptBox(screen, box, nullptr, &top)) {
        // ... except Claude Code's session surveys, drawn above the box, and
        // its asks, drawn under it.
        if (std::string survey = surveyAbove(screen, top); !survey.empty())
            return survey;
        if (std::string ask = askAbove(screen, top); !ask.empty())
            return ask;
        return askBelow(screen, top);
    }
    // The footer is one of the last two lines with text: further up it is
    // something said in the conversation.
    // A panel taller than the screen (/usage at 40 rows) shows no footer,
    // only its scroll mark alone in the last line: it ends there.
    int footer = -1, seen = 0;
    for (int r = screen.rows() - 1; r >= 0 && seen < 2 && footer < 0; --r) {
        const std::string row = screen.row(r);
        if (trim(row, " ").empty())
            continue;
        if (++seen == 1 && trim(row, " ") == "\xE2\x86\x93") { // ↓
            footer = r - 1;
            break;
        }
        if (footerRow(row))
            footer = r;
    }
    if (footer < 0) {
        // No footer line either: a list with the selection arrow on a
        // numbered row, in the last rows, is a dialog all the same.
        for (int r = screen.rows() - 1, seen2 = 0; r >= 0 && seen2 < 12; --r) {
            const std::string row = screen.row(r);
            if (trim(row, " ").empty())
                continue;
            ++seen2;
            const std::string t = trim(row, " ");
            if (pointerLen(t) > 0 && numberedRow(row)) {
                footer = screen.rows() - 1;
                while (footer > r && trim(screen.row(footer), " ").empty())
                    --footer;
                break;
            }
        }
    }
    if (footer < 0)
        return {};
    // Upwards to the rule or box edge above the dialog, at most 30 lines.
    const std::vector<std::string> lines = collectUp(screen, footer, -1, false).lines;
    // The usage-limit notice in Claude Code's conversation is no dialog: its
    // line about /upgrade or /usage-credits stays with the history. (A folded
    // "… N more lines" alone can be a real dialog's preview, so it counts.)
    for (const auto &line : lines)
        if (line.find("/upgrade or /usage-credits") != std::string::npos)
            return {};
    return joinLines(lines);
}

bool promptBox(const Screen &screen, std::string &text, bool *shell, int *topRule, int *bottomRule)
{
    // A box taller than 16 rows is a long prompt wrapped: every row after
    // the first is indented text (a rule far up with a ❯ line under it is
    // an old prompt in the conversation).
    auto wrapped = [&](int top, int bottom) {
        for (int k = top + 2; k < bottom; ++k) {
            const std::string row = screen.row(k);
            // (an empty line inside the paste is a blank row)
            if (!trim(row, " ").empty() && row.compare(0, 2, "  ") != 0)
                return false;
        }
        return true;
    };
    int below = -1;
    for (int r = screen.rows() - 1; r >= 0; --r) {
        if (!isRule(screen.row(r)))
            continue;
        if (below < 0 || below - r < 2 || (below - r > 16 && !wrapped(r, below))) {
            below = r;
            continue;
        }
        const std::string first = screen.row(r + 1);
        const auto from = first.find_first_not_of(' ');
        // "!" and a space; Claude Code draws a no-break space there.
        const bool bang = from != std::string::npos
            && (first.compare(from, 2, "! ") == 0 || first.compare(from, 3, "!\xC2\xA0") == 0);
        if (from == std::string::npos || (!bang && pointerLen(first, from) == 0)) {
            below = r;
            continue;
        }
        if (shell)
            *shell = bang;
        if (topRule)
            *topRule = r;
        if (bottomRule)
            *bottomRule = below;
        text.clear();
        for (int k = r + 1; k < below; ++k)
            text += (k > r + 1 ? "\n" : "") + screen.row(k);
        return true;
    }
    return false;
}

bool sideOverlayShown(const Screen &screen, const std::string &text)
{
    // The overlay's footer ("esc to close") is one of the last two rows with
    // text; further up the words are something said in the conversation.
    auto lower = [](std::string row) {
        for (char &c : row)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return row;
    };
    int footer = -1, seen = 0;
    for (int r = screen.rows() - 1; r >= 0 && seen < 2; --r) {
        const std::string row = screen.row(r);
        if (trim(row, " ").empty())
            continue;
        ++seen;
        if (lower(row).find("esc to close") != std::string::npos) {
            footer = r;
            break;
        }
    }
    if (footer < 0)
        return false;
    // The submitted text, as far as the overlay's top line shows it (it
    // cuts a long one), or the "Answering..." line of a side question.
    std::string head = spaceNbsp(trim(text.substr(0, text.find('\n')), " "));
    if (head.size() > 24)
        head.resize(utf8Boundary(head, 24));
    // Rows of a prompt box that still stands do not count: that is the text
    // staying in the box.
    int top = -1, bottom = -1;
    std::string box;
    if (!promptBox(screen, box, nullptr, &top, &bottom))
        top = bottom = -1;
    int looked = 0;
    for (int r = footer - 1; r >= 0 && looked < 12; --r) {
        if (r >= top && r <= bottom && top >= 0)
            continue;
        const std::string row = spaceNbsp(screen.row(r));
        if (trim(row, " ").empty())
            continue;
        ++looked;
        if (row.find("Answering") != std::string::npos)
            return true;
        if (!head.empty() && row.find(head) != std::string::npos)
            return true;
    }
    return false;
}

int promptLinesShown(const Screen &screen, const std::string &text)
{
    std::string box;
    int top = -1;
    if (!promptBox(screen, box, nullptr, &top))
        return 0;
    // The start of the first line, as far as one row shows it.
    std::string first = text.substr(0, text.find('\n'));
    first = trim(first, " ");
    if (first.size() > 40)
        first.resize(utf8Boundary(first, 40));
    if (first.empty())
        return 0;
    int count = 0;
    for (int r = 0; r < top; ++r) {
        const std::string row = spaceNbsp(screen.row(r));
        // A sent prompt starts at the left edge; an indented mark is the
        // highlighted row of the slash command menu over the box.
        const std::size_t mark = pointerLen(row);
        if (mark == 0)
            continue;
        const auto start = row.find_first_not_of(' ', mark);
        if (start != std::string::npos && row.compare(start, first.size(), first) == 0)
            ++count;
    }
    return count;
}

bool promptHolds(const Screen &screen, const std::string &text)
{
    std::string box;
    if (!promptBox(screen, box))
        return false;
    std::string head = trim(text.substr(0, text.find('\n')), " ");
    if (head.size() > 40)
        head.resize(utf8Boundary(head, 40));
    return !head.empty() && box.find(head) != std::string::npos;
}

namespace {
// Text as the box shows it: one line, runs of blanks (and the no-break
// space Claude Code draws after the mark) as one space.
std::string flat(const std::string &in)
{
    const std::string s = spaceNbsp(in);
    std::string out;
    for (char c : s) {
        const bool blank = c == ' ' || c == '\n' || c == '\r' || c == '\t';
        if (blank) {
            if (!out.empty() && out.back() != ' ')
                out += ' ';
        } else {
            out += c;
        }
    }
    return trim(out, " ");
}
} // namespace

namespace {
// All blanks gone. Soft wrapping splits a line between rows, in the middle of
// a word too, and the box draws no character for it: flat() would turn such a
// split into a space the wanted text does not have. With no blank on either
// side the two compare right however the box wrapped (blank runs and blank
// lines of the text count nothing).
std::string squeezed(const std::string &in)
{
    std::string out;
    for (const char c : spaceNbsp(in))
        if (c != ' ' && c != '\n' && c != '\r' && c != '\t')
            out += c;
    return out;
}

// Claude Code folds a big paste in the box into "[Pasted text #1 +12 lines]"
// (also "[Image #2]", "[...Truncated text #1 +N lines...]"). Each such marker
// in `shown` (flattened text) becomes one \x01.
std::string foldMarkers(const std::string &shown, int *count)
{
    std::string out;
    *count = 0;
    for (std::size_t at = 0; at < shown.size();) {
        if (shown[at] == '[') {
            const std::size_t close = shown.find(']', at);
            if (close != std::string::npos && close - at < 60) {
                const std::string inner = shown.substr(at + 1, close - at - 1);
                if (inner.find_first_of("0123456789") != std::string::npos
                    && (inner.compare(0, 13, "Pasted text #") == 0 || inner.compare(0, 7, "Image #") == 0
                        || inner.find("Truncated text #") != std::string::npos)) {
                    out += '\x01';
                    ++*count;
                    at = close + 1;
                    continue;
                }
            }
        }
        out += shown[at++];
    }
    return out;
}
} // namespace

bool promptStands(const Screen &screen, const std::string &text)
{
    std::string box;
    int top = -1, bottom = -1;
    if (!promptBox(screen, box, nullptr, &top, &bottom))
        return false;
    std::string shown = flat(box);
    if (const std::size_t mark = pointerLen(shown); mark > 0)
        shown = trim(shown.substr(mark), " ");
    const std::string want = flat(text);
    if (want.empty())
        return false;
    const std::string w = squeezed(want);

    int markers = 0;
    const std::string s = squeezed(foldMarkers(shown, &markers));

    // The whole text, however wrapped.
    if (markers == 0 && s == w)
        return true;

    if (markers > 0) {
        // A folded paste: the markers stand for text we cannot see. What is
        // visible around them must be the text's start, its end and the
        // pieces between, in order, and the marker must hide something.
        std::vector<std::string> parts;
        std::size_t from = 0;
        for (std::size_t at; (at = s.find('\x01', from)) != std::string::npos; from = at + 1)
            parts.push_back(s.substr(from, at - from));
        parts.push_back(s.substr(from));
        std::size_t sum = 0;
        for (const auto &p : parts)
            sum += p.size();
        const std::string &first = parts.front(), &last = parts.back();
        if (sum >= w.size() || w.compare(0, first.size(), first) != 0 || w.compare(w.size() - last.size(), last.size(), last) != 0)
            return false;
        std::size_t pos = first.size();
        const std::size_t end = w.size() - last.size();
        for (std::size_t i = 1; i + 1 < parts.size(); ++i) {
            const std::size_t f = w.find(parts[i], pos);
            if (f == std::string::npos || f + parts[i].size() > end)
                return false;
            pos = f + parts[i].size();
        }
        return true;
    }

    // A box as tall as the screen scrolls: its top rule on the first row or
    // its bottom rule on the last one means rows are cut off. The cursor
    // stands at the end of what was typed, so the rows shown are the tail of
    // the text (a leading ellipsis may mark the cut). The visible part must be
    // a real piece of the text that reaches its end: the start alone proves
    // nothing about the body.
    if (top == 0 || bottom >= screen.rows() - 1) {
        std::string v = s;
        for (const char *dots : {"\xE2\x80\xA6", "..."})
            if (v.compare(0, std::strlen(dots), dots) == 0)
                v.erase(0, std::strlen(dots));
        if (v.size() >= 40 && v.size() <= w.size() && w.compare(w.size() - v.size(), v.size(), v) == 0)
            return true;
    }

    // Claude Code draws a slash command's argument hint after it, dimmed
    // ("/compact <optional custom summarization instructions>"): it is
    // no text of the owner's.
    if (want[0] == '/' && shown.size() > want.size() && shown.compare(0, want.size(), want) == 0 && shown[want.size()] == ' ') {
        const std::string rest = trim(shown.substr(want.size()), " ");
        return !rest.empty() && (rest[0] == '<' || rest[0] == '[') && rest.back() == (rest[0] == '<' ? '>' : ']');
    }
    return false;
}

// A status line: its spinner glyph in the first column, "\xE2\x80\xA6 (" after
// it. The conversation's own rows are indented or start with their mark (an
// answer "\xE2\x8F\xBA" or "\xE2\x97\x8F", a tool result "\xE2\x8E\xBF", a prompt
// "\xE2\x9D\xAF"), so an ellipsis in them is no work going on.
static bool statusLine(const std::string &row)
{
    if (row.find("\xE2\x80\xA6 (") == std::string::npos)
        return false;
    if (row[0] == '*') // one of the spinner's frames on some terminals
        return row.size() > 1 && row[1] == ' ';
    if (static_cast<unsigned char>(row[0]) < 0x80)
        return false;
    for (const char *mark : {"\xE2\x8F\xBA", "\xE2\x97\x8F", "\xE2\x8E\xBF", "\xE2\x9D\xAF", "\xE2\x80\xA6"})
        if (row.compare(0, 3, mark) == 0)
            return false;
    return true;
}

bool workingShown(const Screen &screen)
{
    std::string box;
    int top = -1;
    if (!promptBox(screen, box, nullptr, &top))
        return false;
    for (int r = 0; r < top; ++r)
        if (statusLine(screen.row(r)))
            return true;
    return false;
}

bool turnWorkingShown(const Screen &screen)
{
    std::string box;
    int top = -1, bottom = -1;
    if (!promptBox(screen, box, nullptr, &top, &bottom))
        return false;
    // The footer under the box says so while any turn runs, also one with no
    // spinner line above it (a background agent's turn: only a ticking row).
    for (int r = bottom + 1; r < screen.rows(); ++r) {
        std::string row = screen.row(r);
        for (char &c : row)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (row.find("esc to interrupt") != std::string::npos)
            return true;
    }
    int seen = 0;
    for (int r = top - 1; r >= 0 && seen < 6; --r) {
        const std::string row = trim(screen.row(r), " ");
        if (row.empty())
            continue;
        ++seen;
        // A status line starts with its spinner glyph; the conversation's
        // own lines (an answer "\xE2\x8F\xBA", a tool result "\xE2\x8E\xBF") do not count.
        if (static_cast<unsigned char>(row[0]) < 0x80 || row.compare(0, 3, "\xE2\x8F\xBA") == 0 || row.compare(0, 3, "\xE2\x8E\xBF") == 0)
            continue;
        if (row.find("\xE2\x80\xA6 (") != std::string::npos)
            return true;
    }
    return false;
}

bool screenLoginShown(const Screen &screen)
{
    std::string box;
    int bottom = -1;
    if (!promptBox(screen, box, nullptr, nullptr, &bottom))
        return false;
    for (int r = bottom + 1; r < screen.rows(); ++r) {
        const std::string row = screen.row(r);
        const auto at = row.find("Not logged in");
        if (at != std::string::npos && row.find("/login", at) != std::string::npos)
            return true;
    }
    return false;
}

std::string screenMode(const Screen &screen)
{
    static const std::pair<const char *, const char *> marks[] = {
        {"accept edits on", "acceptEdits"},
        {"plan mode on", "plan"},
        {"auto mode on", "auto"},
        {"bypass permissions on", "bypassPermissions"},
    };
    // Only the footer: the rows under the prompt box's bottom rule (the
    // conversation above may well say "plan mode on").
    std::string box;
    int bottom = -1;
    if (!promptBox(screen, box, nullptr, nullptr, &bottom))
        return "";
    int seen = 0;
    for (int r = screen.rows() - 1; r > bottom && seen < 6; --r) {
        std::string row = screen.row(r);
        if (trim(row, " ").empty())
            continue;
        ++seen;
        for (char &c : row)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (const auto &[mark, mode] : marks)
            if (row.find(mark) != std::string::npos)
                return mode;
    }
    return "default";
}

std::string screenSnapshot(const Screen &screen)
{
    std::vector<std::string> lines; // bottom up, as screenDialog collects them
    for (int r = screen.rows() - 1; r >= 0 && lines.size() < 20; --r) {
        const std::string row = screen.row(r);
        if (trim(row, " ").empty()) {
            if (!lines.empty() && !lines.back().empty())
                lines.push_back({});
            continue;
        }
        lines.push_back(isRule(row) ? std::string("\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80") : row); // a rule as ───
    }
    return joinLines(lines);
}

} // namespace pvai
