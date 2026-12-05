#include "inbox_trust.h"

#include "common.h"
#include "inbox.h"
#include "screen.h"
#include "sys.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#ifndef _WIN32
#include <csignal>
#include <sys/wait.h>
#endif

namespace pvai {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

std::string slashed(std::string path)
{
    std::replace(path.begin(), path.end(), '\\', '/');
    return path;
}

bool windowsPath(const std::string &path)
{
    return path.size() >= 2 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':';
}

std::string lower(std::string text)
{
    for (char &c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// The parent of an absolute path with "/" separators; the path itself at the top ("/", "C:/").
std::string parentOf(const std::string &path)
{
    const std::size_t floor = windowsPath(path) ? 3 : 1;
    if (path.size() <= floor)
        return path;
    std::string trimmed = path;
    while (trimmed.size() > floor && trimmed.back() == '/')
        trimmed.pop_back();
    const auto slash = trimmed.rfind('/');
    if (slash == std::string::npos)
        return path;
    return trimmed.substr(0, std::max(slash, floor == 3 ? std::size_t(3) : std::size_t(1)));
}

bool entryTrusted(const json &projects, const std::string &key, bool anyCase)
{
    if (const auto it = projects.find(key); it != projects.end())
        return it->is_object() && it->value("hasTrustDialogAccepted", json()) == json(true);
    if (!anyCase)
        return false;
    const std::string want = lower(key);
    for (const auto &[name, value] : projects.items())
        if (lower(slashed(name)) == want)
            return value.is_object() && value.value("hasTrustDialogAccepted", json()) == json(true);
    return false;
}

bool gitInside(const std::string &path)
{
    std::error_code ec;
    for (std::string at = slashed(path);;) {
        if (fs::exists(fs::path(at) / ".git", ec))
            return true;
        const std::string up = parentOf(at);
        if (up == at)
            return false;
        at = up;
    }
}

std::string realPath(const std::string &path)
{
    char real[PATH_MAX];
    return ::realpath(path.c_str(), real) ? std::string(real) : path;
}

} // namespace

std::string claudeConfigFile()
{
    const char *dir = std::getenv("CLAUDE_CONFIG_DIR");
    std::string base = dir ? dir : "";
    while (!base.empty() && std::isspace(static_cast<unsigned char>(base.back())))
        base.pop_back();
    while (!base.empty() && std::isspace(static_cast<unsigned char>(base.front())))
        base.erase(0, 1);
    return (base.empty() ? homeDir() : base) + "/.claude.json";
}

bool pathTrustedIn(const json &config, const std::string &path)
{
    if (!config.is_object() || !config.contains("projects") || !config["projects"].is_object())
        return false;
    const json &projects = config["projects"];
    const std::string start = slashed(path);
    const bool anyCase = windowsPath(start);
    for (std::string at = start;;) {
        if (entryTrusted(projects, at, anyCase))
            return true;
        const std::string up = parentOf(at);
        if (up == at)
            return false;
        at = up;
    }
}

bool pathTrusted(const std::string &configFile, const std::string &path)
{
    std::ifstream in(configFile);
    if (!in)
        return false;
    const json config = json::parse(in, nullptr, false);
    return !config.is_discarded() && pathTrustedIn(config, path);
}

bool inboxTrustDisabled()
{
    const char *v = std::getenv("PVAI_INBOX_TRUST");
    return v && std::string(v) == "0";
}

bool inboxTrusted()
{
    return pathTrusted(claudeConfigFile(), inboxRoot());
}

std::string trustSkipReason(const std::string &root, const std::string &home)
{
    const std::string r = slashed(realPath(root));
    const std::string h = slashed(realPath(home));
    for (std::string at = h;;) {
        if (at == r)
            return "the inbox folder is the home folder or above it";
        const std::string up = parentOf(at);
        if (up == at)
            break;
        at = up;
    }
    if (gitInside(r))
        return "the inbox folder is inside a git repository";
    return {};
}

// ---- The trust run ----

namespace {

using Clock = std::chrono::steady_clock;

bool exited(pid_t pid)
{
    int status = 0;
    const pid_t got = sys::waitpid(pid, &status, WNOHANG);
    return got != 0; // the pid itself, or an error: nothing left to wait for
}

void stopChild(pid_t pid)
{
    sys::kill(-pid, SIGTERM);
    const auto until = Clock::now() + std::chrono::seconds(3);
    while (!exited(pid)) {
        if (Clock::now() > until) {
            sys::kill(-pid, SIGKILL);
            sys::waitpid(pid, nullptr, 0);
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

// Claude Code's folder trust question on the screen: shown, and the keys that
// move the arrow to "Yes, I trust this folder" (then Return).
struct TrustKeys {
    bool shown = false;
    int moves = 0;
    bool down = true;
};

TrustKeys trustKeys(const Screen &screen)
{
    TrustKeys out;
    std::string letters;
    int yesRow = -1, arrowRow = -1;
    for (int r = 0; r < screen.rows(); ++r) {
        const std::string row = screen.row(r);
        for (const char c : row)
            if (std::isalpha(static_cast<unsigned char>(c)))
                letters += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        std::size_t at = row.find_first_not_of(' ');
        if (at == std::string::npos)
            continue;
        const bool pointer = pointerLen(row, at) > 0;
        at += pointerLen(row, at);
        while (at < row.size() && row[at] == ' ')
            ++at;
        std::size_t digits = at; // an optional "1. "
        while (digits < row.size() && std::isdigit(static_cast<unsigned char>(row[digits])))
            ++digits;
        if (digits > at && digits + 1 < row.size() && row[digits] == '.' && row[digits + 1] == ' ')
            at = digits + 2;
        const std::string label = row.substr(at);
        if (label.compare(0, 3, "Yes") == 0 && label.find("trust") != std::string::npos)
            yesRow = r;
        else if (pointer && (label.compare(0, 2, "No") == 0 || label.compare(0, 3, "Yes") == 0))
            arrowRow = r;
        if (pointer && label.compare(0, 3, "Yes") == 0 && label.find("trust") != std::string::npos)
            arrowRow = r;
    }
    out.shown = letters.find("itrustthisfolder") != std::string::npos && yesRow >= 0 && arrowRow >= 0;
    if (out.shown) {
        out.down = yesRow > arrowRow;
        out.moves = std::abs(yesRow - arrowRow);
    }
    return out;
}

int settle(bool ok, const std::string &line)
{
    std::printf("%s\n", line.c_str());
    std::fflush(stdout);
    return ok ? 0 : 1;
}

} // namespace

int runTrustInbox()
{
    const std::string root = inboxRoot();
    if (const std::string why = trustSkipReason(root, homeDir()); !why.empty())
        return settle(true, "skipped: " + why);
    if (pathTrusted(claudeConfigFile(), root))
        return settle(true, "already trusted");
    const std::string bin = claudeBinary();
    if (bin.empty())
        return settle(false, "failed: Claude Code is not installed");

    // Claude Code in its own terminal, started in the inbox root and nowhere
    // else. Nothing is ever typed but the answer to the trust question.
    int master = -1;
    ChildOptions options;
    options.argv = {bin};
    options.cwd = root;
    options.cwdFailure = 127;
    options.env = claudeTokenEnv();
    options.env.emplace_back("CLAUDE_CODE_ENABLE_PROMPT_SUGGESTION", "false");
    options.ptyRows = 40;
    options.ptyCols = 120;
    options.ptyMaster = &master;
    const pid_t pid = spawnChild(options);
    if (pid < 0)
        return settle(false, "failed: cannot start Claude Code");
    setNonBlocking(master);

    // The question is read off the screen: Claude Code 2.1.333 preselects
    // "No, exit", earlier versions "Yes", so the keys depend on where the
    // arrow stands. Keys are ignored for a moment after the dialog is drawn.
    Screen screen(40, 120);
    std::string scratch;
    std::optional<Clock::time_point> answerAt;
    int answers = 0;
    std::optional<Clock::time_point> answeredAt;
    const auto deadline = Clock::now() + std::chrono::seconds(25);
    bool trusted = false;
    std::string failure = "the trust question did not appear";
    while (Clock::now() < deadline) {
        scratch.clear();
        const bool eof = readAvailable(master, scratch, 1 << 16);
        if (!scratch.empty())
            screen.feed(scratch.data(), scratch.size());
        const TrustKeys keys = trustKeys(screen);
        if (!keys.shown) {
            answerAt.reset();
        } else if (!answerAt) {
            answerAt = Clock::now() + std::chrono::milliseconds(1200);
        } else if (Clock::now() >= *answerAt && answers < 3 && (!answeredAt || Clock::now() - *answeredAt > std::chrono::seconds(2))) {
            std::string typed;
            for (int i = 0; i < keys.moves; ++i)
                typed += keys.down ? "\x1b[B" : "\x1b[A";
            if (!typed.empty()) {
                writeAll(master, typed);
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
            }
            writeAll(master, "\r");
            ++answers;
            answeredAt = Clock::now();
        }
        if (answeredAt && pathTrusted(claudeConfigFile(), root)) {
            trusted = true;
            break;
        }
        if (answeredAt && Clock::now() - *answeredAt > std::chrono::seconds(8)) {
            failure = "Claude Code did not record the trust";
            break;
        }
        if (eof) {
            failure = answeredAt ? "Claude Code ended before it recorded the trust" : "Claude Code ended at once";
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    // No prompt was sent: the process only ends.
    stopChild(pid);
    sys::close(master);
    if (trusted || pathTrusted(claudeConfigFile(), root))
        return settle(true, "trusted " + root);
    return settle(false, "failed: " + failure);
}

} // namespace pvai
