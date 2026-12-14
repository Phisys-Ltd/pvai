// A test program killed with SIGKILL mid-run leaves nothing behind: its daemon, what
// the daemon started and a detached process of the test's HOME are all gone shortly
// after (TestHome's guardian, DaemonProcess's parent-death signal).
#include "support.h"

#include <csignal>
#include <dirent.h>
#include <sys/wait.h>

using namespace pvai;
using namespace pvai::test;

#ifdef __linux__
// The pids whose environment has exactly HOME=<home>.
static std::vector<long> withHome(const std::string &home)
{
    std::vector<long> found;
    const std::string wanted = "HOME=" + home;
    DIR *proc = ::opendir("/proc");
    while (proc) {
        const dirent *entry = ::readdir(proc);
        if (!entry)
            break;
        const long pid = std::strtol(entry->d_name, nullptr, 10);
        if (pid <= 0)
            continue;
        std::ifstream in(std::string("/proc/") + entry->d_name + "/environ", std::ios::binary);
        std::string env((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        for (std::size_t at = 0; at < env.size();) {
            const std::size_t end = env.find('\0', at);
            const std::size_t stop = end == std::string::npos ? env.size() : end;
            if (env.compare(at, stop - at, wanted) == 0 && stop - at == wanted.size()) {
                found.push_back(pid);
                break;
            }
            at = stop + 1;
        }
    }
    if (proc)
        ::closedir(proc);
    return found;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return 2;
    int fds[2];
    if (::pipe(fds) != 0)
        return 2;
    const pid_t child = ::fork();
    if (child == 0) {
        ::close(fds[0]);
        TestHome home;
        DaemonProcess daemon;
        daemon.start(std::filesystem::canonical(argv[1]).string(), freePortPair(), 300);
        // A process that left every group and session, as a daemon's session does.
        (void)std::system("setsid sleep 300 >/dev/null 2>&1 &");
        const std::string line = home.path + "\n";
        (void)::write(fds[1], line.data(), line.size());
        ::pause();
        return 0;
    }
    ::close(fds[1]);
    std::string home;
    char c;
    while (::read(fds[0], &c, 1) == 1 && c != '\n')
        home += c;
    check(!home.empty(), "the test program reported its HOME");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    check(withHome(home).size() >= 2, "while it runs: the daemon and the detached process carry that HOME");
    ::kill(child, SIGKILL);
    ::waitpid(child, nullptr, 0);
    bool gone = false;
    for (int i = 0; i < 100 && !gone; ++i) {
        gone = withHome(home).empty();
        if (!gone)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    check(gone, "after SIGKILL of the test program no process with its HOME remains");
    for (int i = 0; i < 50 && std::filesystem::exists(home); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    check(!std::filesystem::exists(home), "and its HOME directory is removed");
    return finish();
}
#else
int main() { return 0; }
#endif
