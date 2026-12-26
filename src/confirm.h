// Asking the user of this computer on its screen whether a device may pair
// (docs/PROTOCOL.md, "Pairing by comparison code", since 0.15.1). The daemon
// runs a child process and takes its exit status: 0 allows, anything else not.
// All that depends on the platform is in confirm.cpp.
#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pvai {

// Whether this daemon can ask on the screen.
bool confirmerAvailable();

// The program to run and its arguments. `self` is the daemon's own binary;
// PVAI_TEST_CONFIRM (tests) names a program to run instead; "none" there means
// this daemon cannot ask.
struct ConfirmerCommand {
    std::string program;
    std::vector<std::string> args;
};
ConfirmerCommand confirmerCommand(const std::string &self, const std::string &name, const std::string &code, long long seconds);

// The dialog's words in one language.
struct ConfirmText {
    const char *language;
    const char *header;
    const char *message; // {name} and {code} are filled in
    const char *deny;    // the default button
    const char *allow;
};
// Every language there are words for; English first.
std::span<const ConfirmText> confirmTexts();
// The words for a language code; English for one there are none for.
const ConfirmText &confirmText(std::string_view language);
// The code of the dialog's language, one of confirmTexts(): the system's first
// preferred language on macOS, else LC_ALL, LC_MESSAGES or LANG (those also
// with PVAI_TEST_CONFIRM).
std::string dialogLanguage();
// `text.message` filled in; the six digits of `code` are shown as 123 456.
std::string confirmMessage(const ConfirmText &text, const std::string &name, const std::string &code);

// `pvai confirm-pair --name NAME --code CODE --seconds N`: shows the dialog.
int runConfirmPair(const std::vector<std::string> &args);

} // namespace pvai
