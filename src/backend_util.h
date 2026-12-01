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
