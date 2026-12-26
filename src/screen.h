// What a terminal shows: a small model of the screen Claude Code draws into
// the pseudo-terminal (cursor moves, erases, scrolling, the alternate
// screen), enough to read the text that is visible now. Colours and other
// attributes are dropped.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pvai {

class Screen {
public:
    Screen(int rows = 24, int cols = 80) { resize(rows, cols); }

    // A new size empties the screen; Claude Code draws it again.
    void resize(int rows, int cols);
    void reset() { resize(rows_, cols_); }
    void feed(const char *data, std::size_t n);

    int rows() const { return rows_; }
    int cols() const { return cols_; }
    // A synchronized update (DEC private mode 2026) is open: the program has
    // begun a frame and not finished it, so the grid may show half of it
    // (a new box drawn above the old one still standing).
    bool syncOpen() const { return sync_; }
    // One row's text, without trailing blanks.
    std::string row(int r) const;

private:
    using Grid = std::vector<std::vector<std::string>>; // one UTF-8 character per cell, "" = blank

    void put(const std::string &ch, int width);
    void lineFeed();
    void scrollUp(int top, int bottom, int n);
    void scrollDown(int top, int bottom, int n);
    void eraseCells(int r, int from, int to);
    void csi(char final);
    int param(std::size_t i, int fallback) const;
    Grid &grid() { return alternate_ ? alt_ : main_; }
    const Grid &grid() const { return alternate_ ? alt_ : main_; }

    int rows_ = 24, cols_ = 80;
    Grid main_, alt_;
    bool alternate_ = false;
    bool sync_ = false;
    int r_ = 0, c_ = 0;
    int savedR_ = 0, savedC_ = 0;
    int top_ = 0, bottom_ = 23; // scrolling region
    bool wrapPending_ = false;

    enum class State { Text, Escape, EscapeSkip, Csi, Osc, OscEscape, String };
    State state_ = State::Text;
    std::string params_;
    bool private_ = false;
    std::string utf8_;
    std::size_t utf8Need_ = 0;
    int lastR_ = -1, lastC_ = -1; // the cell a combining mark joins
    bool joinNext_ = false;       // after a zero width joiner: the next character joins too
    bool riOpen_ = false;         // the last character is a lone regional indicator
};

// The dialog Claude Code shows in place of its prompt, read off the screen:
// its text (title, options, footer) when the last lines carry a dialog's
// footer ("Enter to confirm", "Esc to cancel", ...), else empty. Over a
// prompt box that stays: a session survey above it, an ask with numbered
// options and a footer under it.
std::string screenDialog(const Screen &screen);
// Claude Code's "Adding a new directory" question for `dir` (letters only
// compared, so a wrapped path matches), read off the screen: Gone when it is
// not shown (or asks about another directory), Enter when the arrow stands on
// "Yes, add it", Down when it does not (or cannot be found).
enum class AddDirAction { Gone, Down, Enter };
AddDirAction addDirAction(const Screen &screen, const std::string &dir);

// The letters of `text`, lower case: the add-dir question is matched on these
// only (wrapping, punctuation and a drive letter's case do not matter). The
// question is recognised by its structure: "Adding a new directory", then
// exactly our path; whatever it explains after the path is ignored.
std::string lowerLetters(const std::string &text);
// Length of the pointer Claude Code draws on the focused row / the prompt
// row at `from` in `row`: "\xE2\x9D\xAF" (❯), or the ASCII fallback ">"
// followed by a space (a no-break space too). 0: none.
std::size_t pointerLen(const std::string &row, std::size_t from = 0);
// The options of a session survey as screenDialog's text shows them (id =
// the key Claude Code takes, label), or the numbered rows ("1. Yes") of any
// other text with at least two; else empty.
std::vector<std::pair<std::string, std::string>> surveyOptions(const std::string &text);

// The same options with what a picker row adds ("1. Default ✔   Opus 5.5"):
// the description after a run of two or more spaces, and whether a check
// mark shows. `label` is the name alone.
struct ScreenOption {
    std::string id, label, description;
    bool selected = false;
    bool cursor = false; // the row behind the pointer; not the check mark
};
std::vector<ScreenOption> screenOptions(const std::string &text);

// The keys that take the cursor of a numbered select (the row behind "❯")
// to option `id` and press Return, from the dialog's text: "down" or "up"
// once per row, then "enter". Nothing when the option or the cursor is not
// in the text.
std::optional<std::vector<std::string>> screenMoveTo(const std::string &text, const std::string &id);

// Whether the text lists unnumbered options (Yes/No rows with the pointer on
// one, "No, start without it" / "Yes, add it"): their ids are positions, 1
// up, and no digit selects them: only screenMoveTo does.
bool screenUnnumbered(const std::string &text);

// Claude Code's prompt box: the lines between the last two rules on the
// screen, the first starting with "❯", or with "!" in shell mode (`shell`
// set then: what is typed there runs as a command, no prompt may go in);
// `topRule` gets the row of the rule above it, `bottomRule` the one below.
// False when the screen shows none.
bool promptBox(const Screen &screen, std::string &text, bool *shell = nullptr, int *topRule = nullptr, int *bottomRule = nullptr);

// An overlay with an "esc to close" footer that took the prompt box's place
// and shows what was submitted: Claude Code's /btw side question (the slash
// line, then "Answering..." and later the answer, both with the footer). The
// Return did take; the text is no draft in the box. `text` is the submitted
// prompt: its start in a row above the footer counts, as does an
// "Answering..." row without it.
bool sideOverlayShown(const Screen &screen, const std::string &text = std::string());

// How many conversation lines above the prompt box show `text` as a
// submitted prompt ("❯ " and the start of its first line). Claude Code
// draws a prompt it took that way, the box below then free again. 0 when
// the screen shows no prompt box.
int promptLinesShown(const Screen &screen, const std::string &text);

// Whether `row` is such a status line: the glyph in the first column, "\xE2\x80\xA6 (" after it.
bool statusLine(const std::string &row);

// Claude Code works (a turn or a compaction runs): a status line above the
// prompt box such as "✻ Compacting conversation… (0s)" or "· Thinking… (4s
// · ↓ 257 tokens)", an ellipsis followed by " (".
// Only a row that starts with a spinner glyph counts, not one of the
// conversation.
// The prompt box still holds the start of `text` (a paste not sent yet).
bool promptHolds(const Screen &screen, const std::string &text);
// The prompt box holds `text` itself, not just its start: the whole text
// when it is short (a short dictated "ja" must not match the owner's draft
// "ja, aber ..."), its first 80 bytes at the box's start when it is long.
// Rows are joined with one space, the mark and the indentation dropped.
bool promptStands(const Screen &screen, const std::string &text);
bool workingShown(const Screen &screen);
// A turn is still being drawn: workingShown() narrowed to what a gate can
// trust, the status line within the six rows above the prompt box and
// starting with a spinner glyph. A line of the conversation higher up that
// happens to hold "… (" does not count. Also true when the footer under
// the box says "esc to interrupt" (a turn without a spinner line above the box).
bool turnWorkingShown(const Screen &screen);

// The lower part of the screen as text (the last 20 lines with text, up to
// 2000 bytes): what an unknown dialog shows.
std::string screenSnapshot(const Screen &screen);

// Claude Code's footer (the rows under the prompt box) says "Not logged in ·
// Run /login": no login, or none that works. Only that area counts: the
// conversation above the box can hold the same words when Claude writes or
// quotes them. False when the screen shows no prompt box.
bool screenLoginShown(const Screen &screen);

// Claude Code's permission mode as its footer shows it ("⏵⏵ accept edits
// on", "⏸ plan mode on", "⏵⏵ auto mode on", "bypass permissions on"):
// acceptEdits, plan, auto, bypassPermissions; default when the prompt box
// shows and none of them; empty when the screen does not tell.
std::string screenMode(const Screen &screen);

} // namespace pvai
