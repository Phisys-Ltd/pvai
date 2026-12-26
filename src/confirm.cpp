#include "confirm.h"

#include <cstdlib>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif

namespace pvai {

namespace {

const ConfirmText kTexts[] = {
    {"en", "pvai: pair this computer",
     "\"{name}\" on this computer wants to pair with pvai.\n\nCode: {code}\n\nAllow only if PhiVoice AI shows the same code.",
     "Don't Allow", "Allow"},
    {"de", "pvai: Diesen Computer koppeln",
     "„{name}“ auf diesem Computer möchte sich mit pvai koppeln.\n\nCode: {code}\n\nErlaube es nur, wenn PhiVoice AI denselben Code zeigt.",
     "Nicht erlauben", "Erlauben"},
    {"es", "pvai: vincular este ordenador",
     "«{name}» en este ordenador quiere vincularse con pvai.\n\nCódigo: {code}\n\nPermítelo solo si PhiVoice AI muestra el mismo código.",
     "No permitir", "Permitir"},
    {"fr", "pvai : jumeler cet ordinateur",
     "« {name} » sur cet ordinateur souhaite se jumeler avec pvai.\n\nCode : {code}\n\nN’autorisez que si PhiVoice AI affiche le même code.",
     "Ne pas autoriser", "Autoriser"},
    {"it", "pvai: abbina questo computer",
     "“{name}” su questo computer vuole abbinarsi a pvai.\n\nCodice: {code}\n\nConsenti solo se PhiVoice AI mostra lo stesso codice.",
     "Non consentire", "Consenti"},
};

std::string testProgram()
{
    const char *value = std::getenv("PVAI_TEST_CONFIRM");
    return value ? value : "";
}

// "de" of "de_DE.UTF-8"; empty when no variable says anything.
std::string environmentLanguage()
{
    for (const char *name : {"LC_ALL", "LC_MESSAGES", "LANG"})
        if (const char *value = std::getenv(name); value && *value) {
            const std::string text = value;
            return text.substr(0, text.find_first_of("_.@-"));
        }
    return {};
}

#if defined(__APPLE__)

bool platformAvailable()
{
    return true;
}

// "de" of the first preferred language, "de-DE".
std::string systemLanguage()
{
    std::string language;
    if (const CFArrayRef preferred = CFLocaleCopyPreferredLanguages()) {
        if (CFArrayGetCount(preferred) > 0) {
            char buffer[64] = {};
            const auto first = static_cast<CFStringRef>(CFArrayGetValueAtIndex(preferred, 0));
            if (CFStringGetCString(first, buffer, sizeof buffer, kCFStringEncodingUTF8))
                language.assign(buffer, 2);
        }
        CFRelease(preferred);
    }
    return language;
}

// Whether Allow was pressed; no answer within `seconds` comes back as the
// cancel response.
bool askOnScreen(const std::string &name, const std::string &code, long long seconds)
{
    const ConfirmText &text = confirmText(dialogLanguage());
    auto string = [](const std::string &value) {
        return CFStringCreateWithCString(kCFAllocatorDefault, value.c_str(), kCFStringEncodingUTF8);
    };
    const CFStringRef header = string(text.header);
    const CFStringRef message = string(confirmMessage(text, name, code));
    const CFStringRef deny = string(text.deny);
    const CFStringRef allow = string(text.allow);
    bool allowed = false;
    if (header && message && deny && allow) {
        CFOptionFlags response = 0;
        const SInt32 failed = CFUserNotificationDisplayAlert(static_cast<CFTimeInterval>(seconds), kCFUserNotificationCautionAlertLevel,
                                                             nullptr, nullptr, nullptr, header, message, deny, allow, nullptr, &response);
        allowed = failed == 0 && (response & 0x3) == kCFUserNotificationAlternateResponse;
    }
    for (const CFStringRef value : {header, message, deny, allow})
        if (value)
            CFRelease(value);
    return allowed;
}

#elif defined(_WIN32)

// STUB, to be written for Windows: the dialog (and whether there is an
// interactive desktop, in platformAvailable). Until then there is no
// confirmer. confirmerCommand may then name pvaiw.exe beside `self`.
bool platformAvailable()
{
    return false; // STUB: no confirmer
}

bool askOnScreen(const std::string &, const std::string &, long long)
{
    return false; // STUB
}

std::string systemLanguage()
{
    return "en"; // STUB: GetUserDefaultUILanguage
}

#else

bool platformAvailable()
{
    return false; // no confirmer
}

bool askOnScreen(const std::string &, const std::string &, long long)
{
    return false;
}

std::string systemLanguage()
{
    return environmentLanguage();
}

#endif

} // namespace

bool confirmerAvailable()
{
    const std::string test = testProgram();
    return test.empty() ? platformAvailable() : test != "none";
}

ConfirmerCommand confirmerCommand(const std::string &self, const std::string &name, const std::string &code, long long seconds)
{
    if (const std::string test = testProgram(); !test.empty())
        return {test, {name, code, std::to_string(seconds)}};
    return {self, {"confirm-pair", "--name", name, "--code", code, "--seconds", std::to_string(seconds)}};
}

std::span<const ConfirmText> confirmTexts()
{
    return kTexts;
}

std::string dialogLanguage()
{
    const std::string language = testProgram().empty() ? systemLanguage() : environmentLanguage();
    return confirmText(language).language;
}

const ConfirmText &confirmText(std::string_view language)
{
    for (const ConfirmText &text : kTexts)
        if (language == text.language)
            return text;
    return kTexts[0];
}

std::string confirmMessage(const ConfirmText &text, const std::string &name, const std::string &code)
{
    const std::string shown = code.size() == 6 ? code.substr(0, 3) + " " + code.substr(3) : code;
    // One pass over the template: a name that holds "{code}" stays as it is.
    std::string out;
    for (std::string_view rest = text.message; !rest.empty();) {
        if (rest.starts_with("{name}")) {
            out += name;
            rest.remove_prefix(6);
        } else if (rest.starts_with("{code}")) {
            out += shown;
            rest.remove_prefix(6);
        } else {
            out += rest.front();
            rest.remove_prefix(1);
        }
    }
    return out;
}

int runConfirmPair(const std::vector<std::string> &args)
{
    std::string name, code;
    long long seconds = 0;
    for (std::size_t i = 0; i + 1 < args.size(); i += 2) {
        if (args[i] == "--name")
            name = args[i + 1];
        else if (args[i] == "--code")
            code = args[i + 1];
        else if (args[i] == "--seconds")
            seconds = std::atoll(args[i + 1].c_str());
    }
    if (name.empty() || code.empty() || seconds <= 0)
        return 2;
    return askOnScreen(name, code, seconds) ? 0 : 1;
}

} // namespace pvai
