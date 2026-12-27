# Windows port (work in progress, branch `windows-port`)

Goal: a native `pvai.exe` (no Cygwin) for Windows 10 1809+ / 11, built with
MinGW-w64 (MSYS2 UCRT64, GCC) first and MSVC later. Linux and macOS behaviour
must not change.

First scope: Claude Code (`pvai run`, hooks, daemon sessions, `pvai attach`)
and the app connections (local TCP 7470, direct TLS 7471, pairing, mDNS).
Codex and Kimi: installing from the app is supported (PROTOCOL.md, "Install
and login"); Codex sessions work (measured 2026-12-27, without a real login);
Kimi Code needs Git for Windows (Git Bash) and the socketPair fix.

## Build (Windows)

```
# MSYS2 UCRT64 packages: gcc gdb cmake ninja openssl nlohmann-json python
export PATH=/c/msys64/ucrt64/bin:$PATH
cmake -S . -B build-win -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build-win
```

The tests are off on Windows by default (`BUILD_TESTING` OFF there); with
`-DBUILD_TESTING=ON` the programs ported so far are built and run by ctest
(`PVAI_WINDOWS_TESTS` in CMakeLists.txt): direct-access, screen, skill, mdns,
service-plist, transcript. `pvai.exe` still needs the MSYS2 runtime DLLs next to it or on the
PATH (libssl/libcrypto, libstdc++, libgcc_s, libwinpthread); a static build
for distribution is part of phase 8.

## Design

**One rule for the event loops: everything a loop polls is a socket.**
`WSAPoll` only handles sockets, but the loops (daemon.cpp, run.cpp and the
small ones) poll pipes, PTY masters and the terminal as well. On Windows those
are bridged into sockets by small threads:

| POSIX fd                     | Windows                                                        |
|------------------------------|----------------------------------------------------------------|
| PTY master (`forkpty`)       | ConPTY; output pipe -> bridge thread -> socket; input written to the pipe |
| child stdout pipe            | anonymous pipe -> bridge thread -> socket                      |
| terminal stdin (`pvai run`, `attach`) | console in VT input mode -> bridge thread -> socket     |
| SIGWINCH self-pipe           | the console bridge reports size changes on its own socket      |
| unix socket                  | AF_UNIX (Windows 10 1803+)                                     |
| `socketpair`                 | AF_UNIX listen/connect pair                                    |

So the loops keep their shape and Linux/macOS keep their code paths.

**Platform layer** `src/sys.h` (POSIX: inline pass-throughs), `src/sys_win.cpp`,
`src/process_win.cpp` (CreateProcess, ConPTY), `src/console_win.cpp`:
- descriptors: `sys::closeFd`, `sys::readFd`, `sys::writeFd`, `sys::poll`
  (socket vs file on Windows), `setNonBlocking`, `socketPair`
- processes: `spawnChild` on `CreateProcessW` + Job Objects (groups, kill on
  close), detach via `CREATE_BREAKAWAY_FROM_JOB | DETACHED_PROCESS`,
  `waitChild`/`killChild`/`killGroup` instead of `waitpid`/`kill(-pgid)`
- PTY: `ConPty` (CreatePseudoConsole, ResizePseudoConsole)
- files: private directory/file (owner-only DACL instead of 0700/0600),
  atomic replace (`MoveFileExW` with retry on sharing violations), file
  identity (volume serial + file index instead of dev/ino), `realPath`
- misc: random (BCryptGenRandom), `selfExe`, `homeDir` (USERPROFILE),
  `findBinary` (`;`, PATHEXT), time (`localtime_s`, `_mkgmtime`), user/host
  name, auth log (Event Log or a log file instead of syslog)

## Phases

0. Toolchain (MSYS2), branch, this plan.                                   ✅
1. Platform layer; `pvai_core` and `pvai.exe` compile on Windows; Linux and
   macOS still build and pass the tests (checked on the Mac via ssh).      ✅
2. Daemon on Windows: runtime dir, AF_UNIX listeners, TCP 7470, token,
   `pvai watch`/`sessions`; `forkJob` as a thread or a re-exec.            ✅
3. `pvai run` on ConPTY + `pvai attach`; screen spotting checked against
   ConPTY output.          detached sessions ✅; interactive run/attach open
4. Hooks: `install-hooks`, hook quoting for the shell Claude Code uses on
   Windows (Git Bash, or PowerShell without it: a bare path to pvai.exe),
   statusline chain.                   hooks ✅; status line not checked yet
   Open without Git Bash: a folder of pvai whose short name (8.3) is off or
   has a sign like `&` or `(` in it, and an own status line (`--chain`) with
   a quote in it, which PowerShell passes on otherwise. The chained command
   runs in cmd.exe on every Windows host.
5. Direct TLS (7471), pairing, mDNS (port 5353 sharing with Windows' own
   responder).                                                              ✅
   Paired and logged in from the PhiVoice AI app on the M4 over the LAN.
6. Autostart: a Scheduled Task at logon (`install-service`).              ✅
7. Tests on Windows. 13 of 14 pass; open: sessions (its fake agents are
   `#!/bin/sh` scripts the daemon starts).
   The tests' commands run in a POSIX sh there (MSYS2 or Git for Windows,
   `PVAI_TEST_SH` to name another), so they stay as written. What has no
   Windows counterpart is skipped or checked another way:
   - mode bits (0600/0700): `privateMode()` checks the DACL instead (only
     the user, SYSTEM and Administrators);
   - symbolic links need Developer Mode or an administrator: without, the
     checks that need one print `skip` (fetch, upload, skill);
   - fork(): `race()` in common_test runs threads;
   - a command line holds 32767 characters: the too-long proposal goes on
     stdin.
8. Packaging: a per-user MSI (WiX v5, `packaging/windows/`), built by
   `scripts/windows-msi.sh` with everything linked statically (no DLLs),
   and `.github/workflows/windows-package.yml`; `pvai firewall` for the
   inbound rules. See docs/INSTALL.md, "Windows installer". Still later:
   winget manifest, signing, MSVC build.

## Snapshot install (by hand; the MSI does this now)

```
cmake -S . -B build-win-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-win-release --target pvai pvaiw
```

Copy `pvai.exe`, `pvaiw.exe` and the DLLs they need from
`C:\msys64\ucrt64\bin` (libssl-4-x64, libcrypto-4-x64, libstdc++-6,
libgcc_s_seh-1, libwinpthread-1) to `%LOCALAPPDATA%\Programs\pvai`, then
`pvai install-service`. Windows Firewall needs an inbound rule per program
(pvai.exe and pvaiw.exe) for direct access; private networks only:
`pvai firewall` adds them (it asks for an administrator through UAC). The MSI
installs into the same folder and takes over such an install (the DLLs it
leaves there are no longer used).

## Autostart (phase 6)

`pvai install-service` registers the task `pvai` (no elevation needed):
`pvaiw.exe daemon --task` at the user's logon, in that user's session, not
elevated, without a time limit. `pvaiw.exe` is the same program built for the
GUI subsystem: no console window; the daemon then writes `daemon.log` itself,
and its children get CREATE_NO_WINDOW.

Task Scheduler's "restart on failure" only covers a task that fails to
*start*, not a process that dies. So the logon trigger (and a registration
trigger, since the logon trigger's repetition only begins at the next logon)
repeat every minute with `MultipleInstancesPolicy IgnoreNew`: nothing
happens while the daemon runs, a dead one is back within a minute.
`pvai daemon stop` leaves `run/stopped`; a `--task` start leaves at once
while it is there and younger than the last boot. Every deliberate start
(`spawnDaemon`, `install-service`) removes it. Checked: killed -> back after
55 s; stopped -> stays off; `pvai token` -> starts it through the task.

## Findings

- Direct access listened with SO_REUSEADDR, which on Windows lets another
  process bind the same port and take the app's connections (app-socket
  test). Now SO_EXCLUSIVEADDRUSE, like the app port already had.
- Inbox quota: `dirUsage` skipped the upload's own `.part` by comparing
  paths as text; a directory iterator joins with `\`, pvai with `/`, so the
  `.part` counted twice and a second 49 MiB upload hit the 100 MiB quota.
  Compared as `generic_string()` now.
- Dismissing a proposal while its file downloads: Windows will not rename a
  directory with an open file in it. Downloads open with FILE_SHARE_DELETE
  (`sys::openRead`) and `discardDir` deletes in place when the rename fails;
  the open download streams on, as on POSIX.
- `pvai propose --file` sent `C:\...` paths: now forward slashes like every
  other path pvai hands out.
- A native program's stdout in a pipe ends lines with `\r\n`;
  `runCommand` in the tests folds them.

- Pairing links: with a wildcard listener the link named the first IPv4
  address, here VirtualBox's host-only 192.168.56.1, which no phone reaches.
  Now the source address of the default route (a UDP socket connected to
  192.0.2.1, nothing sent), else the first address that is not 169.254/16.
  Not Windows-only: a Linux host with docker or libvirt bridges has the same.
- Phase 5: OpenSSL's SSL_set_fd wants the SOCKET on Windows, not a CRT
  descriptor (`sys::sslFd`). Without that no TLS connection would work.
- Socket descriptors: the CRT slot now holds a placeholder (a NUL handle)
  and the registry maps descriptor -> SOCKET. Before, closesocket() and
  _close() closed the same handle value twice; with threads, the second
  close could hit a handle another thread had just been given.
- Winsock starts in a static initializer too, for programs without
  sys::init() (the tests).
- Pair codes came from /dev/urandom directly (pairing.cpp): BCryptGenRandom.
- `st_ino` is always 0 on Windows: `sys::fileIdentity()` (volume serial +
  NTFS file index) tells a replaced transcript or devices.json from the same
  file.
- mDNS: IP_MULTICAST_TTL takes a DWORD on Windows (one byte fails silently
  and leaves TTL 1). UDP 5353 can be bound with SO_REUSEADDR next to the
  Windows DNS client, which holds it.
- Tests: cmd.exe drops the first and last quote of a `/c` line that starts
  with one (runCommand quotes the whole line); a file that is still open
  cannot be removed (a test home with the redirected stderr in it).

- Phase 2/3/4 checked end to end on Windows 11 (26200), Claude Code 2.1.334:
  daemon starts on demand (`pvai token`), refuses a second one (LockFileEx),
  owner-only ACLs on `%LOCALAPPDATA%/pvai/run` and `%APPDATA%/pvai`, wrong
  token refused on 7470; `pvai start` launches `pvai run --detached` with
  Claude Code in a ConPTY; the trust dialog and a screen dialog are spotted
  from ConPTY output and answered over the app protocol; hooks reach the
  daemon (Claude Code runs `D:/.../pvai.exe hook`); a prompt typed
  through the app protocol is answered and read back from the transcript;
  stop leaves no processes behind.
- ConPTY: without `STARTF_USESTDHANDLES` (and empty handles) the child takes
  the parent's redirected std handles (the daemon's NUL) instead of the
  pseudo console; Claude Code then thinks it has no terminal and wants
  `--print` input.
- A blocking `recv()` on an AF_UNIX socket held up a `send()` on the same
  socket from another thread: the ConPTY copy threads use a non-blocking
  socket and WSAPoll.
- Absolute paths are checked with `isAbsolutePath()` (`C:/...` too), program
  names with `programName()` (`claude.exe` is `claude`).
- On Windows the home folder is not trusted in Claude Code, so the
  `--add-dir` of pvai's inbox (`~/.cache/pvai/inbox`) asks once per session
  ("Adding a new directory", default "No, exit"). The app can answer it;
  pre-trusting the inbox would be nicer (open).
- The cwd of a session is reported with backslashes (the wrapper's getcwd);
  the app shows it as it is. Open whether to normalise it.

- Phase 1 on macOS (M4, macOS 26.6, Homebrew OpenSSL 3): builds without a
  warning; ctest gives exactly the same result as the unchanged base commit
  (036da06): 11 of 14 pass, the same three checks fail in both:
  `sessions` ("the same arguments plus --add-dir, --continue gives way to
  --resume"), `upload` ("at the start: old files and empty directories are
  gone") and `app-socket` ("the test holds the direct port", which collides
  with the host's own running daemon on 7471). Not caused by the port.
- Two fixes found on the way that are not Windows-only: OpenSSL 4 returns
  the certificate's subject name as const (tls.cpp now builds its own
  X509_NAME), and `100L * 365 * 86400` overflows a 32-bit `long` (Windows),
  which would have given the TLS certificate a wrong expiry; now
  `X509_time_adj_ex` with days.
- `SO_REUSEADDR` on Windows allows another process to bind the same port;
  the listeners use `SO_EXCLUSIVEADDRUSE` there.

- Claude Code on Windows: `claude.exe` in `%USERPROFILE%\.local\bin`; project
  directories under `~/.claude/projects` are mangled the same way
  (`C:\Users\x` -> `C--Users-x`), so `projectDir` needs no change.
- MSYS2 ships OpenSSL 4.1; pvai builds against it unchanged so far.
