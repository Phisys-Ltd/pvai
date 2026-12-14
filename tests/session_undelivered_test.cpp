// Prompts a wrapper could not deliver: failed checks, undelivered dialogs, versions of the wrapper, the test hook.
//
// usage: pvai-session-undelivered-test /path/to/pvai
#include "session_support.h"

using namespace pvai;
using namespace pvai::test;

int main(int argc, char **argv)
{
    if (argc == 3 && std::string(argv[1]) == "--fake-kimi")
        return relay(argv[2]);
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s /path/to/pvai\n", argv[0]);
        return 2;
    }
    Fixture fixture(argv[0], argv[1], {false, false});
    FIXTURE_NAMES

    // The terminal session the checks below work on.
    LineClient wrapper;
    wrapper.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wterm"}, {"cwd", project}, {"label", "term"}});
    waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "starting"; });
    hook("wterm", {{"hook_event_name", "SessionStart"}, {"session_id", "running-1"}, {"source", "startup"}});
    json term = waitSession(a, "wterm", [](const json &s) { return s.value("state", "") == "idle"; });

    // An undelivered prompt (since the wrapper sends a reason): after the
    // third failed check it is `undelivered`, not a screen dialog, unless a
    // dialog really stands on the screen.
    {
        LineClient uw;
        uw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wundel"}, {"cwd", project}, {"label", "undel"}, {"restart", true}, {"verify", true}, {"clear", true}});
        hook("wundel", {{"hook_event_name", "SessionStart"}, {"session_id", "undel-1"}, {"source", "startup"}});
        check(!waitSession(a, "wundel", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "undelivered: idle");
        const std::string longText = "Bitte " + std::string(400, 'x');
        const std::string lower = "Next steps:\n1. do this\n2. do that";
        a.send({{"type", "prompt"}, {"ref", 200}, {"session", "wundel"}, {"text", longText}});
        for (int i = 0; i < 3; ++i) {
            check(uw.next("type", {}, 20000).value("text", "") == longText, "undelivered: typed, try " + std::to_string(i + 1));
            if (i == 0)
                uw.send({{"type", "typed"}, {"ok", false}, {"reason", "paste-not-shown"}, {"screen", lower},
                         {"box", ""}, {"expected", "\xF0\x9F\x8E\x99 Bitte"}});
            else
                uw.send({{"type", "typed"}, {"ok", false}, {"reason", "no-box"}, {"screen", lower}});
            uw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        }
        const json gist = a.next("attention", [](const json &m) { return m.value("session", "") == "wundel" && m.value("kind", "") == "undelivered"; }, 20000);
        check(gist.value("text", "") == longText.substr(0, 40) + "\xE2\x80\xA6", "undelivered: attention with the first 40 characters: " + gist.dump());
        json card = waitSession(a, "wundel", [](const json &s) { return s.value("dialog", json()) == "undelivered"; });
        const json info = sub(card, "dialogInfo");
        check(card.value("state", "") == "waiting" && card.value("queued", 0) == 1 && info.value("text", "") == longText.substr(0, 300) + "\xE2\x80\xA6"
                  && info.value("reason", "") == "no-box" && info.value("message", "") == "The prompt box was not visible."
                  && info.value("screen", "") == lower && info.contains("inBox") && info["inBox"] == false,
              "undelivered: dialogInfo has text, reason, message, screen: " + card.dump());
        const std::string log = readFile(daemonLog);
        check(log.find("typed check failed (paste-not-shown)") != std::string::npos
                  && log.find("paste not shown, box \"\", expected \"\\xf0\\x9f\\x8e\\x99 Bitte\"") != std::string::npos,
              "undelivered: paste-not-shown logs the box and the expected text escaped");
        check(log.find("typed check failed (no-box)") != std::string::npos && log.find("typed check failed 3 times (no-box), waits for the owner") != std::string::npos,
              "undelivered: the log names the reason");
        check(log.find("typed check failed (paste-not-shown) [screen: Next steps: | 1. do this | 2. do that]") != std::string::npos
                  && log.find("waits for the owner [screen: Next steps: | 1. do this | 2. do that]") != std::string::npos,
              "undelivered: every failed check logs the box and footer of the screen");
        check(uw.next("type", {}, 1500).empty(), "undelivered: not typed again by itself");
        // allow: tried again with the check, no key goes to Claude Code
        a.send({{"type", "answer"}, {"ref", 201}, {"session", "wundel"}, {"choice", "allow"}});
        uw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        // It fails again until it gives up once more, with a new reason.
        for (int i = 0; i < 3; ++i) {
            const json retry = uw.next("type", {}, 20000);
            check(retry.value("verify", false) && retry.value("text", "") == longText, "undelivered: allow types it with the check, try " + std::to_string(i + 1));
            uw.send({{"type", "typed"}, {"ok", false}, {"reason", "paste-not-shown"}, {"screen", lower}});
            uw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        }
        card = waitSession(a, "wundel", [](const json &s) { return s.value("dialog", json()) == "undelivered" && sub(s, "dialogInfo").value("reason", "") == "paste-not-shown"; }, 5000);
        check(!card.empty(), "undelivered: again after allow, with the new reason");
        a.send({{"type", "answer"}, {"ref", 202}, {"session", "wundel"}, {"choice", "send"}});
        const json anyway = uw.next("type");
        check(anyway.value("text", "") == longText && !anyway.value("verify", true), "undelivered: send types it without the check");
        uw.send({{"type", "typed"}, {"ok", true}});
        hook("wundel", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "undel-1"}, {"prompt", longText}});
        check(a.next("delivered", [](const json &m) { return m.value("ref", 0) == 200; }).value("session", "") == "wundel", "undelivered: send delivers it");
        hook("wundel", {{"hook_event_name", "Stop"}, {"session_id", "undel-1"}, {"last_assistant_message", "Ok."}});
        check(!waitSession(a, "wundel", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "undelivered: idle again");

        // deny gives it up: dropped, idle, the dialog closed
        a.send({{"type", "prompt"}, {"ref", 203}, {"session", "wundel"}, {"text", "zweiter"}});
        for (int i = 0; i < 3; ++i) {
            check(uw.next("type", {}, 20000).value("text", "") == "zweiter", "undelivered deny: typed");
            uw.send({{"type", "typed"}, {"ok", false}, {"reason", "draft"}, {"screen", lower}});
            uw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        }
        check(!waitSession(a, "wundel", [](const json &s) { return s.value("dialog", json()) == "undelivered"; }, 20000).empty(), "undelivered deny: the dialog");
        a.send({{"type", "answer"}, {"ref", 204}, {"session", "wundel"}, {"choice", "deny"}});
        const json gone = a.next("dropped", [](const json &m) { return m["prompts"][0].value("ref", 0) == 203; }, 3000);
        check(!gone.empty() && gone["prompts"][0].value("text", "") == "zweiter", "undelivered deny: dropped with the text: " + gone.dump());
        check(!waitSession(a, "wundel", [](const json &s) { return s.value("state", "") == "idle" && s.value("dialog", json()).is_null() && s.value("queued", -1) == 0; }).empty(),
              "undelivered deny: idle, no dialog, queue empty");

        // its own prompt stands in the box: inBox, send refused, allow and deny clear the box
        {
            const std::string rule = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";
            const std::string standing = "Some earlier lines\n" + rule + "\n\xE2\x9D\xAF vierter\n" + rule + "\n";
            const auto fail3 = [&](int ref) {
                for (int i = 0; i < 3; ++i) {
                    check(uw.next("type", {}, 20000).value("text", "") == "vierter", "undelivered inBox: typed " + std::to_string(ref));
                    uw.send({{"type", "typed"}, {"ok", false}, {"reason", "draft"}, {"screen", standing}});
                    uw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
                }
            };
            a.send({{"type", "prompt"}, {"ref", 210}, {"session", "wundel"}, {"text", "vierter"}});
            fail3(210);
            card = waitSession(a, "wundel", [](const json &s) { return s.value("dialog", json()) == "undelivered"; }, 20000);
            check(!card.empty() && sub(card, "dialogInfo").value("inBox", false) && sub(card, "dialogInfo").value("reason", "") == "draft"
                      && sub(card, "dialogInfo").value("message", "") == "The prompt stands in the box, not sent.",
                  "undelivered inBox: inBox true, real reason: " + card.dump());
            a.send({{"type", "answer"}, {"ref", 211}, {"session", "wundel"}, {"choice", "send"}});
            check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 211; }).value("reason", "") == "bad-choice", "undelivered inBox: send is bad-choice");
            check(uw.next("type", {}, 1000).empty(), "undelivered inBox: send typed nothing");
            a.send({{"type", "answer"}, {"ref", 212}, {"session", "wundel"}, {"choice", "allow"}});
            check(!uw.next("clear", {}, 3000).empty(), "undelivered inBox: allow clears the box");
            uw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
            fail3(212);
            card = waitSession(a, "wundel", [](const json &s) { return s.value("dialog", json()) == "undelivered"; }, 20000);
            check(!card.empty(), "undelivered inBox: the dialog again after the retry");
            a.send({{"type", "answer"}, {"ref", 213}, {"session", "wundel"}, {"choice", "deny"}});
            check(!uw.next("clear", {}, 3000).empty(), "undelivered inBox: deny clears the box");
            check(!a.next("dropped", [](const json &m) { return m["prompts"][0].value("ref", 0) == 210; }, 3000).empty(), "undelivered inBox: deny drops it");
            check(!waitSession(a, "wundel", [](const json &s) { return s.value("state", "") == "idle" && s.value("dialog", json()).is_null(); }).empty(), "undelivered inBox: idle");
        }

        // a Windows box marks its row with "> " instead of the pointer: inBox as well
        {
            const std::string rule = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";
            const std::string winBox = "Some earlier lines\n" + rule + "\n> /context\n" + rule + "\n";
            a.send({{"type", "prompt"}, {"ref", 220}, {"session", "wundel"}, {"text", "/context"}});
            for (int i = 0; i < 3; ++i) {
                check(uw.next("type", {}, 20000).value("text", "") == "/context", "undelivered inBox windows: typed");
                uw.send({{"type", "typed"}, {"ok", false}, {"reason", "draft"}, {"screen", winBox}});
                uw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
            }
            card = waitSession(a, "wundel", [](const json &s) { return s.value("dialog", json()) == "undelivered"; }, 20000);
            check(!card.empty() && sub(card, "dialogInfo").value("inBox", false), "undelivered inBox windows: a \"> \" box gives inBox true: " + card.dump());
            a.send({{"type", "answer"}, {"ref", 221}, {"session", "wundel"}, {"choice", "deny"}});
            check(!uw.next("clear", {}, 3000).empty(), "undelivered inBox windows: deny clears the box");
            check(!waitSession(a, "wundel", [](const json &s) { return s.value("state", "") == "idle" && s.value("dialog", json()).is_null(); }).empty(), "undelivered inBox windows: idle");
        }

        // Transient reasons (drawing, typing, held) are no strikes: three of
        // them in a row (the old limit) and the fourth try goes in.
        {
            a.send({{"type", "prompt"}, {"ref", 230}, {"session", "wundel"}, {"text", "busy one"}});
            const char *reasons[] = {"drawing", "typing", "held"};
            for (int i = 0; i < 3; ++i) {
                check(uw.next("type", {}, 20000).value("text", "") == "busy one", "transient: typed, try " + std::to_string(i + 1));
                uw.send({{"type", "typed"}, {"ok", false}, {"reason", reasons[i]}, {"screen", lower + std::to_string(i)}});
                uw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
            }
            check(uw.next("type", {}, 20000).value("text", "") == "busy one", "transient: typed a fourth time");
            uw.send({{"type", "typed"}, {"ok", true}});
            hook("wundel", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "undel-1"}, {"prompt", "busy one"}});
            check(!a.next("delivered", [](const json &m) { return m.value("ref", 0) == 230; }, 5000).empty(), "transient: delivered after three busy refusals");
            hook("wundel", {{"hook_event_name", "Stop"}, {"session_id", "undel-1"}, {"last_assistant_message", "Ok."}});
            check(!waitSession(a, "wundel", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "transient: idle again");
            check(readFile(daemonLog).find("typed check failed 3 times (drawing)") == std::string::npos, "transient: no three-strike give-up for drawing");

            // Drawing for longer than the bound: undelivered with that reason.
            a.send({{"type", "prompt"}, {"ref", 231}, {"session", "wundel"}, {"text", "busy two"}});
            json bounded;
            for (int i = 0; i < 20 && bounded.empty(); ++i) {
                if (uw.next("type", {}, 3000).value("text", "") != "busy two")
                    continue;
                uw.send({{"type", "typed"}, {"ok", false}, {"reason", "drawing"}, {"screen", lower + std::to_string(i)}});
                uw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
                bounded = waitSession(a, "wundel", [](const json &s) { return s.value("dialog", json()) == "undelivered"; }, 300);
            }
            check(!bounded.empty() && sub(bounded, "dialogInfo").value("reason", "") == "drawing", "transient: drawing past the bound is undelivered with reason drawing: " + bounded.dump());
            a.send({{"type", "answer"}, {"ref", 232}, {"session", "wundel"}, {"choice", "deny"}});
            check(!a.next("dropped", [](const json &m) { return m["prompts"][0].value("ref", 0) == 231; }, 3000).empty(), "transient: deny drops it");
            check(!waitSession(a, "wundel", [](const json &s) { return s.value("state", "") == "idle" && s.value("dialog", json()).is_null(); }).empty(), "transient: idle after deny");
        }

        // a real dialog on the screen keeps today's screen dialog
        a.send({{"type", "prompt"}, {"ref", 205}, {"session", "wundel"}, {"text", "dritter"}});
        const std::string question = "Something new\n\xE2\x9D\xAF 1. Yes";
        for (int i = 0; i < 3; ++i) {
            if (i > 0) // a retry waits for a free prompt: the dialog came and went
                uw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
            check(uw.next("type", {}, 20000).value("text", "") == "dritter", "undelivered screen: typed");
            uw.send({{"type", "screen"}, {"dialog", question}, {"prompt", false}});
            uw.send({{"type", "typed"}, {"ok", false}, {"reason", "dialog"}, {"screen", question}});
        }
        card = waitSession(a, "wundel", [](const json &s) { return s.value("dialog", json()) == "screen"; }, 20000);
        check(!card.empty() && sub(card, "dialogInfo").value("text", "") == question, "a real dialog: still a screen dialog: " + card.dump());
        check(a.next("attention", [](const json &m) { return m.value("session", "") == "wundel" && m.value("kind", "") == "stuck"; }, 1000).value("text", "") == "dritter",
              "and the stuck attention as before");
    }

    // A wrapper of another version says so in the undelivered dialog's message.
    {
        LineClient ow;
        ow.send({{"type", "register"}, {"claudePid", 4242}, {"version", "0.9.5"}, {"id", "wold"}, {"cwd", project}, {"label", "old"}, {"restart", true}, {"verify", true}, {"clear", true}});
        hook("wold", {{"hook_event_name", "SessionStart"}, {"session_id", "old-1"}, {"source", "startup"}});
        check(!waitSession(a, "wold", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "old wrapper: idle");
        a.send({{"type", "testUndelivered"}, {"ref", 1690}, {"session", "wold"}, {"reason", "no-box"}, {"inBox", false}});
        check(!a.next("testArmed", [](const json &m) { return m.value("ref", 0) == 1690; }).empty(), "old wrapper: armed");
        a.send({{"type", "prompt"}, {"ref", 1691}, {"session", "wold"}, {"text", "alt"}});
        const json card = waitSession(a, "wold", [](const json &s) { return s.value("dialog", json()) == "undelivered"; });
        const std::string message = sub(card, "dialogInfo").value("message", "");
        check(message.find("The prompt box was not visible.") == 0 && message.find("pvai run is 0.9.5, the daemon " + std::string(kVersion)) != std::string::npos,
              "old wrapper: the dialog names both versions: " + message);
    }

    // The hidden test hook (pvai test-undelivered): the next prompt ends undelivered.
    {
        LineClient tw;
        tw.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wtest"}, {"cwd", project}, {"label", "tst"}, {"restart", true}, {"verify", true}, {"clear", true}});
        hook("wtest", {{"hook_event_name", "SessionStart"}, {"session_id", "tst-1"}, {"source", "startup"}});
        check(!waitSession(a, "wtest", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "test hook: idle");
        const auto isCard = [](const json &s) { return s.value("dialog", json()) == "undelivered"; };
        // bad input and unknown sessions
        a.send({{"type", "testUndelivered"}, {"ref", 1700}, {"session", "wtest"}, {"reason", "nonsense"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 1700; }).value("reason", "") == "bad-reason", "test hook: unknown reason refused");
        a.send({{"type", "testUndelivered"}, {"ref", 1699}, {"session", "wtest"}, {"reason", "dialog"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 1699; }).value("reason", "") == "bad-reason", "test hook: reason dialog refused");
        a.send({{"type", "testUndelivered"}, {"ref", 1701}, {"session", "nope"}, {"reason", "no-box"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 1701; }).value("reason", "") == "unknown-session", "test hook: unknown session refused");
        // without --in-box: nothing typed, the dialog at once
        a.send({{"type", "testUndelivered"}, {"ref", 1702}, {"session", "wtest"}, {"reason", "no-box"}, {"inBox", false}});
        const json armed = a.next("testArmed", [](const json &m) { return m.value("ref", 0) == 1702; });
        check(armed.value("reason", "") == "no-box" && !armed.value("inBox", true), "test hook: armed: " + armed.dump());
        a.send({{"type", "prompt"}, {"ref", 1703}, {"session", "wtest"}, {"text", "erster test"}});
        json card = waitSession(a, "wtest", isCard);
        check(!card.empty() && sub(card, "dialogInfo").value("reason", "") == "no-box" && !sub(card, "dialogInfo").value("inBox", true)
                  && sub(card, "dialogInfo").value("text", "") == "erster test" && card["queued"] == 1,
              "test hook: undelivered with the chosen reason, not in the box: " + card.dump());
        check(tw.next("type", {}, 1000).empty(), "test hook: nothing was typed");
        // one shot: allow types it normally
        tw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        a.send({{"type", "answer"}, {"ref", 1704}, {"session", "wtest"}, {"choice", "allow"}});
        const json again = tw.next("type", {}, 5000);
        check(again.value("text", "") == "erster test" && again.value("verify", false) && !again.value("noReturn", false), "test hook: one shot, the retry types normally: " + again.dump());
        tw.send({{"type", "typed"}, {"ok", true}, {"how", "shown"}});
        hook("wtest", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "tst-1"}, {"prompt", "erster test"}});
        hook("wtest", {{"hook_event_name", "Stop"}, {"session_id", "tst-1"}, {"last_assistant_message", "Ok."}});
        check(!waitSession(a, "wtest", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "test hook: idle again");

        // --in-box: pasted without Return, inBox true, allow clears and retries
        const std::string rule = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80";
        const std::string standing = "Some earlier lines\n" + rule + "\n\xE2\x9D\xAF zweiter test\n" + rule + "\n";
        a.send({{"type", "testUndelivered"}, {"ref", 1710}, {"session", "wtest"}, {"reason", "held"}, {"inBox", true}});
        check(a.next("testArmed", [](const json &m) { return m.value("ref", 0) == 1710; }).value("inBox", false), "test hook: armed in box");
        a.send({{"type", "prompt"}, {"ref", 1711}, {"session", "wtest"}, {"text", "zweiter test"}});
        const json pasted = tw.next("type", {}, 5000);
        check(pasted.value("text", "") == "zweiter test" && pasted.value("noReturn", false), "test hook: pasted without Return: " + pasted.dump());
        tw.send({{"type", "typed"}, {"ok", true}, {"how", "pasted"}, {"screen", standing}});
        card = waitSession(a, "wtest", isCard);
        check(!card.empty() && sub(card, "dialogInfo").value("inBox", false) && sub(card, "dialogInfo").value("reason", "") == "held"
                  && sub(card, "dialogInfo").value("message", "") == "The prompt stands in the box, not sent.",
              "test hook: undelivered, in the box: " + card.dump());
        a.send({{"type", "answer"}, {"ref", 1712}, {"session", "wtest"}, {"choice", "send"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 1712; }).value("reason", "") == "bad-choice", "test hook: send is bad-choice in the box");
        a.send({{"type", "answer"}, {"ref", 1713}, {"session", "wtest"}, {"choice", "allow"}});
        check(!tw.next("clear", {}, 3000).empty(), "test hook: allow clears the box");
        tw.send({{"type", "screen"}, {"dialog", nullptr}, {"prompt", true}});
        const json retry = tw.next("type", {}, 5000);
        check(retry.value("text", "") == "zweiter test" && retry.value("verify", false) && !retry.value("noReturn", false), "test hook: allow retries normally: " + retry.dump());
        tw.send({{"type", "typed"}, {"ok", true}, {"how", "shown"}});
        hook("wtest", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "tst-1"}, {"prompt", "zweiter test"}});
        hook("wtest", {{"hook_event_name", "Stop"}, {"session_id", "tst-1"}, {"last_assistant_message", "Ok."}});
        check(!waitSession(a, "wtest", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "test hook: idle after the retry");

        // in box + deny drops it; an interrupt disarms
        a.send({{"type", "testUndelivered"}, {"ref", 1720}, {"session", "wtest"}, {"reason", "draft"}, {"inBox", true}});
        a.next("testArmed", [](const json &m) { return m.value("ref", 0) == 1720; });
        a.send({{"type", "prompt"}, {"ref", 1721}, {"session", "wtest"}, {"text", "dritter test"}});
        tw.next("type", {}, 5000);
        tw.send({{"type", "typed"}, {"ok", true}, {"how", "pasted"}, {"screen", standing}});
        check(!waitSession(a, "wtest", isCard).empty(), "test hook: the dialog for deny");
        a.send({{"type", "answer"}, {"ref", 1722}, {"session", "wtest"}, {"choice", "deny"}});
        check(!tw.next("clear", {}, 3000).empty(), "test hook: deny clears the box");
        check(!a.next("dropped", [](const json &m) { return m["prompts"][0].value("ref", 0) == 1721; }, 3000).empty(), "test hook: deny drops it");
        check(!waitSession(a, "wtest", [](const json &s) { return s.value("state", "") == "idle" && s.value("dialog", json()).is_null(); }).empty(), "test hook: idle after deny");
        // update-installed: the state of a real failed Return, restart is accepted
        a.send({{"type", "testUndelivered"}, {"ref", 1750}, {"session", "wtest"}, {"reason", "update-installed"}});
        a.next("testArmed", [](const json &m) { return m.value("ref", 0) == 1750; });
        a.send({{"type", "prompt"}, {"ref", 1751}, {"session", "wtest"}, {"text", "update test"}});
        card = waitSession(a, "wtest", isCard);
        check(!card.empty() && sub(card, "dialogInfo").value("reason", "") == "update-installed" && card["queued"] == 1, "test hook: update-installed dialog: " + card.dump());
        a.send({{"type", "restart"}, {"ref", 1752}, {"session", "wtest"}});
        check(!a.next("restarting", {}, 2000).empty(), "test hook: restart is accepted for update-installed");
        check(!tw.next("restart", {}, 2000).empty(), "test hook: the wrapper restarts");
        hook("wtest", {{"hook_event_name", "SessionStart"}, {"session_id", "tst-1"}, {"source", "resume"}});
        check(tw.next("type", {}, 5000).value("text", "") == "update test", "test hook: the prompt goes in after the restart");
        tw.send({{"type", "typed"}, {"ok", true}});
        hook("wtest", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "tst-1"}, {"prompt", "update test"}});
        hook("wtest", {{"hook_event_name", "Stop"}, {"session_id", "tst-1"}, {"last_assistant_message", "Ok."}});
        check(!waitSession(a, "wtest", [](const json &s) { return s.value("state", "") == "idle"; }).empty(), "test hook: idle after the update restart");
        // return-ignored: deny drops it as after a real failed Return
        a.send({{"type", "testUndelivered"}, {"ref", 1760}, {"session", "wtest"}, {"reason", "return-ignored"}});
        a.next("testArmed", [](const json &m) { return m.value("ref", 0) == 1760; });
        a.send({{"type", "prompt"}, {"ref", 1761}, {"session", "wtest"}, {"text", "ignored test"}});
        card = waitSession(a, "wtest", isCard);
        check(!card.empty() && sub(card, "dialogInfo").value("reason", "") == "return-ignored", "test hook: return-ignored dialog: " + card.dump());
        a.send({{"type", "answer"}, {"ref", 1762}, {"session", "wtest"}, {"choice", "deny"}});
        check(!a.next("dropped", [](const json &m) { return m["prompts"][0].value("ref", 0) == 1761; }, 3000).empty(), "test hook: deny drops the return-ignored prompt");
        check(!waitSession(a, "wtest", [](const json &s) { return s.value("state", "") == "idle" && s.value("dialog", json()).is_null(); }).empty(), "test hook: idle after deny of return-ignored");
        a.send({{"type", "testUndelivered"}, {"ref", 1730}, {"session", "wtest"}, {"reason", "typing"}});
        a.next("testArmed", [](const json &m) { return m.value("ref", 0) == 1730; });
        a.send({{"type", "interrupt"}, {"ref", 1731}, {"session", "wtest"}});
        a.send({{"type", "prompt"}, {"ref", 1732}, {"session", "wtest"}, {"text", "vierter test"}});
        check(tw.next("type", {}, 5000).value("text", "") == "vierter test", "test hook: an interrupt disarms, the prompt is typed");
        tw.send({{"type", "typed"}, {"ok", true}, {"how", "shown"}});
        hook("wtest", {{"hook_event_name", "UserPromptSubmit"}, {"session_id", "tst-1"}, {"prompt", "vierter test"}});
        hook("wtest", {{"hook_event_name", "Stop"}, {"session_id", "tst-1"}, {"last_assistant_message", "Ok."}});
        // --in-box needs a wrapper of the daemon's version
        LineClient oldw;
        oldw.send({{"type", "register"}, {"claudePid", 4242}, {"version", "0.9.0"}, {"id", "wtestold"}, {"cwd", project}, {"label", "tsto"}, {"restart", true}, {"verify", true}, {"clear", true}});
        check(!waitSession(a, "wtestold", [](const json &) { return true; }).empty(), "test hook: old wrapper registered");
        a.send({{"type", "testUndelivered"}, {"ref", 1741}, {"session", "wtestold"}, {"reason", "no-box"}, {"inBox", true}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 1741; }).value("reason", "") == "not-supported", "test hook: --in-box with an older wrapper is not-supported");
        a.send({{"type", "testUndelivered"}, {"ref", 1742}, {"session", "wtestold"}, {"reason", "no-box"}});
        check(a.next("testArmed", [](const json &m) { return m.value("ref", 0) == 1742; }).value("session", "") == "wtestold", "test hook: without --in-box an older wrapper is fine");
        // an older wrapper without verify cannot do it
        LineClient plain;
        plain.send({{"type", "register"}, {"claudePid", 4242}, {"version", kVersion}, {"id", "wtestplain"}, {"cwd", project}, {"label", "tstp"}, {"restart", true}});
        waitSession(a, "wtestplain", [](const json &) { return true; });
        a.send({{"type", "testUndelivered"}, {"ref", 1740}, {"session", "wtestplain"}, {"reason", "no-box"}});
        check(a.next("rejected", [](const json &m) { return m.value("ref", 0) == 1740; }).value("reason", "") == "not-supported", "test hook: a wrapper without verify is not-supported");
    }


    daemon.stop();
    return finish();
}
