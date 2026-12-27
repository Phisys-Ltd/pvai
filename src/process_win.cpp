// spawnChild() and execChild() on Windows: CreateProcessW instead of fork and
// exec (common.cpp has the POSIX ones). See sys.h for the descriptor model.
#ifdef _WIN32

#include "common.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>

namespace pvai {

namespace {

// How long what a pseudo console still holds is waited for after its child ended.
constexpr DWORD kConsoleDrainMs = 2000;

// One argument quoted the way CommandLineToArgvW and the CRT split it again.
void appendQuoted(std::wstring &line, const std::wstring &arg)
{
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        line += arg;
        return;
    }
    line += L'"';
    for (auto it = arg.begin();; ++it) {
        std::size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            line.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"') {
            line.append(backslashes * 2 + 1, L'\\');
            line += L'"';
        } else {
            line.append(backslashes, L'\\');
            line += *it;
        }
    }
    line += L'"';
}

// One argument for a batch file's command line. cmd.exe reads that line
// before the program does, so whatever it could take for syntax is inside
// quotes: a quote is doubled ("" , which leaves cmd inside the quotes and
// is one quote for the CRT), and each % is followed by an expansion to
// nothing, so that no %NAME% is left to expand. Delayed expansion is off
// (/v:OFF), so ! is a plain character.
void appendBatchQuoted(std::wstring &line, const std::wstring &arg)
{
    const bool plain = !arg.empty() && std::all_of(arg.begin(), arg.end(), [](wchar_t c) {
        return (c < 128 && std::iswalnum(c)) || std::wcschr(L"-_.:/\\", c) != nullptr;
    });
    if (plain) {
        line += arg;
        return;
    }
    line += L'"';
    std::size_t backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
        } else {
            if (c == L'"') {
                line.append(backslashes, L'\\'); // doubled: they stand before a quote
                line += L'"';
            } else if (c == L'%') {
                line += L"%%cd:~,";
            }
            backslashes = 0;
        }
        line += c;
    }
    line.append(backslashes, L'\\');
    line += L'"';
}

bool endsWithNoCase(const std::string &text, const char *suffix)
{
    const std::size_t n = std::strlen(suffix);
    if (text.size() < n)
        return false;
    for (std::size_t i = 0; i < n; ++i)
        if (std::tolower(static_cast<unsigned char>(text[text.size() - n + i])) != suffix[i])
            return false;
    return true;
}

// The program to start: an absolute or relative path as given, or found on
// the PATH (with PATHEXT) when `search` is set and the name has no slash.
std::string resolveProgram(const std::string &exe, bool search)
{
    if (!search || exe.find_first_of("/\\") != std::string::npos)
        return exe;
    const std::string found = findBinary(exe);
    return found.empty() ? exe : found;
}

// The command line: a batch file (an npm shim) needs cmd.exe to run it.
std::wstring commandLine(const std::string &program, const std::vector<std::string> &argv, std::wstring &application)
{
    std::wstring line;
    const bool batch = endsWithNoCase(program, ".cmd") || endsWithNoCase(program, ".bat");
    if (batch) {
        wchar_t system[MAX_PATH];
        GetSystemDirectoryW(system, MAX_PATH);
        application = std::wstring(system) + L"\\cmd.exe";
        // cmd /s /c "<line>": the outer quotes are removed, the rest is kept.
        // /e:ON for the expansion appendBatchQuoted uses, /v:OFF for !.
        line = L"cmd.exe /e:ON /v:OFF /d /s /c \"";
        std::wstring inner;
        appendBatchQuoted(inner, sys::widen(program));
        for (std::size_t i = 1; i < argv.size(); ++i) {
            inner += L' ';
            appendBatchQuoted(inner, sys::widen(argv[i]));
        }
        line += inner + L"\"";
        return line;
    }
    application = sys::widen(program);
    std::replace(application.begin(), application.end(), L'/', L'\\');
    for (std::size_t i = 0; i < argv.size(); ++i) {
        if (i > 0)
            line += L' ';
        appendQuoted(line, sys::widen(argv[i]));
    }
    return line;
}

// A launcher that pvai's install wrote for Codex or Kimi Code (setup.cpp): Node
// is started itself, so that no cmd.exe stands between (an argument may then
// hold a line break, and ending the process ends Node). Taken only when the
// file is exactly these five lines and both Node and the program are there;
// anything else runs through cmd.exe like every batch file. Its lines:
//   @echo off / rem pvai-launcher / setlocal / set "PATH=<node's folder>;%PATH%"
//   / "<node.exe>" "<program.js>" %*
void unwrapLauncher(std::string &program, ChildOptions &options)
{
    if (!endsWithNoCase(program, ".cmd"))
        return;
    std::ifstream in(std::filesystem::path(sys::widen(program)), std::ios::binary);
    std::string lines[5];
    for (auto &line : lines) {
        std::getline(in, line);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
    }
    if (!in || lines[0] != "@echo off" || lines[1] != "rem pvai-launcher" || lines[2] != "setlocal" || in.peek() != EOF)
        return;
    auto expanded = [](const std::string &text) {
        const std::wstring wide = sys::widen(text);
        std::wstring out(32768, L'\0');
        const DWORD n = ExpandEnvironmentStringsW(wide.c_str(), out.data(), static_cast<DWORD>(out.size()));
        out.resize(n > 0 && n <= out.size() ? n - 1 : 0);
        return sys::narrow(out);
    };
    const std::string set = "set \"PATH=", rest = ";%PATH%\"", &last = lines[4];
    const auto middle = last.find("\" \"");
    const auto end = last.rfind("\" %*");
    if (lines[3].size() <= set.size() + rest.size() || lines[3].rfind(set, 0) != 0 || last.rfind('"', 0) != 0
        || middle == std::string::npos || end == std::string::npos || end < middle + 3)
        return;
    const std::string folder = expanded(lines[3].substr(set.size(), lines[3].size() - set.size() - rest.size()));
    const std::string node = expanded(last.substr(1, middle - 1));
    const std::string script = expanded(last.substr(middle + 3, end - middle - 3));
    if (end + 4 != last.size())
        return;
    for (const std::string &file : {node, script}) {
        const DWORD found = GetFileAttributesW(sys::widen(file).c_str());
        if (found == INVALID_FILE_ATTRIBUTES || (found & FILE_ATTRIBUTE_DIRECTORY))
            return;
    }
    std::string path;
    for (const auto &[name, value] : options.env)
        if (_stricmp(name.c_str(), "PATH") == 0)
            path = value;
    if (path.empty())
        if (const wchar_t *ours = _wgetenv(L"PATH"))
            path = sys::narrow(ours);
    std::erase_if(options.env, [](const auto &entry) { return _stricmp(entry.first.c_str(), "PATH") == 0; });
    options.env.emplace_back("PATH", folder + ";" + path);
    program = node;
    options.argv.erase(options.argv.begin());
    options.argv.insert(options.argv.begin(), {node, script});
}

bool dropped(const std::wstring &name)
{
    // dropClaudeEnvironment's rule, case-insensitive like Windows' names.
    std::string upper = sys::narrow(name);
    for (auto &c : upper)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (upper == kEnvClaudeToken || upper == kEnvGitBash)
        return false;
    return upper.rfind("CLAUDE_CODE_", 0) == 0 || upper == "CLAUDECODE" || upper == kEnvId || upper == kEnvSocket;
}

// The child's environment block: ours, without the Claude Code variables when
// asked, with `env` on top. Sorted case-insensitively, as Windows wants it.
std::wstring environmentBlock(const ChildOptions &options)
{
    struct NoCase {
        bool operator()(const std::wstring &a, const std::wstring &b) const
        {
            return _wcsicmp(a.c_str(), b.c_str()) < 0;
        }
    };
    std::map<std::wstring, std::wstring, NoCase> vars;
    if (wchar_t *block = GetEnvironmentStringsW()) {
        for (const wchar_t *p = block; *p; p += std::wcslen(p) + 1) {
            const std::wstring entry = p;
            // "=C:=C:\dir" entries (per-drive directories) start with '='.
            const auto eq = entry.find(L'=', 1);
            if (eq == std::wstring::npos)
                continue;
            const std::wstring name = entry.substr(0, eq);
            if (options.dropEnv && dropped(name))
                continue;
            vars[name] = entry.substr(eq + 1);
        }
        FreeEnvironmentStringsW(block);
    }
    for (const auto &[name, value] : options.env)
        vars[sys::widen(name)] = sys::widen(value);
    std::wstring out;
    for (const auto &[name, value] : vars) {
        out += name + L"=" + value;
        out += L'\0';
    }
    out += L'\0';
    return out;
}

// What a socket descriptor of ours gets from the child: a pipe end for the
// child and a thread that copies between the pipe and the socket (WSAPoll
// loops read sockets; a child expects a pipe or a file as its stream).
HANDLE bridgedPipe(int fd, bool childWrites)
{
    // A duplicate of the socket for the thread: the caller closes its own
    // descriptor after the spawn, as after a fork.
    WSAPROTOCOL_INFOW info;
    if (WSADuplicateSocketW(sys::toSocket(fd), GetCurrentProcessId(), &info) != 0)
        return nullptr;
    const SOCKET copy = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0,
                                   WSA_FLAG_NO_HANDLE_INHERIT);
    if (copy == INVALID_SOCKET)
        return nullptr;
    u_long blocking = 0;
    ioctlsocket(copy, FIONBIO, &blocking);
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE readEnd = nullptr, writeEnd = nullptr;
    if (!CreatePipe(&readEnd, &writeEnd, &inherit, 0)) {
        closesocket(copy);
        return nullptr;
    }
    HANDLE ours = childWrites ? readEnd : writeEnd;
    HANDLE theirs = childWrites ? writeEnd : readEnd;
    SetHandleInformation(ours, HANDLE_FLAG_INHERIT, 0);
    if (childWrites) {
        std::thread([ours, copy] {
            char buffer[16384];
            DWORD got = 0;
            while (ReadFile(ours, buffer, sizeof buffer, &got, nullptr) && got > 0) {
                DWORD sent = 0;
                while (sent < got) {
                    const int n = ::send(copy, buffer + sent, static_cast<int>(got - sent), 0);
                    if (n == SOCKET_ERROR)
                        goto done;
                    sent += static_cast<DWORD>(n);
                }
            }
        done:
            CloseHandle(ours);
            ::shutdown(copy, SD_SEND);
            closesocket(copy);
        }).detach();
    } else {
        std::thread([ours, copy] {
            char buffer[16384];
            for (;;) {
                const int n = ::recv(copy, buffer, sizeof buffer, 0);
                if (n <= 0)
                    break;
                DWORD done = 0;
                while (done < static_cast<DWORD>(n)) {
                    DWORD wrote = 0;
                    if (!WriteFile(ours, buffer + done, static_cast<DWORD>(n) - done, &wrote, nullptr))
                        goto out;
                    done += wrote;
                }
            }
        out:
            CloseHandle(ours);
            closesocket(copy);
        }).detach();
    }
    return theirs;
}

// An inheritable handle for one of the child's streams; nullptr for
// Kind::Inherit when we have no such stream ourselves.
HANDLE streamHandle(const Stdio &stdio, DWORD which, HANDLE out, bool &owned)
{
    owned = true;
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    const bool input = which == STD_INPUT_HANDLE;
    HANDLE source = nullptr;
    switch (stdio.kind) {
    case Stdio::Kind::Null:
        return CreateFileW(L"NUL", input ? GENERIC_READ : GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                           OPEN_EXISTING, 0, nullptr);
    case Stdio::Kind::Append: {
        HANDLE file = CreateFileW(sys::widen(stdio.path).c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inherit, OPEN_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        return file == INVALID_HANDLE_VALUE ? nullptr : file;
    }
    case Stdio::Kind::Fd:
        if (sys::isSocket(stdio.fd))
            return bridgedPipe(stdio.fd, !input);
        source = sys::toHandle(stdio.fd);
        break;
    case Stdio::Kind::SameAsOut:
        source = out;
        break;
    case Stdio::Kind::Inherit:
        source = GetStdHandle(which);
        break;
    }
    if (!source || source == INVALID_HANDLE_VALUE)
        return nullptr;
    HANDLE copy = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &copy, 0, TRUE, DUPLICATE_SAME_ACCESS))
        return nullptr;
    return copy;
}

// The pseudo consoles of the master descriptors spawnPty() handed out.
std::mutex g_ptyMutex;
std::map<int, HPCON> g_ptys;

// The child in a pseudo console (ConPTY): *options.ptyMaster becomes one end
// of a socket pair, both ways, like a POSIX pty master. Threads copy the
// console's output pipe to it and what is written to it into the console's
// input pipe; a third waits for the child and closes the pseudo console, so
// that the master reads EOF when the child is gone (ConPTY itself keeps the
// output open until it is closed).
pid_t spawnPty(const ChildOptions &options, const std::string &program, std::wstring &application, std::wstring &line,
               std::wstring &environment)
{
    HANDLE inRead = nullptr, inWrite = nullptr, outRead = nullptr, outWrite = nullptr;
    if (!CreatePipe(&inRead, &inWrite, nullptr, 0)) {
        sys::setErrnoFromWin32();
        return -1;
    }
    if (!CreatePipe(&outRead, &outWrite, nullptr, 0)) {
        sys::setErrnoFromWin32();
        CloseHandle(inRead);
        CloseHandle(inWrite);
        return -1;
    }
    COORD size{static_cast<SHORT>(options.ptyCols > 0 ? options.ptyCols : 120),
               static_cast<SHORT>(options.ptyRows > 0 ? options.ptyRows : 40)};
    HPCON console = nullptr;
    const HRESULT made = CreatePseudoConsole(size, inRead, outWrite, 0, &console);
    // The pseudo console has its own copies now.
    CloseHandle(inRead);
    CloseHandle(outWrite);
    if (FAILED(made)) {
        CloseHandle(inWrite);
        CloseHandle(outRead);
        errno = ENOSYS;
        return -1;
    }

    SIZE_T attributeSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeSize);
    std::vector<unsigned char> storage(attributeSize);
    auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    InitializeProcThreadAttributeList(attributes, 1, 0, &attributeSize);
    UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, console, sizeof console, nullptr,
                              nullptr);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof startup;
    // Standard handles left empty on purpose: without STARTF_USESTDHANDLES the
    // child takes over our redirected stdin/stdout (a daemon's NUL), not the
    // pseudo console, and a program like Claude Code then thinks it has no
    // terminal. With the flag and no handles it gets the pseudo console's.
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.lpAttributeList = attributes;
    // No STARTF_USESTDHANDLES and no inherited handles: the child's streams
    // are the pseudo console's.
    std::wstring cwd = sys::widen(options.cwd);
    std::replace(cwd.begin(), cwd.end(), L'/', L'\\');
    PROCESS_INFORMATION process{};
    const BOOL started = CreateProcessW(application.c_str(), line.data(), nullptr, nullptr, FALSE,
                                        CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT, environment.data(),
                                        options.cwd.empty() ? nullptr : cwd.c_str(), &startup.StartupInfo, &process);
    const DWORD error = started ? 0 : GetLastError();
    DeleteProcThreadAttributeList(attributes);
    if (!started) {
        ClosePseudoConsole(console);
        CloseHandle(inWrite);
        CloseHandle(outRead);
        SetLastError(error);
        sys::setErrnoFromWin32();
        if (options.execFailure)
            std::fprintf(stderr, "%s: %s: %s\n", options.execFailure, program.c_str(), sys::lastError().c_str());
        return -1;
    }
    CloseHandle(process.hThread);

    int pair[2];
    if (sys::socketPair(pair) != 0) {
        TerminateProcess(process.hProcess, 127);
        CloseHandle(process.hProcess);
        ClosePseudoConsole(console);
        CloseHandle(inWrite);
        CloseHandle(outRead);
        return -1;
    }
    const int master = pair[0];
    // The threads use the other end's socket; its descriptor stays open for
    // them and is closed by the last one.
    const SOCKET peerSocket = sys::toSocket(pair[1]);
    const int peerFd = pair[1];
    auto remaining = std::make_shared<std::atomic<int>>(3); // both relays and the watcher
    auto release = [remaining, peerFd] {
        if (--*remaining == 0)
            sys::close(peerFd);
    };
    // Both threads use this one socket. A blocking recv() on an AF_UNIX
    // socket that is not overlapped holds up a send() on it from another thread
    // (seen on Windows 11; socketPair's are overlapped now). It is non-blocking
    // and each thread waits in WSAPoll.
    u_long nonBlocking = 1;
    ioctlsocket(peerSocket, FIONBIO, &nonBlocking);
    // Signalled when all output is through (or null: then nothing waits for it).
    const std::shared_ptr<void> outputDone(CreateEventW(nullptr, TRUE, FALSE, nullptr), [](void *event) {
        if (event)
            CloseHandle(event);
    });
    std::thread([outRead, peerSocket, release, outputDone] {
        char buffer[16384];
        DWORD got = 0;
        while (ReadFile(outRead, buffer, sizeof buffer, &got, nullptr) && got > 0) {
            DWORD sent = 0;
            while (sent < got) {
                const int n = ::send(peerSocket, buffer + sent, static_cast<int>(got - sent), 0);
                if (n == SOCKET_ERROR) {
                    if (WSAGetLastError() != WSAEWOULDBLOCK)
                        goto done;
                    WSAPOLLFD room{peerSocket, POLLOUT, 0};
                    WSAPoll(&room, 1, 200);
                    continue;
                }
                sent += static_cast<DWORD>(n);
            }
        }
    done:
        CloseHandle(outRead);
        ::shutdown(peerSocket, SD_SEND);
        if (outputDone)
            SetEvent(outputDone.get());
        release();
    }).detach();
    std::thread([inWrite, peerSocket, release] {
        char buffer[16384];
        for (;;) {
            WSAPOLLFD typed{peerSocket, POLLIN, 0};
            if (WSAPoll(&typed, 1, 200) == SOCKET_ERROR)
                break;
            if (typed.revents == 0)
                continue;
            const int n = ::recv(peerSocket, buffer, sizeof buffer, 0);
            if (n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK)
                continue;
            if (n <= 0)
                break;
            DWORD done = 0;
            while (done < static_cast<DWORD>(n)) {
                DWORD wrote = 0;
                if (!WriteFile(inWrite, buffer + done, static_cast<DWORD>(n) - done, &wrote, nullptr))
                    goto out;
                done += wrote;
            }
        }
    out:
        CloseHandle(inWrite);
        release();
    }).detach();
    HANDLE watched = nullptr;
    DuplicateHandle(GetCurrentProcess(), process.hProcess, GetCurrentProcess(), &watched, SYNCHRONIZE, FALSE, 0);
    {
        std::lock_guard lock(g_ptyMutex);
        g_ptys[master] = console;
    }
    std::thread([watched, console, master, peerSocket, release, outputDone] {
        if (watched) {
            WaitForSingleObject(watched, INFINITE);
            CloseHandle(watched);
        }
        {
            std::lock_guard lock(g_ptyMutex);
            if (auto it = g_ptys.find(master); it != g_ptys.end() && it->second == console)
                g_ptys.erase(it);
        }
        // Flushes what the child wrote last, then the output pipe breaks, when the
        // console's host ends. That can take it many seconds in a process without a
        // window (10 s and more seen on Windows 11), and the reader of `master`
        // must not wait for it to learn that the child is gone: the output ends here.
        ClosePseudoConsole(console);
        if (outputDone && WaitForSingleObject(outputDone.get(), kConsoleDrainMs) == WAIT_TIMEOUT)
            ::shutdown(peerSocket, SD_SEND);
        release();
    }).detach();

    *options.ptyMaster = master;
    const pid_t pid = static_cast<pid_t>(process.dwProcessId);
    sys::adoptChild(pid, process.hProcess, nullptr);
    return pid;
}

} // namespace

pid_t spawnChild(const ChildOptions &given)
{
    if (given.argv.empty()) {
        errno = EINVAL;
        return -1;
    }
    ChildOptions options = given;
    std::string program = resolveProgram(options.exe.empty() ? options.argv.at(0) : options.exe, options.search);
    unwrapLauncher(program, options);
    std::wstring application;
    // A line break ends cmd's command line: what follows it cannot be passed
    // to a batch file.
    if ((endsWithNoCase(program, ".cmd") || endsWithNoCase(program, ".bat"))
        && std::any_of(options.argv.begin(), options.argv.end(), [](const std::string &arg) { return arg.find_first_of("\r\n") != std::string::npos; })) {
        errno = EINVAL;
        if (options.execFailure)
            std::fprintf(stderr, "%s: %s: a line break in an argument of a batch file\n", options.execFailure, program.c_str());
        return -1;
    }
    std::wstring line = commandLine(program, options.argv, application);
    std::wstring environment = environmentBlock(options);
    if (options.ptyMaster)
        return spawnPty(options, program, application, line, environment);

    // With a console of its own the child's streams are that console's: none
    // of ours are passed.
    const bool window = options.newConsole;
    bool ownIn = false, ownOut = false, ownErr = false;
    HANDLE in = window ? nullptr : streamHandle(options.in, STD_INPUT_HANDLE, nullptr, ownIn);
    HANDLE out = window ? nullptr : streamHandle(options.out, STD_OUTPUT_HANDLE, nullptr, ownOut);
    HANDLE err = window ? nullptr : streamHandle(options.err, STD_ERROR_HANDLE, out, ownErr);

    // Only these three handles go to the child, not every inheritable one.
    std::vector<HANDLE> inherited;
    for (HANDLE h : {in, out, err})
        if (h && std::find(inherited.begin(), inherited.end(), h) == inherited.end())
            inherited.push_back(h);
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> storage(size);
    auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    InitializeProcThreadAttributeList(attributes, 1, 0, &size);
    if (!inherited.empty())
        UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.data(),
                                  inherited.size() * sizeof(HANDLE), nullptr, nullptr);

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof startup;
    startup.StartupInfo.dwFlags = window ? 0 : STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = in;
    startup.StartupInfo.hStdOutput = out;
    startup.StartupInfo.hStdError = err;
    startup.lpAttributeList = attributes;

    DWORD flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED;
    if (window) {
        // Not CREATE_NEW_PROCESS_GROUP: it would switch Ctrl+C off in there.
        flags |= CREATE_NEW_CONSOLE | CREATE_BREAKAWAY_FROM_JOB;
    } else if (options.detach || options.newSession) {
        // Belongs to nobody: its own process group, no console window, and out
        // of any job of ours (a service's job would end it with us).
        flags |= CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB;
    }
    // Without a console of our own (pvaiw.exe, the logon task) a console
    // program would get a window of its own: none.
    if (!window && !GetConsoleWindow())
        flags |= CREATE_NO_WINDOW;
    std::wstring cwd = sys::widen(options.cwd);
    std::replace(cwd.begin(), cwd.end(), L'/', L'\\');
    if (!options.cwd.empty()) {
        const DWORD attributesOfCwd = GetFileAttributesW(cwd.c_str());
        if (attributesOfCwd == INVALID_FILE_ATTRIBUTES || !(attributesOfCwd & FILE_ATTRIBUTE_DIRECTORY)) {
            // As the POSIX child exits with cwdFailure when chdir fails.
            DeleteProcThreadAttributeList(attributes);
            for (auto [h, own] : {std::pair{in, ownIn}, {out, ownOut}, {err, ownErr}})
                if (h && own)
                    CloseHandle(h);
            errno = ENOENT;
            return -1;
        }
    }

    PROCESS_INFORMATION process{};
    BOOL started = CreateProcessW(application.c_str(), line.data(), nullptr, nullptr, window ? FALSE : TRUE, flags, environment.data(),
                                  options.cwd.empty() ? nullptr : cwd.c_str(), &startup.StartupInfo, &process);
    if (!started && (flags & CREATE_BREAKAWAY_FROM_JOB) && GetLastError() == ERROR_ACCESS_DENIED) {
        // A job that does not allow breaking away: stay in it.
        flags &= ~static_cast<DWORD>(CREATE_BREAKAWAY_FROM_JOB);
        started = CreateProcessW(application.c_str(), line.data(), nullptr, nullptr, window ? FALSE : TRUE, flags, environment.data(),
                                 options.cwd.empty() ? nullptr : cwd.c_str(), &startup.StartupInfo, &process);
    }
    const DWORD error = started ? 0 : GetLastError();
    DeleteProcThreadAttributeList(attributes);
    for (auto [h, own] : {std::pair{in, ownIn}, {out, ownOut}, {err, ownErr}})
        if (h && own)
            CloseHandle(h);
    if (!started) {
        SetLastError(error);
        sys::setErrnoFromWin32();
        if (options.execFailure)
            std::fprintf(stderr, "%s: %s\n", options.execFailure, sys::lastError().c_str());
        return -1;
    }

    HANDLE job = nullptr;
    if (options.ownGroup) {
        job = CreateJobObjectW(nullptr, nullptr);
        if (job && !AssignProcessToJobObject(job, process.hProcess)) {
            CloseHandle(job);
            job = nullptr;
        }
    }
    ResumeThread(process.hThread);
    CloseHandle(process.hThread);
    const pid_t pid = static_cast<pid_t>(process.dwProcessId);
    if (options.detach) {
        // Nobody waits for it, as for the grandchild of a double fork.
        CloseHandle(process.hProcess);
        if (job)
            CloseHandle(job);
        return 0;
    }
    sys::adoptChild(pid, process.hProcess, job);
    return pid;
}

void sys::resizePty(int master, int rows, int cols)
{
    std::lock_guard lock(g_ptyMutex);
    if (const auto it = g_ptys.find(master); it != g_ptys.end())
        ResizePseudoConsole(it->second, COORD{static_cast<SHORT>(cols), static_cast<SHORT>(rows)});
}

void execChild(const std::string &exe, const std::vector<std::string> &argv, bool search)
{
    // Windows cannot replace a process: start the program on our streams, wait
    // for it and leave with its exit code. Returns only when it did not start.
    ChildOptions options;
    options.exe = exe;
    options.argv = argv;
    options.search = search;
    options.dropEnv = false;
    const pid_t pid = spawnChild(options);
    if (pid <= 0)
        return;
    int status = 0;
    sys::waitpid(pid, &status, 0);
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(status);
}

} // namespace pvai

#endif // _WIN32
