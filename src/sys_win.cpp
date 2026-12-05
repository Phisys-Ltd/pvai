// Windows implementation of sys.h. See there for the model: every descriptor
// is a CRT descriptor, sockets among them are remembered, the event loops poll
// sockets only and other handles are bridged into sockets by threads.
#ifdef _WIN32

#include "sys.h"

#include <aclapi.h>
#include <sddl.h>

#include <algorithm>
#include <memory>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pvai::sys {

namespace {

// Descriptors that stand for a socket, and the socket. The descriptor's CRT
// slot holds a placeholder handle of its own (NUL), not the socket:
// close() then frees two different handles. With the socket in the slot,
// closesocket() and _close() would close the same handle value twice, and
// between the two another thread may already have been given that value.
std::mutex g_mutex;
std::unordered_map<int, SOCKET> g_sockets;

// Files are binary everywhere, as on POSIX: _open, fopen and so the
// iostreams would otherwise turn "\n" into "\r\n".
// Binary files, and Winsock up before any socket: also in programs that do
// not call sys::init() (the tests).
const bool g_binary = [] {
    _set_fmode(_O_BINARY);
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
    return true;
}();

struct Child {
    HANDLE process = nullptr; // or the thread of startThread()
    HANDLE job = nullptr;     // ChildOptions::ownGroup
    bool thread = false;
    bool abandoned = false;   // a killed thread: reported as gone, left to finish
};
std::mutex g_childMutex;
std::unordered_map<pid_t, Child> g_children;

void remember(int fd, SOCKET s)
{
    std::lock_guard lock(g_mutex);
    g_sockets[fd] = s;
}

// The socket of `fd`, taken off the registry; INVALID_SOCKET for none.
SOCKET forget(int fd)
{
    std::lock_guard lock(g_mutex);
    const auto it = g_sockets.find(fd);
    if (it == g_sockets.end())
        return INVALID_SOCKET;
    const SOCKET s = it->second;
    g_sockets.erase(it);
    return s;
}

int errnoFromWsa(int code)
{
    switch (code) {
    case WSAEWOULDBLOCK:
    case WSAEINPROGRESS:
    case WSAEALREADY:
        return EAGAIN;
    case WSAEINTR:
        return EINTR;
    case WSAEBADF:
    case WSAENOTSOCK:
        return EBADF;
    case WSAEACCES:
        return EACCES;
    case WSAEFAULT:
        return EFAULT;
    case WSAEINVAL:
        return EINVAL;
    case WSAEMFILE:
        return EMFILE;
    case WSAEMSGSIZE:
        return EMSGSIZE;
    case WSAEADDRINUSE:
        return EADDRINUSE;
    case WSAEADDRNOTAVAIL:
        return EADDRNOTAVAIL;
    case WSAENETDOWN:
        return ENETDOWN;
    case WSAENETUNREACH:
        return ENETUNREACH;
    case WSAECONNABORTED:
        return ECONNABORTED;
    case WSAECONNRESET:
        return ECONNRESET;
    case WSAENOBUFS:
        return ENOBUFS;
    case WSAEISCONN:
        return EISCONN;
    case WSAENOTCONN:
        return ENOTCONN;
    case WSAETIMEDOUT:
        return ETIMEDOUT;
    case WSAECONNREFUSED:
        return ECONNREFUSED;
    case WSAEHOSTUNREACH:
        return EHOSTUNREACH;
    case WSAEAFNOSUPPORT:
        return EAFNOSUPPORT;
    default:
        return EIO;
    }
}

int errnoFromWin32(DWORD code)
{
    switch (code) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
        return ENOENT;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        return EACCES;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
        return EEXIST;
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA:
        return EPIPE;
    case ERROR_INVALID_HANDLE:
        return EBADF;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        return ENOMEM;
    case ERROR_INVALID_PARAMETER:
        return EINVAL;
    default:
        return EIO;
    }
}

// Two connected AF_UNIX stream sockets through a listener on a fresh path in
// the temp directory (Windows has no socketpair).
bool rawSocketPair(SOCKET pair[2])
{
    init();
    wchar_t tempDir[MAX_PATH + 1];
    const DWORD n = GetTempPathW(MAX_PATH + 1, tempDir);
    if (n == 0 || n > MAX_PATH)
        return false;
    for (int attempt = 0; attempt < 16; ++attempt) {
        LARGE_INTEGER counter;
        QueryPerformanceCounter(&counter);
        const std::string path = narrow(tempDir) + "pvai-pair-" + std::to_string(GetCurrentProcessId()) + "-"
            + std::to_string(counter.QuadPart) + ".sock";
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        if (path.size() >= sizeof address.sun_path)
            return false;
        std::memcpy(address.sun_path, path.c_str(), path.size() + 1);

        SOCKET listener = WSASocketW(AF_UNIX, SOCK_STREAM, 0, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
        if (listener == INVALID_SOCKET)
            return false;
        if (::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0) {
            const int error = WSAGetLastError();
            closesocket(listener);
            if (error == WSAEADDRINUSE)
                continue;
            return false;
        }
        bool ok = false;
        SOCKET client = INVALID_SOCKET, server = INVALID_SOCKET;
        if (::listen(listener, 1) == 0) {
            client = WSASocketW(AF_UNIX, SOCK_STREAM, 0, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
            if (client != INVALID_SOCKET
                && ::connect(client, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0) {
                server = ::accept(listener, nullptr, nullptr);
                ok = server != INVALID_SOCKET;
            }
        }
        closesocket(listener);
        DeleteFileW(widen(path).c_str());
        if (!ok) {
            if (client != INVALID_SOCKET)
                closesocket(client);
            return false;
        }
        pair[0] = server;
        pair[1] = client;
        return true;
    }
    return false;
}

} // namespace

void init()
{
    static std::once_flag once;
    std::call_once(once, [] {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
        SetConsoleOutputCP(CP_UTF8);
        SetConsoleCP(CP_UTF8);
    });
}

std::wstring widen(const std::string &text)
{
    if (text.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

std::string narrow(const std::wstring &text)
{
    if (text.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string lastError()
{
    const DWORD code = GetLastError();
    wchar_t *buffer = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                   code, 0, reinterpret_cast<wchar_t *>(&buffer), 0, nullptr);
    std::string text = buffer ? narrow(buffer) : "error " + std::to_string(code);
    LocalFree(buffer);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
        text.pop_back();
    return text;
}

void setErrnoFromWsa()
{
    errno = errnoFromWsa(WSAGetLastError());
}

void setErrnoFromWin32()
{
    errno = errnoFromWin32(GetLastError());
}

std::string slashes(std::string path)
{
    std::replace(path.begin(), path.end(), '\\', '/');
    return path;
}

bool isSocket(int fd)
{
    std::lock_guard lock(g_mutex);
    return g_sockets.count(fd) != 0;
}

SOCKET toSocket(int fd)
{
    std::lock_guard lock(g_mutex);
    const auto it = g_sockets.find(fd);
    return it == g_sockets.end() ? INVALID_SOCKET : it->second;
}

bool fileIdentity(const std::string &path, std::uint64_t &device, std::uint64_t &file)
{
    // No access rights asked for: works on a file another program writes.
    HANDLE h = CreateFileW(widen(path).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    BY_HANDLE_FILE_INFORMATION info;
    const bool ok = GetFileInformationByHandle(h, &info) != 0;
    CloseHandle(h);
    if (!ok)
        return false;
    device = info.dwVolumeSerialNumber;
    file = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    return true;
}

int openRead(const std::string &path, bool noFollow)
{
    HANDLE h = CreateFileW(widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, noFollow ? FILE_FLAG_OPEN_REPARSE_POINT : FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        setErrnoFromWin32();
        return -1;
    }
    if (noFollow) {
        // A reparse point opened as itself is a link: refused like O_NOFOLLOW.
        FILE_ATTRIBUTE_TAG_INFO tag{};
        if (GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag)
            && (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            CloseHandle(h);
            errno = ELOOP;
            return -1;
        }
    }
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (fd < 0)
        CloseHandle(h);
    return fd;
}

HANDLE toHandle(int fd)
{
    if (const SOCKET s = toSocket(fd); s != INVALID_SOCKET)
        return reinterpret_cast<HANDLE>(s);
    return reinterpret_cast<HANDLE>(_get_osfhandle(fd));
}

int adoptSocket(SOCKET s)
{
    if (s == INVALID_SOCKET)
        return -1;
    // Sockets are not inherited unless asked for (setCloseOnExec's default).
    SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0);
    // NUL: _open_osfhandle takes only handles with a file type (no event).
    HANDLE placeholder = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (placeholder == INVALID_HANDLE_VALUE)
        placeholder = nullptr;
    const int fd = placeholder ? _open_osfhandle(reinterpret_cast<intptr_t>(placeholder), _O_BINARY | _O_RDWR) : -1;
    if (fd < 0) {
        if (placeholder)
            CloseHandle(placeholder);
        closesocket(s);
        errno = EMFILE;
        return -1;
    }
    remember(fd, s);
    return fd;
}

int socket(int domain, int type, int protocol)
{
    init();
    const SOCKET s = WSASocketW(domain, type, protocol, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) {
        setErrnoFromWsa();
        return -1;
    }
    return adoptSocket(s);
}

namespace {

SOCKET socketOf(int fd)
{
    const SOCKET s = toSocket(fd);
    if (s == INVALID_SOCKET)
        errno = EBADF;
    return s;
}

} // namespace

int accept(int fd, sockaddr *address, socklen_t *length)
{
    const SOCKET s = socketOf(fd);
    if (s == INVALID_SOCKET)
        return -1;
    const SOCKET accepted = ::accept(s, address, length);
    if (accepted == INVALID_SOCKET) {
        setErrnoFromWsa();
        return -1;
    }
    // A socket accepted from a non-blocking listener is non-blocking too;
    // POSIX accept() gives a blocking one: do the same.
    u_long off = 0;
    ioctlsocket(accepted, FIONBIO, &off);
    SetHandleInformation(reinterpret_cast<HANDLE>(accepted), HANDLE_FLAG_INHERIT, 0);
    return adoptSocket(accepted);
}

#define PVAI_SOCKET_CALL(call)            \
    const SOCKET s = socketOf(fd);        \
    if (s == INVALID_SOCKET)              \
        return -1;                        \
    const auto result = (call);           \
    if (result == SOCKET_ERROR) {         \
        setErrnoFromWsa();                \
        return -1;                        \
    }                                     \
    return result;

int bind(int fd, const sockaddr *address, socklen_t length) { PVAI_SOCKET_CALL(::bind(s, address, length)) }
int listen(int fd, int backlog) { PVAI_SOCKET_CALL(::listen(s, backlog)) }
int connect(int fd, const sockaddr *address, socklen_t length) { PVAI_SOCKET_CALL(::connect(s, address, length)) }
int shutdown(int fd, int how) { PVAI_SOCKET_CALL(::shutdown(s, how)) }
int setsockopt(int fd, int level, int name, const void *value, socklen_t length)
{
    PVAI_SOCKET_CALL(::setsockopt(s, level, name, static_cast<const char *>(value), length))
}
int getsockopt(int fd, int level, int name, void *value, socklen_t *length)
{
    PVAI_SOCKET_CALL(::getsockopt(s, level, name, static_cast<char *>(value), length))
}
int getsockname(int fd, sockaddr *address, socklen_t *length) { PVAI_SOCKET_CALL(::getsockname(s, address, length)) }

namespace {
int clampSize(std::size_t size)
{
    return static_cast<int>(std::min<std::size_t>(size, INT_MAX));
}
} // namespace

ssize_t send(int fd, const void *data, std::size_t size, int flags)
{
    PVAI_SOCKET_CALL(::send(s, static_cast<const char *>(data), clampSize(size), flags & ~MSG_NOSIGNAL))
}
ssize_t recv(int fd, void *buffer, std::size_t size, int flags)
{
    PVAI_SOCKET_CALL(::recv(s, static_cast<char *>(buffer), clampSize(size), flags))
}
ssize_t sendto(int fd, const void *data, std::size_t size, int flags, const sockaddr *to, socklen_t length)
{
    PVAI_SOCKET_CALL(::sendto(s, static_cast<const char *>(data), clampSize(size), flags, to, length))
}
ssize_t recvfrom(int fd, void *buffer, std::size_t size, int flags, sockaddr *from, socklen_t *length)
{
    PVAI_SOCKET_CALL(::recvfrom(s, static_cast<char *>(buffer), clampSize(size), flags, from, length))
}

#undef PVAI_SOCKET_CALL

ssize_t read(int fd, void *buffer, std::size_t size)
{
    if (isSocket(fd)) {
        const ssize_t n = recv(fd, buffer, size, 0);
        // A peer that reset the connection is an end of stream for the readers.
        if (n < 0 && errno == ECONNRESET)
            return 0;
        return n;
    }
    return ::_read(fd, buffer, static_cast<unsigned>(std::min<std::size_t>(size, INT_MAX)));
}

ssize_t write(int fd, const void *data, std::size_t size)
{
    if (isSocket(fd)) {
        const ssize_t n = send(fd, data, size, 0);
        if (n < 0 && (errno == ECONNRESET || errno == ECONNABORTED || errno == ENOTCONN))
            errno = EPIPE;
        return n;
    }
    return ::_write(fd, data, static_cast<unsigned>(std::min<std::size_t>(size, INT_MAX)));
}

int close(int fd)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (const SOCKET s = forget(fd); s != INVALID_SOCKET) {
        closesocket(s);
        ::_close(fd); // the placeholder
        return 0;
    }
    return ::_close(fd);
}

int socketPair(int fds[2])
{
    SOCKET pair[2];
    if (!rawSocketPair(pair)) {
        setErrnoFromWsa();
        return -1;
    }
    fds[0] = adoptSocket(pair[0]);
    fds[1] = adoptSocket(pair[1]);
    if (fds[0] < 0 || fds[1] < 0) {
        if (fds[0] >= 0)
            close(fds[0]);
        if (fds[1] >= 0)
            close(fds[1]);
        return -1;
    }
    return 0;
}

int pipe(int fds[2])
{
    if (socketPair(fds) != 0)
        return -1;
    // A pipe is one-way: what the read end would send is never read.
    ::shutdown(toSocket(fds[0]), SD_SEND);
    ::shutdown(toSocket(fds[1]), SD_RECEIVE);
    return 0;
}

void setNonBlocking(int fd, bool on)
{
    const SOCKET s = toSocket(fd);
    if (s == INVALID_SOCKET)
        return; // files and console handles are never polled
    u_long mode = on ? 1 : 0;
    ioctlsocket(s, FIONBIO, &mode);
}

void setCloseOnExec(int fd)
{
    SetHandleInformation(toHandle(fd), HANDLE_FLAG_INHERIT, 0);
}

int bridgeFromHandle(HANDLE source)
{
    SOCKET pair[2];
    if (!rawSocketPair(pair)) {
        CloseHandle(source);
        return -1;
    }
    const int fd = adoptSocket(pair[0]);
    if (fd < 0) {
        closesocket(pair[1]);
        CloseHandle(source);
        return -1;
    }
    const SOCKET sink = pair[1];
    std::thread([source, sink] {
        char buffer[16384];
        for (;;) {
            DWORD got = 0;
            if (!ReadFile(source, buffer, sizeof buffer, &got, nullptr) || got == 0)
                break;
            DWORD sent = 0;
            bool ok = true;
            while (sent < got) {
                const int n = ::send(sink, buffer + sent, static_cast<int>(got - sent), 0);
                if (n == SOCKET_ERROR) {
                    ok = false;
                    break;
                }
                sent += static_cast<DWORD>(n);
            }
            if (!ok)
                break;
        }
        CloseHandle(source);
        ::shutdown(sink, SD_SEND);
        closesocket(sink);
    }).detach();
    return fd;
}

int bridgeToHandle(HANDLE target)
{
    SOCKET pair[2];
    if (!rawSocketPair(pair)) {
        CloseHandle(target);
        return -1;
    }
    const int fd = adoptSocket(pair[0]);
    if (fd < 0) {
        closesocket(pair[1]);
        CloseHandle(target);
        return -1;
    }
    const SOCKET source = pair[1];
    std::thread([source, target] {
        char buffer[16384];
        for (;;) {
            const int n = ::recv(source, buffer, sizeof buffer, 0);
            if (n <= 0)
                break;
            DWORD done = 0;
            bool ok = true;
            while (done < static_cast<DWORD>(n)) {
                DWORD wrote = 0;
                if (!WriteFile(target, buffer + done, static_cast<DWORD>(n) - done, &wrote, nullptr)) {
                    ok = false;
                    break;
                }
                done += wrote;
            }
            if (!ok)
                break;
        }
        closesocket(source);
        CloseHandle(target);
    }).detach();
    return fd;
}

namespace {

// The SIDs of the current user, SYSTEM and the Administrators group.
struct PrivateSids {
    std::vector<unsigned char> user;
    PSID system = nullptr;
    PSID admins = nullptr;
    PrivateSids()
    {
        HANDLE token = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
            DWORD size = 0;
            GetTokenInformation(token, TokenUser, nullptr, 0, &size);
            std::vector<unsigned char> info(size);
            if (GetTokenInformation(token, TokenUser, info.data(), size, &size)) {
                const PSID sid = reinterpret_cast<TOKEN_USER *>(info.data())->User.Sid;
                user.resize(GetLengthSid(sid));
                CopySid(static_cast<DWORD>(user.size()), user.data(), sid);
            }
            CloseHandle(token);
        }
        SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
        AllocateAndInitializeSid(&nt, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0, 0, 0, 0, &system);
        AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admins);
    }
    ~PrivateSids()
    {
        if (system)
            FreeSid(system);
        if (admins)
            FreeSid(admins);
    }
};

} // namespace

bool makePrivate(const std::string &path)
{
    PrivateSids sids;
    if (sids.user.empty() || !sids.system || !sids.admins)
        return false;
    EXPLICIT_ACCESSW entries[3]{};
    const PSID who[3] = {sids.user.data(), sids.system, sids.admins};
    for (int i = 0; i < 3; ++i) {
        entries[i].grfAccessPermissions = GENERIC_ALL;
        entries[i].grfAccessMode = SET_ACCESS;
        entries[i].grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
        entries[i].Trustee.TrusteeForm = TRUSTEE_IS_SID;
        entries[i].Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
        entries[i].Trustee.ptstrName = static_cast<LPWSTR>(who[i]);
    }
    PACL acl = nullptr;
    if (SetEntriesInAclW(3, entries, nullptr, &acl) != ERROR_SUCCESS)
        return false;
    std::wstring wide = widen(path);
    const DWORD result = SetNamedSecurityInfoW(wide.data(), SE_FILE_OBJECT,
                                               DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                               nullptr, nullptr, acl, nullptr);
    LocalFree(acl);
    return result == ERROR_SUCCESS;
}

bool ownedByMe(const std::string &path)
{
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (GetNamedSecurityInfoW(widen(path).c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr,
                              nullptr, &descriptor)
        != ERROR_SUCCESS)
        return false;
    PrivateSids sids;
    // A directory an elevated process of this user made is owned by Administrators.
    const bool mine = owner
        && ((!sids.user.empty() && EqualSid(owner, sids.user.data())) || (sids.admins && EqualSid(owner, sids.admins)));
    LocalFree(descriptor);
    return mine;
}

int rename(const char *from, const char *to)
{
    const std::wstring source = widen(from), target = widen(to);
    // A reader that opened the target without FILE_SHARE_DELETE blocks the
    // replace for as long as it holds it: wait a little, like a slow disk.
    for (int attempt = 0;; ++attempt) {
        if (MoveFileExW(source.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return 0;
        const DWORD error = GetLastError();
        if ((error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION) || attempt >= 50) {
            setErrnoFromWin32();
            return -1;
        }
        Sleep(20);
    }
}

bool tryLock(int fd)
{
    OVERLAPPED at{};
    if (LockFileEx(toHandle(fd), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &at))
        return true;
    errno = GetLastError() == ERROR_LOCK_VIOLATION ? EWOULDBLOCK : EIO;
    return false;
}

void adoptChild(pid_t pid, HANDLE process, HANDLE job)
{
    std::lock_guard lock(g_childMutex);
    g_children[pid] = Child{process, job};
}

HANDLE childJob(pid_t pid)
{
    std::lock_guard lock(g_childMutex);
    const auto it = g_children.find(pid);
    return it == g_children.end() || it->second.thread ? nullptr : it->second.job;
}

pid_t waitpid(pid_t pid, int *status, int options)
{
    Child child;
    {
        std::lock_guard lock(g_childMutex);
        const auto it = g_children.find(pid);
        if (it == g_children.end()) {
            errno = ECHILD;
            return -1;
        }
        child = it->second;
    }
    DWORD code = 128 + SIGKILL;
    if (!child.abandoned) {
        const DWORD waited = WaitForSingleObject(child.process, (options & WNOHANG) ? 0 : INFINITE);
        if (waited == WAIT_TIMEOUT)
            return 0;
        if (waited != WAIT_OBJECT_0) {
            setErrnoFromWin32();
            return -1;
        }
        if (child.thread)
            GetExitCodeThread(child.process, &code);
        else
            GetExitCodeProcess(child.process, &code);
    }
    if (status)
        *status = static_cast<int>(code);
    std::lock_guard lock(g_childMutex);
    g_children.erase(pid);
    CloseHandle(child.process);
    if (child.job)
        CloseHandle(child.job);
    return pid;
}

int kill(pid_t pid, int sig)
{
    const bool group = pid < 0;
    const pid_t id = group ? -pid : pid;
    HANDLE process = nullptr, job = nullptr;
    {
        std::lock_guard lock(g_childMutex);
        if (const auto it = g_children.find(id); it != g_children.end()) {
            if (it->second.thread) {
                if (sig == 0)
                    return it->second.abandoned || WaitForSingleObject(it->second.process, 0) != WAIT_TIMEOUT
                        ? (errno = ESRCH, -1)
                        : 0;
                it->second.abandoned = true;
                return 0;
            }
            process = it->second.process;
            job = it->second.job;
        }
    }
    const UINT code = 128 + static_cast<UINT>(sig);
    if (process) {
        if (sig == 0)
            return WaitForSingleObject(process, 0) == WAIT_TIMEOUT ? 0 : (errno = ESRCH, -1);
        if (group && job)
            return TerminateJobObject(job, code) ? 0 : (setErrnoFromWin32(), -1);
        return TerminateProcess(process, code) ? 0 : (setErrnoFromWin32(), -1);
    }
    // Not our child: a process we only know by its id (a pid file, a lock holder).
    HANDLE other = OpenProcess(sig == 0 ? SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION : PROCESS_TERMINATE | SYNCHRONIZE,
                               FALSE, static_cast<DWORD>(id));
    if (!other) {
        errno = GetLastError() == ERROR_ACCESS_DENIED ? EPERM : ESRCH;
        return -1;
    }
    int result = 0;
    if (sig == 0) {
        if (WaitForSingleObject(other, 0) != WAIT_TIMEOUT) {
            errno = ESRCH;
            result = -1;
        }
    } else if (!TerminateProcess(other, code)) {
        setErrnoFromWin32();
        result = -1;
    }
    CloseHandle(other);
    return result;
}

pid_t startThread(std::function<int()> body)
{
    auto *work = new std::function<int()>(std::move(body));
    DWORD id = 0;
    HANDLE thread = CreateThread(
        nullptr, 0,
        [](void *argument) -> DWORD {
            std::unique_ptr<std::function<int()>> fn(static_cast<std::function<int()> *>(argument));
            try {
                return static_cast<DWORD>((*fn)());
            } catch (...) {
                return 1;
            }
        },
        work, 0, &id);
    if (!thread) {
        delete work;
        setErrnoFromWin32();
        return -1;
    }
    std::lock_guard lock(g_childMutex);
    g_children[static_cast<pid_t>(id)] = Child{thread, nullptr, true, false};
    return static_cast<pid_t>(id);
}

} // namespace pvai::sys

using namespace pvai;

int lstat(const char *path, struct stat *st)
{
    return ::stat(path, st);
}

int fchmod(int, mode_t)
{
    return 0;
}

int fsync(int fd)
{
    return ::_commit(fd);
}

char *realpath(const char *path, char *resolved)
{
    const std::wstring wide = sys::widen(path);
    HANDLE file = CreateFileW(wide.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        sys::setErrnoFromWin32();
        return nullptr;
    }
    wchar_t buffer[32768];
    const DWORD n = GetFinalPathNameByHandleW(file, buffer, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(file);
    if (n == 0 || n >= 32768) {
        errno = ENAMETOOLONG;
        return nullptr;
    }
    std::wstring full(buffer, n);
    if (full.rfind(L"\\\\?\\UNC\\", 0) == 0)
        full = L"\\\\" + full.substr(8);
    else if (full.rfind(L"\\\\?\\", 0) == 0)
        full = full.substr(4);
    const std::string out = sys::slashes(sys::narrow(full));
    if (out.size() >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return nullptr;
    }
    if (!resolved) {
        resolved = static_cast<char *>(std::malloc(out.size() + 1));
        if (!resolved)
            return nullptr;
    }
    std::memcpy(resolved, out.c_str(), out.size() + 1);
    return resolved;
}

int setenv(const char *name, const char *value, int overwrite)
{
    if (!overwrite && std::getenv(name))
        return 0;
    // _putenv_s with an empty value removes the variable; Windows cannot hold
    // an empty one in the CRT environment.
    return _putenv_s(name, value) == 0 ? 0 : -1;
}

int unsetenv(const char *name)
{
    return _putenv_s(name, "") == 0 ? 0 : -1;
}

uid_t getuid()
{
    return 0;
}

uid_t geteuid()
{
    return 0;
}

time_t timegm(struct tm *tm)
{
    return _mkgmtime(tm);
}

struct tm *localtime_r(const time_t *t, struct tm *out)
{
    return localtime_s(out, t) == 0 ? out : nullptr;
}

struct tm *gmtime_r(const time_t *t, struct tm *out)
{
    return gmtime_s(out, t) == 0 ? out : nullptr;
}

int mkdir(const char *path, mode_t)
{
    return ::_wmkdir(sys::widen(path).c_str());
}

int link(const char *existing, const char *created)
{
    if (CreateHardLinkW(sys::widen(created).c_str(), sys::widen(existing).c_str(), nullptr))
        return 0;
    sys::setErrnoFromWin32();
    return -1;
}

int gethostname(char *name, std::size_t size)
{
    wchar_t buffer[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD length = MAX_COMPUTERNAME_LENGTH + 1;
    if (!GetComputerNameW(buffer, &length))
        return -1;
    const std::string text = sys::narrow(std::wstring(buffer, length));
    if (size == 0)
        return -1;
    const std::size_t n = std::min(text.size(), size - 1);
    std::memcpy(name, text.data(), n);
    name[n] = '\0';
    return 0;
}

int getifaddrs(ifaddrs **list)
{
    *list = nullptr;
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buffer;
    ULONG result = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 4 && result == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(size);
        result = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr,
                                      reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buffer.data()), &size);
    }
    if (result != NO_ERROR) {
        errno = EIO;
        return -1;
    }
    ifaddrs *head = nullptr, **tail = &head;
    for (auto *adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buffer.data()); adapter; adapter = adapter->Next) {
        char name[NDIS_IF_MAX_STRING_SIZE + 1] = {};
        if (ConvertInterfaceLuidToNameA(&adapter->Luid, name, sizeof name) != NO_ERROR)
            continue;
        unsigned int flags = 0;
        if (adapter->OperStatus == IfOperStatusUp)
            flags |= IFF_UP;
        if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
            flags |= IFF_LOOPBACK;
        if (!(adapter->Flags & IP_ADAPTER_NO_MULTICAST))
            flags |= IFF_MULTICAST;
        if (adapter->IfType == IF_TYPE_PPP || adapter->IfType == IF_TYPE_TUNNEL)
            flags |= IFF_POINTOPOINT;
        for (auto *unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next) {
            const sockaddr *address = unicast->Address.lpSockaddr;
            const int length = unicast->Address.iSockaddrLength;
            if (!address || (address->sa_family != AF_INET && address->sa_family != AF_INET6))
                continue;
            auto *entry = static_cast<ifaddrs *>(std::calloc(1, sizeof(ifaddrs)));
            if (!entry)
                break;
            entry->ifa_name = _strdup(name);
            entry->ifa_flags = flags;
            entry->ifa_addr = static_cast<sockaddr *>(std::malloc(static_cast<std::size_t>(length)));
            if (entry->ifa_addr)
                std::memcpy(entry->ifa_addr, address, static_cast<std::size_t>(length));
            *tail = entry;
            tail = &entry->ifa_next;
        }
    }
    *list = head;
    return 0;
}

void freeifaddrs(ifaddrs *list)
{
    while (list) {
        ifaddrs *next = list->ifa_next;
        std::free(list->ifa_name);
        std::free(list->ifa_addr);
        std::free(list);
        list = next;
    }
}

int poll(pvai::pollfd *fds, nfds_t count, int timeoutMs)
{
    sys::init();
    std::vector<WSAPOLLFD> sockets;
    std::vector<std::size_t> index; // into fds
    sockets.reserve(count);
    int ready = 0;
    for (nfds_t i = 0; i < count; ++i) {
        fds[i].revents = 0;
        if (fds[i].fd < 0)
            continue;
        const SOCKET s = sys::toSocket(fds[i].fd);
        if (s == INVALID_SOCKET) {
            // Only sockets are polled on Windows (sys.h).
            fds[i].revents = POLLNVAL;
            ++ready;
            continue;
        }
        WSAPOLLFD entry{};
        entry.fd = s;
        // WSAPoll refuses flags it does not know (POLLPRI among them).
        entry.events = static_cast<SHORT>(fds[i].events & (POLLIN | POLLOUT));
        sockets.push_back(entry);
        index.push_back(i);
    }
    if (ready > 0)
        timeoutMs = 0;
    if (sockets.empty()) {
        if (ready == 0 && timeoutMs != 0)
            Sleep(timeoutMs < 0 ? INFINITE : static_cast<DWORD>(timeoutMs));
        return ready;
    }
    const int n = WSAPoll(sockets.data(), static_cast<ULONG>(sockets.size()), timeoutMs);
    if (n == SOCKET_ERROR) {
        sys::setErrnoFromWsa();
        return -1;
    }
    for (std::size_t k = 0; k < sockets.size(); ++k) {
        const short got = sockets[k].revents;
        if (got != 0) {
            fds[index[k]].revents = got;
            ++ready;
        }
    }
    return ready;
}

#endif // _WIN32
