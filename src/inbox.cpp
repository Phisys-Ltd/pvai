#include "inbox.h"

#include "common.h"
#include "files.h"
#include "text.h"

#include "sys.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <ctime>
#include <cstdio>
#include <filesystem>
#include <tuple>
#include <vector>

namespace pvai {

namespace fs = std::filesystem;

std::string inboxRoot()
{
    // Created on demand and canonical (symlinks in HOME resolved), so that every
    // path derived from it agrees with what realpath() gives back later.
    const std::string path = homeDir() + "/.cache/pvai/inbox";
    std::error_code ec;
    fs::create_directories(path, ec);
    ::chmod(path.c_str(), 0700);
    char real[PATH_MAX];
    return ::realpath(path.c_str(), real) ? std::string(real) : path;
}

static bool goodId(const std::string &id)
{
    return !id.empty() && id != "." && id != ".." && id.size() <= 200 && id.find('/') == std::string::npos
        && std::none_of(id.begin(), id.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
}

// Claude Code trusts the whole inbox root (src/inbox_trust.h) and loads settings,
// skills, commands, agents, hooks, MCP servers and CLAUDE.md files from trusted
// folders, so nothing under the root may be a dot entry (.claude, .mcp.json, .git ...)
// or a CLAUDE*.md file. Uploaded files are stored as STAMP-NAME (the stamp starts with a
// digit, see InboxUpload::open); the one name that comes from outside and becomes an
// entry of its own is the session directory, held to the same rule here.
static bool goodInboxId(const std::string &id)
{
    if (!goodId(id) || id[0] == '.' || id.find('\\') != std::string::npos)
        return false;
    std::string lower = id;
    for (char &c : lower)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return lower.rfind("claude", 0) != 0;
}

std::string inboxDir(const std::string &session)
{
    return goodInboxId(session) ? inboxRoot() + "/" + session : std::string();
}

std::string sanitizeUploadName(const std::string &name)
{
    // The basename: what follows the last / (or \).
    std::string base = name.substr(name.find_last_of("/\\") == std::string::npos ? 0 : name.find_last_of("/\\") + 1);
    std::string clean;
    for (const char c : dropHidden(base))
        if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7f)
            clean += c;
    for (std::size_t at; (at = clean.find("..")) != std::string::npos;)
        clean.erase(at, 1);
    clean = trim(clean, " ");
    clean.erase(0, clean.find_first_not_of('.') == std::string::npos ? clean.size() : clean.find_first_not_of('.'));
    clean = trim(clean, " ");
    if (clean.size() > kMaxUploadName) {
        const auto dot = clean.rfind('.');
        const std::string extension = dot != std::string::npos && dot > 0 && clean.size() - dot <= 20 ? clean.substr(dot) : "";
        const std::size_t room = kMaxUploadName - extension.size();
        clean = clean.substr(0, utf8Boundary(clean, room)) + extension;
    }
    return clean;
}

std::string inboxFile(const std::string &session, const std::string &path)
{
    const std::string dir = inboxDir(session);
    if (dir.empty() || !isAbsolutePath(path) || path.find('\0') != std::string::npos)
        return {};
    char real[PATH_MAX], root[PATH_MAX];
    if (!::realpath(dir.c_str(), root) || !::realpath(path.c_str(), real))
        return {};
    const std::string base = std::string(root) + "/";
    if (std::string(real).compare(0, base.size(), base) != 0)
        return {};
    struct stat st;
    if (::stat(real, &st) != 0 || !S_ISREG(st.st_mode))
        return {};
    return real;
}

void cleanInbox(std::chrono::seconds maxAge, std::chrono::seconds emptyDirAge)
{
    std::error_code ec;
    const auto now = fs::file_time_type::clock::now();
    std::vector<fs::path> dirs;
    for (fs::directory_iterator it(inboxRoot(), ec), end; !ec && it != end; it.increment(ec))
        if (it->symlink_status(ec).type() == fs::file_type::directory)
            dirs.push_back(it->path());
    for (const auto &dir : dirs) {
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const auto written = fs::last_write_time(it->path(), ec);
            if (!ec && now - written >= maxAge)
                fs::remove_all(it->path(), ec);
            ec.clear();
        }
        ec.clear();
        if (!fs::is_empty(dir, ec) || ec)
            continue;
        const auto touched = fs::last_write_time(dir, ec);
        // No age asked for: the directory goes now. Its time may be a hair ahead of
        // the clock (macOS), just after the last file left it.
        if (!ec && (emptyDirAge.count() <= 0 || now - touched >= emptyDirAge))
            fs::remove(dir, ec);
    }
}

namespace {

void makePrivateDir(const std::string &path)
{
    std::error_code ec;
    fs::create_directories(path, ec);
    ::chmod(path.c_str(), 0700);
}

unsigned long long dirUsage(const std::string &dir, const std::string &except)
{
    unsigned long long total = 0;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (it->path().generic_string() == except || !it->is_regular_file(e2))
            continue;
        total += it->file_size(e2);
    }
    return total;
}

// The .part files of the uploads that are running.
std::set<std::string> &running()
{
    static std::set<std::string> parts;
    return parts;
}

std::string stamp()
{
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    ::localtime_r(&now, &local);
    char text[32];
    std::strftime(text, sizeof text, "%Y%m%d-%H%M%S-", &local);
    return text;
}

} // namespace

std::string fileSha256(const std::string &path)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return {};
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    EVP_DigestInit_ex(md, EVP_sha256(), nullptr);
    char chunk[65536];
    for (ssize_t n; (n = sys::read(fd, chunk, sizeof chunk)) > 0;)
        EVP_DigestUpdate(md, chunk, static_cast<std::size_t>(n));
    sys::close(fd);
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    EVP_DigestFinal_ex(md, digest, &length);
    EVP_MD_CTX_free(md);
    return hexEncode(digest, length);
}

Sha256::Sha256()
    : md_(EVP_MD_CTX_new())
{
    EVP_DigestInit_ex(md_, EVP_sha256(), nullptr);
}

Sha256::~Sha256()
{
    EVP_MD_CTX_free(md_);
}

void Sha256::update(const char *data, std::size_t size)
{
    EVP_DigestUpdate(md_, data, size);
}

std::string Sha256::finish()
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    EVP_DigestFinal_ex(md_, digest, &length);
    return hexEncode(digest, length);
}

std::string bytesSha256(const std::string &data)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    EVP_Digest(data.data(), data.size(), digest, &length, EVP_sha256(), nullptr);
    return hexEncode(digest, length);
}

InboxUpload::InboxUpload(std::string session, std::string name, unsigned long long size, std::string sha256,
                         unsigned long long limit, InboxKeep keep)
    : session_(std::move(session))
    , name_(std::move(name))
    , sha_(std::move(sha256))
    , size_(size)
    , limit_(limit)
    , keep_(std::move(keep))
{
}

InboxUpload::~InboxUpload()
{
    abort();
    if (md_)
        EVP_MD_CTX_free(md_);
}

std::string InboxUpload::open()
{
    const std::string clean = sanitizeUploadName(name_);
    dir_ = inboxDir(session_);
    if (clean.empty() || dir_.empty())
        return "bad-name";
    makePrivateDir(inboxRoot());
    makePrivateDir(dir_);
    // Known before the bytes come; what has to go goes when they are all here.
    std::vector<std::pair<std::string, unsigned long long>> doomed;
    if (!makeRoom("", doomed))
        return "quota";
    // NAME.part first; a counter before the extension when the name is taken.
    const auto dot = clean.rfind('.');
    const std::string stem = dot != std::string::npos && dot > 0 ? clean.substr(0, dot) : clean;
    const std::string extension = stem.size() == clean.size() ? "" : clean.substr(stem.size());
    for (int n = 1; n < 1000 && fd_ < 0; ++n) {
        stored_ = stamp() + stem + (n > 1 ? "-" + std::to_string(n) : "") + extension;
        path_ = dir_ + "/" + stored_;
        part_ = path_ + ".part";
        struct stat st;
        if (::lstat(path_.c_str(), &st) == 0)
            continue;
        fd_ = ::open(part_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    }
    if (fd_ < 0)
        return "write-failed";
    running().insert(part_);
    md_ = EVP_MD_CTX_new();
    if (!md_ || EVP_DigestInit_ex(md_, EVP_sha256(), nullptr) != 1) {
        abort();
        return "write-failed";
    }
    return {};
}

bool InboxUpload::makeRoom(const std::string &except, std::vector<std::pair<std::string, unsigned long long>> &doomed) const
{
    doomed.clear();
    if (size_ > limit_)
        return false;
    const unsigned long long used = dirUsage(dir_, except);
    if (used + size_ <= limit_)
        return true;
    // Regular files only (a link is none), oldest first, the name (it starts with a time) on a tie.
    std::vector<std::tuple<fs::file_time_type, std::string, std::string, unsigned long long>> old;
    std::error_code ec;
    const auto now = fs::file_time_type::clock::now();
    for (fs::directory_iterator it(dir_, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e1, e2, e3;
        if (it->symlink_status(e1).type() != fs::file_type::regular || running().count(dir_ + "/" + it->path().filename().string()))
            continue;
        const std::string name = it->path().filename().string();
        const auto written = it->last_write_time(e2);
        const auto size = it->file_size(e3);
        if (e1 || e2 || e3 || now - written < kInboxFresh || (keep_ && keep_(name)))
            continue;
        old.emplace_back(written, name, it->path().string(), size);
    }
    std::sort(old.begin(), old.end());
    unsigned long long freed = 0;
    for (const auto &[written, name, path, size] : old) {
        if (used - freed + size_ <= limit_)
            break;
        doomed.emplace_back(path, size);
        freed += size;
    }
    return used - freed + size_ <= limit_;
}

bool InboxUpload::write(const char *data, std::size_t size)
{
    if (fd_ < 0 || !writeAll(fd_, data, size))
        return false;
    EVP_DigestUpdate(md_, data, size);
    received_ += size;
    return true;
}

std::string InboxUpload::finish()
{
    if (fd_ < 0 || received_ != size_)
        return "short";
    sys::close(fd_);
    fd_ = -1;
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    EVP_DigestFinal_ex(md_, digest, &length);
    if (hexEncode(digest, length) != sha_) {
        abort();
        return "checksum";
    }
    // Other uploads of the session may have finished meanwhile.
    std::vector<std::pair<std::string, unsigned long long>> doomed;
    if (!makeRoom(part_, doomed)) {
        abort();
        return "quota";
    }
    for (const auto &[path, size] : doomed) {
        std::error_code ec;
        if (fs::remove(path, ec)) {
            ++removedFiles_;
            removedBytes_ += size;
        }
    }
    // One that would not go (held open on Windows) leaves too little room.
    if (!doomed.empty() && dirUsage(dir_, part_) + size_ > limit_) {
        abort();
        return "quota";
    }
    // No clobbering: the final name appears by a link, the .part goes after.
    if (::link(part_.c_str(), path_.c_str()) == 0) {
        ::unlink(part_.c_str());
    } else if (errno == EEXIST || sys::rename(part_.c_str(), path_.c_str()) != 0) {
        abort();
        return "write-failed";
    }
    running().erase(part_);
    part_.clear();
    return {};
}

void InboxUpload::abort()
{
    if (fd_ >= 0)
        sys::close(fd_);
    fd_ = -1;
    if (!part_.empty()) {
        ::unlink(part_.c_str());
        running().erase(part_);
    }
    part_.clear();
}

// ---- The outbox ----

std::string outboxRoot()
{
    const std::string path = homeDir() + "/.cache/pvai/outbox";
    std::error_code ec;
    fs::create_directories(path, ec);
    ::chmod(path.c_str(), 0700);
    char real[PATH_MAX];
    return ::realpath(path.c_str(), real) ? std::string(real) : path;
}

std::string outboxDir(const std::string &proposal)
{
    return goodId(proposal) ? outboxRoot() + "/" + proposal : std::string();
}

void clearOutbox()
{
    std::error_code ec;
    std::vector<fs::path> entries;
    for (fs::directory_iterator it(outboxRoot(), ec), end; !ec && it != end; it.increment(ec))
        entries.push_back(it->path());
    for (const auto &entry : entries)
        fs::remove_all(entry, ec);
}

void cleanOutbox(const std::set<std::string> &live, std::chrono::seconds minAge)
{
    std::error_code ec;
    const auto now = fs::file_time_type::clock::now();
    std::vector<fs::path> entries;
    for (fs::directory_iterator it(outboxRoot(), ec), end; !ec && it != end; it.increment(ec)) {
        if (live.count(it->path().filename().string()))
            continue;
        const auto written = fs::last_write_time(it->path(), ec);
        if (ec || now - written >= minAge)
            entries.push_back(it->path());
        ec.clear();
    }
    for (const auto &entry : entries)
        fs::remove_all(entry, ec);
}

std::string checkOutboxSource(const std::string &path, unsigned long long &size)
{
    if (!isAbsolutePath(path) || path.find('\0') != std::string::npos)
        return "bad-file";
    struct stat st;
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || ::access(path.c_str(), R_OK) != 0)
        return "bad-file";
    size = static_cast<unsigned long long>(st.st_size);
    return {};
}

std::string copyToOutbox(const std::string &proposal, std::size_t index, const std::string &source,
                         unsigned long long maxFile, OutboxFile &out)
{
    const std::string dir = outboxDir(proposal);
    if (dir.empty())
        return "bad-file";
    makePrivateDir(outboxRoot());
    makePrivateDir(dir);
    std::string name = sanitizeUploadName(source);
    if (name.empty())
        name = "file";
    char prefix[16];
    std::snprintf(prefix, sizeof prefix, "%02zu-", index);
    const std::string path = dir + "/" + prefix + name;
    const int in = ::open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (in < 0)
        return "bad-file";
    struct stat st;
    if (::fstat(in, &st) != 0 || !S_ISREG(st.st_mode)) {
        sys::close(in);
        return "bad-file";
    }
    const int dst = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (dst < 0) {
        sys::close(in);
        return "bad-file";
    }
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    EVP_DigestInit_ex(md, EVP_sha256(), nullptr);
    std::string reason;
    unsigned long long total = 0;
    char chunk[65536];
    for (;;) {
        const ssize_t n = sys::read(in, chunk, sizeof chunk);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            reason = "bad-file";
            break;
        }
        if (n == 0)
            break;
        total += static_cast<unsigned long long>(n);
        if (total > maxFile) {
            reason = "too-large";
            break;
        }
        if (!writeAll(dst, chunk, static_cast<std::size_t>(n))) {
            reason = "bad-file";
            break;
        }
        EVP_DigestUpdate(md, chunk, static_cast<std::size_t>(n));
    }
    sys::close(in);
    if (sys::close(dst) != 0 && reason.empty())
        reason = "bad-file";
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    EVP_DigestFinal_ex(md, digest, &length);
    EVP_MD_CTX_free(md);
    if (!reason.empty()) {
        ::unlink(path.c_str());
        return reason;
    }
    out.name = name;
    out.size = total;
    out.sha256 = hexEncode(digest, length);
    out.path = path;
    return {};
}

} // namespace pvai
