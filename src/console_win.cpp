// The Windows console under `pvai run` and `pvai attach` (sys.h): its size,
// raw mode and a reader thread that turns what is typed into bytes on a
// socket, so that the run loop can poll it like a POSIX terminal.
#ifdef _WIN32

#include "sys.h"

#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

namespace pvai::sys {

namespace {

DWORD g_inMode = 0, g_outMode = 0;
bool g_raw = false;

void restoreConsole()
{
    if (!g_raw)
        return;
    SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), g_inMode);
    SetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), g_outMode);
    g_raw = false;
}

void sendAll(SOCKET s, const char *data, std::size_t size)
{
    while (size > 0) {
        const int n = ::send(s, data, static_cast<int>(std::min<std::size_t>(size, 1 << 20)), 0);
        if (n == SOCKET_ERROR)
            return;
        data += n;
        size -= static_cast<std::size_t>(n);
    }
}

} // namespace

bool consoleSize(winsize &size)
{
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info))
        return false;
    size = {};
    size.ws_row = static_cast<unsigned short>(info.srWindow.Bottom - info.srWindow.Top + 1);
    size.ws_col = static_cast<unsigned short>(info.srWindow.Right - info.srWindow.Left + 1);
    return true;
}

void consoleRaw()
{
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleMode(in, &g_inMode) || !GetConsoleMode(out, &g_outMode))
        return;
    // Keys as VT sequences, size changes as events; no cooked input, and
    // Ctrl+C arrives as 0x03 for the program in the pseudo console.
    DWORD inMode = ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_WINDOW_INPUT | ENABLE_EXTENDED_FLAGS;
    SetConsoleMode(in, inMode);
    SetConsoleMode(out, g_outMode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING
                            | DISABLE_NEWLINE_AUTO_RETURN);
    g_raw = true;
    static std::once_flag once;
    std::call_once(once, [] { std::atexit(restoreConsole); });
}

int consoleInput(int *resize)
{
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (!GetConsoleMode(in, &mode))
        return -1;
    int input[2], sizes[2];
    if (socketPair(input) != 0)
        return -1;
    if (socketPair(sizes) != 0) {
        close(input[0]);
        close(input[1]);
        return -1;
    }
    // The thread keeps the sockets' other ends for the life of the process;
    // their descriptors are left to it (never closed by the loop).
    const SOCKET keys = toSocket(input[1]), changes = toSocket(sizes[1]);
    std::thread([in, keys, changes] {
        INPUT_RECORD records[128];
        wchar_t pendingHigh = 0; // the first half of a surrogate pair from the last batch
        for (;;) {
            DWORD n = 0;
            if (!ReadConsoleInputW(in, records, 128, &n))
                break;
            std::wstring typed;
            bool resized = false;
            for (DWORD i = 0; i < n; ++i) {
                const INPUT_RECORD &r = records[i];
                if (r.EventType == WINDOW_BUFFER_SIZE_EVENT) {
                    resized = true;
                    continue;
                }
                if (r.EventType != KEY_EVENT || !r.Event.KeyEvent.bKeyDown)
                    continue;
                const wchar_t c = r.Event.KeyEvent.uChar.UnicodeChar;
                if (c == 0)
                    continue; // a modifier or a key VT input mode sends as a sequence
                for (WORD k = 0; k < std::max<WORD>(1, r.Event.KeyEvent.wRepeatCount); ++k) {
                    if (pendingHigh) {
                        typed += pendingHigh;
                        pendingHigh = 0;
                    }
                    if (c >= 0xD800 && c <= 0xDBFF)
                        pendingHigh = c;
                    else
                        typed += c;
                }
            }
            if (!typed.empty()) {
                const std::string bytes = narrow(typed);
                sendAll(keys, bytes.data(), bytes.size());
            }
            if (resized)
                sendAll(changes, "w", 1);
        }
        ::shutdown(keys, SD_SEND);
    }).detach();
    setNonBlocking(sizes[0]);
    *resize = sizes[0];
    return input[0];
}

} // namespace pvai::sys

#endif // _WIN32
