// The inbox: files the app uploaded for a session (docs/PROTOCOL.md, "Files").
// ~/.cache/pvai/inbox/SESSIONID/, directories 0700, files 0600. Pure file
// handling; the daemon (daemon.cpp) owns the connections that feed it.
#pragma once

#include <openssl/evp.h>

#include <chrono>
#include <cstddef>
#include <functional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace pvai {

constexpr unsigned long long kMaxUploadFile = 500ull * 1024 * 1024;     // one file
constexpr unsigned long long kMaxUploadSession = 1024ull * 1024 * 1024;  // one session's inbox
constexpr std::size_t kMaxUploadName = 120;                            // bytes of a stored name, without the stamp
constexpr std::size_t kMaxPromptFiles = 32;                            // `files` of one prompt
constexpr auto kInboxLife = std::chrono::hours(24);
// A file written less than this ago is never removed to make room: it may belong to a prompt still being written.
constexpr auto kInboxFresh = std::chrono::minutes(10);

std::string inboxRoot();                          // ~/.cache/pvai/inbox, created, canonical (realpath)
std::string inboxDir(const std::string &session); // empty for an id that is no path component, starts with "." or "claude" (any case)

// The name as it is stored, without the timestamp: basename only, control
// characters and leading dots dropped, ".." made ".", at most
// kMaxUploadName bytes (the extension kept). Empty when nothing is left.
std::string sanitizeUploadName(const std::string &name);

// The SHA-256 of a file as lowercase hex; empty when it cannot be read.
std::string fileSha256(const std::string &path);
// The SHA-256 of bytes in memory as lowercase hex.
std::string bytesSha256(const std::string &data);

// An incremental SHA-256: feed bytes in slices, then take the hex digest.
class Sha256 {
public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256 &) = delete;
    Sha256 &operator=(const Sha256 &) = delete;
    void update(const char *data, std::size_t size);
    std::string finish(); // lowercase hex; the object is done after it

private:
    EVP_MD_CTX *md_;
};

// `path` as a file of the session's inbox: the real path of a regular file
// inside the session's inbox directory; empty for anything else.
std::string inboxFile(const std::string &session, const std::string &path);

// Files older than `maxAge` and empty session directories (not touched for
// `emptyDirAge`: a helper process running beside the daemon leaves one an upload
// may be about to fill) go (so the
// directory of a session that is gone leaves once its files are old).
void cleanInbox(std::chrono::seconds maxAge, std::chrono::seconds emptyDirAge = {});

// Whether a finished file of the inbox (its stored name) must stay when room is made.
using InboxKeep = std::function<bool(const std::string &name)>;

// One upload: bytes go to NAME.part as they come, the size and the SHA-256
// are checked at the end and the file takes its name by one rename. Whatever
// is left of a failed upload is removed (also by the destructor).
// A full inbox makes room: when the file is complete and checked, the oldest
// files of the inbox go until it fits, never one `keep` names, one younger
// than kInboxFresh or one still being received. "quota" when that is not enough; nothing goes then.
class InboxUpload {
public:
    InboxUpload(std::string session, std::string name, unsigned long long size, std::string sha256,
                unsigned long long limit = kMaxUploadSession, InboxKeep keep = {});
    ~InboxUpload();
    InboxUpload(const InboxUpload &) = delete;
    InboxUpload &operator=(const InboxUpload &) = delete;

    // The reason to reject ("bad-name", "quota", "write-failed") or empty.
    std::string open();
    bool write(const char *data, std::size_t size); // false: the disk refused
    unsigned long long received() const { return received_; }
    // "checksum", "quota", "write-failed" or empty; then path() and name() say where it went.
    std::string finish();
    void abort();
    const std::string &path() const { return path_; }
    const std::string &name() const { return stored_; }
    // What finish() deleted to make room.
    std::size_t removedFiles() const { return removedFiles_; }
    unsigned long long removedBytes() const { return removedBytes_; }

private:
    // The files that have to go so that this one fits beside the rest of the
    // inbox (`except`: its own .part), oldest first; false when it cannot.
    bool makeRoom(const std::string &except, std::vector<std::pair<std::string, unsigned long long>> &doomed) const;

    std::string session_, name_, sha_, dir_, part_, path_, stored_;
    unsigned long long size_, received_ = 0;
    unsigned long long limit_, removedBytes_ = 0;
    std::size_t removedFiles_ = 0;
    InboxKeep keep_;
    int fd_ = -1;
    EVP_MD_CTX *md_ = nullptr;
};

// ---- The outbox: files an agent offered with a proposal ----
// ~/.cache/pvai/outbox/PROPOSALID/NN-NAME, directories 0700, files 0600
// (docs/PROTOCOL.md, "Agent messages"). The proposals live in memory only, so
// the daemon empties the outbox at its start.

constexpr std::size_t kMaxProposalFiles = 32;                            // files of one proposal
constexpr unsigned long long kMaxProposalBytes = 500ull * 1024 * 1024;   // one proposal's files together
constexpr unsigned long long kMaxOutboxBytes = 1024ull * 1024 * 1024;    // all open proposals' files together

std::string outboxRoot(); // ~/.cache/pvai/outbox, created, canonical
std::string outboxDir(const std::string &proposal); // empty for an id that is no path component
void clearOutbox();                                    // every proposal directory
// The directories of proposals that are not in `live` and have not been written to for `minAge`
// (a helper process runs this beside the daemon, which may start a proposal meanwhile).
void cleanOutbox(const std::set<std::string> &live, std::chrono::seconds minAge = {});

// One copied file.
struct OutboxFile {
    std::string name;   // the sanitised base name, without the NN- prefix
    unsigned long long size = 0;
    std::string sha256;
    std::string path;   // the copy
};

// Whether `path` is an absolute path to a regular file (links followed) that
// can be read: its size in `size`, or "bad-file".
std::string checkOutboxSource(const std::string &path, unsigned long long &size);
// Copies the source (the INDEX-th file, from 1) into the proposal's
// directory in chunks and hashes it on the way. "bad-file" when it cannot be
// read or written, "too-large" when it grew over `maxFile` meanwhile.
std::string copyToOutbox(const std::string &proposal, std::size_t index, const std::string &source,
                         unsigned long long maxFile, OutboxFile &out);

} // namespace pvai
