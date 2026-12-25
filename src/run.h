// pvai run and pvai attach.
#pragma once

#include "sys.h"

#include <atomic>
#include <chrono>
#include <string>
#include <vector>

namespace pvai {

struct WrapperOptions {
    std::string label;
    std::string id;        // given by the daemon for the sessions it starts
    bool detached = false; // no terminal; seen through `pvai attach`
    std::vector<std::string> command;
};

int runWrapper(const WrapperOptions &options);
int runAttach(const std::string &id);
// Connects to this host's daemon, starting it first when `start` is set and
// nobody listens; -1 when there is none.
int openDaemon(bool start);

// The wrapper's child, -1 once it is reaped. childEnded: reaps it without
// waiting and says whether it did. reapChild: waits for it, SIGKILL at
// `deadline`.
bool childEnded(std::atomic<pid_t> &child);
void reapChild(std::atomic<pid_t> &child, int *status, std::chrono::steady_clock::time_point deadline);

} // namespace pvai
