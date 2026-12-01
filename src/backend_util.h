// Small helpers the backends share (not part of any protocol).
#pragma once

#include "common.h"
#include "session.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <string>
#include <vector>

namespace pvai {

// A regular file the owner may run.
inline bool executableFile(const std::string &path)
{
    struct stat st;
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(path.c_str(), X_OK) == 0;
}

// The program a backend drives: the one `envName` names (an empty value
// turns the backend off: empty result), else `name` found on the PATH.
// (claudeBinary in common.cpp does the same with a bare access() check and
// can use this once common.cpp is free to change.)
inline std::string binaryFromEnv(const char *envName, const std::string &name)
{
    if (const char *chosen = std::getenv(envName))
        return *chosen && executableFile(chosen) ? chosen : std::string();
    return findBinary(name);
}

// A conversation for the listing, unless it has no title (a conversation
// without a prompt of the owner's is none to go back to). `title` is final.
inline void addConversation(std::vector<Conversation> &list, const std::string &id, std::string title, long long at)
{
    if (!title.empty())
        list.push_back({id, std::move(title), at});
}

// The session `id` of the host when it is a `T` (a backend's own kind), else null.
template <class T>
T *sessionAs(Host &host, const std::string &id)
{
    return dynamic_cast<T *>(host.session(id));
}

} // namespace pvai
