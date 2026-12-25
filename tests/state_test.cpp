// State files that cannot be read: labels.json, codex-threads.json and
// guest-prompts.json (restore.json is in restore_test.cpp). The daemon starts,
// keeps what was there as <file>.corrupt and does not write an empty one over
// it; an empty file is nothing to keep.
//
// usage: pvai-state-test /path/to/pvai
#include "support.h"

#include "files.h"

#include <filesystem>
#include <fstream>

using namespace pvai;
using namespace pvai::test;
namespace fs = std::filesystem;

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s /path/to/pvai\n", argv[0]);
        return 2;
    }
    ::signal(SIGPIPE, SIG_IGN);
    const std::string pvai = fs::absolute(argv[1]).string();
    const TestHome home;
    // A fake codex, so that the daemon has its Codex side (which reads codex-threads.json).
    const std::string codex = home.path + "/bin/codex";
    fs::create_directories(home.path + "/bin");
    std::ofstream(codex) << "#!/bin/sh\ncase \"$1\" in\n--version) echo codex-cli 5.5.5;;\nesac\n";
    fs::permissions(codex, fs::perms::owner_all);
    ::setenv("PVAI_CODEX", codex.c_str(), 1);
    const std::string dir = configDir(), log = home.path + "/daemon.log";
    fs::create_directories(dir);
    const int port = freePortPair();

    const std::pair<const char *, std::string> contents[] = {
        {"garbage", "\x01\x02 not json }{\n"}, {"truncated", "{\"threads\": [\"t-1\", "}, {"empty", ""}};
    for (const char *name : {"labels.json", "codex-threads.json", "guest-prompts.json"}) {
        const std::string file = dir + "/" + name, aside = file + ".corrupt";
        for (const auto &[kind, content] : contents) {
            const std::string what = std::string(name) + " " + kind + ": ";
            fs::remove(aside);
            fs::remove(log);
            std::ofstream(file, std::ios::binary | std::ios::trunc) << content;
            const int saved = ::dup(STDERR_FILENO);
            std::fflush(stderr);
            const int fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
            ::dup2(fd, STDERR_FILENO);
            sys::close(fd);
            DaemonProcess daemon;
            daemon.start(pvai, port, 200, true);
            ::dup2(saved, STDERR_FILENO);
            sys::close(saved);
            {
                LineClient client;
                client.send({{"type", "hello"}, {"client", "test-state"}, {"version", "0"}});
                check(!client.next("welcome").empty(), what + "the daemon starts");
            }
            daemon.stop();
            if (content.empty()) {
                check(!fs::exists(aside), what + "nothing is set aside");
            } else {
                check(fs::exists(aside) && readWholeFile(aside) == content, what + "set aside as .corrupt, as it was");
                check(!fs::exists(file) || !readWholeFile(file).empty(), what + "no empty file in its place");
                check(readWholeFile(log).find(file + " cannot be read") != std::string::npos, what + "and the log says so");
            }
        }
        fs::remove(file);
        fs::remove(aside);
    }
    return finish();
}
