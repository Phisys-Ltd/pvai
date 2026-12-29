#include "confirm.h"

#include <cstdlib>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#elif defined(_WIN32)
#include <string>
#include <windows.h>
#include <commctrl.h>
#include <wtsapi32.h>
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
    {"pl", "pvai: parowanie tego komputera",
     "„{name}” na tym komputerze chce sparować się z pvai.\n\nKod: {code}\n\nZezwól tylko wtedy, gdy PhiVoice AI pokazuje ten sam kod.",
     "Nie zezwalaj", "Zezwól"},
    {"pt", "pvai: parear este computador",
     "“{name}” neste computador quer ser pareado com o pvai.\n\nCódigo: {code}\n\nPermita somente se o PhiVoice AI mostrar o mesmo código.",
     "Não permitir", "Permitir"},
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

std::wstring wide(const std::string &text)
{
    if (text.empty())
        return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size > 0 ? size : 0), L'\0');
    if (size > 0)
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

// A dialog reaches the user only from a session someone sits at: not from
// session 0 (a service, the processes of Windows' sshd), not from a session
// that is disconnected, not from a window station other than the interactive
// one, and not while the screen is locked (the input desktop is Winlogon's
// then, and a dialog behind it would only run out its time).
bool platformAvailable()
{
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || session == 0)
        return false;
    LPWSTR buffer = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSConnectState, &buffer, &bytes) || !buffer)
        return false;
    const bool active = bytes >= sizeof(WTS_CONNECTSTATE_CLASS) && *reinterpret_cast<WTS_CONNECTSTATE_CLASS *>(buffer) == WTSActive;
    WTSFreeMemory(buffer);
    if (!active)
        return false;
    wchar_t station[64] = {};
    if (!GetUserObjectInformationW(GetProcessWindowStation(), UOI_NAME, station, sizeof station - sizeof(wchar_t), nullptr)
        || _wcsicmp(station, L"WinSta0") != 0)
        return false;
    const HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input)
        return false;
    CloseDesktop(input);
    return true;
}

// "de" of the user's UI language, "de-DE".
std::string systemLanguage()
{
    wchar_t name[LOCALE_NAME_MAX_LENGTH] = {};
    if (LCIDToLocaleName(MAKELCID(GetUserDefaultUILanguage(), SORT_DEFAULT), name, LOCALE_NAME_MAX_LENGTH, 0) <= 0)
        return {};
    std::string language;
    for (const wchar_t *c = name; *c && *c != L'-' && *c != L'_' && language.size() < 8; ++c)
        language += static_cast<char>(*c < 128 ? *c : '?');
    return language;
}

// The task dialog's state: when it showed, its time, and how it ended.
struct ConfirmDialog {
    ULONGLONG shownAt = 0;
    ULONGLONG limitMs = 0;
    bool timedOut = false;
};

constexpr int kAllowButton = 100;
constexpr int kDenyButton = 101;
// Keys and clicks that reach the dialog within this time after it came up are
// not taken as an answer: someone typing Enter or Space in another window as
// it appears neither allows nor denies by accident.
constexpr ULONGLONG kGuardMs = 1000;

HRESULT CALLBACK confirmDialogEvent(HWND window, UINT event, WPARAM, LPARAM, LONG_PTR data)
{
    auto *dialog = reinterpret_cast<ConfirmDialog *>(data);
    switch (event) {
    case TDN_CREATED:
        dialog->shownAt = GetTickCount64();
        // On top of every window, and to the front where Windows lets it:
        // the app asked for this daemon's request with
        // AllowSetForegroundWindow, so the foreground may pass to the dialog.
        SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(window);
        FlashWindow(window, TRUE);
        break;
    case TDN_TIMER:
        if (GetTickCount64() - dialog->shownAt >= dialog->limitMs) {
            dialog->timedOut = true;
            SendMessageW(window, TDM_CLICK_BUTTON, kDenyButton, 0);
        }
        break;
    case TDN_BUTTON_CLICKED:
        if (!dialog->timedOut && GetTickCount64() - dialog->shownAt < kGuardMs)
            return S_FALSE; // too early to be an answer: stays open
        break;
    default:
        break;
    }
    return S_OK;
}

using TaskDialogIndirectFunction = HRESULT(WINAPI *)(const TASKDIALOGCONFIG *, int *, int *, BOOL *);

// TaskDialogIndirect is in Common Controls 6 (the manifest asks for them);
// looked up at run time so that pvai still starts where it is missing.
TaskDialogIndirectFunction taskDialogIndirect()
{
    const HMODULE controls = LoadLibraryExW(L"comctl32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return controls ? reinterpret_cast<TaskDialogIndirectFunction>(reinterpret_cast<void *>(GetProcAddress(controls, "TaskDialogIndirect")))
                    : nullptr;
}

// Whether Allow was pressed. Don't Allow is the default button; the dialog
// closes itself as Don't Allow after `seconds` (and the daemon ends this
// process a little later in any case).
bool askOnScreen(const std::string &name, const std::string &code, long long seconds)
{
    const ConfirmText &text = confirmText(dialogLanguage());
    const std::wstring header = wide(text.header);
    const std::wstring message = wide(confirmMessage(text, name, code));
    const std::wstring deny = wide(text.deny);
    const std::wstring allow = wide(text.allow);

    if (const TaskDialogIndirectFunction show = taskDialogIndirect()) {
        const TASKDIALOG_BUTTON buttons[] = {{kAllowButton, allow.c_str()}, {kDenyButton, deny.c_str()}};
        ConfirmDialog dialog;
        dialog.limitMs = static_cast<ULONGLONG>(seconds) * 1000;
        TASKDIALOGCONFIG config{};
        config.cbSize = sizeof config;
        config.dwFlags = TDF_CALLBACK_TIMER | TDF_POSITION_RELATIVE_TO_WINDOW;
        config.pszWindowTitle = L"pvai";
        config.pszMainIcon = TD_WARNING_ICON;
        config.pszMainInstruction = header.c_str();
        config.pszContent = message.c_str();
        config.cButtons = 2;
        config.pButtons = buttons;
        config.nDefaultButton = kDenyButton;
        config.pfCallback = confirmDialogEvent;
        config.lpCallbackData = reinterpret_cast<LONG_PTR>(&dialog);
        int pressed = 0;
        if (SUCCEEDED(show(&config, &pressed, nullptr, nullptr)))
            return pressed == kAllowButton && !dialog.timedOut;
    }

    // Without task dialogs: a message box, Yes for Allow, No the default. It
    // cannot time out; the daemon ends this process when the time is over.
    const std::wstring body = message + L"\n\n" + allow + L" = Yes / " + deny + L" = No";
    return MessageBoxW(nullptr, body.c_str(), header.c_str(),
                       MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST | MB_SETFOREGROUND)
           == IDYES;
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
