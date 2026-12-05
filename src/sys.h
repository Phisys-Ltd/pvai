// The operating system under pvai: the descriptor, socket and process calls
// that differ between POSIX (Linux, macOS) and Windows.
//
// On POSIX everything here is a thin inline pass-through to the system call
// of the same name, so the Linux and macOS code paths do not change.
//
// On Windows a descriptor is always a C runtime descriptor (an int from the
// CRT), also for a socket: a socket is wrapped with _open_osfhandle and
// remembered, so `int fd` stays meaningful everywhere and socket and file
// numbers cannot collide. sys::read/write/close and ::poll look up which kind
// a descriptor is. The event loops poll sockets only (WSAPoll), so whatever
// else a loop waits on (a child's pipe, a pseudo console, the console) is
// bridged into a socket by a thread (sys_win.cpp).
//
// Paths on Windows are kept with forward slashes inside pvai ("C:/Users/x");
// the functions here that hand out paths (realpath, getcwd) normalize them.
#pragma once

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#include <windows.h>
#include <iphlpapi.h> // if_nametoindex

#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef __MINGW32__
#include <unistd.h>
#endif

#include <cerrno>
#include <csignal>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <ctime>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC _O_NOINHERIT
#endif
#ifndef O_NOCTTY
#define O_NOCTTY 0
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef S_ISLNK
#define S_ISLNK(m) 0
#endif
#ifndef S_ISREG
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#endif
#ifndef X_OK
#define X_OK 0 // Windows has no execute bit; access(X_OK) means "exists"
#endif
#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#ifndef SHUT_WR
#define SHUT_RD SD_RECEIVE
#define SHUT_WR SD_SEND
#define SHUT_RDWR SD_BOTH
#endif

// The POSIX signals Windows lacks. They are only ever sent to processes
// through sys::kill* (which maps them to a termination) or compared; never
// pass them to ::signal() on Windows.
#ifndef SIGHUP
#define SIGHUP 1
#endif
#ifndef SIGQUIT
#define SIGQUIT 3
#endif
#ifndef SIGKILL
#define SIGKILL 9
#endif
#ifndef SIGPIPE
#define SIGPIPE 13
#endif
#ifndef SIGCHLD
#define SIGCHLD 17
#endif
#ifndef SIGTSTP
#define SIGTSTP 20
#endif
#ifndef SIGWINCH
#define SIGWINCH 28
#endif

// waitpid's status on Windows is the exit code; there are no signals.
#ifndef WIFEXITED
#define WIFEXITED(s) 1
#define WEXITSTATUS(s) (s)
#define WIFSIGNALED(s) 0
#define WTERMSIG(s) 0
#endif
#ifndef WNOHANG
#define WNOHANG 1
#endif

typedef unsigned long nfds_t;
typedef int uid_t;

// A terminal's size, as TIOCGWINSZ gives it on POSIX.
struct winsize {
    unsigned short ws_row;
    unsigned short ws_col;
    unsigned short ws_xpixel;
    unsigned short ws_ypixel;
};

#ifndef IFF_POINTOPOINT
#define IFF_POINTOPOINT IFF_POINTTOPOINT
#endif
#ifndef IFF_RUNNING
#define IFF_RUNNING 0x40 // as on Linux; Windows has no such flag (ws2ipdef.h uses 0x1-0x10)
#endif

// getifaddrs() as on POSIX, from GetAdaptersAddresses: one entry per unicast
// address; ifa_name is the interface name if_nametoindex() takes.
struct ifaddrs {
    ifaddrs *ifa_next;
    char *ifa_name;
    unsigned int ifa_flags; // IFF_UP, IFF_LOOPBACK, IFF_MULTICAST, IFF_POINTOPOINT
    sockaddr *ifa_addr;
    sockaddr *ifa_netmask;  // always null
};
int getifaddrs(ifaddrs **list);
void freeifaddrs(ifaddrs *list);

// POSIX functions the Windows C runtime lacks, global like the real ones, so
// that the `::name(...)` calls compile unchanged.
int lstat(const char *path, struct stat *st);                // stat(): no symlinks are told apart
int fchmod(int fd, mode_t mode);                             // modes are ACLs on Windows: no-op
int fsync(int fd);                                           // _commit
char *realpath(const char *path, char *resolved);            // forward slashes, NULL when missing
int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);
uid_t getuid();
uid_t geteuid();
time_t timegm(struct tm *tm);
struct tm *localtime_r(const time_t *t, struct tm *out);
struct tm *gmtime_r(const time_t *t, struct tm *out);
int mkdir(const char *path, mode_t mode);                    // the mode is ignored
int link(const char *existing, const char *created);         // a hard link
int gethostname(char *name, std::size_t size);               // without WSAStartup's help

namespace pvai {
// The descriptor field of winsock's pollfd is a SOCKET; pvai's is an int,
// like on POSIX. Inside namespace pvai the unqualified name is this one.
struct pollfd {
    int fd;
    short events;
    short revents;
};
} // namespace pvai
int poll(pvai::pollfd *fds, nfds_t count, int timeoutMs);

#else // POSIX

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdio>

namespace pvai {
using ::pollfd; // (Windows has a pollfd of its own: pvai::pollfd works on both)
}

#endif

#include <cstdint>
#include <functional>
#include <string>

namespace pvai::sys {

#ifdef _WIN32

// Once per process before any socket call; idempotent. Also sets the console
// to UTF-8. Called by the functions below as needed.
void init();

int socket(int domain, int type, int protocol);
int accept(int fd, sockaddr *address, socklen_t *length);
int bind(int fd, const sockaddr *address, socklen_t length);
int listen(int fd, int backlog);
int connect(int fd, const sockaddr *address, socklen_t length);
int shutdown(int fd, int how);
int setsockopt(int fd, int level, int name, const void *value, socklen_t length);
int getsockopt(int fd, int level, int name, void *value, socklen_t *length);
int getsockname(int fd, sockaddr *address, socklen_t *length);
ssize_t send(int fd, const void *data, std::size_t size, int flags);
ssize_t recv(int fd, void *buffer, std::size_t size, int flags);
ssize_t sendto(int fd, const void *data, std::size_t size, int flags, const sockaddr *to, socklen_t length);
ssize_t recvfrom(int fd, void *buffer, std::size_t size, int flags, sockaddr *from, socklen_t *length);
// A socket or a file.
ssize_t read(int fd, void *buffer, std::size_t size);
ssize_t write(int fd, const void *data, std::size_t size);
int close(int fd);
// Two connected stream sockets (AF_UNIX), like socketpair(AF_UNIX, SOCK_STREAM).
int socketPair(int fds[2]);
// pipe() for the event loops: a socket pair, read end first.
int pipe(int fds[2]);
void setNonBlocking(int fd, bool on = true);
void setCloseOnExec(int fd);

bool isSocket(int fd);
SOCKET toSocket(int fd);       // INVALID_SOCKET for a non-socket
// A file's identity, to tell a replaced file from the same one: the
// volume's serial and the NTFS file index (st_ino is always 0 there).
bool fileIdentity(const std::string &path, std::uint64_t &device, std::uint64_t &file);
// open(path, O_RDONLY | O_CLOEXEC [| O_NOFOLLOW]), with FILE_SHARE_DELETE: the
// file and its directory can still be renamed and deleted while it is open,
// as on POSIX (a download streams on after its proposal was dismissed).
int openRead(const std::string &path, bool noFollow = false);
// What OpenSSL's SSL_set_fd wants for a socket descriptor: on Windows the
// SOCKET itself (OpenSSL calls recv/send on it), as OpenSSL casts it.
inline int sslFd(int fd) { return static_cast<int>(toSocket(fd)); }
HANDLE toHandle(int fd);       // the OS handle of any descriptor
int adoptSocket(SOCKET s);     // wraps a socket into a descriptor; -1 on failure
// A thread copies what `source` yields into a socket until EOF or an error,
// then closes `source`; the returned descriptor is the socket's other end
// (to poll and read). -1 on failure.
int bridgeFromHandle(HANDLE source);
// The other way: what is written to the returned descriptor ends up in
// `target` (a thread writes it); `target` is closed when the descriptor is.
int bridgeToHandle(HANDLE target);

// UTF-8 <-> UTF-16 for the W functions.
std::wstring widen(const std::string &text);
std::string narrow(const std::wstring &text);
// The last Win32 error as text.
std::string lastError();
// errno from WSAGetLastError() / GetLastError().
void setErrnoFromWsa();
void setErrnoFromWin32();
// Backslashes to forward slashes.
std::string slashes(std::string path);

// A directory or file only this user (and SYSTEM, Administrators) can open:
// the DACL is replaced by one with those entries and no inheritance.
bool makePrivate(const std::string &path);
// Whether `path` is a directory whose owner is the current user.
bool ownedByMe(const std::string &path);

// flock(fd, LOCK_EX | LOCK_NB): true when this process now holds the lock,
// false with errno EWOULDBLOCK when somebody else does (LockFileEx). The lock
// goes with the descriptor's close or the process.
bool tryLock(int fd);

// rename() that replaces an existing target like POSIX does (MoveFileExW),
// retried for a while when a reader holds the target open.
int rename(const char *from, const char *to);

// Processes. A pid is the Windows process id; the process handle stays open
// in a table until waitpid() reaped the process. A child started with
// ChildOptions::ownGroup is put into a Job Object of its own: kill(-pid, sig)
// ends that job (the child and everything it started).
// Registers a started child (spawnChild does it).
void adoptChild(pid_t pid, HANDLE process, HANDLE job);
// The Job Object of a registered child started with ChildOptions::ownGroup;
// null for any other pid. The table keeps owning it (never close it).
HANDLE childJob(pid_t pid);
// waitpid(pid, &status, 0 or WNOHANG) for a registered child: pid when it
// ended (status = its exit code), 0 when it still runs (WNOHANG), -1 with
// errno ECHILD when it is unknown. pid -1 is not supported.
pid_t waitpid(pid_t pid, int *status, int options);
// kill(pid, 0) checks that the process exists; any other signal ends it
// (TerminateProcess, exit code 128 + sig). A negative pid ends its job.
int kill(pid_t pid, int sig);
// fork() for work that runs pvai's own code (daemon jobs): a thread. Its id
// is a pid for waitpid() (exit status: what `body` returned) and kill(); a
// thread cannot be ended from outside, so kill() lets it run to its end in
// the background and waitpid() reports it as gone at once.
pid_t startThread(std::function<int()> body);

// The console pvai runs in (pvai run, pvai attach); console_win.cpp.
// Its visible size; false when stdout is no console.
bool consoleSize(winsize &size);
// Raw mode: no line editing, echo or Ctrl+C handling, VT sequences both ways
// (keys arrive as the escape sequences a POSIX terminal sends). Restored at exit.
void consoleRaw();
// Starts a thread that reads the console: what is typed arrives as bytes
// (UTF-8, VT sequences) on the returned descriptor, and every size change
// as one byte on *resize. -1 when stdin is no console.
int consoleInput(int *resize);

// The pseudo console behind a master descriptor from spawnChild(ptyMaster):
// TIOCSWINSZ (process_win.cpp).
void resizePty(int master, int rows, int cols);

#else

inline int socket(int domain, int type, int protocol) { return ::socket(domain, type, protocol); }
inline int accept(int fd, sockaddr *address, socklen_t *length) { return ::accept(fd, address, length); }
inline int bind(int fd, const sockaddr *address, socklen_t length) { return ::bind(fd, address, length); }
inline int listen(int fd, int backlog) { return ::listen(fd, backlog); }
inline int connect(int fd, const sockaddr *address, socklen_t length) { return ::connect(fd, address, length); }
inline int shutdown(int fd, int how) { return ::shutdown(fd, how); }
inline int setsockopt(int fd, int level, int name, const void *value, socklen_t length) { return ::setsockopt(fd, level, name, value, length); }
inline int getsockopt(int fd, int level, int name, void *value, socklen_t *length) { return ::getsockopt(fd, level, name, value, length); }
inline int getsockname(int fd, sockaddr *address, socklen_t *length) { return ::getsockname(fd, address, length); }
inline ssize_t send(int fd, const void *data, std::size_t size, int flags) { return ::send(fd, data, size, flags); }
inline ssize_t recv(int fd, void *buffer, std::size_t size, int flags) { return ::recv(fd, buffer, size, flags); }
inline ssize_t sendto(int fd, const void *data, std::size_t size, int flags, const sockaddr *to, socklen_t length) { return ::sendto(fd, data, size, flags, to, length); }
inline ssize_t recvfrom(int fd, void *buffer, std::size_t size, int flags, sockaddr *from, socklen_t *length) { return ::recvfrom(fd, buffer, size, flags, from, length); }
inline ssize_t read(int fd, void *buffer, std::size_t size) { return ::read(fd, buffer, size); }
inline ssize_t write(int fd, const void *data, std::size_t size) { return ::write(fd, data, size); }
inline int close(int fd) { return ::close(fd); }
inline int socketPair(int fds[2]) { return ::socketpair(AF_UNIX, SOCK_STREAM, 0, fds); }
inline int pipe(int fds[2]) { return ::pipe(fds); }
inline void setNonBlocking(int fd, bool on = true)
{
    const int flags = ::fcntl(fd, F_GETFL);
    ::fcntl(fd, F_SETFL, on ? flags | O_NONBLOCK : flags & ~O_NONBLOCK);
}
inline void setCloseOnExec(int fd) { ::fcntl(fd, F_SETFD, ::fcntl(fd, F_GETFD) | FD_CLOEXEC); }
inline int rename(const char *from, const char *to) { return ::rename(from, to); }
inline bool tryLock(int fd) { return ::flock(fd, LOCK_EX | LOCK_NB) == 0; }
inline pid_t waitpid(pid_t pid, int *status, int options) { return ::waitpid(pid, status, options); }
inline int kill(pid_t pid, int sig) { return ::kill(pid, sig); }
inline int sslFd(int fd) { return fd; }
inline int openRead(const std::string &path, bool noFollow = false)
{
    return ::open(path.c_str(), O_RDONLY | O_CLOEXEC | (noFollow ? O_NOFOLLOW : 0));
}
inline bool fileIdentity(const std::string &path, std::uint64_t &device, std::uint64_t &file)
{
    struct stat st;
    if (::stat(path.c_str(), &st) != 0)
        return false;
    device = static_cast<std::uint64_t>(st.st_dev);
    file = static_cast<std::uint64_t>(st.st_ino);
    return true;
}

#endif

} // namespace pvai::sys
