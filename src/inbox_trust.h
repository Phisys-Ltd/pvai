// Workspace trust for pvai's inbox folder in Claude Code (docs/INSTALL.md,
// "The inbox folder"). Claude Code asks "Adding a new directory" for the
// inbox (--add-dir) in every session unless the folder, or an ancestor, is
// trusted in ~/.claude.json (projects[PATH].hasTrustDialogAccepted). pvai
// never writes that file: it lets Claude Code write it, once per host, by
// starting Claude Code hidden in the inbox root and accepting its own
// workspace trust question there (`pvai trust-inbox`, run by the daemon).
#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace pvai {

// Claude Code's global config: $CLAUDE_CONFIG_DIR/.claude.json, else
// ~/.claude.json (the same rule Claude Code uses).
std::string claudeConfigFile();

// Whether `config` (the parsed ~/.claude.json) has hasTrustDialogAccepted ===
// true for `path` or any ancestor of it, as Claude Code walks it. Paths are
// compared with "/" separators; a Windows path (drive letter) is compared
// without regard to case.
bool pathTrustedIn(const nlohmann::json &config, const std::string &path);
// The same, reading `configFile` read-only; false when it is missing or not JSON.
bool pathTrusted(const std::string &configFile, const std::string &path);
// The inbox root (inboxRoot()) in the config of this host.
bool inboxTrusted();

// Why trust must not be set up for `root`: empty when it may. Skipped when the
// root is `home` or an ancestor of it (trust would cover the whole home) or
// lies inside a git repository (Claude Code then trusts the repository only).
std::string trustSkipReason(const std::string &root, const std::string &home);

// PVAI_INBOX_TRUST=0 switches the whole thing off (tests, owners).
bool inboxTrustDisabled();

// The trust run: `pvai trust-inbox`. Prints one line, exit status 0 when it is
// settled (trusted, skipped), 1 when it failed.
int runTrustInbox();

} // namespace pvai
