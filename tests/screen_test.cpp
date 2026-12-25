// The screen model and the dialogs read off it, from drawn output.
#include "screen.h"
#include "support.h"

#include <cstdio>
#include <string>

namespace {

using pvai::test::check;

void feed(pvai::Screen &screen, const std::string &data) { screen.feed(data.data(), data.size()); }

} // namespace

int main()
{
    pvai::Screen screen(12, 40);
    const std::string rule = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80"; // ──────
    // A conversation that quotes a footer, then the prompt with a status line.
    feed(screen, "\x1b[2J\x1b[HSay: Enter to confirm\r\n\r\n" + rule + "\r\n\xE2\x9D\xAF \r\n" + rule + "\r\n  ? for shortcuts");
    check(screen.row(0) == "Say: Enter to confirm", "text lands in its row: " + screen.row(0));
    check(pvai::screenDialog(screen).empty(), "a footer in the conversation is no dialog");
    std::string box;
    check(pvai::promptBox(screen, box) && box == "\xE2\x9D\xAF", "the prompt box between its rules: [" + box + "]");

    // The prompt redrawn as a dialog: up, erase, draw, with colours.
    feed(screen, "\x1b[3A\r\x1b[J" + rule + "\r\n\x1b[1m Pick one\x1b[0m\r\n \xE2\x9D\xAF 1. Yes\r\n   2. No\r\n\r\n Enter to confirm \xC2\xB7 Esc to cancel");
    const std::string dialog = pvai::screenDialog(screen);
    check(dialog == "Pick one\n\xE2\x9D\xAF 1. Yes\n  2. No\n\nEnter to confirm \xC2\xB7 Esc to cancel", "the dialog: [" + dialog + "]");
    check(!pvai::promptBox(screen, box), "no prompt box under the dialog");


    // The selection moves: one cell rewritten in place.
    feed(screen, "\x1b[3A\x1b[2G \x1b[1B\x1b[2G\xE2\x9D\xAF");
    check(pvai::screenDialog(screen).find("  1. Yes\n\xE2\x9D\xAF 2. No") != std::string::npos,
          "a moved selection: [" + pvai::screenDialog(screen) + "]");

    // Closed: the prompt again.
    feed(screen, "\x1b[3A\r\x1b[J" + rule + "\r\n\xE2\x9D\xAF \r\n" + rule + "\r\n  ? for shortcuts");
    check(pvai::screenDialog(screen).empty(), "the closed dialog is gone");
    feed(screen, "\x1b[2A\x1b[3Ghi");
    check(pvai::promptBox(screen, box) && box == "\xE2\x9D\xAF hi", "typing into the box changes it: [" + box + "]");

    // Shell mode: the box starts with "!", a command in it is no free prompt.
    {
        pvai::Screen shell(8, 40);
        bool bang = false;
        feed(shell, "\x1b[2J\x1b[H" + rule + "\r\n!  cd /tmp && ls\r\n  -la\r\n" + rule + "\r\n  ! for shell mode");
        std::string text;
        check(pvai::promptBox(shell, text, &bang) && bang && text == "!  cd /tmp && ls\n  -la",
              "a box in shell mode: [" + text + "]");
        check(pvai::screenDialog(shell).empty(), "shell mode is no dialog");
        feed(shell, "\x1b[2;1H\x1b[J\xE2\x9D\xAF \r\n" + rule);
        check(pvai::promptBox(shell, text, &bang) && !bang, "back to the prompt: not shell mode");
        feed(shell, "\x1b[2;1H\x1b[J!important\r\n" + rule);
        check(!pvai::promptBox(shell, text, &bang), "\"!\" without a space is no shell box");
        feed(shell, "\x1b[2;1H\x1b[J!\xC2\xA0" "echo\x1b[8Gzwei\r\n" + rule);
        check(pvai::promptBox(shell, text, &bang) && bang, "as Claude Code draws it, with a no-break space: [" + text + "]");
    }

    // The permission mode in the footer under the prompt box.
    check(pvai::screenMode(screen) == "default", "no mode in the footer: default");
    feed(screen, "\x1b[2B\r\x1b[K  \xE2\x8F\xB8 plan mode on (shift+tab to cycle)");
    check(pvai::screenMode(screen) == "plan", "plan mode on: " + pvai::screenMode(screen));
    feed(screen, "\r\x1b[K  \xE2\x8F\xB5\xE2\x8F\xB5 accept edits on (shift+tab to cycle)");
    check(pvai::screenMode(screen) == "acceptEdits", "accept edits on");
    feed(screen, "\r\x1b[K  \xE2\x8F\xB5\xE2\x8F\xB5 auto mode on (shift+tab to cycle)");
    check(pvai::screenMode(screen) == "auto", "auto mode on");

    // Scrolling at the bottom and the alternate screen.
    pvai::Screen small(3, 12);
    feed(small, "a\r\nb\r\nc\r\nd");
    check(small.row(0) == "b" && small.row(2) == "d", "a line feed at the bottom scrolls");
    feed(small, "\x1b[?1049h\x1b[HEsc to exit");
    check(pvai::screenDialog(small) == "Esc to exit", "the alternate screen is read: [" + pvai::screenDialog(small) + "] [" + small.row(0) + "]");
    feed(small, "\x1b[?1049l");
    check(small.row(2) == "d" && pvai::screenDialog(small).empty(), "and leaving it shows the main screen again");

    // A panel taller than the screen: no footer, its scroll mark at the bottom.
    {
        pvai::Screen panel(8, 40);
        feed(panel, "\x1b[2J\x1b[H\xE2\x96\x94\xE2\x96\x94\xE2\x96\x94\r\n  Settings  Usage\r\n\r\n  Current week (Fable)\r\n  10% used\r\n\r\n  Subagents\r\n\x1b[38G\xE2\x86\x93");
        const std::string text = pvai::screenDialog(panel);
        check(text == "Settings  Usage\n\nCurrent week (Fable)\n10% used\n\nSubagents", "a scrolled panel: [" + text + "]");
        feed(panel, "\x1b[2J\x1b[HSee below:\r\n\xE2\x86\x93 here");
        check(pvai::screenDialog(panel).empty(), "an arrow in a line of text is no panel");
    }

    // Wide characters take two cells.
    pvai::Screen wide(2, 10);
    feed(wide, "\xF0\x9F\x8E\x99x");
    check(wide.row(0) == "\xF0\x9F\x8E\x99x", "an emoji and the letter after it: " + wide.row(0));

    // Emoji follow Emoji_Presentation: two columns with it (U+1F50A, U+26A1,
    // U+1F916), one without (U+1F399, U+2600, U+1F6E0), as Claude Code draws.
    struct Emoji { const char *utf8; int columns; };
    for (const Emoji &e : {Emoji{"\xF0\x9F\x94\x8A", 2}, Emoji{"\xE2\x9A\xA1", 2}, Emoji{"\xF0\x9F\xA4\x96", 2},
                          Emoji{"\xF0\x9F\x8E\x99", 1}, Emoji{"\xE2\x98\x80", 1}, Emoji{"\xF0\x9F\x9B\xA0", 1}}) {
        pvai::Screen probe(2, 10);
        feed(probe, std::string(e.utf8) + "ab\r\x1b[3CZ"); // a width of one leaves "abZ", of two "aZ"
        const std::string want = std::string(e.utf8) + (e.columns == 1 ? "abZ" : "aZ");
        check(probe.row(0) == want, std::string("width of ") + e.utf8 + " is " + std::to_string(e.columns) + ": " + probe.row(0));
    }
    // With variation selector 16 a text-style symbol is two columns, as Claude Code draws it.
    pvai::Screen vs16(2, 10);
    feed(vs16, "\xF0\x9F\x8E\x99\xEF\xB8\x8F" "ab\r\x1b[3CZ");
    check(vs16.row(0) == "\xF0\x9F\x8E\x99\xEF\xB8\x8F" "aZ", "a symbol with VS16 takes two columns: " + vs16.row(0));

    // Joined sequences are one character of two columns for Claude Code: a
    // family, a flag, a keycap, a heart with VS16. It then moves by absolute
    // column, so a different width leaves letters of the old line behind
    // (the bytes are Claude Code 2.1.316 streaming a reply).
    struct Cluster { const char *name; const char *utf8; };
    for (const Cluster &c : {Cluster{"family", "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7"},
                             Cluster{"flag", "\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA"}, Cluster{"keycap", "1\xEF\xB8\x8F\xE2\x83\xA3"},
                             Cluster{"heart", "\xE2\x9D\xA4\xEF\xB8\x8F"}, Cluster{"skin tone", "\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD"}}) {
        pvai::Screen cluster(4, 40);
        const std::string line = std::string("  a ") + c.utf8 + " bcdefgh ijklmnop";
        feed(cluster, "\x1b[H" + line + "\r\n");
        // The next frame rewrites the same row: letters at absolute columns.
        feed(cluster, "\x1b[H\r\x1b[2Ca\x1b[5G" + std::string(c.utf8) + "\x1b[8Gbcdefgh\x1b[16Gijklmnop");
        check(cluster.row(0) == line, std::string("a ") + c.name + " is two columns: [" + cluster.row(0) + "]");
    }

    // A prompt typed with the mic mark, drawn as Claude Code 2.1.316 does: the
    // mark is one column, later updates move by absolute column.
    pvai::Screen mic(8, 60);
    std::string rules;
    for (int i = 0; i < 20; ++i)
        rules += "\xE2\x94\x80";
    feed(mic, "\x1b[2J\x1b[H" + rules + rules + rules + "\r\n\xE2\x9D\xAF\xC2\xA0\xF0\x9F\x8E\x99 O\x1b[K\r\n" + rules + rules + rules);
    feed(mic, "\x1b[1A\r\x1b[5Ckay\x1b[9G, wie\x1b[K\x1b[1B");
    std::string micBox;
    check(pvai::promptBox(mic, micBox) && micBox == "\xE2\x9D\xAF\xC2\xA0\xF0\x9F\x8E\x99 Okay, wie", "the prompt box with the mic mark: [" + micBox + "]");

    // A prompt Claude Code took shows as its own line above a free box (the
    // frame at the "running UserPromptSubmit hook" moment of 2.1.316).
    pvai::Screen taken(12, 60);
    std::string rules2;
    for (int i = 0; i < 20; ++i)
        rules2 += "\xE2\x94\x80";
    const std::string mic2 = "\xF0\x9F\x8E\x99 Antworte nur mit dem Wort ok.";
    feed(taken, "\x1b[2J\x1b[H\xE2\x9D\xAF " + mic2 + "\r\n\r\n\xE2\x9C\xBB Ebbing\xE2\x80\xA6 (running UserPromptSubmit hook)\r\n\r\n" + rules2 + "\r\n\xE2\x9D\xAF\xC2\xA0\r\n" + rules2);
    check(pvai::promptLinesShown(taken, mic2) == 1, "the taken prompt is a line above the box");
    check(pvai::promptLinesShown(taken, "something else") == 0, "another text is not shown");
    pvai::Screen pasted(12, 60);
    feed(pasted, "\x1b[2J\x1b[H\r\n\r\n" + rules2 + "\r\n\xE2\x9D\xAF\xC2\xA0" + mic2 + "\r\n" + rules2);
    check(pvai::promptLinesShown(pasted, mic2) == 0, "the text only in the prompt box is not a submitted prompt");
    // A pasted /compact: Claude Code 2.1.317 opens its command menu over the
    // box, the highlighted row indented with the same mark. Not a sent prompt.
    pvai::Screen menu(12, 70);
    feed(menu, "\x1b[2J\x1b[H\xE2\x9D\xAF hallo\r\n\r\n  \xE2\x9D\xAF /compact      Free up context by summarizing\r\n    /autocompact  Set how full\r\n" + rules2
                   + "\r\n\xE2\x9D\xAF\xC2\xA0/compact\r\n" + rules2);
    check(pvai::promptLinesShown(menu, "/compact") == 0, "the command menu's highlighted row is not a sent prompt");
    check(!pvai::workingShown(menu), "the menu is no work going on");
    pvai::Screen compacting(12, 70);
    feed(compacting, "\x1b[2J\x1b[H\xE2\x9D\xAF hallo\r\n\r\n\xE2\x9C\xBB Compacting conversation\xE2\x80\xA6 (0s)\r\n" + rules2
                         + "\r\n\xE2\x9D\xAF\xC2\xA0noch eine Frage\r\n" + rules2);
    check(pvai::workingShown(compacting), "a compaction with the prompt still in the box: Claude Code works");

    // The gate before a prompt is typed: a status line right above the box
    // (still closing a turn, or running the hooks) is a turn that is not over;
    // an ellipsis in an answer higher up, or a free box, is not.
    check(pvai::turnWorkingShown(compacting), "the compaction status line is a turn drawing");
    check(pvai::turnWorkingShown(taken), "a hook status line without a time counts too");
    check(!pvai::turnWorkingShown(menu), "the command menu is no turn");
    pvai::Screen done(14, 70);
    feed(done, "\x1b[2J\x1b[H\xE2\x8F\xBA Das sp\xC3\xA4ter\xE2\x80\xA6 (siehe unten) bleibt offen.\r\n\r\n\xE2\x9C\xBB Cogitated for 1m 19s\r\n\r\n" + rules2
                     + "\r\n\xE2\x9D\xAF\xC2\xA0\r\n" + rules2);
    check(!pvai::turnWorkingShown(done) && !pvai::workingShown(done), "an answer with an ellipsis is no work going on");
    pvai::Screen listing(14, 70);
    feed(listing, "\x1b[2J\x1b[H\xE2\x9D\xAF was steht\xE2\x80\xA6 (hier)\r\n\r\n\xE2\x8F\xBA Bash(ls)\r\n  \xE2\x8E\xBF  Entwurf\xE2\x80\xA6 (2).txt\r\n  notes\xE2\x80\xA6 (old)\r\n\r\n"
                  "\xE2\x97\x8F Mehr\xE2\x80\xA6 (unten)\r\n  und noch\xE2\x80\xA6 (hier)\r\n" + rules2 + "\r\n\xE2\x9D\xAF\xC2\xA0\r\n" + rules2);
    check(!pvai::workingShown(listing), "a prompt, a file listing and an answer with ellipses are no work going on");
    // A real one with the task list under its status line, and the "*" frame.
    for (const char *glyph : {"\xC2\xB7", "\xE2\x9C\xA2", "\xE2\x9C\xB3", "\xE2\x9C\xB6", "\xE2\x9C\xBB", "\xE2\x9C\xBD", "*"}) {
        pvai::Screen busy(20, 70);
        feed(busy, "\x1b[2J\x1b[H\xE2\x8F\xBA Ich fange an.\r\n\r\n" + std::string(glyph)
                       + " Thinking\xE2\x80\xA6 (4s \xC2\xB7 \xE2\x86\x93 257 tokens)\r\n  \xE2\x8E\xBF  \xE2\x98\x90 eins\r\n     \xE2\x98\x90 zwei\r\n     \xE2\x98\x90 drei\r\n     \xE2\x98\x90 vier\r\n     \xE2\x98\x90 f\xC3\xBCnf\r\n     \xE2\x98\x90 sechs\r\n\r\n"
                       + rules2 + "\r\n\xE2\x9D\xAF\xC2\xA0\r\n" + rules2);
        check(pvai::workingShown(busy), std::string("a status line with the glyph ") + glyph + " above a task list: Claude Code works");
    }
    pvai::Screen closing(14, 70);
    feed(closing, "\x1b[2J\x1b[H\xE2\x8F\xBA Fertig.\r\n\r\n\xC2\xB7 Running stop hooks\xE2\x80\xA6 (3s)\r\n\r\n" + rules2
                      + "\r\n\xE2\x9D\xAF\xC2\xA0\r\n" + rules2);
    check(pvai::turnWorkingShown(closing), "stop hooks still running right above the box");
    pvai::Screen background(14, 70);
    feed(background, "\x1b[2J\x1b[H\xE2\x8F\xBA Fertig.\r\n\r\n" + rules2 + "\r\n\xE2\x9D\xAF\xC2\xA0\r\n" + rules2
                         + "\r\n  \xE2\xA7\x89 3 \xC2\xB7 esc to interrupt \xC2\xB7 \xE2\x86\x93 to manage");
    check(pvai::turnWorkingShown(background), "the footer's esc to interrupt is a turn working, with no spinner line");
    pvai::Screen footerIdle(14, 70);
    feed(footerIdle, "\x1b[2J\x1b[H\xE2\x8F\xBA Fertig.\r\n\r\n" + rules2 + "\r\n\xE2\x9D\xAF\xC2\xA0\r\n" + rules2 + "\r\n  \xE2\xA7\x89 3 \xC2\xB7 ? for shortcuts");
    check(!pvai::turnWorkingShown(footerIdle), "a footer without it is no turn");
    pvai::Screen farAway(20, 70);
    feed(farAway, "\x1b[2J\x1b[H\xC2\xB7 Thinking\xE2\x80\xA6 (4s)\r\n\r\n\r\na\r\nb\r\nc\r\nd\r\ne\r\nf\r\ng\r\n" + rules2 + "\r\n\xE2\x9D\xAF\xC2\xA0\r\n" + rules2);
    check(!pvai::turnWorkingShown(farAway), "a status line far above the box is not looked at");

    pvai::Screen select_(14, 70);
    // Claude Code's select list (/model with usage credits): its footer is "Enter to select".
    feed(select_, "\x1b[2J\x1b[H" + rule + "\r\n You've used your included Fable usage for this week\r\n\r\n \xE2\x9D\xAF 1. Switch to Opus and continue\r\n   2. Continue with usage credits\r\n   3. Manage on claude.ai\r\n\r\n \xE2\x86\x91/\xE2\x86\x93 to navigate \xC2\xB7 Enter to select \xC2\xB7 Esc to cancel");
    const std::string select = pvai::screenDialog(select_);
    check(select.find("Continue with usage credits") != std::string::npos && select.find("Enter to select") != std::string::npos,
          "a select list is a dialog: [" + select + "]");

    // The usage-limit notice in the conversation, folded tool output above
    // it, and a footer: Claude Code's own history, not a dialog.
    pvai::Screen limit(12, 100);
    feed(limit, "\x1b[2J\x1b[H\xE2\x80\xA6 27 more lines\r\n  \xE2\x8E\xBF  Allowed by auto mode\r\n  \xE2\x8E\xBF  You've reached your Fable limit. Run /usage-credits to continue or switch models with /model.\r\n  /upgrade or /usage-credits to finish what you're working on.\r\n Esc to cancel");
    check(pvai::screenDialog(limit).empty(), "the usage-limit notice above a footer is no dialog: [" + pvai::screenDialog(limit) + "]");
    // The usage-limit notice of a Fable limit, in the conversation right above
    // a footer, with a folded tool result: no dialog.
    {
        pvai::Screen notice(12, 100);
        feed(notice, "\x1b[2J\x1b[H\xE2\x80\xA6 27 more lines\r\n  \xE2\x8E\xBF  You've reached your Fable limit. Run /usage-credits to continue or switch models with /model.\r\n     /upgrade or /usage-credits to finish what you're working on.\r\n Enter to confirm");
        check(pvai::screenDialog(notice).empty(), "the limit notice above a footer is no dialog: [" + pvai::screenDialog(notice) + "]");
    }
    // A real dialog with folded output of its own (no notice) still is one.
    feed(limit, "\x1b[2J\x1b[H\xE2\x80\xA6 3 more lines\r\n" + rule + "\r\n Allow Bash?\r\n \xE2\x9D\xAF 1. Yes\r\n   2. No\r\n\r\n Enter to confirm \xC2\xB7 Esc to cancel");
    check(pvai::screenDialog(limit).find("Allow Bash?") != std::string::npos, "a permission dialog is still a dialog");
    // While the prompt box shows there is no dialog, whatever stands near
    // it: an indented answer line and a rule above, a menu with a footer
    // under it.
    {
        pvai::Screen menu(12, 40);
        feed(menu, "\x1b[2J\x1b[H    entscheidet Taifun.\r\n" + rule + "\r\n" + rule + "\r\n\xE2\x9D\xAF /mo\r\n" + rule
                       + "\r\n  /model  Set the model\r\n  Enter to select \xC2\xB7 Esc to cancel");
        std::string box;
        check(pvai::promptBox(menu, box) && box == "\xE2\x9D\xAF /mo", "the box shows: [" + box + "]");
        check(pvai::screenDialog(menu).empty(), "a footer under a showing box is no dialog: [" + pvai::screenDialog(menu) + "]");
    }
    // A long prompt wrapped into a box taller than 16 rows (1200 characters
    // at 120 columns, pasted twice) is still the box.
    {
        pvai::Screen tall(40, 120);
        std::string draw = "\x1b[2J\x1b[H\xE2\x9D\xAF old prompt\r\n" + rule + "\r\n\xE2\x9D\xAF [Message p1 from M4/w1]";
        for (int i = 0; i < 22; ++i)
            draw += "\r\n  wrapped words of a long message, line " + std::to_string(i);
        feed(tall, draw + "\r\n" + rule + "\r\n  ? for shortcuts");
        std::string box;
        check(pvai::promptBox(tall, box) && box.rfind("\xE2\x9D\xAF [Message p1", 0) == 0
                  && box.find("line 21") != std::string::npos,
              "a 23-row box is found: [" + box.substr(0, 40) + "]");
        // Rows with a blank or unindented line between: no box that tall.
        pvai::Screen farAway(40, 120);
        draw = "\x1b[2J\x1b[H" + rule + "\r\n\xE2\x9D\xAF old prompt\r\n";
        for (int i = 0; i < 20; ++i)
            draw += (i == 5 ? std::string("Answer text\r\n") : "  more\r\n");
        feed(farAway, draw + rule + "\r\n  ? for shortcuts");
        check(!pvai::promptBox(farAway, box), "rules far apart with conversation between are no box");
    }
    // Claude Code's session surveys stand above the prompt box: a dialog.
    {
        const std::string r2 = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";
        const std::string q1 = "\xE2\x97\x8F How is Claude doing this session? (optional)"; // ●
        const std::string o1 = "  1: Bad       2: Fine      3: Good      0: Dismiss";
        const std::string tail = "\r\n" + r2 + "\r\n\xE2\x9D\xAF \r\n" + r2 + "\r\n  ? for shortcuts";
        pvai::Screen survey(20, 70);
        feed(survey, "\x1b[2J\x1b[H\xE2\x8F\xBA Done.\r\n\r\n" + q1 + "\r\n" + o1 + "\r\n" + tail);
        std::string box;
        check(pvai::promptBox(survey, box), "the box still shows under a survey");
        const std::string text = pvai::screenDialog(survey);
        check(text == "\xE2\x97\x8F How is Claude doing this session? (optional)\n  1: Bad       2: Fine      3: Good      0: Dismiss",
              "question and options joined: [" + text + "]");
        const auto options = pvai::surveyOptions(text);
        check(options.size() == 4 && options[0] == std::make_pair(std::string("1"), std::string("Bad"))
                  && options[3] == std::make_pair(std::string("0"), std::string("Dismiss")),
              "the survey's keys");

        // The same words quoted higher up in the conversation: no dialog.
        pvai::Screen quoted(20, 70);
        feed(quoted, "\x1b[2J\x1b[H" + q1 + "\r\n" + o1 + "\r\n\r\nI see, a survey.\r\n\r\n" + tail);
        check(pvai::screenDialog(quoted).empty(), "a quoted survey is no dialog: [" + pvai::screenDialog(quoted) + "]");
        pvai::Screen nearQuote(20, 70);
        feed(nearQuote, "\x1b[2J\x1b[H" + q1 + "\r\nI see, a survey.\r\n" + tail);
        check(pvai::screenDialog(nearQuote).empty(), "a question without options is no dialog");

        // The transcript-share survey: question, link, options.
        pvai::Screen share(20, 70);
        feed(share, "\x1b[2J\x1b[H\xE2\x97\x8F Can Anthropic look at your session transcript to help us improve Claude Code?\r\n"
                    "  https://code.claude.com/docs/en/data-usage#session-quality-surveys\r\n"
                    "  y: Yes     n: No      d: Don't ask again\r\n" + tail);
        const std::string st = pvai::screenDialog(share);
        check(st.find("Can Anthropic look") != std::string::npos && st.find("y: Yes") != std::string::npos
                  && st.find("https") == std::string::npos,
              "the transcript survey: [" + st + "]");
        const auto so = pvai::surveyOptions(st);
        check(so.size() == 3 && so[2] == std::make_pair(std::string("d"), std::string("Don't ask again")), "its keys y n d");
        check(pvai::surveyOptions("Pick one\n1: Bad").empty(), "other text has no survey options");
    }
    // The /model picker: name, check mark and description in one row.
    {
        const std::string picker = "Select model\n\xE2\x9D\xAF 1. Default (recommended) \xE2\x9C\x94   Opus 5.5 \xC2\xB7 Most capable for complex work\n"
                                   "  2. Sonnet   Sonnet 5.5 \xC2\xB7 Best for everyday tasks\n  3. Haiku \xE2\x9C\x93\n\nEnter to confirm";
        const auto options = pvai::screenOptions(picker);
        check(options.size() == 3 && options[0].id == "1" && options[0].label == "Default (recommended)" && options[0].selected
                  && options[0].description == "Opus 5.5 \xC2\xB7 Most capable for complex work",
              "the picker's first row: name, check mark, description");
        check(options[1].label == "Sonnet" && !options[1].selected && options[1].description == "Sonnet 5.5 \xC2\xB7 Best for everyday tasks",
              "the second row has no check mark");
        check(options[2].label == "Haiku" && options[2].selected && options[2].description.empty(), "a check mark without a description");
        const auto plain = pvai::screenOptions("Do it?\n\xE2\x9D\xAF 1. Yes\n  2. Yes, and don't ask again for foo (shift+tab)\n  3. No");
        check(plain.size() == 3 && plain[1].label == "Yes, and don't ask again for foo (shift+tab)" && plain[1].description.empty()
                  && !plain[1].selected,
              "a permission dialog's rows stay whole");
        const auto second = pvai::screenOptions("Select model\n  1. Default \xE2\x9C\x94\n\xE2\x9D\xAF 2. Sonnet\n  3. Haiku\n\nEnter to confirm");
        check(second.size() == 3 && !second[0].cursor && second[0].selected && second[1].cursor && !second[1].selected && !second[2].cursor,
              "numbered picker: cursor on row 2, check mark stays on row 1");
        check(pvai::surveyOptions(picker)[0].second == "Default (recommended)", "surveyOptions gives the name alone");
    }
    // Claude Code's offer under the prompt box (auto mode setup): the select
    // under it takes Return and the digits.
    {
        const std::string r2 = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";
        const std::string offer =
            " Teach auto mode about your environment?\r\n"
            " Auto mode works better when it knows your environment. Takes about a minute.\r\n\r\n"
            " \xE2\x9D\xAF 1. Yes\r\n   2. Not now\r\n   3. Don't show again\r\n\r\n"
            " Enter to confirm \xC2\xB7 Esc to cancel";
        pvai::Screen under(24, 80);
        feed(under, "\x1b[2J\x1b[H\xE2\x8F\xBA Done.\r\n\r\n" + r2 + "\r\n\xE2\x9D\xAF \r\n" + r2 + "\r\n" + r2 + "\r\n" + offer);
        std::string box;
        check(pvai::promptBox(under, box), "the box shows over the offer");
        const std::string text = pvai::screenDialog(under);
        check(text == "Teach auto mode about your environment?\nAuto mode works better when it knows your environment. "
                      "Takes about a minute.\n\n\xE2\x9D\xAF 1. Yes\n  2. Not now\n  3. Don't show again\n\nEnter to confirm \xC2\xB7 Esc to cancel",
              "the offer under the box: [" + text + "]");
        const auto options = pvai::surveyOptions(text);
        check(options.size() == 3 && options[0] == std::make_pair(std::string("1"), std::string("Yes"))
                  && options[2] == std::make_pair(std::string("3"), std::string("Don't show again")),
              "the offer's keys 1 2 3");

        // A title in the dialog's top border, a mode line under the footer.
        pvai::Screen titled(24, 80);
        feed(titled, "\x1b[2J\x1b[H" + r2 + "\r\n\xE2\x9D\xAF \r\n" + r2 + "\r\n" + r2 + " Teach auto mode about your environment? " + r2
                         + "\r\n Auto mode works better.\r\n\r\n 1. Yes\r\n 2. Not now\r\n\r\n Enter to confirm \xC2\xB7 Esc to cancel\r\n"
                           "  auto mode on (shift+tab to cycle)");
        const std::string tt = pvai::screenDialog(titled);
        check(tt.find("Teach auto mode") != std::string::npos && tt.find("2. Not now") != std::string::npos,
              "a title in the border: [" + tt + "]");

        // The offer ABOVE a box that stays (Claude Code 2.1.337, Windows draws
        // the pointer as ">"): the list has the focus, no paste may go in.
        pvai::Screen above(30, 100);
        feed(above, "\x1b[2J\x1b[H\xE2\x8F\xBA Done.\r\n\r\n" + r2 + "\r\n Teach auto mode about your environment?\r\n"
                        " Auto mode works better when it knows your environment. Takes about a minute.\r\n\r\n"
                        " > 1. Yes\r\n   2. Not now\r\n   3. Don't show again\r\n\r\n Enter to confirm \xC2\xB7 Esc to cancel\r\n"
                        + r2 + "\r\n>\xC2\xA0\r\n" + r2 + "\r\n  ? for shortcuts");
        std::string aboveBox;
        check(pvai::promptBox(above, aboveBox), "the box shows under the offer");
        const std::string at = pvai::screenDialog(above);
        check(at.rfind("Teach auto mode about your environment?\n", 0) == 0, "the offer above the box is a dialog: [" + at + "]");
        const auto ao = pvai::screenOptions(at);
        check(ao.size() == 3 && ao[0].cursor && !ao[1].cursor && ao[2].label == "Don't show again", "its three options, cursor on 1");
        pvai::Screen aboveBang(30, 100);
        feed(aboveBang, "\x1b[2J\x1b[H" + r2 + "\r\n Teach auto mode?\r\n \xE2\x9D\xAF 1. Yes\r\n   2. Not now\r\n\r\n Enter to confirm \xC2\xB7 Esc to cancel\r\n"
                            + r2 + "\r\n\xE2\x9D\xAF \r\n" + r2);
        check(!pvai::screenDialog(aboveBang).empty(), "the same with the \xE2\x9D\xAF pointer");
        // Numbered rows without a pointer and a footer, then the box: conversation.
        pvai::Screen listed(30, 100);
        feed(listed, "\x1b[2J\x1b[H 1. one\r\n 2. two\r\n\r\n Enter to confirm\r\n" + r2 + "\r\n\xE2\x9D\xAF \r\n" + r2);
        check(pvai::screenDialog(listed).empty(), "no pointer: no dialog");

        // The same words quoted in the conversation above the box: no dialog.
        pvai::Screen quoted(30, 80);
        feed(quoted, "\x1b[2J\x1b[H" + offer + "\r\n\r\nThat was the offer.\r\n\r\n" + r2 + "\r\n\xE2\x9D\xAF \r\n" + r2 + "\r\n  ? for shortcuts");
        check(pvai::screenDialog(quoted).empty(), "a quoted offer is no dialog: [" + pvai::screenDialog(quoted) + "]");
        // A menu under the box (no footer, no numbers) is none either.
        pvai::Screen menu(24, 80);
        feed(menu, "\x1b[2J\x1b[H" + r2 + "\r\n\xE2\x9D\xAF /mo\r\n" + r2 + "\r\n  /model   Set the model\r\n  /mobile  Get the app");
        check(pvai::screenDialog(menu).empty(), "a slash menu under the box is no dialog");
        // Numbers without a footer: no dialog.
        pvai::Screen plain(24, 80);
        feed(plain, "\x1b[2J\x1b[H" + r2 + "\r\n\xE2\x9D\xAF \r\n" + r2 + "\r\n 1. a\r\n 2. b\r\n  ? for shortcuts");
        check(pvai::screenDialog(plain).empty(), "numbers without a footer are no dialog");
    }
    // A long paste standing in a tall box, an equal line in the conversation
    // above: the box holds it, the line above is not a box row.
    {
        pvai::Screen tall(40, 100);
        const std::string r3 = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";
        const std::string head = "[Message p1 from Mac]";
        std::string draw = "\x1b[2J\x1b[H\xE2\x9D\xAF " + head + " older\r\n\r\n" + r3 + "\r\n\xE2\x9D\xAF " + head;
        for (int i = 0; i < 20; ++i)
            draw += i == 9 ? "\r\n" : "\r\n  more text " + std::to_string(i);
        feed(tall, draw + "\r\n" + r3 + "\r\n  ? for shortcuts");
        check(pvai::promptHolds(tall, head + "\nmore"), "the tall box holds the paste");
        check(pvai::promptLinesShown(tall, head + "\nmore") <= 1, "the box's own first row is no line above it");
        pvai::Screen gone(40, 100);
        feed(gone, "\x1b[2J\x1b[H\xE2\x9D\xAF " + head + " older\r\n\r\n" + r3 + "\r\n\xE2\x9D\xAF \r\n" + r3 + "\r\n  ? for shortcuts");
        check(!pvai::promptHolds(gone, head + "\nmore"), "an empty box holds nothing");
        // The text itself must stand there, not only its start: a short
        // prompt does not match the owner's longer draft.
        pvai::Screen draft(40, 100);
        feed(draft, "\x1b[2J\x1b[H" + r3 + "\r\n\xE2\x9D\xAF ja, aber erst morgen\r\n" + r3 + "\r\n  ? for shortcuts");
        check(pvai::promptHolds(draft, "ja"), "the start alone is held");
        check(!pvai::promptStands(draft, "ja"), "a short prompt does not stand in a longer draft");
        check(pvai::promptStands(draft, "ja, aber  erst morgen"), "the same text stands, blanks aside");
        // A slash command comes back with its argument hint behind it, also
        // with the autocomplete list drawn under the box.
        pvai::Screen hint(40, 100);
        feed(hint, "\x1b[2J\x1b[H" + r3 + "\r\n\xE2\x9D\xAF /compact  <optional custom summarization instructions>\r\n" + r3 + "\r\n  ? for shortcuts");
        check(pvai::promptStands(hint, "/compact"), "a slash command stands with its argument hint");
        check(!pvai::promptStands(hint, "/comp"), "a shorter command does not stand in it");
        pvai::Screen menu(40, 100);
        feed(menu, "\x1b[2J\x1b[H" + r3 + "\r\n\xE2\x9D\xAF /compact  <optional custom summarization instructions>\r\n" + r3
                       + "\r\n  \xE2\x9D\xAF /compact   Clear conversation history but keep a summary in context\r\n    /context   Visualize current context usage");
        check(pvai::promptStands(menu, "/compact"), "and with the autocomplete list under the box");
        pvai::Screen own(40, 100);
        feed(own, "\x1b[2J\x1b[H" + r3 + "\r\n\xE2\x9D\xAF /compact focus on the tests\r\n" + r3 + "\r\n  ? for shortcuts");
        check(!pvai::promptStands(own, "/compact"), "the owner's own argument is not an argument hint");
        pvai::Screen wrapped(40, 60);
        const std::string longText = "[Message p2 from srv] Vorschlag: bitte einen Lauf des Workflows nur mit dem Upload starten und danach melden";
        feed(wrapped, "\x1b[2J\x1b[H" + r3 + "\r\n\xE2\x9D\xAF [Message p2 from srv] Vorschlag: bitte einen Lauf\r\n  des Workflows nur mit dem Upload starten und danach\r\n  melden\r\n" + r3 + "\r\n  ? for shortcuts");
        check(pvai::promptStands(wrapped, longText), "a long wrapped paste stands in the box");
        // The whole long text must stand, not only its first 80 characters.
        const std::string body = "Zeile eins des Auftrags mit etwas Text darin, damit der Anfang lang genug wird fuer die Pruefung.\n"
                                 "Zeile zwei: der Koerper des Prompts, den Claude wirklich bekommen muss.\nZeile drei: Schluss.";
        auto boxOf = [&](const std::string &rows, int height = 40) {
            auto scr = std::make_unique<pvai::Screen>(height, 60);
            feed(*scr, "\x1b[2J\x1b[H" + r3 + "\r\n" + rows + "\r\n" + r3 + "\r\n  ? for shortcuts");
            return scr;
        };
        check(pvai::promptStands(*boxOf("\xE2\x9D\xAF Zeile eins des Auftrags mit etwas Text darin, damit der Anfang lang genug wird fuer die Pruefung.\r\n  Zeile zwei: der Koerper des Prompts, den Claude wirklich bekommen muss.\r\n  Zeile drei: Schluss."), body),
              "a long multi-line text stands whole");
        check(!pvai::promptStands(*boxOf("\xE2\x9D\xAF Zeile eins des Auftrags mit etwas Text darin, damit der Anfang lang genug wird fuer die Pruefung."), body),
              "head ok but body missing does not stand");
        check(!pvai::promptStands(*boxOf("\xE2\x9D\xAF Zeile eins des Auftrags mit etwas Text darin, damit der Anfang lang genug wird fuer die Pruefung.\r\n  Zeile zwei: der Koerper des Prompts, den Claude wirklich bekommen muss."), body),
              "body cut short at the end does not stand");
        check(!pvai::promptStands(*boxOf("\xE2\x9D\xAF Zeile eins des Auftrags mit etwas Text darin, damit der Anfang lang genug wird fuer die Pruefung.\r\n  Zeile zwei: der Koerper des Prompts, den Claude wirklich bekommen muss.\r\n  Zeile drei: Schluss.\r\n  noch mehr"), body),
              "extra text behind does not stand");
        // Soft wrapping inside a word adds no space.
        check(pvai::promptStands(*boxOf("\xE2\x9D\xAF Zeile eins des Auftrags mit etwas Text darin, damit der Anfang lang genug wird fuer die Pru\r\n  efung.\r\n  Zeile zwei: der Koerper des Prompts, den Claude wirklich bekommen muss.\r\n  Zeile drei: Schluss."), body),
              "a line wrapped mid-word stands");
        // A folded paste.
        check(pvai::promptStands(*boxOf("\xE2\x9D\xAF Zeile eins des Auftrags mit etwas Text darin, damit der Anfang lang genug wird fuer die Pruefung. [Pasted text #1 +2 lines]"),
                                 "Zeile eins des Auftrags mit etwas Text darin, damit der Anfang lang genug wird fuer die Pruefung. Zeile zwei\nund drei"),
              "a folded paste stands when what shows matches");
        check(pvai::promptStands(*boxOf("\xE2\x9D\xAF [Pasted text #1 +3 lines]"), body), "a paste folded entirely stands");
        check(!pvai::promptStands(*boxOf("\xE2\x9D\xAF Ganz anderer Anfang des Textes hier [Pasted text #1 +2 lines]"), body),
              "a folded paste with another head does not stand");
        check(!pvai::promptStands(*boxOf("\xE2\x9D\xAF [Pasted text #1 +2 lines] anderes Ende"), body), "a folded paste with another end does not stand");
        // A box as tall as the screen scrolls: the tail shows.
        {
            // The top rule on the first row: the rows above are cut off, the
            // tail of the text shows.
            pvai::Screen tail(5, 120);
            feed(tail, "\x1b[2J\x1b[H" + r3 + "\r\n\xE2\x9D\xAF Zeile zwei: der Koerper des Prompts, den Claude wirklich bekommen muss.\r\n  Zeile drei: Schluss.\r\n" + r3 + "\r\n  ? for shortcuts");
            check(pvai::promptStands(tail, body), "a scrolled box showing the tail of the text stands");
            pvai::Screen other(5, 120);
            feed(other, "\x1b[2J\x1b[H" + r3 + "\r\n\xE2\x9D\xAF Zeile zwei: etwas ganz anderes als der Koerper des Prompts, wirklich.\r\n  Zeile drei: Schluss.\r\n" + r3 + "\r\n  ? for shortcuts");
            check(!pvai::promptStands(other, body), "a scrolled box contradicting the tail does not stand");
            pvai::Screen headOnly(5, 120);
            feed(headOnly, "\x1b[2J\x1b[H" + r3 + "\r\n\xE2\x9D\xAF Zeile eins des Auftrags mit etwas Text darin, damit der Anfang lang genug wird fuer die Pruefung.\r\n  Zeile zwei: der Koerper\r\n" + r3 + "\r\n  ? for shortcuts");
            check(!pvai::promptStands(headOnly, body), "a scrolled box showing only a head does not stand");
        }
    }
    // A long paste redraws the box taller. Half way through the frame the new
    // top rule and "❯ [Message ..." row stand higher up while the old empty
    // box still stands below: promptBox finds the old one and the new row
    // counts as a submitted line above it (the false "taken"). Inside a
    // synchronized update (2026) the screen says the frame is open.
    {
        pvai::Screen half(30, 100);
        const std::string r3 = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";
        const std::string head = "[Message paad6e016 from phisys/w9950894f]";
        const std::string text = head + "\nsecond line";
        feed(half, "\x1b[2J\x1b[Hanswer\x1b[10;1H" + r3 + "\r\n\xE2\x9D\xAF \r\n" + r3 + "\r\n  ? for shortcuts");
        check(!half.syncOpen(), "no frame open at first");
        feed(half, "\x1b[?2026h\x1b[5;1H" + r3 + "\r\n\xE2\x9D\xAF " + head + "\r\n  second line");
        check(half.syncOpen(), "mode 2026 h opens a frame");
        check(pvai::promptLinesShown(half, text) == 1, "the half drawn frame reads as a taken prompt");
        feed(half, "\x1b[?2026l");
        check(!half.syncOpen(), "mode 2026 l closes it");
        half.resize(30, 100);
        feed(half, "\x1b[?2026h");
        half.resize(30, 100);
        check(!half.syncOpen(), "a resize drops the open frame");
    }
    // "Not logged in" counts in the footer under the prompt box only, not in the conversation above it.
    {
        pvai::Screen s(14, 80);
        const std::string r6 = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";
        feed(s, "\x1b[2J\x1b[H\xE2\x9D\xAF hi\r\n  \xE2\x8E\xBF  Not logged in \xC2\xB7 Please run /login\r\n\r\n" + r6 + "\r\n\xE2\x9D\xAF \r\n" + r6 + "\r\n  ? for shortcuts");
        check(!pvai::screenLoginShown(s), "the words in the conversation are no login problem");
        feed(s, "\x1b[2J\x1b[HIf it says Not logged in \xC2\xB7 Run /login, log in.\r\n" + r6 + "\r\nan old rule above\r\n" + r6 + "\r\n\xE2\x9D\xAF \r\n" + r6 + "\r\n  ? for shortcuts");
        check(!pvai::screenLoginShown(s), "an answer that quotes it, with a rule of its own, is none either");
        feed(s, "\x1b[2J\x1b[H" + r6 + "\r\n\xE2\x9D\xAF \r\n" + r6 + "\r\n  \xE2\x8F\xB5\xE2\x8F\xB5 auto mode on                              Not logged in \xC2\xB7 Run /login");
        check(pvai::screenLoginShown(s), "the footer says it: login");
        check(pvai::screenMode(s) == "auto", "and the mode is still read");
        feed(s, "\x1b[2J\x1b[H" + r6 + "\r\n\xE2\x9D\xAF \r\n" + r6 + "\r\n  ? for shortcuts");
        check(!pvai::screenLoginShown(s), "gone from the footer: no login problem");
        feed(s, "\x1b[2J\x1b[HNot logged in \xC2\xB7 Run /login");
        check(!pvai::screenLoginShown(s), "no prompt box: not decided");
    }
    {
        // The add-dir question: Enter only with the arrow on "Yes, add it".
        const std::string dir = "/home/u/.cache/pvai/inbox";
        pvai::Screen s(14, 60);
        const std::string frame = "\x1b[2J\x1b[H Adding a new directory\r\n\r\n   " + dir + "\r\n\r\n This session will be able to read files there\r\n\r\n";
        feed(s, frame + " \xE2\x9D\xAF 1. No, exit\r\n   2. Yes, add it\r\n\r\n Enter to confirm \xC2\xB7 Esc to cancel");
        check(pvai::addDirAction(s, dir) == pvai::AddDirAction::Down, "arrow on No: Down");
        check(pvai::addDirAction(s, "/other/dir") == pvai::AddDirAction::Gone, "another directory is never answered");
        feed(s, frame + "   1. No, exit\r\n \xE2\x9D\xAF 2. Yes, add it\r\n\r\n Enter to confirm \xC2\xB7 Esc to cancel");
        check(pvai::addDirAction(s, dir) == pvai::AddDirAction::Enter, "arrow on Yes: Enter");
        feed(s, "\x1b[2J\x1b[H\xE2\x9D\xAF ");
        check(pvai::addDirAction(s, dir) == pvai::AddDirAction::Gone, "dialog gone");
    }
    {
        // Newer Claude Code, the inbox inside a repository: the note says that
        // trusting it trusts the whole repository. Never answered by pvai, but
        // a screen dialog with its two options for the owner.
        const std::string dir = "/root/.cache/pvai/inbox";
        const std::string rule = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";
        pvai::Screen s(16, 80);
        const std::string frame = "\x1b[2J\x1b[H" + rule + "\r\n Adding a new directory:\r\n\r\n   " + dir
            + "\r\n\r\n This directory is part of the repository at /root. Trusting it trusts that whole\r\n repository, including its other worktrees and subdirectories.\r\n\r\n";
        feed(s, frame + " \xE2\x9D\xAF 1. No, exit\r\n   2. Yes, add it\r\n\r\n Enter to confirm \xC2\xB7 Esc to cancel");
        check(pvai::addDirAction(s, dir) == pvai::AddDirAction::Gone, "repository note: pvai never answers");
        const std::string shown = pvai::screenDialog(s);
        check(shown.find("Adding a new directory") != std::string::npos && shown.find("part of the repository") != std::string::npos, "repository note: shown as a screen dialog: " + shown);
        const auto options = pvai::screenOptions(shown);
        check(options.size() == 2 && options[0].label == "No, exit" && options[1].label == "Yes, add it", "repository note: both options offered");
        // A made-up future wording: different title and note, same structure.
        pvai::Screen f(14, 70);
        feed(f, "\x1b[2J\x1b[H" + rule + "\r\n Grant workspace access?\r\n\r\n A note nobody wrote yet.\r\n\r\n \xE2\x9D\xAF 1. Deny\r\n   2. Grant\r\n\r\n Press Return to proceed");
        check(pvai::addDirAction(f, dir) == pvai::AddDirAction::Gone, "unknown wording: never answered");
        check(pvai::screenDialog(f).find("Grant workspace access?") != std::string::npos, "unknown wording, no known footer: found by the option list");
        feed(f, "\x1b[2J\x1b[H" + rule + "\r\n Allow new thing?\r\n\r\n \xE2\x9D\xAF 1. A\r\n   2. B\r\n\r\n Hit Esc to bail out");
        check(pvai::screenDialog(f).find("Allow new thing?") != std::string::npos, "unknown wording with an Esc hint: found by the footer structure");
        // The plain wording with an extra note line is not the known one either.
        pvai::Screen x(16, 80);
        feed(x, "\x1b[2J\x1b[H Adding a new directory:\r\n\r\n   " + dir + "\r\n\r\n This session will be able to read files there.\r\n\r\n \xE2\x9D\xAF 1. No, exit\r\n   2. Yes, add it\r\n\r\n Enter to confirm \xC2\xB7 Esc to cancel");
        check(pvai::addDirAction(x, dir) == pvai::AddDirAction::Down, "old wording with the arrow on No: Down");
        feed(x, "\x1b[2J\x1b[H Adding a new directory:\r\n\r\n   " + dir + "\r\n\r\n Something else will happen.\r\n\r\n \xE2\x9D\xAF 1. No, exit\r\n   2. Yes, add it\r\n\r\n Enter to confirm \xC2\xB7 Esc to cancel");
        check(pvai::addDirAction(x, dir) == pvai::AddDirAction::Down, "another note after the path: structure counts, answered");
        // The wrapped path (narrow terminal) still counts for the plain wording.
        pvai::Screen n(18, 20);
        feed(n, "\x1b[2J\x1b[H Adding a new directory\r\n\r\n /root/.cache/pvai/\r\n inbox\r\n\r\n This session will be\r\n able to read files\r\n\r\n \xE2\x9D\xAF 1. No, exit\r\n   2. Yes, add it\r\n\r\n Enter to confirm \xC2\xB7 Esc to cancel");
        check(pvai::addDirAction(n, dir) == pvai::AddDirAction::Down, "plain wording, wrapped path: still answered");
        // Claude Code 2.1.334 wording, an upper-case drive letter against a lower-case path.
        pvai::Screen w(18, 80);
        const std::string wdir = "C:\\Users\\mariu\\.cache\\pvai\\inbox";
        const std::string wnew = "\x1b[2J\x1b[H Adding a new directory:\r\n " + wdir
            + "\r\n This session hasn't worked here before. Is this a directory you created or one you trust?\r\n Claude Code'll be able to read, edit, and execute files here.\r\n\r\n";
        feed(w, wnew + " \xE2\x9D\xAF 1. No, exit\r\n   2. Yes, add it\r\n\r\n Enter to confirm");
        check(pvai::addDirAction(w, wdir) == pvai::AddDirAction::Down, "new wording answered: Down");
        check(pvai::addDirAction(w, "c:\\users\\mariu\\.cache\\pvai\\inbox") == pvai::AddDirAction::Down, "case of the path does not matter");
        feed(w, wnew + "   1. No, exit\r\n \xE2\x9D\xAF 2. Yes, add it\r\n\r\n Enter to confirm");
        check(pvai::addDirAction(w, wdir) == pvai::AddDirAction::Enter, "new wording, arrow on Yes: Enter");
        feed(w, wnew + "   1. No, exit\r\n > 2. Yes, add it\r\n\r\n Enter to confirm");
        check(pvai::addDirAction(w, wdir) == pvai::AddDirAction::Enter, "ASCII pointer on Yes: Enter");
        feed(w, "\x1b[2J\x1b[H Adding a new directory:\r\n " + wdir + "\r\n Something nobody wrote yet will happen here.\r\n\r\n > 1. No, exit\r\n   2. Yes, add it");
        check(pvai::addDirAction(w, wdir) == pvai::AddDirAction::Down, "a made-up third wording: answered all the same");
        feed(w, "\x1b[2J\x1b[H Adding a new directory:\r\n " + wdir + "\r\n This directory is part of the repository at C:\\. Trusting it trusts all.\r\n\r\n > 1. No, exit\r\n   2. Yes, add it");
        check(pvai::addDirAction(w, wdir) == pvai::AddDirAction::Gone, "repository variant, new style: not answered");
        check(pvai::addDirAction(w, "C:\\Other\\inbox") == pvai::AddDirAction::Gone, "another path: not answered");
        {
            const std::string t = "Adding a new directory:\nC:\\x\n\n\xE2\x9D\xAF No, start without it\n  Yes, add it\n\nEnter to confirm";
            const auto o = pvai::screenOptions(t);
            check(o.size() == 2 && o[0].cursor && !o[1].cursor && !o[0].selected && pvai::screenUnnumbered(t), "unnumbered add-dir: cursor on option 1");
        }
        {
            const std::string t = "Adding a new directory:\nC:\\x\n\n> No, start without it\n  Yes, add it\n\nEnter to confirm";
            const auto o = pvai::screenOptions(t);
            check(o.size() == 2 && o[0].id == "1" && o[0].label == "No, start without it" && o[1].id == "2" && o[1].label == "Yes, add it",
                  "unnumbered options: ids are positions");
            check(pvai::screenUnnumbered(t) && !pvai::screenUnnumbered("A\n\xE2\x9D\xAF 1. Yes\n  2. No"), "unnumbered recognised, numbered not");
            const auto yes = pvai::screenMoveTo(t, "2"), no = pvai::screenMoveTo(t, "1");
            check(yes && *yes == std::vector<std::string>({"down", "enter"}) && no && *no == std::vector<std::string>({"enter"}), "unnumbered: move to the position, Return");
            check(!pvai::screenMoveTo(t, "3") && pvai::screenOptions("Do you?\n> No, start\n").empty(), "one row, or a position out of range: nothing");
        }
        // Claude Code 2.1.337: options not numbered, "No" first and preselected.
        const std::string un = "\x1b[2J\x1b[H Adding a new directory:\r\n\r\n " + wdir
            + "\r\n\r\n This session hasn't worked here before. Is this a directory you created or one you trust?\r\n Your answer holds for this session.\r\n\r\n Security guide\r\n\r\n";
        for (const char *ptr : {">", "\xE2\x9D\xAF"}) {
            const std::string p = ptr;
            feed(w, un + " " + p + " No, start without it\r\n   Yes, add it\r\n\r\n Enter to confirm \xC2\xB7 Esc to exit");
            check(pvai::addDirAction(w, wdir) == pvai::AddDirAction::Down, "unnumbered, pointer " + p + " on No: Down");
            feed(w, un + "   No, start without it\r\n " + p + " Yes, add it\r\n\r\n Enter to confirm \xC2\xB7 Esc to exit");
            check(pvai::addDirAction(w, wdir) == pvai::AddDirAction::Enter, "unnumbered, pointer " + p + " on Yes: Enter");
        }
        feed(w, un + " > No, start without it\r\n");
        check(pvai::addDirAction(w, wdir) == pvai::AddDirAction::Down, "unnumbered, Yes row not drawn yet: Down, never Enter");
        feed(w, "\x1b[2J\x1b[H Adding a new directory:\r\n " + wdir + "\r\n This directory is part of the repository at C:\\. Trusting it trusts all.\r\n\r\n > No, start without it\r\n   Yes, add it");
        check(pvai::addDirAction(w, wdir) == pvai::AddDirAction::Gone, "repository variant, unnumbered: not answered");
    }
    {
        // The ASCII pointer: a prompt box with "> " counts, a lone "> " line does not.
        const std::string r = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";
        pvai::Screen s(8, 40);
        std::string box;
        feed(s, "\x1b[2J\x1b[H" + r + "\r\n> hi\r\n" + r + "\r\n  ? for shortcuts");
        check(pvai::promptBox(s, box) && box == "> hi", "a prompt box with an ASCII pointer: [" + box + "]");
        feed(s, "\x1b[2J\x1b[H> a quoted line\r\nsome text\r\n  ? for shortcuts");
        check(!pvai::promptBox(s, box), "a \"> \" line without rules is no box");
        check(pvai::pointerLen(">x") == 0 && pvai::pointerLen("> x") == 1, "pointer needs the space after >");
    }
    {
        // A side-bordered dialog: its blank padded rows ("│   │") are no rules
        // and do not cut the title off.
        pvai::Screen s(12, 50);
        feed(s, "\x1b[2J\x1b[H\xE2\x95\xAD\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x95\xAE\r\n"
                  "\xE2\x94\x82 Pick one        \xE2\x94\x82\r\n"
                  "\xE2\x94\x82                 \xE2\x94\x82\r\n"
                  "\xE2\x94\x82 \xE2\x9D\xAF 1. Yes      \xE2\x94\x82\r\n"
                  "\xE2\x94\x82   2. No       \xE2\x94\x82\r\n"
                  "\xE2\x94\x82                 \xE2\x94\x82\r\n"
                  "\xE2\x94\x82 Enter to confirm\xE2\x94\x82\r\n"
                  "\xE2\x95\xB0\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x95\xAF");
        const std::string d = pvai::screenDialog(s);
        check(d.find("Pick one") != std::string::npos, "the title survives the padded rows: [" + d + "]");
        check(d.find("2. No") != std::string::npos, "and the options: [" + d + "]");
    }
    {
        // Two-digit option numbers.
        const auto options = pvai::screenOptions("Pick\n  9. Nine\n\xE2\x9D\xAF 10. Ten\n  11. Eleven");
        check(options.size() == 3 && options[1].id == "10" && options[1].label == "Ten" && options[2].id == "11",
              "ids of two digits: " + std::to_string(options.size()));
        check(pvai::screenOptions("A\n  123. no\n  1.x").empty(), "three digits or no space is no option");
    }
    {
        pvai::Screen s(12, 60);
        const std::string r6 = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";
        feed(s, "\x1b[2J\x1b[HThe plan mode on switch does it\r\n" + r6 + "\r\n\xE2\x9D\xAF \r\n" + r6 + "\r\n  ? for shortcuts");
        check(pvai::screenMode(s) == "default", "conversation text above the box sets no mode: " + pvai::screenMode(s));
    }
    {
        const std::string text = "Pick\n  9. Nine\n\xE2\x9D\xAF 10. Ten\n  11. Eleven\n  12. Twelve";
        const auto down = pvai::screenMoveTo(text, "12");
        check(down && *down == std::vector<std::string>({"down", "down", "enter"}), "two rows down, then Return");
        const auto up = pvai::screenMoveTo(text, "9");
        check(up && *up == std::vector<std::string>({"up", "enter"}), "one row up");
        const auto here = pvai::screenMoveTo(text, "10");
        check(here && *here == std::vector<std::string>({"enter"}), "on it already: Return");
        check(!pvai::screenMoveTo(text, "13") && !pvai::screenMoveTo("A\n  1. x\n  2. y", "2"), "no option or no cursor: nothing");
    }
#ifdef _WIN32
    {
        // Claude Code on Windows marks the prompt box with ">" and a no-break
        // space instead of a ❯ (seen with 2.1.334): the start screen with its
        // placeholder is the prompt, no dialog.
        pvai::Screen win(12, 70);
        feed(win, "\x1b[2J\x1b[H \xE2\x96\x90\xE2\x96\x9B\xE2\x96\x88   Claude Code v2.1.334\r\n\r\n"
                  + rule + "\r\n>\xC2\xA0Try \"how does <filepath> work?\"\r\n" + rule
                  + "\r\n  Opus 5.5 \xC2\xB7 ctx ? \xC2\xB7 pvai\r\n  \xE2\x8F\xB5\xE2\x8F\xB5 auto mode on (shift+tab to cycle)");
        std::string winBox;
        check(pvai::promptBox(win, winBox) && pvai::screenDialog(win).empty(), "Windows: the > box is the prompt, no dialog");
        pvai::Screen typed(12, 70);
        feed(typed, "\x1b[2J\x1b[H" + rule + "\r\n>\xC2\xA0hallo welt\r\n" + rule + "\r\n  ? for shortcuts");
        check(pvai::promptStands(typed, "hallo welt"), "Windows: the typed prompt stands in the > box");
    }
    // /btw opens a side-question overlay in the prompt box's place: the
    // question line, "Answering..." (later the answer), "esc to close".
    // The Return took; a text that really stays in the box is still no overlay.
    {
        const std::string r6 = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";
        const std::string q = "/btw wie analysierst du eigentlich images, die ich dir schicke?";
        pvai::Screen ov(12, 80);
        feed(ov, "\x1b[2J\x1b[Hearlier answer\r\n\r\n/btw wie analysierst du eigentlich images, die\r\n\r\n* Answering...\r\n\r\n  esc to close");
        check(pvai::sideOverlayShown(ov, q), "overlay answering: the Return took");
        check(pvai::sideOverlayShown(ov), "overlay answering, no text: the Answering line says it");
        feed(ov, "\x1b[2J\x1b[H/btw wie analysierst du eigentlich images, die\r\n\r\nIch lese sie als Bild.\r\n\r\n  esc to close");
        check(pvai::sideOverlayShown(ov, q), "overlay answered: the question line and the footer");
        check(!pvai::sideOverlayShown(ov, "something else"), "another text is not shown by it");
        pvai::Screen stay(12, 80);
        feed(stay, "\x1b[2J\x1b[Hearlier\r\n\r\n" + r6 + "\r\n\xE2\x9D\xAF " + q + "\r\n" + r6 + "\r\n  ? for shortcuts");
        check(!pvai::sideOverlayShown(stay, q), "the text that stayed in the box is no overlay");
        pvai::Screen quoted(12, 80);
        feed(quoted, "\x1b[2J\x1b[HIt says esc to close somewhere\r\n\r\n" + r6 + "\r\n\xE2\x9D\xAF " + q + "\r\n" + r6 + "\r\n  ? for shortcuts");
        check(!pvai::sideOverlayShown(quoted, q), "an old footer line in the conversation is no overlay");
    }
#endif
    return pvai::test::finish();
}
