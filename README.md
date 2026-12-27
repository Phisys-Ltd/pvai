# pvai

The daemon behind PhiVoice AI: it makes Claude Code, Codex and Kimi Code
sessions on a host reachable for an app, so prompts can be spoken instead of typed and the
end of each turn can be read aloud. One C++20 binary for Linux, macOS and
Windows, without Qt; the app talks to it over the JSON protocol in
`docs/PROTOCOL.md`.

## Shape

`pvai` is one binary with these parts:

- `pvai run [--name N] -- claude …` starts Claude Code in a pseudo-terminal
  and passes the real terminal through, so the session looks and works as
  always; prompts from the app are typed into it (bracketed paste, then
  Return) only while its prompt is free.
- `pvai hook` is what Claude Code's hooks call (`SessionStart`,
  `UserPromptSubmit`, `Stop`, `StopFailure`, `Notification`, `PermissionRequest`); it tells the wrapper where
  the turn stands. `pvai run` puts them into `~/.claude/settings.json`
  when they are missing or name another pvai binary, and sets the status
  line to `pvai statusline` (context window and rate limits for the app; an
  existing status line command keeps printing through `--chain`); the rest
  of the file stays as it is, the old one is kept as `settings.json.pvai-bak`.
  `pvai install-hooks` does the same on its own, `pvai uninstall-hooks`
  takes them out again. `pvai run` also marks Claude Code's onboarding as
  done in `~/.claude.json` (`hasCompletedOnboarding`, `theme`) when those
  keys are missing, so a fresh install starts without the first-run pages.
- `pvai codex …` starts the Codex TUI on Codex's shared app server
  (`--remote unix://`), where the daemon follows its threads; Codex needs
  no wrapper and no hooks.
- Kimi Code needs no command of pvai's: the daemon runs one `kimi acp`
  (Agent Client Protocol over stdio) for the sessions the app starts.
- `pvai daemon` (started on demand by the first `pvai run`) knows the live
  sessions of the host (Claude Code under `pvai run`, Codex threads in the
  app server, Kimi sessions it started) and speaks `docs/PROTOCOL.md` on 127.0.0.1:7470.
- `pvai token` prints the host's token for the app and starts the daemon
  when none runs.

Claude Code tells pvai where a turn stands through its hooks: `Stop` carries
the final answer (`last_assistant_message`). A spoken prompt starts with
`🎙 `; the `SessionStart` hook gives every pvai session the convention, so
Claude ends such a turn with a `🔊 ` line meant for the ear. An Esc that
interrupts a turn fires no hook: the wrapper reports the key and the daemon
looks for Claude Code's interrupt note in the session transcript.

## Agent skill

The daemon installs its skill (`skills/pvai/SKILL.md`, embedded in the
binary) on every start into `~/.claude/skills/pvai/` (Claude Code) and
`~/.agents/skills/pvai/` (Codex and Kimi Code). It rewrites a copy that
carries the `managed-by: pvai` frontmatter key when the content differs, and
leaves a file without that key, or a symlink, alone: a skill you wrote
yourself is never overwritten.

## Build and use

Installation (apt, dnf or zypper, Homebrew, macOS package, Windows
installer, static Linux binary, source), setting up a user, connecting the
app, updating and removing: see [`docs/INSTALL.md`](docs/INSTALL.md).

The commands:

```
pvai run -- claude                   # instead of plain `claude` (writes the hooks when needed)
pvai run --new -- claude             # a new session even where a restored one could be continued
pvai install-hooks / uninstall-hooks # the hooks and status line in ~/.claude/settings.json
pvai install-service                 # the daemon as a systemd user service / macOS LaunchAgent / Windows logon task, up after every boot
pvai uninstall-service               # remove that service again
pvai daemon stop|restart [--force]   # stop or restart the daemon; refused while prompts are queued
pvai install claude|codex|kimi       # install an assistant for this user, as the app can (on Windows since 0.16.0)
pvai login claude|codex|kimi         # log it in: shows a link and a code
pvai codex [--new]                   # instead of plain `codex`
pvai start [--name L] DIR            # Claude Code without a terminal (as the app's +)
pvai attach <session>                # look at / type into it; Ctrl+\ leaves it running
pvai stop <session>                  # end a session started with start
pvai listen 192.168.1.10             # direct access without ssh (TLS, port 7471)
pvai announce [on|off]               # announce the host on the local network (mDNS), or not
pvai firewall [--remove]             # Windows: let other devices in the private network reach pvai
pvai pair                            # a link and QR code for one device, 10 minutes
pvai devices / pvai revoke <name>    # paired devices ("TLS 1.2" marks one that cannot do TLS 1.3)
pvai share <session>                 # invite a guest to one session; share list / share revoke <name>
pvai answer <session> allow|deny     # the dialog it waits on
pvai clear-input <session>           # empty its prompt box (a draft, a command left in shell mode)
pvai interrupt <session>             # cancel the running turn or a hung request, the session stays (Esc; since 0.5.81)
pvai effort <session> <level>        # Claude Code low|medium|high|xhigh|max, Codex minimal..xhigh (since 0.5.82)
pvai upload <session> <file>         # put a file into the session's inbox, as the app does (since 0.5.83; up to 500 MiB)
pvai forget <dir> <id>               # delete an ended Claude Code conversation for good
pvai sessions                        # what runs on this host
pvai watch                           # what an app would see, for checks
pvai log [-f]                        # the daemon log (runtime dir, daemon.log; under systemd the journal); -f: last lines, then follow
pvai report                          # a support report to read before you share it; nothing is sent (since 0.16.0)
pvai send --voice <session> "text"   # a prompt without the app
pvai propose <host>/<session> "text" # a message to another session, released by the owner in the app
pvai propose <host>/<session> --file /abs/or/relative/path [--file ...] ["text"]  # the same with files (since 0.6.0)
pvai download <proposal> <file> <outpath>  # fetch a proposal's file from the daemon's outbox (tests, debugging; since 0.6.0)
pvai peers                           # the sessions it can go to, also on other hosts (from the app)
pvai --version                       # print the version
```

A device that cannot do TLS 1.3, such as the PhiVoice AI app on Windows 10,
is accepted with TLS 1.2 by itself (since 0.16.0).

Since 0.16.0 one file can be up to 500 MiB and a session's inbox up to
1 GiB; a full inbox deletes its oldest files to make room.

## Problems

`pvai report` prints a support report; read it before you share it, nothing
is sent. Report problems with pvai as
[GitHub issues](https://github.com/Phisys-Ltd/pvai/issues). Report a
vulnerability privately, not as an issue: see [`SECURITY.md`](SECURITY.md).

## Licence

Apache License 2.0, see `LICENSE`. `third_party/qrcodegen` is Nayuki's QR
Code generator under the MIT licence (its own `LICENSE` there);
`third_party/mdns` is mjansson's mDNS/DNS-SD header, public domain (its
own `LICENSE` there). The
PhiVoice AI app is a separate, proprietary product of Phisys Ltd.
