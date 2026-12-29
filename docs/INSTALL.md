# Installing pvai

pvai is the host side of PhiVoice AI. Install it on every machine where
Claude Code, Codex or Kimi Code runs and that the PhiVoice AI app should
reach; the app runs on the same computer or on another device.

## Requirements

- **Systems**: Debian 13 (trixie) and Ubuntu 24.04 (noble) on amd64 or
  arm64, from the apt repository below; Fedora, RHEL, AlmaLinux, Rocky and
  openSUSE from the RPM repository; other Linux systems with the static
  binary or from source; macOS (Apple silicon or Intel) through Homebrew,
  the installer package or from source; Windows 10 1809 or newer (x64)
  with the MSI.
- **Claude Code** (`claude` on the PATH), **Codex** (`codex` on the
  PATH or in `~/.local/bin`) and/or **Kimi Code** (`kimi`). pvai is
  tested with Claude Code 2.1.314 and Codex 0.166.0. It reads hook payloads, status line fields and app server
  methods that older versions may lack, so update those first if something
  is missing (`claude update`, `npm install -g @openai/codex` or however
  you installed Codex).
- **For the app over ssh**: an ssh server on the host and a key login from
  the Mac (see "Connect the app").

## Install

### Debian and Ubuntu over apt

The repository is signed with this key:

```
pub   rsa4096 2026-02-08 [SC]
      196F CEFA B8FB B779 774B  D1A0 2206 F9E6 FEBE F00A
uid   Aptly Repo Signing <aptly@phisys.com>
```

Fetch the key, check that it is this one, then add the source for your
release (`trixie` on Debian 13, `noble` on Ubuntu 24.04; the line below
picks it from `/etc/os-release`):

```
sudo install -d /etc/apt/keyrings
curl -fsSL https://apt.phisys.com/repo-signing-key.asc -o /tmp/phisys.asc
gpg --show-keys --with-fingerprint /tmp/phisys.asc   # must show the fingerprint above
sudo gpg --dearmor -o /etc/apt/keyrings/phisys-archive-keyring.gpg /tmp/phisys.asc
. /etc/os-release
echo "deb [signed-by=/etc/apt/keyrings/phisys-archive-keyring.gpg] https://apt.phisys.com/stable $VERSION_CODENAME main" \
  | sudo tee /etc/apt/sources.list.d/phisys.list
sudo apt update && sudo apt install pvai
pvai --version
```

apt checks every package against the key; the fingerprint check above is
what makes the key itself trustworthy. (Plain `http://` works as well, for
older sources.) `stable` follows the releases; the same line with
`testing` instead of `stable` gets each release first, usually three days
before it moves on to `stable`.

The package installs `/usr/bin/pvai`, two firewall profiles for direct
access (ufw and firewalld, see "Connect the app"; they open nothing) and a
fail2ban filter and jail that are off (see "fail2ban"): no
service, nothing in anyone's home directory. The daemon starts on demand (or at boot, see "The daemon after a reboot"), and each user sets pvai up
once (see "Set up per user").

### macOS with Homebrew

```
brew install phisys-ltd/tap/pvai
pvai --version
```

The formula lives in
[Phisys-Ltd/homebrew-tap](https://github.com/Phisys-Ltd/homebrew-tap) and
builds the release tarball from
[Releases](https://github.com/Phisys-Ltd/pvai/releases).

### macOS installer package

The `.pkg` installs `/usr/local/bin/pvai` as one universal binary (Apple
silicon and Intel, macOS 13 or newer) with a static OpenSSL. It carries the
same version as the Homebrew formula and refuses to install when Homebrew
already has pvai (update that one with `brew upgrade pvai`). For the user
logged in at the Mac it also runs `pvai install-service` (a LaunchAgent, see
"The daemon after a reboot"); an agent that already runs is restarted with the
new binary, and a failing service step never fails the installation. Other
users run `pvai install-service` themselves; see "Set up per user". Build it with
`scripts/macos-pkg.sh --source . --out dist` (or `--tag vX.Y.Z`; `--help`
lists the signing options).

### Windows installer (MSI)

`pvai-X.Y.Z-x64.msi` from [Releases](https://github.com/Phisys-Ltd/pvai/releases)
(Windows 10 1809 or newer, x64), with `pvai-X.Y.Z-x64.msi.sha256` beside it.
It installs per user, without admin rights: `pvai.exe` and `pvaiw.exe` (the
same program without a console window, for the logon task; both linked
statically, no DLLs) go to `%LOCALAPPDATA%\Programs\pvai`, which is put on
your PATH (a new terminal sees it). After the files it runs `pvai
install-service`: the logon task "pvai" starts the daemon now and at every
login. Check it in a new terminal:

```
pvai --version
pvai token
```

The last page of the installer offers **Allow direct access from other
devices in the private network (Windows Firewall, asks for admin)**,
unchecked. It is only needed for direct access from other machines and
phones (see "Connect the app"); the PhiVoice AI app on the same PC reaches
the daemon over 127.0.0.1 and needs no rule. The same later, from any
terminal (Windows asks for an administrator's consent):

```
pvai firewall            # rules for pvai.exe and pvaiw.exe: TCP, and UDP 5353 for mDNS; private networks only
pvai firewall --remove   # takes them away again
```

Silent install, for scripts: `msiexec /i pvai-X.Y.Z-x64.msi /qn` (no
firewall rules then; run `pvai firewall` yourself).

An upgrade stops the daemon (it waits up to a minute while prompts are
queued, then stops it anyway) and starts the new one through the task.
Running `pvai run` sessions go on: the installer renames their `pvai.exe`
aside (`pvai.exe.msi-….old`, deleted by the next install once nothing runs
it) instead of closing them or asking for a restart; they report to the new
daemon and use the new program from their next start.

The MSI is not signed yet, so SmartScreen warns on download ("Windows
protected your PC": More info, Run anyway). Signing, when it comes, will be
Artifact Signing from the release workflow through OIDC federation, with no
key or password stored as a GitHub secret.

winget (`winget install Phisys.pvai`) is planned: the manifest points at the
same MSI on the release.

Build it with `scripts/windows-msi.sh --source . --out dist` in an MSYS2
UCRT64 shell (`--test` also runs the tests; `--help` lists what it needs).
`.github/workflows/windows-package.yml` builds it on every tag, installs,
upgrades and uninstalls it on a fresh runner and adds it to the release.

### Static Linux binary

For distributions without a package: one self-contained `pvai` (musl,
OpenSSL linked in, no libraries needed) per architecture, attached to each
release as `pvai-X.Y.Z-linux-amd64.tar.gz` and `pvai-X.Y.Z-linux-arm64.tar.gz`
with a `SHA256SUMS` file. The build script is `scripts/linux-static.sh`.

```
tar -xzf pvai-X.Y.Z-linux-amd64.tar.gz
sudo install -m 755 pvai-X.Y.Z-linux-amd64/pvai /usr/local/bin/pvai
pvai --version
```

`sudo` is only for the installation, here and with the packages above and
below. pvai itself needs no root: the daemon and the sessions run as the user
who starts them, with that user's rights.

#### Without sudo

The same binary runs from your home directory (the hooks and the service name
its full path):

```
tar -xzf pvai-X.Y.Z-linux-amd64.tar.gz
mkdir -p ~/.local/bin
install -m 755 pvai-X.Y.Z-linux-amd64/pvai ~/.local/bin/pvai
```

Then put this line at the very top of `~/.bashrc` (with zsh: into
`~/.zshenv`) and log in again:

```
export PATH="$HOME/.local/bin:$PATH"
```

At the top, because the `~/.bashrc` of Debian and Ubuntu ends early for a
command over ssh, and the app over ssh runs `pvai token` that way. Without
the line the app reports that pvai is not found, and an agent in a session
cannot call `pvai`.

`pvai install-service` works as well (see "The daemon after a reboot"). It
turns on lingering, for which systemd asks polkit; most servers have it, a
minimal Debian may not. Then pvai says so, and the daemon runs only while you
are logged in, until an administrator has run `loginctl enable-linger USER`
once.

No package manager updates this binary: see "Update".

### Fedora, RHEL and openSUSE over dnf or zypper (since 0.15.0)

One RPM per architecture (x86_64, aarch64), built on RHEL 9, serves RHEL,
AlmaLinux and Rocky 9 and 10, Fedora and openSUSE (Leap 16, Tumbleweed).
The repository and its packages are signed with this key:

```
pub   rsa3072 2026-12-25 [SC]
      1297 29BD 1094 428D 7B79  5297 85EA 963C 6C17 4DD5
uid   Phisys RPM Repository Signing <rpm-repo@phisys.com>
```

Fetch the key, check that it is this one, then add the repository and
install. With dnf (Fedora, RHEL, AlmaLinux, Rocky):

```
curl -fsSL https://apt.phisys.com/rpm/RPM-GPG-KEY-phisys -o /tmp/phisys-rpm.asc
gpg --show-keys --with-fingerprint /tmp/phisys-rpm.asc   # must show the fingerprint above
sudo rpm --import /tmp/phisys-rpm.asc
sudo curl -fsSLo /etc/yum.repos.d/phisys-rpm-stable.repo https://apt.phisys.com/rpm/phisys-rpm-stable.repo
sudo dnf --refresh install pvai
pvai --version
```

With zypper (openSUSE):

```
curl -fsSL https://apt.phisys.com/rpm/RPM-GPG-KEY-phisys -o /tmp/phisys-rpm.asc
gpg --show-keys --with-fingerprint /tmp/phisys-rpm.asc   # must show the fingerprint above
sudo rpm --import /tmp/phisys-rpm.asc
sudo curl -fsSLo /etc/zypp/repos.d/phisys-rpm-stable.repo https://apt.phisys.com/rpm/phisys-rpm-stable.repo
sudo zypper refresh phisys-rpm-stable
sudo zypper install --from phisys-rpm-stable pvai
pvai --version
```

dnf and zypper check the repository's data and every package against the
key. dnf asks once more to accept the key, for the repository's data: it
shows the same fingerprint. `stable` follows the releases; `phisys-rpm-testing.repo` (in both the
file name and the repository's name) gets each release first. Use one of
the two, not both. `rpm -q --qf '%{RSAHEADER:pgpsig}\n' pvai` shows the
signature of the installed package.

The spec is `packaging/rpm/pvai.spec` (see `packaging/rpm/README.md`); the
unsigned RPMs are also attached to each release on GitHub.

Like the Debian package, the RPM installs the firewalld service and the
fail2ban filter and jail (off) in place. The ufw profile is only in
`/usr/share/doc/pvai/contrib`.

### From source

Dependencies: a C++20 compiler, CMake 3.21 or newer, Ninja, nlohmann-json
3 and OpenSSL 3.

```
# Debian / Ubuntu
sudo apt install build-essential cmake ninja-build nlohmann-json3-dev libssl-dev git
# macOS (with the Xcode command line tools: xcode-select --install)
brew install cmake ninja nlohmann-json openssl@3
```

Build, test and install (to `/usr/local/bin/pvai`):

```
git clone https://github.com/Phisys-Ltd/pvai.git && cd pvai
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
(cd build && ctest --output-on-failure)
sudo cmake --install build
```

On macOS, CMake finds Homebrew's OpenSSL by itself in most setups; if not,
add `-DOPENSSL_ROOT_DIR=$(brew --prefix openssl@3)` to the first `cmake`.

## Set up per user

Do this as the user that runs Claude Code, Codex or Kimi Code.

**Installing an assistant.** A missing assistant can be installed for this
user from the app, or with `pvai install claude|codex|kimi`; `pvai login
claude|codex|kimi` logs it in (it shows a link and a code). Claude Code
comes from Anthropic's installer, Codex and Kimi Code from npm, with the
system's Node when it is new enough, else with a Node that pvai downloads
for itself. Everything goes into the user's own folders, without
administrator rights. Since 0.16.0 this also works on Windows (Kimi Code
needs Git for Windows there), and an installation reports its progress to
the app: the steps, and a percentage while Node is downloaded.

**Claude Code.** pvai learns where a turn stands from Claude Code's hooks
and status line, configured in `~/.claude/settings.json`. Either run

```
pvai install-hooks
```

or just start the first session with `pvai run -- claude`, which does the
same when something is missing. That adds an entry `'<path>/pvai' hook` (the path quoted for the shell; the stable one,
e.g. `/opt/homebrew/bin/pvai`, when that links to this very file, so a Homebrew
upgrade does not break it) to
the hook events `SessionStart`, `UserPromptSubmit`, `Stop`,
`StopFailure`, `Notification` and `PermissionRequest`, and sets `statusLine` to `'<path>/pvai' statusline`. A status
line you already had keeps printing: pvai calls it through
`pvai statusline --chain '<your command>'`. Nothing else in the file
changes. A symlinked `settings.json` is written at its target. The first original is kept as
`~/.claude/settings.json.pvai-bak` (an existing backup is not overwritten). `pvai uninstall-hooks` takes the
entries out again.

pvai switches off Claude Code's prompt suggestions in its sessions (it sets
`CLAUDE_CODE_ENABLE_PROMPT_SUGGESTION=false` for the `claude` it starts); export
`CLAUDE_CODE_ENABLE_PROMPT_SUGGESTION=true` to keep them.

**The daemon after a reboot.** On its own the daemon starts when something
needs it (`pvai run`, `pvai token`), so after a reboot the app finds no
host until then. On Linux with systemd,

```
pvai install-service
```

writes a user unit `~/.config/systemd/user/pvai.service` (with the pvai
binary, `PATH` and locale of the shell it runs in), turns on lingering
(`loginctl enable-linger`) so the user's systemd starts at boot without a
login, and enables and starts the unit. It restarts the daemon when it
fails; sessions outlive it as with `pvai daemon restart`, which then also
goes through the service. A daemon that already runs outside the service
moves in with `pvai daemon restart`. The direct-access address may come
up after the daemon starts; it binds to it anyway. `pvai uninstall-service`
removes the unit again and leaves lingering on. Logs: `journalctl --user
-u pvai`. Since 0.15.0 a command starts the installed service (on any system)
only when it uses the service's runtime directory; with `XDG_RUNTIME_DIR`
pointing elsewhere it starts a daemon of its own there.

On macOS the same command writes a LaunchAgent
`~/Library/LaunchAgents/com.phisys.pvai.plist` (the pvai binary, a `PATH`
with `~/.local/bin`, `/usr/local/bin` and `/opt/homebrew/bin`, `KeepAlive`
on failure) and loads it into your GUI session with `launchctl bootstrap
gui/UID`, so the daemon starts at every login and can read the Keychain.
Run it in Terminal on the Mac, not over ssh: a daemon started from an ssh
login runs outside the GUI session, and the Claude sessions it starts show
"not logged in" (the command refuses over ssh). The `.pkg` does this for the
logged-in user; with Homebrew you run it once yourself, and again after
moving pvai to another path. Running it again reloads the agent, so a new
binary takes effect. `pvai daemon restart` goes through the agent
(`launchctl kickstart -k`); a daemon that already runs outside it moves in
with `pvai daemon restart`. `pvai uninstall-service` boots the agent out and
deletes the plist. Log: `daemon.log` in the pvai runtime directory
(`$TMPDIR/pvai-UID`). Up to 0.16.0 the daemon does not start after a restart
of the Mac; until you update, this helps:
`chmod 700 "$(getconf DARWIN_USER_TEMP_DIR)pvai-$(id -u)"`.

Then start Claude Code through pvai. With an alias in `~/.bashrc` or
`~/.zshrc` nothing else changes for you:

```
alias claude='pvai run -- claude'
```

The session looks and works as always; the app sees it while it runs.
`pvai run --name NAME -- claude …` gives it a label in the app.

**After a reboot** (since 0.12.0) the daemon remembers the sessions that
were running (`restore.json` in the config directory) and offers to resume them
in the app: "resume N sessions?", per session in a terminal (the terminal program it ran in,
when the daemon's user has a graphical session) or detached. Nothing is resumed
without that answer, and a daemon restart without a reboot offers nothing; the
offer expires after 7 days. Also, when you start `pvai run` (or `pvai codex`) in
a terminal in a folder where such a session waits, or where one that the app
restored detached still runs, it continues that conversation with its label
instead of starting a new one; with several there you are asked which (or `n` for
a new one), and a detached one is ended cleanly first. `pvai run --new …` (and
`pvai codex --new`) skips this; so does a `--resume`, `--continue` or `--print`
of your own, or a run without a terminal.

**Codex** needs no hooks. Start the Codex TUI as `pvai codex …` (all
arguments go to Codex), or with an alias:

```
alias codex='pvai codex'
```

The daemon also finds Codex threads that the app starts itself.

**Kimi Code** needs no hooks and no command of pvai's: the daemon runs one
`kimi acp` for the sessions the app starts.

### The inbox folder (since 0.10.1)

Files the app sends to a session land in `~/.cache/pvai/inbox`, and every
Claude session gets that folder with `--add-dir`. Claude Code asks "Adding a
new directory" for it in every session unless the folder is trusted. So the
daemon makes it trusted once per host: before the first Claude session it
starts, if `~/.claude.json` (or `$CLAUDE_CONFIG_DIR/.claude.json`) does not
trust the inbox folder or a folder above it, it starts Claude Code hidden in
the inbox folder (`pvai trust-inbox`), accepts Claude Code's own "Do you
trust the files in this folder?" question there and ends that process without
sending any prompt. Claude Code writes the entry itself; pvai never edits that
part of the file. Once per daemon run at most; if it fails, the log says why
and sessions ask as before (pvai still answers the question itself). It is
skipped when the inbox folder is your home folder or above it, or inside a git
repository (the trust would then cover far more than the inbox).

The trust covers everything below the inbox folder, so pvai stores uploads as
`STAMP-NAME` files in a directory per session and never creates a dot entry
(`.claude`, `.mcp.json`, `.git`) or a `CLAUDE.md` there.

Size limits (since 0.16.0): one file up to 500 MiB, a session's inbox up to
1 GiB. A full inbox makes room by deleting its oldest files; which files it
keeps is in "Files" in `PROTOCOL.md`. The files of one message to another
session may have 500 MiB together, those of all open messages 1 GiB, and
the app can fetch a file of up to 500 MiB from a session.

To undo it, remove the folder's entry from `projects` in `~/.claude.json`
(the inbox folder's full path as the key) while no Claude Code runs. The daemon then sets it up again at its next start;
`PVAI_INBOX_TRUST=0` in the daemon's environment switches that off.

## Connect the app

### The app on the same computer (since 0.15.1)

pvai listens on `127.0.0.1:7471` from the start, reachable from this computer
only.

- **Mac and Windows**: the app pairs by itself; pvai shows a dialog with a
  six-digit code. Allow it only if the app shows the same code.
- **Linux**: nothing to do.

`pvai listen off` turns this off; `pvai listen 127.0.0.1` turns it on again.

### Asking the app on another computer to pair (since 0.15.1)

On the host, with direct access open to the network (`pvai listen 0.0.0.0`),
run `pvai pair --to NAME` with the computer's name (its short host name, e.g.
`pvai pair --to M4`). The PhiVoice AI app on that computer then shows the
request by itself when it is open and in the same network (with an app version
that knows this; otherwise pick the host in the app as usual). Compare the
codes and confirm on both sides. `pvai devices` lists the device with the
computer's name.

### Other computers and phones

The app reaches another host in one of two ways.

### (a) Over ssh (recommended)

The app opens `ssh -N -o BatchMode=yes -L …:127.0.0.1:7470 USER@HOST`
and runs `ssh USER@HOST pvai token` first. So:

Several users on one host (since 0.7.0): each user's daemon also listens on
`app.sock` in their runtime directory, and only the first daemon gets port
7470 (the others log that the port is taken and carry on). An app that knows
this asks `ssh USER@HOST pvai endpoint` (one JSON line with token, socket and
port) and forwards to the socket with `-L PORT:/run/user/UID/pvai/app.sock`
(OpenSSH 6.7 or newer); older apps keep using 7470, which reaches whoever
got it first. Each user sets up the connection with their own login.


1. Log in with a key, without a password or passphrase prompt: put the
   Mac's public key into the host's `~/.ssh/authorized_keys` (for example
   `ssh-copy-id USER@HOST`) and keep the key in the Mac's agent or
   keychain (`ssh-add --apple-use-keychain ~/.ssh/id_ed25519`).
2. Check from the Mac, exactly as the app does it:

   ```
   ssh -o BatchMode=yes USER@HOST pvai token
   ```

   This must print a 32-character token and nothing else, without any
   question. It also starts the daemon on the host if it is not running.
3. `pvai` must be on the PATH of this non-login, non-interactive shell.
   `/usr/bin` (Debian package) and `/usr/local/bin` always are. Homebrew
   on Apple silicon (`/opt/homebrew/bin`) is not: on a Mac host, add
   `export PATH="/opt/homebrew/bin:$PATH"` to `~/.zshenv` (zsh reads that
   file for every shell, `~/.zshrc` only for interactive ones). On macOS,
   ssh must be turned on: System Settings → General → Sharing → Remote
   Login.
4. In the app, add the host as `USER@HOST`.

### (b) Direct, without ssh (TLS)

For devices without ssh, such as an iPhone. Turn on listening on one
address of the host (port 7471 unless you give one):

```
pvai listen 192.168.1.10          # or 192.168.1.10:7471; 0.0.0.0 for every interface
pvai pair                         # prints a link and a QR code, valid 10 minutes for one device
```

Without the first line (since 0.15.1) direct access is on for this computer
only, and `pvai pair` on a terminal asks first whether the link is for an app
on this computer (or one through an ssh tunnel) or for another device in the
network, and stores the choice. `pvai pair --link`, and `pvai pair` without a
terminal, do not ask; their link is for this computer.

Scan the code or open the link in the app. Only paired devices get past the
TLS handshake; `pvai devices` lists them, `pvai revoke NAME` removes one,
`pvai listen off` turns it off.

A device that cannot do TLS 1.3, such as the PhiVoice AI app on Windows 10,
pairs and connects with TLS 1.2 (since 0.16.0). There is nothing to switch
on; `pvai devices` shows "TLS 1.2" for such a device.

While it is on, the host announces itself on the local network (mDNS), so
the app finds it again when its address changes. To stay invisible, switch the
announcement off (since 0.9.3); direct access works as before, the app then
needs the address from the pairing link:

```
pvai listen 192.168.1.10 --no-announce   # listen without announcing (--announce: with)
pvai announce off                        # change only the announcement; "on" turns it back on
pvai announce                            # show it; "pvai listen" shows it too
```

Without `--announce` or `--no-announce`, `pvai listen ADDR` keeps the
announcement setting as it is. Both are stored in `~/.config/pvai/listen` and
take effect at once, without a restart.

To let someone else work with **one** session, with their own app and device
(since 0.7.0), invite them to it:

```
pvai share SESSION                # a link and a QR code for one guest; valid 7 days (--ttl 12h, --ttl none)
pvai share list                   # guests and open invitations
pvai share revoke NAME            # end a guest's share at once
```

Add `--dialogs` to let the guest answer the session's questions and
permission dialogs. The guest works with **your rights**: its prompts run as
your user, and the agent can run any command. Share only with people you
would trust with your account. Direct access must be on; an invitation
does not survive a daemon restart. See "Sharing a session" in `PROTOCOL.md`
for what a guest may do and what happens when the conversation moves on
(`pvai share confirm`, `pvai share move`).

Let port 7471 through the host's firewall, ideally only from your own
network:

```
# ufw (the Debian package brings the profile "pvai")
sudo ufw allow from 192.168.1.0/24 to any app pvai
# without the package: ... to any port 7471 proto tcp

# firewalld (the Debian package brings the service "pvai")
sudo firewall-cmd --permanent --add-rich-rule='rule family=ipv4 source address=192.168.1.0/24 service name=pvai accept'
sudo firewall-cmd --reload

# nftables (with an inet filter table and an input chain; add it to
# /etc/nftables.conf to keep it after a reboot)
sudo nft add rule inet filter input ip saddr 192.168.1.0/24 tcp dport 7471 accept

# iptables (keep it with: sudo apt install iptables-persistent; sudo netfilter-persistent save)
sudo iptables -A INPUT -p tcp -s 192.168.1.0/24 --dport 7471 -j ACCEPT
```

The package only describes the port; it opens nothing by itself. Open
it only for networks you know (your LAN, a VPN), not for the whole
internet: a device that is not paired never gets past the TLS handshake,
but every open port draws scanners.

### fail2ban

Each refused direct access goes to the system log (ident `pvai`, facility
`auth`), one line with the client's address and a fixed reason, nothing
the client sent:

```
pvai[1234]: rejected 203.0.113.7: unknown device
```

The reasons: `unknown device`, `no client certificate`, `handshake
failed`, `handshake timed out`, `no pairing window`, `bad proof`,
`pairing timed out`. pvai itself blocks an address for a minute after 5
failures within a minute (`blocked <address>: repeated failures`, doubling
up to an hour): only paired devices get in from it, and its refusals are
not logged. fail2ban bans it at the firewall for longer: the Debian
package brings `/etc/fail2ban/filter.d/pvai.conf` and
`/etc/fail2ban/jail.d/pvai.conf` (port 7471, the journal, 5 failures in
10 minutes, banned for an hour), off until you turn it on:

```
sudo apt install fail2ban
sudo sed -i 's/^enabled = false/enabled = true/' /etc/fail2ban/jail.d/pvai.conf
sudo systemctl reload fail2ban
sudo fail2ban-client status pvai
```

With `pvai listen` on another port, change `port` there. Without the
journal (rsyslog writing auth messages to a file), use the `backend =
auto` and `logpath` lines in the jail instead. Without the package, copy
both files from `contrib/fail2ban/` in the source.

On macOS with the firewall on (System Settings → Network → Firewall),
allow incoming connections for pvai when macOS asks, or beforehand:

```
sudo /usr/libexec/ApplicationFirewall/socketfilterfw --add "$(command -v pvai)"
sudo /usr/libexec/ApplicationFirewall/socketfilterfw --unblockapp "$(command -v pvai)"
```

Only a running daemon listens. After a reboot it starts with the first
`pvai run`, `pvai codex`, `pvai listen` or `pvai token`.

## Update

- Debian and Ubuntu: `sudo apt update && sudo apt upgrade`.
- Fedora, RHEL: `sudo dnf upgrade --refresh pvai`; openSUSE: `sudo zypper refresh && sudo zypper update pvai`.
- Homebrew: `brew upgrade pvai`.
- macOS package: install the new `.pkg` over the old one.
- Windows: install the new MSI over the old one; it restarts the daemon
  itself (see "Windows installer").
- Static binary: unpack the new tarball and install it over the old one, by
  hand and at the same place (`/usr/local/bin/pvai` or, without sudo,
  `~/.local/bin/pvai`), then `pvai daemon restart`.
- From source: `git pull`, build and install as above.

Then restart the daemon with `pvai daemon restart`; running sessions
report to the new one by themselves. It refuses while prompts wait in a
session's queue (they live in the daemon's memory and would be lost);
`pvai daemon restart --force` drops them and lists which. A pvai binary in a new place (another
prefix) makes `pvai run` rewrite the hooks on its next start.

**macOS, when you replace the binary by hand**: delete the old file first,
then copy the new one (`rm /usr/local/bin/pvai && cp build/pvai
/usr/local/bin/`). Copying over the existing file changes it in place,
and macOS kills every running pvai process with SIGKILL because its code
signature no longer matches. `cmake --install`, `brew` and `apt` replace
the file and are safe.

## Remove

As each user that set pvai up:

```
pvai uninstall-service            # if you ran install-service
pvai uninstall-hooks              # takes pvai's hooks and status line out of ~/.claude/settings.json
pvai daemon stop --force         # stops this user's daemon
rm -r ~/.config/pvai              # token, TLS key, paired devices, listen setting
```

and remove the `claude`/`codex` aliases. `uninstall-hooks` restores a
status line that pvai chained and leaves the rest of the file as it is.
Then the program:

- Debian: `sudo apt remove pvai`, and if you like
  `/etc/apt/sources.list.d/phisys.list` and
  `/etc/apt/keyrings/phisys-archive-keyring.gpg`.
- Homebrew: `brew uninstall pvai`.
- Windows: Settings → Apps → Installed apps → pvai → Uninstall (or
  `msiexec /x pvai-X.Y.Z-x64.msi`). It removes the programs, the PATH entry
  and the logon task, never `%APPDATA%\pvai` (token, TLS key, paired
  devices); delete that folder yourself to remove those. With firewall
  rules: `pvai firewall --remove` first.
- Static binary: `sudo rm /usr/local/bin/pvai` or `rm ~/.local/bin/pvai`.
- From source: `sudo rm /usr/local/bin/pvai`.

## Troubleshooting

- **What does the daemon see?** `pvai sessions` lists the host's sessions,
  `pvai watch` prints everything it tells the apps, live.
- **The app says the token is wrong / cannot connect.** Run the check in
  "Connect the app" (a). The token is `~/.config/pvai/token` of the user
  the app logs in as; it must be the same user that runs Claude Code.
  Deleting the file makes a new token; the app fetches it again on its
  next connection.
- **A session does not show up.** Was it started through `pvai run` or
  `pvai codex`? Is `pvai install-hooks` happy ("in place")? Is the
  daemon running (`pgrep -fl 'pvai daemon'`)?
- **A prompt is "paste not shown" although the box is empty.** Capture the
  raw terminal traffic: set `PVAI_TRACE_PTY=<file>` in the environment of
  the wrapper (`PVAI_TRACE_PTY=/tmp/pty.log pvai run`). Sessions the daemon
  starts inherit the daemon's environment, so set the variable where the
  daemon starts (on Windows: `setx PVAI_TRACE_PTY C:\Users\you\pty.log`,
  then `pvai daemon restart` from a new terminal). Every chunk written to
  (`>`) or read from (`<`) the terminal is appended as
  `<date time.ms> <session id> <dir> <bytes> "<text, \xNN for the rest>"`,
  with `# ...` lines for the wrapper's decisions (paste start, deadline,
  box shows / does not show the paste, Return sent, clearBox). It is off
  when unset and records everything typed, so delete the file afterwards.
  The trace is written by each session's wrapper, so clearing the variable
  and restarting the daemon is not enough: every session started with the
  trace keeps writing to the file and keeps it open until that session is
  stopped (on Windows the file cannot be deleted before then). To clean
  up: clear the variable, restart the daemon, stop each traced session (the
  wrapper exits) and start it anew, then delete the file. A restart from the
  app is not enough: it restarts Claude Code inside the same wrapper, which
  keeps tracing, unless pvai was updated since and the wrapper is replaced.
  The wrapper removes the variable from the environment it passes to Claude
  Code.
- **Restart the daemon**: `pvai daemon restart` (refused while prompts are
  queued; `--force` drops them). A daemon that no longer answers:
  `pkill -f '^pvai daemon'; pvai token >/dev/null`.
  `pvai log` prints the daemon's log (`-f` follows it). When the daemon runs
  as a systemd unit the log is in the journal, which `pvai log` reads since
  0.16.0; else it is `daemon.log` in `$XDG_RUNTIME_DIR/pvai/` (without
  `XDG_RUNTIME_DIR`: `/run/user/<uid>/pvai/` where that directory exists,
  else, as on macOS, `$TMPDIR/pvai-<uid>/`). Since 0.15.0 the daemon removes
  the `<id>.sock` and `<id>.claude` files that a `pvai run` which crashed or was
  cut off by a reboot left there.
- **The daemon dies when the ssh connection ends.** On systems where
  logind kills a user's processes at logout (`KillUserProcesses=yes`),
  allow them to linger: `sudo loginctl enable-linger USER`.
- **Direct access does not answer.** `pvai listen` shows what the daemon
  listens on; check the firewall; a device that was revoked or a host
  whose key changed must pair again (`pvai pair`).
- **Report a problem** (since 0.16.0): `pvai report` prints a support report
  with the version and system, the service, the assistants, the paired
  devices and the end of the daemon's log. Nothing is sent. It is not
  anonymous, so read it before you share it. Problems with pvai go to
  [GitHub issues](https://github.com/Phisys-Ltd/pvai/issues); report a
  vulnerability privately, see [`SECURITY.md`](../SECURITY.md).
