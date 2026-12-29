# pvai protocol

Between the PhiVoice AI app and `pvai daemon` on each host. Both sides own
this file; a change lands here first, then in both implementations.

## Transport

- TCP, **loopback**: `pvai daemon` listens on `127.0.0.1:7470`. Direct
  access over the network is a separate TLS port (see below), which the owner
  opens to the network; by default it listens on this computer only (since
  0.15.1).
- The Mac app reaches its own Mac directly and every other host through an
  ssh port forward it starts itself:
  `ssh -N -o BatchMode=yes -o ExitOnForwardFailure=yes -L <free port>:127.0.0.1:7470 <dest>`.
  `<dest>` is the user that runs Claude Code on that host (`root@taifun`).
  Since 0.7.0 the form for current apps forwards to the app socket instead
  (below), so that several users of one host can each have a daemon.
- App socket (since 0.7.0): each daemon also listens on a unix socket,
  `$XDG_RUNTIME_DIR/pvai/app.sock` (`/run/user/<uid>/pvai/app.sock`; without
  `XDG_RUNTIME_DIR` the same directory logind made, else
  `$TMPDIR/pvai-<uid>/app.sock`). The directory is mode 0700 and owned by the
  user, the socket 0600. The daemon refuses to start in any other; since
  0.16.1 it sets a directory of the user that nobody else can write to to
  0700 itself. A peer on
  it is an app exactly like one on loopback TCP: `hello` needs the `token`,
  the wrapper, hook, `register`, `attach`, `pair-open`, `revoke` and `listen`
  messages are refused, the silence, hello and output limits are the same,
  and `upload`, `download` and `fetch` side connections work the same. (The
  CLI, hooks and wrappers use `daemon.sock`, which stays as it is.) A path
  too long for a unix socket (about 107 bytes) means no app socket; the log
  says so.
  The ssh forward to it is
  `ssh -N -o BatchMode=yes -o ExitOnForwardFailure=yes -L <free port>:<socket path> <dest>`
  and needs OpenSSH 6.7 or newer on both ends. `<socket path>` and the token
  come from one command: `ssh <dest> pvai endpoint`, which prints one JSON
  line `{"token": "...", "socket": "/run/user/1000/pvai/app.sock", "port": 7470}`.
  `socket` is null when there is no app socket, `port` is null when this
  daemon does not hold the TCP port. The daemon's own answer to `endpoint`
  (since 0.16.0, local socket only) also has `journal: {unit, user}` when it
  logs to the systemd journal; `pvai log` asks for that. `pvai endpoint` starts the daemon when
  none runs and asks the running one, so the values are real. An app that
  finds `pvai endpoint` unknown (older pvai) falls back to `pvai token` and
  port 7470. `pvai token` is unchanged.
- Port 7470 stays (an older app uses it). With several users on a host only
  the first daemon gets it; if the bind fails the daemon starts anyway,
  with `daemon.sock` and `app.sock`, and logs
  `app port 127.0.0.1:7470 is taken (another user's daemon?); apps reach this daemon over <app.sock path> only`.
  It does not retry. An app must therefore use the socket (or `pvai endpoint`)
  and never assume that 7470 reaches the right user's daemon.
- Framing: one JSON object per line, UTF-8, ended by `\n`. Every object has
  a `type`. Unknown types and unknown fields are ignored, on both sides.
  A line that opens more than 128 arrays and objects inside each other is
  treated like one that is no JSON (`bad-message`). A `ref` is a string, a
  number or a boolean; anything else counts as `null`.
- Token: the daemon creates `~/.config/pvai/token` (32 random hex chars, mode
  0600) on its first start; `pvai token` prints it (and starts the daemon
  when none runs). The app reads it with
  `ssh <dest> pvai token` (locally: runs `pvai token`) before it connects. It
  keeps other local users of a host out; ssh does the rest.
- Keepalive: the app sends `ping` every 15 s, the daemon answers `pong`. No
  traffic for 45 s means the link is dead; the app reconnects with backoff
  (1, 2, 5, 10 s, then every 10 s). The daemon drops a TCP or direct app
  connection that has sent nothing for 60 s, one that has not sent `hello`
  within 10 s, and one with more than 4 MB of unsent output. Local unix-socket
  peers (CLI, hooks, wrappers) are never dropped for silence. An upload
  connection (see "Files") is not an app: it has its own 60 s of silence.

## Direct access (draft)

A host can also be reached without ssh, straight over the network. From the
network this is off until the owner turns it on, and ssh stays as the
fallback outside the App Store. Whoever talks to the daemon can make an agent run shell commands,
so this path must hold up like ssh.

- Default listen (since 0.15.1): with no setting stored, the daemon (not the
  demo host) listens on `127.0.0.1:7471`, so on this computer only; a daemon
  whose app port was moved (`--port`, `PVAI_PORT`) listens on that port + 1.
  Nothing is written for it, and a loopback address is never announced. A
  taken port is no error: one line in the log, direct access is off.
  `pvai listen` shows `direct access on 127.0.0.1:7471 (default: this
  computer only)`; the `listening` answer has `default: true`, and when the
  port is taken an empty `spec`, `ok: true` and `defaultBusy: "ADDR:PORT"`.
- Beside one address (since 0.15.1): when the stored address is a single one
  (not `0.0.0.0`, `::`, `127.0.0.1` or `::1`), the daemon also listens on
  `127.0.0.1` at the same port, so the app on the same computer finds it
  there. `spec`, the pair link and the announcement stay the stored address;
  `listening.loopback` is true and `pvai listen` adds `and 127.0.0.1`. When
  that port is taken, one log line; the stored address listens all the same.
- `pvai listen ADDR[:PORT]` turns it on for other devices (default port
  `7471`: the owner names the interface, or `0.0.0.0` on purpose; IPv6 as
  `[ADDR]:PORT`); `pvai listen off` turns it off, `pvai listen` shows it.
  Kept in `~/.config/pvai/listen`; the daemon picks it up without a
  restart, and `pvai listen` starts the daemon. Only a running daemon
  listens: after a reboot, until something starts it (`pvai listen`, the
  first `pvai run`), the host is not reachable directly. Since 0.7.0, when
  the port is in use (another user's daemon), the daemon logs and
  `pvai listen` reports `port 7471 on ADDR is in use (another user's daemon?); choose another port with pvai listen ADDR:PORT`
  (`pvai listen` exits 1 and shows it as
  `pvai: the daemon cannot listen on ADDR:7471: <that message> (see .../daemon.log)`;
  the daemon's `listening` answer carries it as `error`, for the local CLI only).
  `pvai log` (since 0.11.0) prints that `daemon.log`, in the runtime
  directory where the daemon and every `pvai run` append to it; `pvai log -f`
  prints its last 50 lines and follows what is added. A daemon that runs as a
  systemd unit writes to the journal; since 0.16.0 `pvai log` runs
  `journalctl` for that unit then.
- Announcing (since 0.9.3): the host announces itself on the local network
  (see "Local discovery") while direct access listens, unless the owner
  turned that off: `pvai listen ADDR[:PORT] --no-announce` (or `--announce`),
  or `pvai announce off` (`pvai announce on`; `pvai announce` shows it). It is
  one setting with two ways to change it. `pvai listen ADDR` without either
  flag keeps the announce setting as it is; `pvai listen` shows it as a line
  `announce on` or `announce off` after the address and fingerprint (since
  0.14.0 a line `fingerprint2` follows the fingerprint).
- The file `~/.config/pvai/listen` is one line, `[SPEC] [no-announce]`: `SPEC` is
  `ADDR:PORT` (IPv6 as `[ADDR]:PORT`) or the word `off`; `no-announce` is the
  only flag and its absence means announce. Examples: `0.0.0.0:7471`,
  `192.168.1.10:7471 no-announce`, `off`, `off no-announce`, `no-announce`.
  Since 0.15.1 `pvai listen off` stores `off`, and the file is absent only when
  nothing was chosen and announcing is on; `no-announce` alone is "nothing
  chosen, do not announce" (`pvai announce off` then; `pvai announce on`
  removes the file). Before 0.15.1 `pvai listen off` removed the file, so a
  host turned off that way gets the default listen after the upgrade. An
  unknown word is ignored.
- The local CLI asks the daemon with `{"type": "listen"}` after every change
  (also `pvai announce`); the daemon reads the file again and answers
  `{"type": "listening", "spec", "ok", "error", "fingerprint", "fingerprint2", "announce"}`:
  `spec` is empty when direct access is off, `ok` false when it should listen
  but cannot, `announce` (since 0.9.3) the stored setting, true or false. The
  announcement starts or stops at once (the goodbye goes out); direct access
  itself is not interrupted.
- Identity: the daemon's Ed25519 key `~/.config/pvai/server.key` (0600) with
  a self-signed certificate, made on the first `listen` or `pair`. Each app
  install has its own Ed25519 key and self-signed certificate (on the Mac in
  the keychain). A **fingerprint** is the SHA-256 of a certificate's
  SubjectPublicKeyInfo (DER), written in lowercase base32 without padding.
- Second identity (since 0.14.0): next to the Ed25519 key the daemon has an
  ECDSA P-256 key `~/.config/pvai/server-p256.key` (0600) with a
  self-signed certificate `server-p256.crt`, made on the first start after an
  upgrade. Its fingerprint is written `fp2` below. A client that offers
  `ed25519` in its `signature_algorithms` gets the Ed25519 certificate, as
  before: every paired client keeps working and nobody pairs again. A client
  that does not offer it (Apple's Network.framework cannot do Ed25519) gets the
  P-256 certificate and pins `fp2` instead of `fp`. The client certificate
  may be of either type: the daemon checks only its fingerprint. The pairing
  exporters work the same over both. A client that does not know `fp2`
  ignores it. If the P-256 pair cannot be made or read, the daemon serves
  Ed25519 only and leaves `fp2` out.
- ALPN `pvai-screen/1` (since 0.15.1): the same protocol as `pvai/1`. The
  daemon selects it only when the client offers it, the connection comes from
  `127.0.0.1` or `::1`, and it can ask on its screen whether a device may pair
  (see "Pairing by comparison code"; the limit of 3 requests does not count
  here). Otherwise it selects `pvai-noscreen/1` (below) or `pvai/1`, so a
  client offers `pvai/1` too. A daemon before 0.15.1 selects `pvai/1`.
- ALPN `pvai-noscreen/1` (since 0.15.1): the same protocol as `pvai/1`. The
  daemon selects it only when the client offers it, the connection comes from
  `127.0.0.1` or `::1` and it cannot ask on its screen now (started over ssh,
  a service, a locked screen, or a system without the dialog such as Linux);
  a demo host never does. The state can pass, so an app asks again. An app
  that wants it offers `pvai-screen/1`, `pvai-noscreen/1`, `pvai/1` in that
  order.
- Probe (since 0.15.1): a handshake from `127.0.0.1` or `::1` that fails only
  because the client showed no certificate is no failure: no log line, no
  system log, nothing counted. An app may so look whether pvai answers: ALPN
  is chosen before the certificate is asked for. It must complete its side of
  the handshake; then it closes. From any other address this counts as before.
  Since 0.16.0 nothing from `127.0.0.1` or `::1` is counted for the lockout when
  the handshake fails before the client has shown a certificate, under TLS 1.2
  and 1.3 alike: a probe (no certificate, or the client closes or resets the
  connection) writes nothing at all; any other such failure (wrong ALPN, no
  extended master secret, protocol version, no TLS) gets the daemon's log line
  only. So an app may also probe with TLS 1.2 and close after the ServerHello
  (see "TLS 1.2"). A handshake that runs out of the time before login counts as
  before.
- TLS 1.3 (since 0.16.0 also TLS 1.2 for devices that cannot do 1.3, see
  "TLS 1.2"), ALPN `pvai/1` (or `pvai-screen/1`, `pvai-noscreen/1`), client certificate required. The daemon
  accepts a client whose fingerprint is in `~/.config/pvai/devices.json`
  (`[{"fingerprint", "name", "added", "lastSeen"}]`; since 0.7.0 an entry
  may also hold a `guest` object, see "Sharing a session") and, while a
  pairing window or an invitation to a session is open, any client for one
  `pair` message; since 0.15.1 also any client on `127.0.0.1` or `::1` while
  the daemon can ask on its screen, for one `pair-request`. Everyone else fails in the handshake and never reaches the
  JSON. Since 0.16.0 the daemon then shuts its side of the socket down and
  reads and drops what still comes, until the client closes, for at most
  300 ms and 64 KiB: closed over unread bytes the connection would be reset,
  and the client might never see the alert.
- After the handshake the framing is the same as on loopback. `hello` needs
  no `token` here: the client certificate is the login.
- The app pins the daemon's fingerprint from pairing and refuses any other,
  with a loud warning; a new server key means pairing every device again.

### TLS 1.2 (since 0.16.0)

For devices that cannot do TLS 1.3 (Schannel on Windows 10). There is no
switch: the host learns at pairing that a device uses TLS 1.2 and remembers it
per device (`"tls12": true` in `devices.json`, written only when true). The
mark is set when a device is added over a TLS 1.2 connection: pairing by code,
pairing by comparison code, and a guest by invitation. No field of any message
says it; the handshake does. The mDNS record does not change.

A ClientHello that lists TLS 1.3 in `supported_versions` is handled as before.
One that offers TLS 1.2 at most:

- Below TLS 1.2: alert `protocol_version` (70).
- From `127.0.0.1` or `::1` (since 0.16.0; not on a demo host) the handshake
  goes on as below, whether or not a device has the mark or pairing is
  possible: an app on this computer reads which ALPN name is chosen, which
  under TLS 1.2 is in the ServerHello. A client certificate that is shown is
  judged as from any address (for none, see below).
- Else: no paired device has the mark and pairing is not possible for this address
  now (no pairing window, no open invitation, no question on the screen, or
  the address is blocked); and, from any address, a host without a P-256
  identity: alert
  `unknown_ca` (48) as the answer to the ClientHello, without a ServerHello.
  This is not counted and writes no `rejected` line to the system log; the
  daemon's log gets at most one line a minute.
- Without the `extended_master_secret` extension: alert `handshake_failure`
  (40), counted as a failed handshake (not from this computer, see "Probe").
- Else the handshake runs with these parameters only: the suites
  `ECDHE-ECDSA-AES256-GCM-SHA384` and `ECDHE-ECDSA-AES128-GCM-SHA256`, the
  group P-256, signatures `ecdsa_secp256r1_sha256` (so the device's own key is
  P-256 too), the daemon's P-256 certificate (never Ed25519; the client pins
  `fp2`), no session tickets, no resumption, no renegotiation, no compression.
  A client without a shared suite or group gets `handshake_failure` (40). ALPN
  is required: a ClientHello without the ALPN extension, or one that offers
  none of the daemon's names, gets `no_application_protocol` (120), counted as
  a failed handshake. A session id, a `session_ticket` extension (empty or with a
  ticket) and `renegotiation_info` or its SCSV (RFC 5746) in the ClientHello
  are no error and are ignored: the daemon does a full handshake, issues no
  ticket and resumes nothing.
- At the client certificate, a device with the mark is admitted. A paired
  device without it is no login over TLS 1.2: while pairing is possible it is
  treated as an unknown device, so it can pair again (a `hello` gets
  `rejected`, `unknown-device`), and a successful pairing writes its entry
  anew, with the mark; else it is refused with `unknown_ca` (48) and counted as
  an unknown device. An unknown device is admitted to pair while pairing is
  possible, and from there everything is as under TLS 1.3; else it is refused
  with `unknown_ca` (48) as under TLS 1.3.

From `127.0.0.1` or `::1` (not on a demo host) a TLS 1.2 handshake without a
client certificate completes, so that the client can read the ALPN choice
(Schannel gives it out of a finished handshake only). The daemon then accepts
nothing on that connection: it sends `close_notify`, reads and drops what comes
for at most 300 ms and closes. This is not counted and not logged. Under TLS
1.3 such a client gets `certificate_required` (116) as before, and from any
other address a TLS 1.2 handshake without certificate fails with
`handshake_failure` (40).

So a refused TLS 1.2 device sees `unknown_ca` (48) either at its ClientHello
or after its certificate; both mean that it is not paired here (for TLS 1.2).

A device with the mark that logs in over TLS 1.3 loses the mark (it has moved
to a system that does 1.3): from then on it is refused over TLS 1.2 like any
paired device without the mark, until it is paired again over TLS 1.2 (see
above; no `pvai revoke` and no new key are needed). Pairing the same device
again over TLS 1.3 leaves no mark either.

The exporter values ("Pairing", "Pairing by comparison code") have the same
labels. Under TLS 1.2 the exporter is computed per RFC 5705 WITHOUT a context,
which is not the same as a context of length zero (without a context the
length field is absent too); under TLS 1.3 there is no such difference. In
OpenSSL terms `use_context = 0`.

A host up to 0.15.1 answers a ClientHello without TLS 1.3 with
`protocol_version` (70) and counts it as a failed handshake, so a client that
gets this alert must not try again by itself (it would block its address).

### Pairing

1. On the host, `pvai pair [--name NAME] [--host HOST] [--port PORT]` opens a window of
   10 minutes for one device and prints a link (and a QR code of it):
   `pvai://pair?host=<address>&port=<port>&fp=<daemon fingerprint>&fp2=<P-256 fingerprint>&code=<secret>&name=<hostname>`
   (`fp2` since 0.14.0, left out when the daemon has no P-256 identity).
   `code` is 128 random bits in lowercase base32 (26 characters). `host` is
   `--host`, else the listening address, else (listening on a wildcard) the
   host's first non-loopback IPv4 address; `name` is `--name`, else the
   short hostname. `port` is the daemon's listening port, or (since 0.9.6)
   `--port` / the `pair-open` field `port` (an integer 1 to 65535; anything
   else is answered with an `error`, code `bad-request`). A host behind a
   reverse tunnel or port forward pairs with `--host PUBLIC --port PUBLICPORT`;
   the app then uses that host:port (the TLS fingerprint is unchanged, the
   tunnel only forwards TCP). The command waits and prints the device's name once it
   is paired, or that the window closed; ending it closes the window. A new
   `pvai pair` replaces an open window.
   Since 0.15.1, a plain `pvai pair` (no `--link`, `--host` or `--to`) on a
   terminal, on a daemon whose listen setting is still the default (the
   `listen` answer has `default: true`), first asks who the pairing is for:
   an app on this computer or through an ssh tunnel (stores `listen
   127.0.0.1`) or another device in the network (stores `listen 0.0.0.0`).
   Without a terminal nothing is asked or changed, and the link names
   127.0.0.1.
   On the local socket this is `{"type": "pair-open", "wait": true, "name"?,
   "host"?, "port"?, "ttl"?}`, answered with `{"type": "pair-window", "link",
   "seconds"}` (without `wait` the daemon then closes the connection; with no
   direct access or a bad `port`: `error`, `not-listening` or `bad-request`).
   A waiting command then gets `pair-request` and `pair-denied` (see "Pairing
   by comparison code") and at the end `{"type": "pair-done", "device",
   "fingerprint"}`, `{"type": "pair-closed", "reason": "expired" |
   "replaced" | "bad-proof"}` or an `error`, `save-failed`.
2. The app connects to `host:port`, checks the daemon against `fp`, shows
   its own certificate, and sends one line:
   `{"type": "pair", "name": "<device name>", "proof": "<hex>"}`, where
   `proof` is HMAC-SHA256, in lowercase hex, keyed with the 16 bytes the
   code encodes (base32-decoded), over 32 bytes of TLS exporter output
   (RFC 8446 7.5, label `EXPORTER-pvai-pair`, empty context; over TLS 1.2 see
   "TLS 1.2"). `name` is
   stored without control characters and cut to 64 bytes. A man in the
   middle has a different TLS connection, hence a different exporter value,
   and cannot make a valid proof.
3. The daemon answers `paired` (`host`, `fingerprint` of the device) and
   adds the device, or `rejected` with `reason` `bad-proof` (also for a
   line that is no well-formed `pair`: since 0.5.52 that includes JSON without a
   `type`, JSON that is no object, and text that is no JSON at all) or `no-window`; either way it closes
   the connection. Since 0.15.1 a first line that is a `hello` is answered
   `unknown-device` instead: it comes from a device this host does not know
   (one that was revoked, say) while pairing is open or possible. It is no
   guess at the code, does not use up the window and, while a window or an
   invitation is open, does not count against the address; the device has to
   be paired again. A daemon before 0.15.1 answers `bad-proof` there. `paired` also ends the window; a wrong proof does not
   (since 0.15.0), only the eighth in one window does (`pvai pair` prints that
   it closed), and each one counts against the sender's address. The app then
   connects again as a paired device. A device that is already paired (a guest too) and sends `pair` or
   `pair-request` gets `rejected` with `already-paired` (since 0.12.1;
   before, `error` `hello first`) and the connection is closed: pairing does
   not repeat, and it gives no second answer `paired`; the app sends `hello`
   instead.

Over an ssh link the app may pair itself: it runs `pvai pair --link` over
ssh (prints only the link and returns; the window stays open for its 10
minutes) and pairs at once, without the owner typing.

### Pairing by comparison code (since 0.9.6)

Pairing without a link or QR code. The owner runs `pvai pair` (without
`--link`) on the host. While that window is open and the command waits, the
mDNS TXT record carries `pair=1` (see "Local discovery"); the app lists the
hosts with the flag, the owner taps one, and both sides show the same six
digits. The owner confirms on both. Link pairing is unchanged and works at
the same time.

`pvai pair --to NAME` (since 0.15.1, not with `--link`) opens the same window
and also announces `to=NAME` (see "Local discovery"), so that the app on the
computer named `NAME` can offer the pairing by itself; the connection and the
comparison code are as below. `pair-open` has the optional field `to` for it
(an older daemon ignores it). The `pair-window` answer echoes `to` (cleaned)
with `announce` (the stored announce setting). While only this computer
reaches direct access nothing is announced: `pair-open` with `to` is then an
`error` with code `loopback-only`. A device that pairs in such a window, by
link or by comparison, is stored as `<its name> (NAME)`, cut to 64 bytes, and
`pair-done.device` is that label. A `pair-window` for a daemon that only this
computer reaches has `thisComputerOnly: true`.

1. The app connects to the announced `host:port`. It has no pinned
   fingerprint yet; it may compare the TXT `fp` (or `fp2`, when it
   cannot do Ed25519) with the presented certificate, but the comparison code is what authenticates. After the
   handshake it sends one line:
   `{"type": "pair-request", "name": "<device name>"}` (`name` is cleaned as
   in `pair`: control characters removed, cut to 64 bytes).
2. The daemon answers `{"type": "pair-compare", "code": "123456", "seconds": 60}`.
3. The comparison code is derived by both sides: 32 bytes of TLS exporter
   output (RFC 8446 7.5, label `EXPORTER-pvai-compare`, empty context; over
   TLS 1.2 see "TLS 1.2"); the
   first 4 bytes as a big-endian unsigned integer, modulo 1000000, as 6 digits
   with leading zeros. The app computes it itself and shows its own value;
   it refuses (and closes) if the `code` of the daemon differs. The terminal
   shows it as `123 456`.
4. The daemon tells the waiting `pvai pair`
   `{"type": "pair-request", "name": ..., "code": "123456", "address": "<peer ip>"}`.
   The command prints `Device "iPhone" (192.168.1.50) wants to pair. Code:
   123 456. Pair? [y/N]` and reads one line from the terminal (without a
   terminal the answer is no). It replies on its connection with
   `{"type": "pair-accept"}` or `{"type": "pair-deny"}`, since 0.15.0 with the
   `code` it showed, so that an answer typed for a request that has ended is
   not taken for the next one (without `code` it counts for the pending one).
5. When the owner tapped OK in the app, the app sends
   `{"type": "pair-confirm"}`; `{"type": "pair-cancel"}` if not. The app
   connection is allowed one line after the request, at most 256 bytes; any
   line other than `pair-confirm` counts as `pair-cancel`.
6. Only when both accepted: the daemon adds the device (its client
   certificate fingerprint and the name), answers `paired` exactly as for
   `pair` (`host`, `fingerprint`), closes the connection and the window;
   `pvai pair` prints the name and exits.

**Asked on the screen (since 0.15.1).** A `pair-request` from `127.0.0.1` or
`::1` (and only those) is put to the owner in a
dialog on the computer, where the daemon can show one (macOS and Windows). No window is
needed or used. The messages are the same, and `pair-compare` has one more
field, `"user": "<login name of the user the daemon runs as>"` (since 0.15.1,
only when the request is asked on the screen): another user's app on the same
computer reaches this daemon on `127.0.0.1`, and the dialog is on that user's
desktop. The dialog's answer stands for the terminal's: Allow and
`pair-confirm` pair the device; Don't Allow is `denied`; no answer within the
60 s is `timeout`. At most 3 dialogs in 10 minutes; a further request is
`too-many`. An SSH tunnel ending on this computer counts as this computer.
This holds also while a `pvai pair` waits: its window is for other devices, is
neither told of the request nor used up by it, and the device is stored under
its plain name, also in a `--to` window. Where no dialog can be shown, a
loopback request with a waiting `pvai pair` is `not-local` as before.

Rejections (`{"type": "rejected", "reason": ...}`, then the connection is closed):

- `no-window`: no window, or one without a waiting terminal (and, since
  0.15.1, no dialog can be shown).
- `too-many`: (since 0.15.1) 3 dialogs on the screen in the last 10 minutes.
- `busy`: another request is pending (one at a time).
- `not-local`: the peer address is not private or link-local (IPv4 10/8,
  172.16/12, 192.168/16, 169.254/16; IPv6 fc00::/7 and fe80::/10; an
  IPv4-mapped IPv6 address counts as its IPv4 one). Loopback is not local,
  because SSH reverse tunnels arrive from 127.0.0.1 or ::1.
- `denied`: the terminal answered no.
- `timeout`: 60 s after the request not both had confirmed. During those 60
  s the pre-login time (10 s) does not apply to this connection.

An app that cancels simply closes the connection (after `pair-cancel`). A
denied, cancelled or timed-out request leaves the window open for another
try, until its 10 minutes (since 0.15.0; before, the third such request
closed it). One window takes at most 5 requests from one address and 20 in
all; further ones get `no-window`, while link pairing still works and a new
`pvai pair` starts over. `pvai pair` is told each end with
`{"type": "pair-denied", "reason": "denied" | "cancelled" | "timeout"}`.

Security: the TXT record is unauthenticated, so anyone on the network can
fake the announcement; the exporter value ties the code to this one TLS
connection, so a man in the middle has two connections and the two sides
show different codes. What grants access is the owner's confirmation in the
terminal on the host, after comparing the codes.

### Devices and limits

- `pvai devices` lists paired devices with their last contact (since 0.16.0
  with the words `TLS 1.2` for a device with that mark, see "TLS 1.2");
  `pvai revoke <name|fingerprint>` removes one and closes its connections.
  In `devices.json`, `added` and `lastSeen` are Unix time (`lastSeen` 0
  before the first login).
- Before login only the handshake and, in a pairing window, one line of at
  most 4 KiB are read, all within 10 s of the connection. (A comparison
  request, since 0.9.6, extends this to 60 s and one more line of at most 256 bytes.)
- At most 32 handshakes run at once, 4 from one source address (since 0.16.0
  an IPv6 source counts as its /64 here too).
- Since 0.16.0 direct access and the apps on this computer (app port and app
  socket) each hold at most 192 connections of their own, so that neither can
  keep the other out. The unix socket of the CLI and the wrappers is not
  capped.
- Failed handshakes, proofs and pre-login timeouts count per source
  address: after 5 in a minute that address is blocked for 60 s, doubling
  up to an hour. A blocked address still gets the TLS handshake, and a
  paired device logs in from it as always (through a tunnel, a port
  forward or a router many devices share one address). A device that is
  not paired is refused in the handshake there, also while a pairing
  window or an invitation is open, so it cannot pair from it or spend a
  proof. Refusals of a blocked address are neither logged nor counted.
- Since 0.16.0, from `127.0.0.1` or `::1`, where all programs share one
  address, refusals of an unknown device (in the handshake, or a `hello`
  where it may only pair) count per client certificate instead: a
  certificate blocked this way is treated like an unknown device from a
  blocked address, other certificates and paired devices are not affected.
  Everything else (a wrong proof, no window, timeouts, other handshake
  failures) counts per address as above.
- Since 0.15.1 a device revoked (or whose share was revoked or expired)
  within the last hour is refused but not counted, so that pairing it again
  from the same address is not blocked by its own reconnects; the daemon
  keeps this in memory only.
- Every login, pairing, revoke and failure goes to the daemon's log with the
  peer address.

## Local discovery (since 0.9.0)

While direct access listens (since 0.15.1: on another than a loopback
address), the daemon announces itself on the local
network over mDNS/DNS-SD (RFC 6762, 6763), so the app can find the host
again after its address changed. It is on while direct access listens
(`pvai listen`), unless the owner turned it off (since 0.9.3: `pvai listen
ADDR --no-announce` or `pvai announce off`, stored in `~/.config/pvai/listen`,
see "Direct access"); then the host is not visible on the network and the app
needs its address (a link or a typed address). The setting takes effect
without a restart: switching it off sends the goodbye, switching it on starts
the announcements; `listening.announce` tells which it is.

- Service type `_pvai._tcp.local.`, port the direct access port.
- Instance name: the host name (short, without the domain);
  when the port is not `7471`, `HOST (PORT)`, so two users' daemons on one
  host do not collide.
- SRV target: `pvai-HOST.local.`, the daemon's own name, never the
  system's `HOST.local`: the host records of avahi or mDNSResponder are not
  touched. A and AAAA records for it carry the addresses of the interface
  the packet goes out on (IPv6 link-local addresses are left out, they are
  unusable without a scope).
- TXT: `txtvers=1`, `fp=` the TLS fingerprint exactly as pairing shows it
  (base32), since 0.14.0 `fp2=` the P-256 fingerprint (left out when there is
  none; `txtvers` stays 1, a client ignores keys it does not know), `host=` the host name, `v=` the daemon's version.
  Since 0.9.6, `pair=1` is added while a pairing window is open and a
  terminal `pvai pair` (not `--link`) waits in it, and removed when the window
  closes, is replaced or is used; the announcement is repeated at each change
  (see "Pairing by comparison code").
  Since 0.15.1, `to=NAME` is added with `pair=1` while the waiting window was
  opened with `pvai pair --to NAME`, and goes with it; a window without
  `--to` has no `to=`. `NAME` (control characters removed, at most 64 bytes)
  is what the user typed: the name of the computer whose app is asked, not
  anything that app announced. The app compares it with its own host name
  (ignoring case, without `.local` or a domain) and sends it nowhere.
- Interfaces: when direct access is bound to `0.0.0.0` (IPv4 addresses) or
  `::` (all), every interface that is up, multicast-capable, not loopback
  and not point-to-point (VPN and tunnels are left out); when it is bound to
  one address, only the interface holding it and only that address. Link-local
  multicast only (`224.0.0.251`, `ff02::fb`, port 5353, shared with avahi or
  mDNSResponder); nothing is routed.
- The daemon answers queries for the type, `_services._dns-sd._udp.local`,
  the instance and the target, always by multicast, at most once a second
  per kind. Records have a TTL of 120 s.
- When listening starts, three unsolicited announcements: at once, after
  1 s, after 2 s more. When listening is switched off, the setting changes
  or the daemon stops, a goodbye (TTL 0). The interfaces are looked at every
  30 s; when an address appears, changes or goes, the sockets are opened
  again and the announcements start over. The cache-flush bit on the unique
  records (SRV, TXT, A, AAAA) replaces what neighbours cached.
- The daemon's log has one line `mdns: announcing NAME._pvai._tcp on
  IFACES` per start or change, and one per error; `announcing on the local
  network` when the announcer is started and `mdns: announcing off` when the
  setting stops it.

A client treats what it finds as a hint where to dial and nothing more: a
host is accepted only if the key it presents in the TLS handshake is the one
the app paired with. The name and the TXT keys, `fp` included, create no
trust. The same goes for `fp2`.

## Sessions

A session is one Claude Code process under `pvai run`: started by the owner
in a terminal, or by the daemon on the app's `start`, without a terminal
(`detached`; `pvai attach <id>` on that host shows it in a terminal, Ctrl+\
leaves it running). Or it is a Codex thread (see "Codex sessions"). The
daemon knows every live one on its host.

```json
{"id": "w1a2b3c4d", "assistant": "claude", "label": "phi-core", "cwd": "/root/projects/phi-core",
 "state": "idle", "queued": 0, "draft": false, "detached": false, "stoppable": false, "restartable": true, "inputClearable": true,
 "dialog": null, "dialogInfo": null, "retry": null, "usage": null, "claudeSession": "4f3b744c-...", "subagents": [], "limited": null}
```

- `id`: opaque, stable while it lives: chosen by the wrapper (`w` + 8 hex
  digits) for Claude Code, Codex's thread id for Codex. Since 0.15.0
  guaranteed: only `[A-Za-z0-9._:-]`, the first character a letter or digit,
  at most 128 bytes (the ids pvai makes always were of this form). A session
  whose id is not is not taken on (`start` answers `bad-start`), and such a
  conversation is left out of `conversations`.
- `assistant`: the `name` of its assistant in `welcome.assistants`: `claude`, `codex` or `kimi`.
- `label`: `pvai run --name`, else the basename of the working directory.
- `state`:
  - `starting`: wrapper up, Claude Code has not reported `SessionStart` yet.
  - `idle`: the prompt is free; a prompt is typed in at once.
  - `busy`: Claude is working on a turn; prompts are queued. A turn ends
    with Claude Code's `Stop` hook, with its `StopFailure` hook (the turn
    ended in an API error: a rate limit, an overload, a login that ran out;
    it comes instead of `Stop`, and the error line the transcript gets
    before it ends the turn too, for a Claude Code without that hook; since
    0.10.2), or when the owner interrupts it with Esc
    (seen in the transcript within about half a second). A typed prompt
    that Claude Code does not confirm with `UserPromptSubmit` within 25 s
    (it answers "Not logged in" without a hook, for one) ends the turn
    too. A slash command
    sent as a prompt (`/compact`, `/context`) fires no hook: it ends when
    its output appears in the transcript. One that opens a picker
    (`/model`, `/usage`) stays `busy` until the picker is closed in the
    terminal. One that writes no output at all and fires no hook ends
    when the wrapper has reported a free prompt box with no work on the
    screen (`working: false` in its `screen` message) for 10 s; a running
    compaction or command shows its status line and never counts.
    A `/compact` ends with its `compact_boundary` in the transcript or
    Claude Code's `SessionStart` hook with source `compact` (a compaction is
    no turn, so no `Stop` follows); only one that never started is given up,
    after 120 s of a free screen. A `busy` the screen alone made (no hook said
    so) ends once the screen shows no work for 4 s, unless the transcript's
    running turn line was written after that busy began: older lines (a
    compaction or command writes no turn end) do not hold it. That holds for
    a `/compact` the owner typed in the terminal (since 0.15.1): the
    `SessionStart` hook with source `compact` does not end that screen-made
    `busy` and no longer keeps it from ending.
    A shell command typed with `!` writes nothing until it ends (Claude
    Code writes its `<bash-input>` and `<bash-stdout>` lines together at
    the end, and nothing at all when it is interrupted), so it stays `busy`
    until its output line, however long it runs. Only when the screen showed
    it working and then shows a free prompt with no work for 20 s (it was
    interrupted), or never showed it working and shows a free prompt for
    10 minutes (it never ran), it is given up. The `command` entry (`! <text>`)
    reaches the history and the subscribers when the command is typed, not
    when it ends; the transcript's `<bash-input>` line for it is not
    repeated (the entry's `id` is then `shell-<n>`, not a transcript uuid).
    A background task or subagent that finishes while the session is
    `idle` hands Claude Code a task notification, and Claude Code may start
    a turn of its own without `UserPromptSubmit`: once Claude answers the
    notification in the transcript (within about half a second), the
    session is `busy`; `Stop` ends that turn as any other. A notification
    that only waits for the next prompt, or one that came and was answered
    within a turn that has ended since, changes nothing.
    A turn that no hook announced and the transcript does not show either
    (since 0.11.0) is seen on the screen: when the wrapper's `screen`
    message says `working: true` (a status line above the box, or "esc to
    interrupt" in the footer under it) with a free prompt box for 2 s while the
    session is `idle`, it is `busy`. Prompts queue behind it; `Stop` or any
    hook (since 0.15.1 except `SessionStart` with source `compact`) takes over, and without one it is `idle` again once the screen has
    shown no work for 4 s. A prompt typed just before the work showed, whose
    typed check fails for any transient reason while `working` is true, goes
    back to the front of the queue and the session is `busy` the same way: no
    strike counts and the 120 s bound does not apply while the work shows.
  - `waiting`: Claude waits on a dialog (`dialog` says which); prompts are
    queued and are **never** typed into the dialog. The app can `answer`
    it, the owner can answer it in the terminal.
- `queued`: prompts waiting for `idle`. They go in one at a time, oldest first,
  each when the previous turn has ended. A prompt that is being typed
  counts until it is `delivered`.
- `queue` (since 0.12.1, with `welcome.unqueue`): the app prompts in
  `queued`, oldest first, each `{id, ref, text, voice, origin}`: `id` the daemon's
  number for it (`"q17"`, for `unqueue`), `ref` the one of its `prompt`
  (other apps' refs may look like the asking app's own), `text` its first
  200 bytes (with `…` when cut), `voice` as sent, `origin` (since 0.12.1) who sent it, as for `say`
  below, never `null`. A prompt of the daemon's own (a model switch) is
  counted in `queued` but not listed. A guest's copy of `sessions` lists
  only its own prompts in `queue`.
- Kept prompts (since 0.5.52): when a Claude Code session ends with prompts
  it did not take (the queue, and a prompt typed and not yet confirmed),
  the daemon keeps them in memory for 24 hours, under the conversation
  (`claudeSession`) and `cwd`, and says so with `kept: true` in `dropped`.
  Only when `claudeSession` was known: a session that ended before its
  first hook has none, and its prompts are lost (`dropped` without `kept`).
  A session that goes on with that conversation in that folder (`start`
  with `resume`, a `pvai run` of it, an in-place `restart`, or Claude Code
  resuming it in a running session; the match is made when the session
  learns its `claudeSession`) gets the prompts queued again, in their old
  order, in front of its own queue: `queued` counts them, and each one is
  `delivered` later with the `ref` of its `prompt`, as usual. When the 24
  hours pass, when the daemon stops (`pvai daemon stop|restart`), or when
  the conversation is forgotten (`forget`), the daemon sends a second
  `dropped` for the same refs without `kept`. At most 16 prompts are kept
  per conversation and 64 in all; the oldest are pushed out first, with a
  plain `dropped` (for a prompt of the ending session itself, already in
  the first one, without `kept`). Kept prompts are not written to disk: a
  daemon restart loses them.
- Delivery under a `pvai run` of 0.5.15 or later: the wrapper pastes a
  prompt only into Claude Code's prompt box when the screen shows it free
  (the lines between two rules, starting with `❯`, no dialog's footer
  below; since 0.5.30 a box in shell mode, starting with `!`, is not free
  and counts as a `draft`), and presses Return only once the box shows the text. If it
  cannot, nothing more is typed, the prompt goes back to the front of
  `queued`, and the session is `waiting` with `dialog` `screen` and the
  lower part of the screen as `dialogInfo.text`; it goes on by itself
  once the prompt box is free. A prompt that went in with Return but got
  no `UserPromptSubmit` within 25 s (no login, an unknown dialog took
  it) goes back to the front as well and shows the screen the same way;
  that one goes on only after an `answer` from the app (any key) once the
  box is free, so a session without a login does not type it again and
  again. A prompt whose typed check failed is typed again at most 3
  times, and only after a pause of 2 s, then 4 s, so a
  screen that stays the same (a survey, a busy box) is not typed into
  over and over. While such a retry is pending and the screen shows no
  dialog of its own (since 0.5.77), the session is published `busy` with
  no `dialog` and raises no `screen` attention: the prompt is on its way.
  The dialog and its attention appear at once when a real dialog shows up
  or the owner acts, after the last failed try (then the `undelivered` dialog, below), or when
  the retry has not happened a few seconds after its pause; the `screen` attention text is the last lines above the
  prompt box (or the dialog's first lines), up to 4 lines and 300 bytes; when
  the prompt that did not go in stands unsent in the box (since 0.5.72) it
  is `The prompt stands in the box, not sent: ` and its first 60 characters
  instead, and `dialogInfo.text` stays the screen. A prompt whose Return
  Claude Code did not take (`submitted` with `ok: false`) is typed again at
  most once, after an `answer` (`allow`, `send`) or `clearInput` (since 0.5.80;
  before, every action of the owner typed it again and
  again). If the Return fails a second time the prompt is `dropped` (the app
  may offer a resend) and never typed again, `stuck` is raised as before, and
  the session is `idle` with the dialog closed. What is still queued then is
  not typed until the owner acts (`clearInput`, a new `prompt`, `restart`) or
  a hook shows Claude Code working. `interrupt` or `answer` `deny` on the
  dialog of such a failed Return drops its prompt the same way, without a
  second try. When the screen at that Return shows "Restart to update"
  (Claude Code installed an update and ignores Returns until it restarts),
  `dialogInfo.reason` is `update-installed` and `restart` is accepted from
  that dialog; the queued prompt goes in after the restart. `answer` `send` types the first queued prompt without the free-box check
  (the owner sees that the prompt is free and the box was not recognised).
  Since 0.9.7 a prompt that gives up (the last failed typed check, or
  the first failed Return) puts the session in `waiting` with `dialog`
  `undelivered` instead of `screen`, and raises attention `undelivered`
  instead of `screen` and `stuck`, unless the screen shows a real dialog at
  that moment (then it stays the `screen` dialog with `stuck` as before: that
  dialog needs its answer first, and one that comes up later turns an
  `undelivered` dialog into the `screen` dialog). The prompt stays at the
  front of `queued`. A prompt typed anyway (`answer` `send`) that the wrapper
  could not type gives up the same way. The wrapper says why a typed check
  failed (`typed` with `ok: false` also carries `reason`, one of `typing`
  (keys or a paste still going, a Return waiting for its check), `drawing`
  (the screen has not settled, a synchronized update is open, or a turn
  draws), `dialog` (a dialog stands over or under the box), `no-box` (no
  prompt box found), `draft` (the box is in shell mode, holds words that are
  not ours, or a paste is left in it), `held` (another prompt waits already,
  or the one that waited was dropped) and `paste-not-shown` (the paste
  went in, the box never showed it within 2 s, and the paste is cleared;
  not one of the checks before the paste, the box may look empty afterwards;
  `typed` then also carries `box` and `expected`, what the box held and what
  was pasted, each cut to 200 bytes, which the daemon logs cut to 80 bytes
  with bytes outside printable ASCII as `\xNN`, for an encoding, emoji-width
  or timing mismatch such as a spoken prompt's `🎙 ` mark on Windows). On Windows `typed` also carries `wakes`, the number of Ctrl+E wake keys (1 to 3) the wrapper sent for this paste while the box did not show it yet; absent when none was sent, and the daemon logs it as ` after N wake keys`; the
  others are evaluated in that order, one code). The daemon logs it
  (`typed check failed (no-box)`, `typed check failed 3 times (no-box), waits
  for the owner`); an older wrapper sends none and the log stays without it.
  Since 0.12.1 a prompt that was typed and whose Return went, but
  that never became a turn (no `UserPromptSubmit` within the wait, nothing
  in the transcript), is looked at by a `snapshot`: when the screen shows no
  dialog it ends as `undelivered` with reason `return-ignored` (the owner can
  send it again), where it used to show a `screen` dialog that was not there;
  only a dialog that really stands is the `screen` dialog.
  `dialogInfo` of an `undelivered` dialog:
  ```json
  {"text": "Please refactor the parser ...", "reason": "no-box", "inBox": false,
   "message": "The prompt box was not visible.", "screen": "Next steps:\n1. ..."}
  ```
  `text` is the prompt cut to 300 bytes (with `…` appended when cut); `reason` the wrapper's code,
  `return-ignored` for a Return Claude Code did not take,
  `update-installed` (see above), or (since 0.11.0) `login`: the
  prompt's turn failed because Claude Code was not logged in (see "Login
  problems"), `message` is `Claude Code was not logged in; send it again?`; `null` from an old wrapper; `message` one
  plain English sentence for it (`The prompt stands in the box, not sent.`
  when the prompt stands unsent in the box; since 0.11.0, when the
  session's `pvai run` is not the daemon's version, it ends with ` This
  session's pvai run is X, the daemon Y: stop the session and start it
  again.`, the same fact `Session.stale` carries); `screen` the lower part of the
  screen, as `dialogInfo.text` of a `screen` dialog is, for a "show screen"
  view. `inBox` is `true` exactly when the prompt stands unsent in
  Claude Code's box (then `message` is the sentence above; `reason` stays the
  real code). Answers with `inBox: false`: `send` types the prompt without
  the free-box check, `allow` tries it again with the check (no key goes to
  Claude Code), `deny` drops it (`dropped`; the session is `idle`; after a
  failed Return what is queued behind it waits as described above). With
  `inBox: true` the box is emptied first, so nothing is pasted twice or
  left behind: `allow` sends the wrapper `clear` and then tries again with
  the check, `deny` sends `clear` and then drops the prompt as above, `send`
  is rejected with `bad-choice` (the app does not offer it). A wrapper that
  cannot clear (no `clear` in its `register`) makes `allow` and `deny`
  answer `not-supported`. `clearInput`, `interrupt` and
  `restart` work as on the `screen` dialog. Attention `undelivered` has the
  prompt cut to 40 bytes (with `…` appended when cut) as `text`. While a retry is pending the
  session stays `busy` without a dialog, as before.
  Since 0.5.71 the wrapper still never presses Return into something that is
  not the paste: it refuses (`typed` `ok: false`) while a `screen` dialog
  stands (answer the dialog instead), and presses Return only once the box
  shows the paste; if it does not within 2 s the paste is cleared once no
  dialog stands and the prompt goes back to the front of `queued` with
  attention `stuck`; it is never retried by itself. Older wrappers type as before.
  Since 0.5.72 the wrapper decides about the box (`typed` `how` `taken`, the
  Return, the `screen` dialog) only on a settled screen: no output for 300 ms,
  and no synchronized update (DEC mode 2026, `ESC[?2026h` ... `ESC[?2026l`)
  open (one left open counts as closed after 1 s). Claude Code draws a tall
  box (a long paste) in several writes, and a screen read in between shows
  the new box above the old empty one, which looked like a prompt it had
  taken. `how` is `taken` only for a prompt that stands as a line above a
  box that no longer holds it, seen on a settled screen. A prompt whose text
  already stands in the box (a retry, or `send` after a Return that did not
  take) is not pasted a second time: only the Return follows, with the usual
  submit check.
  Since 0.5.73 (unreleased) a prompt is not pasted while Claude Code still
  draws a turn: a verified `type` that arrives on a screen that is not
  settled, or with a status line within the six rows above the prompt box
  (`✻ ... (4s`, `· Running stop hooks... (3s)`: a spinner glyph, an ellipsis
  and ` (`), waits in the wrapper until neither holds, at most 3 s; then the
  wrapper answers `typed` `ok: false` as for a busy box and the prompt is
  retried as above. The daemon used to type the next prompt right on the
  `Stop` hook, while Claude Code was still closing the turn; Claude Code
  took that Return into its own queue, the box emptied, and `UserPromptSubmit`
  never came for it. Since 0.5.73 the daemon also reads that queue from the
  transcript (`queue-operation` lines: an `enqueue` with the prompt's text
  and no `dequeue` or `remove` yet) once the wrapper has typed the prompt:
  the prompt stays in flight (counted in `queued`, not `delivered`, no
  `screen` dialog, not typed again), and nothing else is typed behind it.
  Claude Code takes the queue up after the turn and `UserPromptSubmit`
  delivers the prompt as usual. When Claude Code puts the prompt into the
  running turn itself it fires no `UserPromptSubmit`: the transcript has a
  `queue-operation` `remove` with `reason: "absorbed_mid_turn"` and the
  prompt's text, and that is the delivery (`delivered`, the turn counts as
  the prompt's for the voice rule), never a second typing. When the session
  is `idle` and the prompt is still in Claude Code's queue 20 s after the
  turn's `Stop`, it is counted as `delivered` (Claude Code merges it into
  the next prompt) and sent as `attention` `stuck` with the text `In Claude
  Code's queue: ` and its first 40 characters, and (since 0.15.0) with
  `held: true`: with `welcome.protocol` 2 or more an app goes by that field
  (a `stuck` without it is a prompt that did not go in), for an older daemon
  by the start of the text. It is not `dropped` (a resend
  would arrive twice) and not typed again; the prompts behind it go in.
- `draft`: the owner has typed into the session's prompt in the terminal and
  not sent it, or (since 0.5.30) the prompt box is in shell mode (it starts
  with `!`, as after `!` or a command called back from the history: what is
  typed there runs as a shell command). Prompts wait until the prompt is empty again (Return, Ctrl+C,
  Ctrl+U or deleting the text), so they never land in the middle of the
  owner's words. Worked out from the keys; it errs towards `true`.
- `detached`: started by the daemon.
- `pid`, `startedAt`, `killable` (since 0.11.0, read only): the process
  `stop` with `force` may end (see "Force stop"). `pid` is the process id on
  the host: for Claude Code the `pvai run` wrapper (also one the daemon
  started), for a Codex thread a `pvai codex` TUI holds the TUI; `null` for
  every other session (detached Codex threads, Kimi) and on a platform the
  daemon cannot check processes on. `startedAt` is that process's start time,
  Unix seconds, or `null` with `pid`. `killable` is `true` exactly where
  `pid` is set, `false` otherwise: there `stop` with `force` can work. The
  daemon records the process when the session registers or attaches and
  only keeps a pid that runs the expected program (the app never sends a
  pid, and a `pid` in a request is ignored). Missing fields (an older
  daemon) mean not killable.
- `stoppable`: `stop` can end it: detached sessions, and Codex threads that
  no `pvai codex` TUI holds (see "Codex sessions"). A Claude Code session
  in a terminal is the owner's to end there.
- `inputClearable`: `clearInput` can empty the session's prompt box now (since
  0.5.30): a Claude Code session under a `pvai run` of 0.5.30 or later,
  `idle` (with or without a `draft`) or `waiting` on a `screen` dialog that
  a prompt which did not go in opened. The app offers it where the box
  holds something: a `draft`, or the box as `dialogInfo.text` shows it.
- `retry`: `null`, or while the assistant retries a throttled or broken
  provider request on its own (since 0.9.6), `{"attempt": 1, "of": 5, "at":
  1796200501, "status": 429, "text": "..."}`: the attempt and the limit, the
  Unix time of the next try, the HTTP status and the provider's short message
  (at most 200 bytes). Each of `attempt`, `of`, `at`, `status`, `text` is
  left out when the assistant does not say it: Claude Code gives all of
  them (its `api_error` transcript lines), Codex gives no `at` (it sends
  the delay nowhere in the app-server protocol). The session stays `busy`
  and the member goes back to `null` as soon as answers flow again, or the
  turn ends or is interrupted. Pure memory; a restart of the daemon forgets it.
- `restartable`: `restart` can start this session again in place, going on
  with the same conversation: Claude Code sessions (in a terminal or
  detached) once Claude Code's own session id is known (`claudeSession`,
  from its first hook) and under a `pvai run` of 0.5.0 or later (older
  wrappers keep running after an update of pvai and cannot); never Codex
  threads, whose `usage.version` is the app server's.
- `dialog`: while `waiting`, `permission` (Claude asks to use a tool),
  `question` (any other notification that waits on the owner), `trust`
  (a new session asks whether to trust its folder; state `waiting` before
  Claude Code has started) or `screen` (since 0.5.13: a dialog no hook
  reports, such as a picker or a notice to confirm, read off the
  terminal of a `pvai run` of 0.5.13 or later), else `null`. A `screen`
  dialog also stands while the session is still `starting` (after the trust
  answer, before the first SessionStart): any screen that takes the prompt
  box's place before it has shown once (an option list with the selection
  arrow, or a hint line such as "Enter to confirm"; after 5 s without a
  prompt box any settled screen) is reported with `dialogInfo.text` and its
  options. The only one `pvai` answers itself is the known add-dir question
  for its own inbox, recognised by its structure since 0.9.6 (letters only,
  upper and lower case alike: "Adding a new directory", then exactly the inbox
  path, and an option row starting with "Yes", numbered or, as in Claude
  Code 2.1.333 and later where "No" comes first and stands preselected, not;
  the explanation after the path
  is ignored, so a new wording of it still counts); one that says the
  directory is part of a repository, or any other unrecognised screen, is left to the
  owner, whose keys (`key:down`, `key:enter`, ...) go through as for any
  `screen` dialog. The wrapper logs such a dialog ("start dialog: ..."), the
  first one with its size and a flattened copy of the screen. The selection
  arrow and the prompt row count with "❯" or, as Claude Code draws it on a
  terminal it thinks lacks Unicode, ">" and a space (since 0.9.6). While the
  prompt box has never shown, the wrapper looks at a reported start dialog
  again every 2 s and 0.7 s after keys went in, so a box drawn later clears it.
  `undelivered` (since 0.11.0) is not a question of Claude Code: a
  prompt the daemon could not type gave up (see "Delivery"); it is the
  owner's decision whether to send it anyway, try it again or drop it.
- `dialogInfo`: while `dialog` is set, what it is about, else `null` (a `screen` dialog of a failed Return also has `reason: "update-installed"` since 0.5.80, see "Delivery"; the shape of an `undelivered` dialog is given there):
  ```json
  {"tool": "Bash", "text": "git push origin main", "description": "Push the branch",
   "message": "Claude needs your permission to use Bash"}
  ```
  `tool` the tool that asks (`null` for a question); `text` what it would
  do: the command, the file path, the URL or pattern, the questions (one
  per line), the folder for `trust`, the dialog as the screen shows it for
  `screen` (title, options with the `❯` at the selected one, footer, one
  line each, common indent removed), else the tool's input as JSON;
  `description` only for a shell command that has one; `message` the
  assistant's own words (Claude Code's notification, Codex's `reason`).
  Each is cut to 2000 bytes, any may be `null`. A `screen` dialog is one
  whose footer ("Enter to confirm", "Enter to continue", "Enter to
  select", "Enter to submit", "Esc to cancel", "Esc to exit", "Esc to go
  back", "Esc to close") is in the last two lines of the screen, or (since
  0.5.37) a panel taller than the screen shows only its scroll mark `↓`
  alone in the last line (`/usage` at 40 rows; `text` is then the panel's
  lowest 30 lines); it counts
  at once at the prompt, in a turn after a second without a hook's dialog
  (a permission dialog shows such a footer too). `text` follows the
  screen while it is open (a `sessions` update for each change); when it
  is gone the session is back in the state it had before (`idle`: the
  queue goes on). Claude Code's session surveys ("How is Claude doing this
  session? (optional)", the recollection and memory variants, "Can
  Anthropic look at your session transcript ...") are drawn above the
  prompt box, which stays; they count as `screen` dialogs when question
  and options row stand directly over the box's top rule. `text` is the
  question and the options row; `dialogInfo.options` lists the keys shown,
  `[{"id": "1", "label": "Bad"}, ...]` (`1`-`3`, `4` Unsure in some
  variants, `0` Dismiss; or `y` Yes, `n` No, `d` Don't ask again). They are
  answered with `answer` `key:<id>` (one key, passed on unchanged); the
  daemon never types into one or dismisses it by itself, and keeps the
  queue back while it stands. Since 0.5.71 the same holds for an ask drawn
  under the prompt box (Claude Code's offers, such as "Teach auto mode about
  your environment?" with `1. Yes`, `2. Not now`, `3. Don't show again`, then
  "Enter to confirm · Esc to cancel"): numbered options and a footer in the
  last two lines under the box. Its select takes Return and the digits, so
  text typed for the box would answer it. `dialogInfo.options` lists the
  numbers (`id` `1`...`99`) for any `screen` dialog with two or more numbered rows. A numbered row of Claude Code's own pickers (`/model`: `❯ 1. Default (recommended) ✔   Opus 5.5 · Most capable`) is split at the first run of two or more spaces: `label` is the name (the check mark removed), and the options gain `description` (the rest of the row) and `selected: true` (the check mark shows), each only when present. `cursor: true` marks the option whose row the `❯` pointer stands on (only that one, only when found; unlike `selected` it is not the check mark), so a plain `allow`, which presses Return, picks the `cursor` option. Unnumbered options (since 0.11.0; Claude Code 2.1.333 and later draws the add-dir question as `❯ No, start without it` / `  Yes, add it`, with "No" first and preselected) are listed when no row is numbered and two or more consecutive rows start with "Yes" or "No": `id` is the position, `"1"`, `"2"`, ... and `dialogInfo.unnumbered` is `true` (absent otherwise). Digits do nothing in such a dialog, so `key:<id>` moves the pointer from its row to that position with Up/Down and presses Return (a `paced` sequence, like option 10 and up). Claude Code: from its
  `PermissionRequest` hook (tool name and input; `AskUserQuestion` makes a
  `question`, see "Claude Code's questions"), the words from the
  `Notification` that follows or comes first; an older Claude Code without that hook gets the last tool call
  in the transcript (its short summary) instead. Codex: from the approval
  request; `tool` is `shell` for a command, `edit` for a patch (`text` its
  files, one per line), `permissions` for more permissions (`text` the
  profile as JSON), `null` for a question.
- `usage`: what `/context` and `/usage` would show, in short, from Claude
  Code's status line input (so `pvai install-hooks` sets the status line to
  `pvai statusline`); `null` until the first status line. (The wrapper also
  marks Claude Code's onboarding as done, `hasCompletedOnboarding` and
  `theme` in `~/.claude.json`, when the keys are missing, so a fresh install
  starts without the first-run pages.):
  ```json
  {"model": "Opus 5.5",
   "context": {"percent": 5, "tokens": 50971, "size": 1000000},
   "fiveHour": {"percent": 26, "resetsAt": 1793220000},
   "sevenDay": {"percent": 10, "resetsAt": 1793710800},
   "costUsd": 0.0034, "version": "2.1.314",
   "cache": {"ttl": 3600, "at": 1793448005}}
  ```
  `percent` may be `null` before the first answer; `fiveHour`/`sevenDay`
  are `null` until Claude Code knows them (after the first request) and are
  the account's limits, the same in every session of that login; `resetsAt`
  is Unix time. `version` is the version of Claude Code this session runs
  (from the status line input); it can be older than `welcome.installed`
  after an update, until the session restarts. `cache` says how long the
  prompt cache stays warm: `ttl` the seconds it lives after a request
  (`300` or `3600`, from the cache writes of the last request that wrote
  one: `ephemeral_5m`/`ephemeral_1h`), `at` the Unix time of the last API
  request (the timestamp of Claude's last answer in the transcript); it is
  warm until `at + ttl`. `null` until a request wrote to the cache, and
  again after `/clear`; a change of it alone sends a `usage` update.
- `mode` (since 0.5.25): the permission mode the session is in, one of
  its assistant's `modes` (see "Assistants"), `null` when not known.
  Claude Code: from its hooks (`permission_mode`) and, under a `pvai run`
  of 0.5.25 or later, from the footer under the prompt box ("plan mode
  on", "accept edits on", "auto mode on"), so that a Shift+Tab in the
  terminal shows at once. Codex: the thread's approval policy. Kimi: its
  ACP mode. A change sends a `sessions` update.
- `effort` (since 0.5.82): the session's effort level, one of its
  assistant's `efforts` (see "Effort"), `null` when not known or the
  assistant has none. Claude Code: from the status line input
  (`effort.level`, so the owner's own `/effort` in the terminal shows
  too; Claude Code also reports `auto`, which is no `efforts` value).
  Codex: the thread's reasoning effort (start, resume,
  `thread/settings/updated`) and a switch. A change sends a `sessions`
  update.
- `claudeSession`: Claude Code's own session id once known, else `null`
  (always `null` for Codex). It survives a restart of the daemon (kept
  beside the wrapper's socket) once a hook has named it. With it the
  state does too (since 0.5.22): a session whose transcript has a turn
  going on (a prompt or an answer after Claude Code's last turn end) is
  `busy` after the restart, else `idle`.
- `wrapperVersion` (since 0.5.52): the version of the `pvai run` that holds
  a Claude Code session, from `version` in its `register` message; `null`
  for Codex and Kimi sessions and for a wrapper before 0.5.52, which does
  not send it.
- `stale` (since 0.5.52): `true` when `wrapperVersion` is older than the
  daemon's `welcome.version` (a missing one counts), else omitted. The
  wrapper keeps running the old code after pvai is updated. In a session the
  daemon started (`detached`) `restart` replaces it (since 0.5.61, see
  "Restart"). A session in a terminal keeps its `pvai run`: end it there and
  start it again.
  A wrapper that reports a version older than 0.5.44 does
  not relay keys and screens as the daemon expects: `answer`, `clearInput`, `mode`,
  `model` and `restart` to its session are `rejected` with `stale-wrapper`.
  A missing version (`null`, wrappers before 0.5.52) is `stale` but served.
  Prompts still go through (typing works with any wrapper). Versions are
  compared by their dotted numbers, part by part. The wrapper's first line
  to the daemon is (since 0.15.0, only for a `pvai run` the daemon launched,
  before it starts its program) `{"type": "starting", "id"}` on a connection
  of its own, answered `{"type": "go"}`, or `{"type": "terminate"}` when the
  session was stopped or given up on meanwhile: then nothing is started. An
  older daemon answers an `error`, which counts as `go`. Its first line on the
  session's connection is `{"type": "register", "version", "id", "label", "cwd",
  "pid", "claudePid", "running", "detached", "restart", "verify", "modes",
  "clear", "paced", "submitCheck", "terminal", "args"}`; `version` is new in 0.5.52.
  `terminal` and `args` (since 0.12.0) are for a restore after a reboot (see "Restoring
  sessions after a reboot"): `terminal` the terminal program the wrapper runs in (below), empty
  for a detached wrapper or when it cannot be told; `args` the arguments of Claude Code worth
  carrying over to a restored session (`--model`, `--permission-mode`, `--effort` with their
  values, `--dangerously-skip-permissions`, `--verbose`; never a prompt, `--resume` or
  `--continue`). The `exited` line a wrapper sends has a `signal` (since 0.12.0): the
  signal the wrapper itself got (SIGTERM or SIGHUP, a closing terminal or a host going down;
  `CTRL_CLOSE` and shutdown events on Windows), 0 when it ended by itself or on the daemon's own `terminate`.
  `claudePid` (since 0.11.0) is the pid of the Claude Code the
  wrapper started; after a restart the wrapper sends `{"type":
  "claude-pid", "pid"}` for the new process. A hook (`{"type": "hook", "id",
  "claudePid", "event"}`) and a status line (`{"type": "status", "id",
  "claudePid", "status"}`) carry the pid of the Claude Code that ran them:
  the first ancestor of the `pvai hook` process that is not a shell
  (Claude Code runs the command through `sh -c`; Linux reads /proc, macOS
  libproc, Windows the process snapshot). The daemon drops one whose
  `claudePid` is not the session's (a second Claude Code started inside the
  session inherits `PVAI_ID` and `PVAI_SOCK`), with one log line per pid and
  minute; one without a `claudePid` is dropped too. A wrapper that
  registers without `claudePid` (before this version) is taken to run the
  one Claude Code child it has, if the daemon can tell. `submitCheck` (0.5.63)
  says the wrapper checks that the Return of a verified paste took: when
  the prompt box still shows the pasted text 1.5 s after the Return, it
  presses Return again (twice at most, 1.5 s apart); if the box still holds
  the text after that, it empties the box (`draft` dirty until done) and
  sends `{"type": "submitted", "ok": false}`; a Return that took sends
  `{"type": "submitted", "ok": true}` (the daemon ignores it; since
  0.13.0 also `"why": "overlay"` when Claude Code's `/btw` side-question
  overlay stands instead of the box: the question line, "Answering..." or the
  answer, and an "esc to close" footer; the Return took, nothing is cleared or
  typed again, the session waits on the overlay as a screen dialog and an Esc
  or deny from the app only closes it. Since 0.16.0 the wrapper also sends
  `"ok": true` with `"why": "dialog"` when a slash command left the box and
  opened a dialog of its own, such as `Switch model?`, and the daemon takes an
  older wrapper's `ok: false` that shows such a dialog the same way); `ok: false`
  also carries `screen`, the wrapper's snapshot of the screen as the box
  showed it, from which the daemon logs the prompt box and footer
  (about 300 characters, for a slash or shell command only). On `ok: false`
  the daemon types a pending slash or shell command once more (since
  0.10.2; `/model` and `/effort` from the app are not typed again and fail as
  before); the second failure of the same command puts it at the front of
  the queue behind the `undelivered` dialog (reason `return-ignored`, attention
  `undelivered`), like a normal prompt, and the owner can resend it with
  `answer` `send` or give it up with `interrupt`. The daemon puts a normal prompt back at the front of the queue behind the
  `undelivered` dialog (since 0.11.0; before, the `screen` dialog with
  `stuck`); the second failure of the same prompt drops it (see "Delivery"). `pvai daemon stop|restart`
  prints how many sessions run a `pvai run` that is not its own version
  (the daemon lists the wrappers' versions in `shutting-down.wrappers`).
  `clearIf` (0.5.76) says the wrapper understands `{"type": "clear", "if":
  "<text>"}`: it empties the box only when the box holds exactly that text,
  the owner has typed nothing and no shell mode is on, else it leaves the
  box alone and reports its `draft` as it is. After the app's `interrupt`
  the daemon sends it with the text of the prompt it typed: Claude Code
  puts a prompt it has not answered back into the box on an Esc, and the
  next paste would be glued to it. A slash command (since 0.5.77) counts
  like any prompt, also with the argument hint Claude Code draws behind it
  (`/compact <optional custom summarization instructions>`); a shell
  command never does. A `clear` without `if` empties the box
  unconditionally, as before.
- `limited` (since 0.5.50): `null`, or `{"resetsAt": <Unix seconds, null
  when unknown>, "type": "<rateLimitType, e.g. five_hour|seven_day, or
  null>", "text": "<the assistant's text, one line>"}` while a Claude Code
  session waits for its usage limit to reset; see "Usage limit". The
  state stays `busy`. A missing field (an older daemon) means `null`.
- `subagents`: the subagents of a session that run now, oldest first; they
  can outlive the turn that started them (background agents), so a session
  can be `idle` with subagents running. A finished one drops out, and every
  change sends a `sessions` update. A missing field (an older daemon) means
  none.
  ```json
  [{"id": "a2b2c3d4e5f6a7b8c", "type": "build-runner",
    "description": "Build PhiVoice AI app", "background": true,
    "startedAt": 1793381087}]
  ```
  `id` is Claude Code's agent id, `type` its agent type, `description` the
  task's short description, `background` whether it was started in the
  background, `startedAt` Unix time. Read from Claude Code's
  `<session>/subagents/agent-<id>.meta.json` next to the transcript: an
  agent runs until its meta file says `finished`. One left unfinished by
  an earlier process (a restart, a crash) is not counted once its own
  transcript has not changed for 10 minutes. A `<task-notification>` for
  the agent (killed, failed or completed) in the session's transcript also
  ends it, unless the agent's transcript was written after that (a resume).

  Codex: the subagent threads of the thread (`parentThreadId`) that are
  `active` in the app server; a subagent thread is never a session of its
  own. `id` is the thread id, `type` its `agentRole`, else the kind of
  Codex's own helper (`review`, `compact`, `memory_consolidation`), else
  empty; `description` the start of its first prompt (`preview`), else its
  nickname; `name` its `agentNickname` (Codex only, may be empty);
  `background` always `true` (Codex does not tell); `startedAt` the
  thread's `createdAt`. Since 0.12.0 a Codex entry also has `state`
  (optional): `running` while the thread is active, `finished` once it is
  not. A finished one stays in the list until the parent's next turn ends
  (or the thread closes), so a result does not vanish at once; older
  daemons list only running ones, a missing `state` means `running`.

### Claude Code's questions

Since 0.5.33 a `question` from Claude Code's `AskUserQuestion` carries the
questions with their choices, and `answer` takes them:

```json
"dialogInfo": {"tool": null, "text": "Welche Früchte?\nWelche Stadt?", "message": "...",
  "current": 0,
  "questions": [
    {"question": "Welche Früchte?", "header": "Früchte", "multiSelect": true,
     "options": [{"label": "Apfel", "description": "rot"}, {"label": "Kiwi", "description": "grün"}],
     "selected": [2]},
    {"question": "Welche Stadt?", "header": "Stadt", "multiSelect": false,
     "options": [{"label": "Bern", "description": ""}, {"label": "Zürich", "description": ""}]}]}
```

Claude Code shows one question at a time; `current` is its index, and
equals the number of questions on the review that comes after the last
of several ("Submit answers" / "Cancel"). Since 0.5.81 a single
multi-select question has that review too (`current` becomes 1 after
`next`; the dialog stays open and `allow` submits it; before, the daemon
took Tab for the end and the session hung on the open review). A single
single-select question has no review: its answer ends the dialog.
`answer` choices:

- `option:<n>`: the n-th choice (from 1) of the current question. Single
  select: picked, on to the next question. Multi select: toggled, `selected`
  lists the numbers that are on. A choice may carry a `preview` (a string,
  only when there is one); Claude Code then draws the question side by side
  and a digit only moves its highlight, so the daemon adds Return (needs
  a `pvai run` of 0.5.33 or later, else `not-supported`).
- `next`: a multi-select question is done (Tab), on to the next.
- `text:<words>`: the owner's own answer to a single-select question
  (Claude Code's "Type something": the field after the choices, the words,
  Return), at most 2000 bytes, no line breaks; needs a `pvai run` of
  0.5.33 or later, else `not-supported`. Not on a question with previews:
  it has no such field, `bad-choice`.
- `allow` on a question picks its highlighted choice (Return); on the review
  it submits; `deny` (Esc) cancels the whole dialog at
  any point, as `interrupt` does.
- `key:NAME` as before, for anything else; the daemon does not follow it.

Wrong choices (no such option, `text:` or `next` where they do not fit,
`option:` on the review) are `rejected` with `bad-choice`.

## Messages

### Protocol version

Since 0.15.0. `hello` may carry `protocol`, a positive integer: the protocol
version the app speaks. Missing, `null` or not an integer means 1. `welcome`
carries `protocol`, the version the daemon speaks: 2.

- 2 is the protocol as this document describes it at this release, including
  everything marked "since 0.x" up to now. 1 is any peer that sends no
  `protocol`.
- The number goes up only for a change an older peer cannot ignore. Additions
  an older peer can ignore do not raise it and keep being announced by
  `welcome` members, as today.
- `welcome.protocol` missing (a daemon before 0.15.0): treat it as 1.
- `welcome.protocol` lower than the app's own: use only what that version has,
  or tell the user to update pvai on the host.
- A daemon serves an app that announces a higher version than its own as
  usual; adapting is the app's part.
- An app below the lowest version the daemon still serves gets, instead of
  `welcome`, `{"type": "error", "code": "protocol", "text": "...",
  "protocol": 2, "min": 1}` and the connection closes: tell the user to update
  the app. `min` is 1 today, so only a `protocol` of 0 or less is refused.

App to daemon:

| type | fields | meaning |
|---|---|---|
| `hello` | `token`, `client`, `version`, `protocol` | first line on every connection; `token` only on loopback (see "Direct access"); `protocol` since 0.15.0 (see "Protocol version") |
| `prompt` | `ref`, `session`, `text`, `voice`, `files`, `from`, `fromLabel` | type `text` into that session; `ref` is the app's id for the answer; `voice: true` when the text was spoken; the daemon types `text` inside a bracketed paste, so it cleans it first, for every peer: `\r\n` and a lone `\r` become `\n`, and every other control character (C0 except `\n` and `\t`, DEL, C1 U+0080..U+009F; an ESC sequence leaves its printable remainder) is removed; the cleaned text is what is checked (empty, too long, a guest's `/` or `!`) and typed; since 0.15.0 a line of a guest's prompt that starts (after blanks) with `[Message ` or `🎙` is typed with `> ` before it, as in an agent message's body; `files` (since 0.5.83, optional) paths of files uploaded for this session, `text` may then be empty (see "Files"); `from` and `fromLabel` only for an agent message the owner released (see "Agent messages") |
| `upload` | `ref`, `session`, `name`, `size`, `sha256` | (since 0.5.83, `welcome.upload`) on a connection of its own, after its `hello`: one line, then exactly `size` raw bytes; answered with `uploaded` or `rejected` on that connection, which then closes (see "Files") |
| `start` | `ref`, `cwd`, `label`, `args`, `assistant`, `resume` | start a session in `cwd` (absolute) without a terminal; `label` optional; `assistant` one of `welcome.assistants` (default `claude`); `args` optional strings: extra arguments for `claude`; for Codex and Kimi only `-m`/`--model <model>` is read; `resume` optional: an id from `conversations`, to go on with that conversation instead of a new one (see "Ended conversations") |
| `conversations` | `assistant`, `cwd` | the ended conversations of that assistant in `cwd` (see "Ended conversations") |
| `forget` | `ref`, `assistant`, `cwd`, `id` | delete an ended conversation for good (see "Ended conversations") |
| `update` | `ref` | update every assistant on this host to its latest version (see "Versions and updates") |
| `model` | `ref`, `session`, `model` | (since 0.5.34) switch the session's model; a `model` event follows (see "Models") |
| `usageReset` | `ref`, `session`, `creditId`? | (since 0.11.0, `welcome.usageReset`, Codex sessions only) redeem one of the account's rate-limit reset credits; a `usageReset` event follows (see "Reset credits") |
| `effort` | `ref`, `session`, `effort` | (since 0.5.82, `welcome.effort`) switch the session's effort level to one of its assistant's `efforts`; an `effort` event follows (see "Effort") |
| `mode` | `ref`, `session`, `mode` | (since 0.5.25) switch the session's permission mode to one of its assistant's `modes`; a `mode` event follows (see "Permission modes") |
| `install` | `ref`, `assistant` | (since 0.5.24) install an assistant for the daemon's user, only on the owner's click (see "Install and login") |
| `login` | `ref`, `assistant`, `method` | (since 0.5.24) log an assistant in on this host: a link and a code for the owner (see "Install and login"); `method: "token"` (Claude only, `welcome.tokenLogin`) runs `claude setup-token` instead, see "Claude token login" |
| `set-token` | `ref`, `assistant`, `token` | (`welcome.tokenLogin`) store a Claude Code token the owner pasted; answered with `token-set`, see "Claude token login" |
| `login-code` | `ref`, `assistant`, `code` | the code the login page showed, for a login in state `code-needed` (Claude Code) |
| `login-cancel` | `ref`, `assistant` | end a running login |
| `logout` | `ref`, `assistant` | (since 0.5.39) log an assistant out on this host (see "Install and login") |
| `answer` | `ref`, `session`, `choice` | answer the session's dialog: `allow` (the first choice of a permission or question, "Yes, I trust this folder" for trust; Return for `screen`) or `deny` (Esc: the tool is refused and the turn ends; for trust, Claude Code exits; for `screen` it closes the dialog). Since 0.5.13 also `key:NAME`, one key into any dialog but `trust`: `up`, `down`, `left`, `right`, `enter`, `esc`, `tab`, `space`, or a digit or lower-case letter (an option's number, a shortcut such as `s`), or two digits (an option 10 and up: the cursor is moved there with the arrow keys and Return pressed, `bad-choice` when the dialog shows no such option or no cursor); the dialog stays open until the screen or a hook says otherwise. `send`: see "Delivery" under the session fields. Kimi: also `always` and `option:<id>`, see "Kimi sessions". Codex questions: `option:<n>` and `text:<words>`, see "Codex sessions" |
| `interrupt` | `ref`, `session` | stop the running turn, like Esc in the terminal (into a dialog: deny); nothing happens while `idle`, `starting` or on the trust dialog. From the command line: `pvai interrupt SESSION` (since 0.5.81; the same session forms as `pvai stop`), which cancels the running turn or a hung request without ending the session |
| `stop` | `ref`, `session`, `force` | end a `stoppable` session. Since 0.12.1 a `stop` (also with `force`) for a session `start` answered with `started` whose `pvai run` has not registered yet (up to 2 minutes) is answered with `stopping` and wins: the wrapper is told to terminate before it starts its program (since 0.15.0, see `starting`) or when it registers, and the session never shows up in `sessions` (before, `unknown-session`, and the session started anyway). Since 0.10.0, `force: true` ends the session's process instead, on any `killable` session, including a Claude Code session in a terminal (see "Force stop"); a `force` that is not `true` is a plain `stop`. Not for guests (`guest-denied`) |
| `rename` | `ref`, `session`, `label` | (since 0.5.74, `welcome.rename`) give a running session a new label, see "Renaming a session" |
| `clearInput` | `ref`, `session` | empty the session's prompt box, wherever its cursor is, and leave shell mode (Ctrl+K and Ctrl+U to each line, then Backspace; Esc does not empty it); queued prompts go on once the box is free. Only while `inputClearable`. Not Claude Code's `/clear`, which starts a new conversation |
| `unqueue` | `ref`, `session`, `prompt` | (since 0.12.1, `welcome.unqueue`) take a queued prompt back before it is typed: `prompt` is its `queue[].id`; answered with `unqueued`, or `rejected` with `unknown-session` or `not-queued` (typed already, also one typed once and queued again because Claude Code did not take it, dropped, or no such prompt). Every app sees the shorter `queue` in `sessions`; the app that sent the prompt gets no `dropped` for it |
| `restart` | `ref`, `session` | end the session's process and start it again, going on with the same conversation (see "Restart") |
| `projects` | | the directories Claude Code has run in on this host |
| `browse` | `path` | the subdirectories of `path` |
| `subscribe` | `session`, `limit` | follow that session's conversation: `history` with up to `limit` (default 200) of the last entries, then `entry` for each new one |
| `unsubscribe` | `session` | stop following it |
| `dismiss` | `ref`, `proposal` | the owner sent or dropped that agent message; the daemon forgets it |
| `download` | `ref`, `proposal`, `file` | (since 0.6.0, `welcome.proposalFiles`) on a connection of its own, after its `hello`: fetch one file of a proposal; answered with a `download` header line and exactly `size` raw bytes, or with `rejected`, then the connection closes (see "Files") |
| `fetch` | `ref`, `session`, `path` | (since 0.6.2, `welcome.fetch`) on a connection of its own, after its `hello`: a read-only copy of one file a session printed (an absolute `path`, the app strips `:60`, `:60:5` and `#L60` itself); answered with a `fetch` header line and exactly `size` raw bytes, or with `rejected`, then the connection closes (see "Files") |
| `report` | `ref` | (since 0.16.0, `welcome.report`; owners only) ask for a support report: answered with `report` or `rejected`; see "Support report" |
| `share` | `ref`, `session`, `name`, `host`, `port`, `ttl`, `dialogs` | (since 0.7.0, `welcome.share`; owner only) invite a guest to one session: answered with `shared` (a link) or `rejected`; see "Sharing a session" |
| `shares` | `ref` | (since 0.7.0, owner only) the guests and the open invitations: answered with `shares` |
| `share-revoke` | `ref`, `name` | (since 0.7.0, owner only) end a guest's share and close its connections, or cancel an invitation (`name` is the guest's name, its fingerprint or the invitation's `id`): `share-revoked` |
| `share-confirm` | `ref`, `name` | (since 0.7.0, owner only) let a guest on whose share is `scope-moved`, with the session's conversation as it is now: `share-confirmed` |
| `share-move` | `ref`, `name`, `session` | (since 0.7.0, owner only) move a share to another session that runs the same conversation: `share-moved` |
| `propose` | `ref`, `to`, `text`, `from`, `files`, `replyTo` | from `pvai propose` only, on loopback (ignored over TLS): an agent message for the owner to release, `files` (since 0.6.0, optional) an array of up to 32 absolute paths to offer with it (see "Agent messages"); answered with `proposed` (`ref`, `id`, `apps`, optional `warning`, `seenAt`) or `rejected` |
| `peers` | `self`, `peers: [Peer]` | the sessions on other hosts that agents here may write to, as the app knows them; the whole list each time, sent after `welcome` and after every change (see "Peers") |
| `restore` | `ref`, `sessions: [{id, as}]`, `dismissRest` | (since 0.12.0, `welcome.restore`; owner only) resume the chosen restorable sessions, each `as` `"terminal"` or `"detached"` (default: terminal when it ran in one and the daemon can open one); answered with `restored`; see "Restoring sessions after a reboot" |
| `restoreDismiss` | `ref`, `sessions: [id]` | (since 0.12.0, `welcome.restore`; owner only) forget restorable sessions (all when `sessions` is missing or null); answered with `restoreDismissed` |
| `shutdown` | `ref`, `force` | stop the daemon (`pvai daemon stop` and `restart`); only an owner's connection on this host (the local sockets or loopback TCP), ignored over direct access. While prompts are queued it is refused with `rejected` `queued` unless `force`. Otherwise `force` drops them (`dropped` to every app first), kept prompts are given up, the daemon answers `{"type": "shutting-down", "ref", "dropped": [{session, ref, text}], "wrappers": [version]}`, sends what is still unsent and exits |
| `ping` | | keepalive |

Daemon to app:

| type | fields | meaning |
|---|---|---|
| `report` | `ref`, `version`, `time`, `sections` | (since 0.16.0) the answer to `report`, see "Support report" |
| `welcome` | `host`, `user`, `version`, `protocol`, `assistants`, `installed`, `conversations` | answer to a good `hello`; `protocol` (since 0.15.0) the version the daemon speaks (see "Protocol version"); `installedVersion` (since 0.15.0, not to guests) only when the pvai on disk is another version than the running daemon (see "Versions and updates"); `home` (since 0.16.0, not to guests): the home directory of the daemon's user, a path `start` and `browse` take (on Windows with `/`, such as `C:/Users/ann`); omitted when it was no absolute directory at the daemon's start; an app can offer it as the folder of a new session; `installedBy` (since 0.16.1, not to guests, not on a demo host): how the pvai of the running daemon was installed, see "Versions and updates"; `host` is the short hostname; `user` (since 0.5.35) the login name the daemon runs as, which every session runs as too; `fp`, `fp2` (since 0.15.1, on a direct (TLS) connection only, to owners and guests) the daemon's Ed25519 and P-256 certificate fingerprints, written as in the pairing link and the TXT record, `fp2` left out without a P-256 identity: since they arrive over the authenticated connection (a TXT record is only a claim), an app that pinned one of them may move its pairing to the other; `assistants` what `start` can start on this host, see "Assistants"; `installed` the version of each, see "Versions and updates"; `conversations: true`: the daemon answers `conversations` and `start.resume`; `peers: true`: it takes `peers`; `forget: true`: it takes `forget`; `logout: true` (since 0.5.39): it takes `logout`; `rename: true` (since 0.5.74): it takes `rename`, an older daemon ignores the request without an answer; `tokenLogin: true`: it takes `login` with `method: "token"` and `set-token`; `effort: true` (since 0.5.82): it takes `effort`, an older daemon ignores the request without an answer; `usageReset: true` (since 0.11.0): it takes `usageReset` (see "Reset credits"); `unqueue: true` (since 0.12.1): sessions list `queue` and the daemon takes `unqueue`; `restore: true` (since 0.12.0, owner devices only): it sends `restorable` and takes `restore` and `restoreDismiss` (see "Restoring sessions after a reboot"); `upload: {maxFile, maxSession}` (since 0.5.83): it takes `upload` (see "Files"), `maxFile` and `maxSession` are the limits in bytes (524288000 and 1073741824; before 0.16.0 52428800 and 104857600); `upload.maxProposal` and `upload.maxOutbox` (since 0.6.0; since 0.16.0 524288000 and 1073741824, before 104857600 and 209715200): the limits for the files of one proposal and of all open proposals together; `proposalFiles: true` (since 0.6.0): `propose` takes `files`, proposals carry `files` and the daemon takes `download` (see "Agent messages" and "Files"); `fetch: {maxFile}` (since 0.6.2): it takes `fetch` (see "Files"), `maxFile` the largest file in bytes (524288000 since 0.16.0, before 52428800); `demo: true` (since 0.13.0): this is a demo host, see "Demo host"; `report: true` (since 0.16.0, owner devices and local apps only): it takes `report` (see "Support report"); `share: true` (since 0.7.0, owner devices, loopback, the app socket and the CLI only): it takes the `share` requests (see "Sharing a session"); `guest` (since 0.7.0, a guest's welcome only): `{session, assistant, rights, dialogs, expires, state}`, what the share allows |
| `sessions` | `sessions: [Session]` | the full list, sent after `welcome` and after every change of any session (state, queue, label, start, end); a list equal to the last one sent this way is not repeated |
| `accepted` | `ref`, `session`, `delivery` | `delivery` is `typed` (went in now) or `queued`; under a `pvai run` of 0.5.15 or later always `queued`, and `delivered` follows once Claude Code has the prompt |
| `uploaded` | `ref`, `session`, `path`, `name`, `size` | (since 0.5.83) a file is in the session's inbox: `path` absolute, `name` the stored file name; sent on the upload connection and to every app on its main connection (see "Files") |
| `wait` | `hashed`, `size` | (since 0.16.0) on a `fetch` connection while the file is hashed, every 10 s; no `ref`; to be skipped (see "Files") |
| `delivered` | `session`, `ref` | (since 0.5.15) a prompt is Claude Code's: `UserPromptSubmit` confirmed it, or for a slash command the wrapper saw it in the prompt box; `ref` the one of its `prompt`; to every app |
| `rejected` | `ref`, `session`, `reason` | to `prompt`: `unknown-session`, `empty`, `too-long` (over 32 KiB); to `start`: `bad-cwd`, `unknown-assistant`, `no-assistant` (Codex's app server or `kimi acp` is not reachable, yet), `bad-start` (the assistant refused), `not-logged-in` (no login on the host, see "Login problems"), `not-installed` (the assistant's program is not on this host, see "Assistants"), to `pair` and `pair-request` of a device that is paired already `already-paired` (since 0.12.1), `unknown-conversation` (no such `resume` id), `already-running` (since 0.15.0: Claude Code only, the conversation named by `resume`, or by `--resume`/`-r` in `args`, is running, starting or being restored; `session` names that session when known); to `restore` and `restoreDismiss` (since 0.12.0): `bad-request` (`sessions` is no list, is empty for `restore`, has more than 64 entries, an entry names no id or an `as` that is not `terminal` or `detached`), and `guest-denied`; the failures of one session are in `restored.results[].reason`; to `answer`: `unknown-session`, `no-dialog`, `bad-choice`; to `stop`: `unknown-session`, `not-detached` (not `stoppable`: a Claude Code session in a terminal, a Codex thread a `pvai codex` TUI holds; the app can offer `force` there when `killable`; `not-detached` stays what it was), and for `force` (since 0.11.0) `not-supported` (the session is not `killable`, or its process is one that is shared: Codex's app server, Kimi's `kimi acp`, the daemon itself), `gone` (the process no longer exists: no signal, and the session is dropped from `sessions`), `not-verified` (the pid exists but is not the recorded process any more, another start time or another program: no signal is sent and the session stays); to `interrupt`: `unknown-session`; to `restart`: `unknown-session`, `not-restartable`, `busy` (only from `idle` without a `draft`); to `effort`: `unknown-session`, `bad-effort` (not in the assistant's `efforts`), `not-supported` (the assistant has no `efforts`), `busy` (another effort switch is pending); to `usageReset`: `unknown-session`, `not-supported` (not a Codex session), `not-ready` (Codex's app server is not connected); to `answer`, `clearInput`, `mode`, `model`, `effort` and `restart` (also): `stale-wrapper` (since 0.5.52, the session's `pvai run` reports a version older than 0.5.44, see `Session.stale`); to `rename`: `unknown-session`, `bad-label`, `taken` (see "Renaming a session"); to `clearInput`: `unknown-session`, `not-supported` (not Claude Code, or a `pvai run` older than 0.5.30), `busy` (not `inputClearable` now); to `propose`: `empty` (no text and no files), `too-long`, `bad-target` (`to` is no target, or `from` is neither empty nor a `host` or `host/session` whose session is an id of letters, digits, `-`, `_`, `.`, `:`), `no-session` (a host alone), `ambiguous-target`, `bad-reply`, `too-many`, and since 0.6.0 `bad-file` (`files` is no array of at most 32 strings, or a path is not absolute, missing, no regular file after following links, unreadable, or its copy failed), `not-allowed` (since 0.15.0, a path of `files` is protected, see "Files"), `too-large` (a file over 500 MiB, or the files together over `welcome.upload.maxProposal`), `quota` (the open proposals together would hold more than `welcome.upload.maxOutbox`); to `download` (since 0.6.0, on its own connection, with `ref`, `proposal` and `file` as sent): `busy` (since 0.9.3: the device already has 4 downloads or fetches open), `unknown-proposal`, `unknown-file`, `bad-request` (`proposal` or `file` is missing or no string), `read-failed` (the copy cannot be opened); to `fetch` (since 0.6.2, on its own connection, with `ref` and `session` as sent, `session` `null` when it was no string), checked in this order: `busy` (since 0.9.3, as for `download`), `unknown-session` (no running session with that id), `bad-request` (a field is missing or no string, or `path` is not absolute), `not-found` (the path cannot be resolved), `not-a-file` (not a regular file after resolving links), `not-allowed` (a protected file, or outside the session's reach, see "Files"), `too-large` (over `welcome.fetch.maxFile`), `read-failed`; to `prompt` also `self-message` (its `from` is the target session itself), since 0.12.1 `already-sent` (an agent message this daemon took before: the same sender host and `proposal`, see "Agent messages") and, since 0.5.83, `bad-file` (a `files` entry is not a regular file in this session's inbox, or `files` is no array of at most 32 paths); to `upload` (since 0.5.83, on its own connection, with `ref` and `session` as sent): `unknown-session`, `bad-request` (a field is missing or of the wrong type, `sha256` is no 64 hex digits), `too-large` (`size` over `welcome.upload.maxFile`), `quota` (the session's inbox would hold more than `welcome.upload.maxSession`; since 0.16.0 only when deleting old files would not be enough, see "Making room"), `checksum`, `bad-name` (nothing is left of `name` after sanitising), `short` (the connection ended, or sent nothing for 60 s, before `size` bytes came), `write-failed` (the disk refused); to a guest's request (since 0.7.0, see "Sharing a session"), checked in this order: `expired` (the share's time is over), `ended`, `scope-moved` (the share's state), then `guest-denied` (a request or a session a guest may not use, or an answer while `dialogs` is off); to `share`: `unknown-session`, `not-listening` (direct access is off, with `text`), `bad-ttl`, `bad-request`, `not-ready` (the session has not reported its conversation yet), `too-many` (16 open invitations; on a demo host more, and with `new` the cap of sessions, and for a guest's `start` 3 live sessions), `unknown-assistant` (`new` is not `demo`, or no demo host); to `share-revoke`, `share-confirm` and `share-move`: `unknown-share`, `bad-request`, `save-failed`, and for `share-confirm` `not-scope-moved`, `unknown-session`, `not-ready`, for `share-move` `unknown-session`, `conversation-mismatch`; to `shutdown`: `queued` (prompts are waiting and `force` is not set), with `waiting: [{session, label, queued}]`; to `report` (since 0.16.0): `guest-denied` (a guest), `busy` (another report is being built) |
| `started` | `ref`, `session` | the new session's id; it shows up in `sessions` when its wrapper is up (`starting`) |
| `answered` | `ref`, `session` | the keys went in |
| `renamed` | `ref`, `session`, `label` | the session carries `label` (trimmed) now; the `sessions` list follows |
| `inputCleared` | `ref`, `session` | the keys for `clearInput` went in; `draft` and the state follow from the screen |
| `unqueued` | `ref`, `session`, `prompt`, `text` | (since 0.12.1) to `unqueue`: the prompt is out of the queue and will not be typed; `text` is its whole text, for the app to put back into its input |
| `interrupting` | `ref`, `session` | the Esc went in; the session turns `idle` when the transcript shows the interrupt, or after about 4 s anyway, then with its queue dropped (a hung session, such as one without a login). The prompt that was interrupted counts as cancelled and is never typed again; the prompt box is emptied first when Claude Code put the prompt back into it (`clearIf`, see `register`) |
| `restarting` | `ref`, `session` | the session is ending for a restart; it goes `starting`, then `idle` again with the same `id` |
| `stopping` | `ref`, `session` | the session is told to end; it leaves `sessions` when it has. Since 0.10.0 for `stop` with `force`: also `force: true`, the process is being ended in stages (see "Force stop"); the session leaves `sessions` when its process has ended |
| `projects` | `dirs: [path]` | most recently used first |
| `browse` | `path`, `dirs: [name]`, `ok` | sorted, hidden ones left out; `ok: false` when `path` cannot be read |
| `say` | `session`, `text`, `voice`, `origin` | a turn ended; `text` is what to speak; `voice` tells whether the turn counts as spoken, or its answer has a 🔊 line (see "What gets spoken"). `origin` (since 0.12.1): who sent the prompt that started the turn, so that the app can decide where to speak: the device fingerprint as given in `paired` (`fingerprint`) and in `devices.json` (a guest's too), `"owner"` for a prompt from this host's own clients (the CLI, the app socket, loopback), or `null` for a turn no app's prompt started (typed in the terminal, a hand-back or task, a Codex subagent continuation, a restored session; also a prompt of a `pvai run` wrapper too old to verify its typing, which cannot say which prompt a turn belongs to). An agent message the owner released has the origin of the app that released it. The app that sees `null` speaks as before, on every device. A guest hears its own fingerprint, `"owner"` or `null`; the fingerprint of any other device appears as `"other"`. The origin ends with the turn: it never carries over into the next one |
| `attention` | `session`, `kind`, `text`, `origin`, `held` | the session started waiting on a dialog; `held: true` (since 0.15.0, absent otherwise) only on the `stuck` of a prompt that stays in Claude Code's own queue and counts as delivered (see "Delivery"); `origin` (since 0.12.1) as for `say`, of the turn that is running (`null` when none is); `kind` as `dialog`; `text` is Claude Code's notification message (for `trust`: the folder; for `screen`: the last lines above the prompt box, or the dialog's first lines). Also `kind: "login"` (the assistant's login is gone or no longer works, for Claude Code, Codex and Kimi; see "Login problems"; `text` is a fixed sentence such as "Codex is not logged in.") and, since 0.5.18, `kind: "ended"`: a Claude Code session the app started ended within 90 s or with an error, not by `stop`; `text` is the last lines its screen showed (up to 10, such as "command not found" or "Not logged in"), or the exit status; the session leaves `sessions` as usual. Since 0.5.34 also `kind: "model"`: the assistant changed the model on its own (see "Models"); since 0.5.50 `kind: "limited"`: a Claude Code session hit its usage limit, `text` is Claude Code's message (see "Usage limit"); since 0.5.63 `kind: "stuck"`: sent when the wrapper reports that Claude Code did not act on the Return (`submitted` with `ok: false`, see `register`): for a slash or shell command (before 0.9.7; now it is typed once more and then waits like a prompt) the box was emptied and the session is idle again; for a prompt the first failure leaves it at the front of the queue behind the `undelivered` dialog (since 0.11.0, with attention `undelivered` instead of `stuck`; the `screen` dialog and `stuck` when a real dialog shows), and the second failure of the same prompt (since 0.5.80) drops it (`dropped`) and leaves the session `idle`; `text` is the first 40 characters. Since 0.10.0 also `kind: "undelivered"`: a prompt did not go in and gave up, the session waits on the `undelivered` dialog (see "Delivery"); `text` is the prompt cut to 40 bytes (with `…` appended when cut). Since 0.12.0 also `kind: "restore"` without a session (`session: null`), `count` the number of restorable sessions, sent to an owner's app after its `hello` while there are any: the app asks "resume N sessions?" (see "Restoring sessions after a reboot") |
| `history` | `session`, `entries: [Entry]` | answer to `subscribe`, oldest first; sent again, to every subscriber, when the session moves to another transcript (`/clear`): the view starts over |
| `usage` | `session`, `usage` | the session's `usage` changed (not sent for a change of `costUsd` alone) |
| `conversations` | `assistant`, `cwd`, `conversations: [Conversation]` | answer to `conversations` |
| `forgotten` | `ref`, `assistant`, `cwd`, `id` | answer to `forget`: the conversation is deleted |
| `updated` | `ref`, `installed`, `changed`, `errors` | answer to `update` |
| `install` | `ref`, `assistant`, `state`, `step`, `text`, `error` | an install's progress, to every app: `state` `running`, then `done` or `failed` (`error` why); `step` `download` (claude), `node` (only when Node has to be downloaded; before 0.16.0 always), `npm` (codex, kimi), `check`; `text` the last line of output; since 0.16.0 `running` events with a `step` also have `steps`, `stepIndex`, `expectSeconds` and, while the size is known, `percent` (see "Install progress") |
| `login` | `ref`, `assistant`, `state`, `url`, `code`, `text`, `error` | a login's progress, to every app: `state` `waiting` (show `url` and `code`; the owner signs in in a browser), `code-needed` (Claude Code: the page shows a code, send it with `login-code`), `done` or `failed` (`error`: why, also `cancelled` and `timed out`) |
| `token-set` | `ref`, `assistant` | answer to `set-token`: the token is stored (it is never sent back); `rejected` otherwise |
| `logout` | `ref`, `assistant`, `state`, `text`, `error` | a logout's progress, to every app: `state` `running`, then `done` or `failed` (`error` why, also `timed out`); `text` the last line of output |
| `model` | `ref`, `session`, `model`, `state`, `error` | a model change ended, to every app: `done` or `failed` (see "Models"); `rejected` before (`unknown-session`, `bad-model`, `not-supported`) |
| `usageReset` | `ref`, `session`, `state`, `outcome`, `error` | (since 0.11.0) a redeem ended, to every app: `done` with `outcome`, or `failed` with `error` (see "Reset credits"); `rejected` before (`unknown-session`, `not-supported`, `not-ready`) |
| `effort` | `ref`, `session`, `effort`, `state`, `error` | (since 0.5.82) an effort change ended, to every app: `done` or `failed` (see "Effort"); `rejected` before (`unknown-session`, `bad-effort`, `not-supported`, `busy`, `stale-wrapper`) |
| `mode` | `ref`, `session`, `state`, `mode`, `error` | a mode change ended, to every app: `state` `done` (`mode` the new one) or `failed` (`error`: `unavailable`, the mode is not in this session's cycle; `no change on the screen`; Kimi's own words); `rejected` before (`unknown-session`, `unknown-mode`, `not-supported`, `busy`) |
| `assistants` | `assistants`, `installed` | (since 0.5.24) `welcome.assistants` and `welcome.installed` again, to every app, when an install, a login or a logout changed them; since 0.16.0 also when the daemon, reading the versions in the background, finds one that differs from what it had (at its start, a version may arrive this way after `welcome`) |
| `proposals` | `proposals: [Proposal]` | the agent messages waiting for the owner, sent after `welcome` and after every change (see "Agent messages") |
| `restorable` | `sessions: [Restorable]` | (since 0.12.0, owner devices) the sessions a reboot ended that the owner can resume, the whole list after every change (empty when the last one left) and after `welcome` while there are any (see "Restoring sessions after a reboot") |
| `restored` | `ref`, `results: [Result]` | (since 0.12.0) answer to `restore`, once every session has been tried |
| `restoreDismissed` | `ref`, `count` | (since 0.12.0) answer to `restoreDismiss`: how many were forgotten |
| `dismissed` | `ref`, `proposal` | answer to `dismiss`; `proposal` is gone from `proposals` (also when it was unknown) |
| `dropped` | `prompts: [{session, ref, text, kept?}]` | (since 0.5.21, extended 0.5.52) prompts that will not be typed: a session ended with a queue or a prompt typed and not yet confirmed (Claude Code exited, `stop`, a restart that failed, the daemon dropped its wrapper; Codex and Kimi: the thread or session ended), or the daemon is stopping by `pvai daemon stop|restart --force`. Since 0.5.71 also a prompt typed and lost without a trace: Claude Code took a slash command (a `UserPromptSubmit` starting with `/`) instead of it, or the queue was dropped after an interrupt of a hung session; the daemon never types it again, the app may offer to resend. `ref` is the one of their `prompt`; `text` is the whole prompt (before 0.5.52 the first 80 bytes, and only on a forced stop). `kept: true` (since 0.5.52, Claude Code only) says the daemon keeps that prompt for the conversation (see "Kept prompts"); it is omitted otherwise. A prompt kept and later lost for good (24 h, `daemon stop`, `forget`, the caps) comes in a second `dropped` with the same `session` and `ref`, without `kept`. To every app. Without `--force` the daemon does not stop while any prompt is queued (`pvai` gets `rejected` with `queued` over loopback, from `{"type": "shutdown", "ref", "force"}`) |
| `shared` | `ref`, `id`, `link`, `session`, `assistant`, `label`, `dialogs`, `expires`, `warning` | (since 0.7.0) answer to `share`: the invitation (see "Sharing a session") |
| `shares` | `ref`, `shares: [Share]`, `invites: [Invite]` | (since 0.7.0) answer to `shares` |
| `share-revoked` | `ref`, `shares`, `invites` | (since 0.7.0) answer to `share-revoke`: the names of the guests removed and the ids of the invitations cancelled |
| `share-confirmed` | `ref`, `name`, `session`, `conversation` | (since 0.7.0) answer to `share-confirm` |
| `share-moved` | `ref`, `name`, `session`, `from` | (since 0.7.0) answer to `share-move` |
| `share-state` | `state`, `session` | (since 0.7.0, to a guest) its share is now `active`, `scope-moved`, `ended` or `expired` |
| `dialog-answered` | `session`, `choice`, `answeredBy` | (since 0.7.0, to every app, a guest of that session too) a dialog was answered through pvai: by the guest's device name, an owner device's name, or `owner` |
| `entry` | `session`, `entry: Entry` | one new piece of the conversation |
| `pong` | | keepalive |
| `error` | `code`, `text` | `auth` (then the daemon closes), `protocol` (since 0.15.0, with `protocol` and `min`; then the daemon closes, see "Protocol version"), `bad-message` (a line that is no JSON object with a `type`: since 0.9.3 the connection closes after 32 of them in a row, any good message resets the count; a field of a JSON type the daemon cannot read: the connection closes at once), `unknown-session` (`text` is the id), and, to the `pvai` commands on the local socket, `not-listening` (`pair-open` while direct access is off), `bad-request` (`pair-open` with a bad `port`) and `save-failed` (the device list could not be written: `pair`, `revoke`; a device that is pairing gets it too) |

## Agent messages (draft)

An agent on one host can write to a session on another host, but only
through the owner. There is no way, on any host, to type a prompt into a
session without the app: the CLI has no `pvai send` (removed; it was for
tests), and the daemon never turns anything into a prompt on its own.
Every prompt goes back to a person who typed, spoke or released it in the
app. That keeps Claude Code and Codex on subscription logins in plain
interactive use, and no agent can steer the others.

The flow:

1. The agent runs `pvai propose [--reply ID] TO [--file PATH]... [TEXT]` (or
   the text on stdin) in its session. `--file` (since 0.6.0) is repeatable,
   before or after `TO`; the CLI makes every path absolute. The text may be
   left out when there is at least one file (stdin is then read only for a
   `TEXT` of `-`; without files it is read when `TEXT` is left out, as before). `TO` is `host/session`: `host` is the target
   daemon's short hostname (`welcome.host`; `PVAI_HOST` in the environment
   overrides the machine's name, the tests use it), `session` a session id or a
   label. A host alone is no target (before this change it meant
   "whichever session the owner picks"; the app then showed it in the
   sender's tab and *Send* typed it into the sender itself): `pvai propose`
   refuses it at once ("the target needs HOST/SESSION"; `pvai peers` lists
   them) and the daemon `rejected`s it with `no-session`.
   `--reply ID` names the proposal this one answers (the id in the first
   line of the message being answered).
2. `pvai propose` hands it to its own daemon over loopback:
   `{"type": "propose", "ref", "to", "text", "from", "replyTo", "files"}`
   (`files`, since 0.6.0: absolute paths, see below), where `from` is
   `PVAI_ID` from the environment (set by `pvai run`), else `CODEX_THREAD_ID`
   (Codex sets it for the commands of a thread; the thread id is the session
   id; empty in a Kimi session, then only the host is known) and `replyTo` optional. A label
   as `session` becomes the id when exactly one session of that host has
   it (this host's own sessions, or the app's `peers` for other hosts);
   when several have it the proposal is `rejected` with
   `ambiguous-target`, so it cannot land in the wrong one; an unknown name
   stays as it is (the app may know it). The daemon answers `proposed`
   with the proposal's `id`, the `to` it resolved and `apps` (how many apps are connected now;
   connections whose `hello.client` is `pvai`, the CLI's own, do not count)
   and, since 0.5.69, optionally a `warning` (see "Peers"; the proposal is made and queued all the same)
   or `rejected` (`empty`, `too-long` over 32 KiB, `bad-target`,
   `ambiguous-target`, `no-session` (`to` is a host alone), `bad-reply`
   (`replyTo` is not a proposal id: `p` and hex digits), `too-many`, and
   for files `bad-file`, `not-allowed` (since 0.15.0), `too-large`, `quota`, see below). `TO` is a bad target unless `host` is 1 to 64 letters,
   digits, `-`, `.` or `_`, and `session`, when given, 1 to 128 bytes
   without control characters.
   The CLI prints that the message waits for the owner and returns at
   once; it never waits for an answer.
3. The daemon keeps the proposal and lists it in `proposals` to every
   connected app:
   ```json
   {"id": "p3f9a01c2", "from": "w8bb65867", "fromLabel": "phi-claude-voice",
    "to": "taifun/wd718313b", "text": "...", "replyTo": "p77aa0b1e", "at": 1793300000,
    "files": [{"id": "f1", "name": "report.pdf", "size": 48213, "sha256": "<64 hex digits>",
               "source": "/home/u/work/report.pdf"}]}
   ```
   `files` (since 0.6.0) is always there, `[]` for a proposal without files
   (an older daemon omits it: the app treats a missing `files` as empty).
   The ids are `f1`, `f2`, ... in the order given; `name` is the sanitised
   base name (the rules of the inbox, see "Files"), `source` the absolute
   path the agent named.
   `replyTo` (since 0.5.19) is the proposal it answers, else `null`: the
   app can show a message under the one it answers, and see which got no
   answer.
   `fromLabel` is the sender session's label, empty when the daemon does
   not know `from`. At most 16 open proposals per daemon
   (then `too-many`), 10 a minute per sender session (all senders without
   `from` share one budget) and, since 0.16.0, 10 a minute per connection,
   whatever `from` says, each kept for 24 hours. They live in memory only: a restart of
   the daemon drops them.
4. The app shows the proposal to the owner, in the target session's tab
   when it knows the host and the session, else in the sender's tab:
   sender, target and the full text, with *Send*, *Edit* and *Drop*.
   There is no "always allow": each message is released by hand (click,
   or the spoken "senden").
5. On *Send* the app sends a normal `prompt` to the target host, with
   `from: "M4/w8bb65867"` (sender host and session), `fromLabel` (the
   proposal's, which only the sender's daemon knows), and since 0.5.19
   `proposal` (its id) and `replyTo` (the proposal's). The target daemon
   types this first line before the text, so the receiving agent knows
   which message it is, who wrote, what it answers and how to answer it:
   ```
   [Message p3f9a01c2 from M4/w8bb65867 (phi-claude-voice), answering p77aa0b1e, released by the owner. Answer with: pvai propose --reply p3f9a01c2 M4/w8bb65867 "..."]
   ```
   A sender that has no session part in `from` (a bare host: the proposal
   had no `from`) cannot be answered, so the line has no "Answer with":
   `[Message p3f9a01c2 from M4, released by the owner. It cannot be answered: the sender is not a session.]`
   A `from` that is not of that form (see `bad-target`) is not printed: the
   line says `from an unknown sender` and has no "Answer with". `fromLabel`
   loses `[ ] ( ) " $`, the backtick and the backslash. In the
   text below that line, a line that starts (after spaces) with `[Message ` or
   `🎙` gets `> ` in front (since 0.15.0), so it passes for neither a header nor
   a spoken prompt.
   (and a `prompt` whose `from` is this very host and target session is
   `rejected` with `self-message`: nothing is ever typed into the session
   that wrote it).
   Without `proposal` the id and `--reply` are left out, without
   `replyTo` the "answering" part (as before 0.5.19).
   Control characters in `from` and `fromLabel` are dropped, `from` is cut
   to 128 bytes and `fromLabel` to 64; without `fromLabel` the parentheses
   are left out. The line counts toward nothing: the 32 KiB limit is on
   `text` alone.
   Then the app sends `dismiss` to the sender's daemon. *Drop* sends only
   `dismiss`.
   Since 0.12.1 the target daemon takes each message once: a
   `prompt` with the sender host (the part of `from` before `/`) and
   `proposal` of one it already took (the last 1024 are remembered) is
   `rejected` with `already-sent` and typed nowhere. Two apps can release
   the same message before either one's `dismiss` reaches the sender; the
   second one learns from this that it went in, and dismisses it too.
   Since 0.15.1 a message the session loses before it went in (`dropped`, for
   example the app's Esc on a hung session) is forgotten again, so that it can
   be released once more.
   Since 0.16.0 `already-sent` is answered before the session is looked up,
   so a message that went into a session that has ended since is
   `already-sent` and not `unknown-session`; one a session still held
   undelivered when it ended is forgotten again, unless the daemon keeps it
   for the conversation (see "Kept prompts"), then once it is dropped for
   good.

**Files with a proposal (since 0.6.0, `welcome.proposalFiles`).** An agent
can offer files: `pvai propose` sends `files`, an array of absolute paths.
Before it keeps the proposal the daemon checks everything and refuses the
whole proposal otherwise: at most 32 files; each a regular file after
following links and readable (`bad-file` for a missing, non-regular or
unreadable one, or `files` not an array of strings); each at most 500 MiB
and all of the proposal at most `welcome.upload.maxProposal` (500 MiB):
`too-large`; the files of all open proposals together at most
`welcome.upload.maxOutbox` (1 GiB): `quota` (before 0.16.0 the limits were 50,
100 and 200 MiB). It then copies each file in
chunks into
`~/.cache/pvai/outbox/PROPOSALID/NN-NAME` (directories 0700, files 0600;
`NN` the position from 01, `NAME` the sanitised base name, `file` when
nothing is left of it) and computes the SHA-256 while copying. If a copy
fails the whole directory is removed and the proposal is `rejected` with
`bad-file` (`too-large` when a file grew past the limit meanwhile). The copy
is what is offered: a change to the original after the propose changes
nothing. Since 0.9.3 the copying (up to 500 MiB read, written and hashed) runs
in a helper process and the daemon goes on serving its other connections; the
`proposed` (or `rejected`) answer comes when the copies are done. Until then
the files count against the limits above and the proposal counts for `too-many`,
but it is not yet in the proposal list. Since 0.15.0 a protected file (the list under "Files", as for `fetch`;
links resolved) is refused with `not-allowed`: keys, credentials and browser
profiles are never attached. Any other file the agent can read is a file the
owner may be shown, which is why the app shows each file's `source`
prominently and nothing leaves the sender's host before the owner releases
it.

The app gets a file from the sender's daemon by a download connection (see
"Files"). The outbox directory of a proposal is deleted on `dismiss` (*Send*
or *Drop*), when the proposal expires after 24 hours, and when its propose
is rejected; the daemon empties the whole outbox when it starts (proposals
live in memory only) and its hourly pass removes outbox directories that
belong to no open proposal (and have not been touched for a minute). Since
0.9.3 a directory that goes (a dismissed or expired proposal, an ended
session's inbox) is renamed away at once and removed by a helper process, so
a large one does not hold up the daemon; the hourly pass runs in one too.

**Release with files (app side).** On *Send* the app, for each file of the
proposal: downloads it from the sender's daemon (download connection),
uploads the bytes to the target session's daemon on an upload connection
(`uploaded.path`), and then sends the normal `prompt` to the target with
`files` (the uploaded paths), `from`, `fromLabel`, `proposal` and
`replyTo`, and last `dismiss` to the sender's daemon. If a download or
upload fails the app sends no `prompt` and no `dismiss`; the proposal stays
(and the owner can try again). The target daemon types the `[Message ...]`
line first, then the text, then the paths as for any prompt with files
(see "Files"); a prompt with `from` and files but no text is the
`[Message ...]` line, a blank line and the paths, so it never starts with a
path. The card shows each file's name, size, a thumbnail for pictures and
its `source` path.

Answers go the same way, as a new proposal from the other side. Nothing
here waits or blocks: a proposal the owner never releases simply expires.

`pvai propose` is no lock: any process of the same user can read the
token and talk to the daemon. The rule is that pvai offers no path from
an agent to a prompt; it is not a sandbox around the agent.

## Peers

An agent can only propose to a session it knows of, and a daemon knows
only its own host. So the app tells each daemon the sessions on the other
hosts:

```json
{"type": "peers", "self": "taifun", "peers": [
  {"host": "M4", "session": "w97dde1bd", "label": "Projekte", "assistant": "claude",
   "state": "idle", "cwd": "/Users/m/Projekte"},
  {"host": "M4", "session": "w290e2a02", "label": "Docs", "offline": true, "seenAt": 1762330000}]}
```

`self` is the app's name for the receiving host (optional; else the
daemon's `welcome.host`). `host` is the name an agent puts into `pvai
propose`, so the app must resolve it later; `session` the id (may be
empty: the host as a whole). `label`, `assistant`, `state` and `cwd` are
optional. The receiving host's own sessions belong not in the list (the
daemon knows them). Each `peers` replaces the last; the daemon keeps it in
memory only, after the app disconnects too, and gives it to no other app.
At most 256 entries; an entry whose `host` is no good target host (see
"Agent messages") is dropped, strings are cut (`label` 64, `assistant`
and `state` 16, `cwd` 512 bytes).

Since 0.5.69 a Peer may also carry `offline` (boolean: the app knows the
host but cannot reach it now) and `seenAt` (number, Unix time the app last
reached it). Both are optional, kept as given and passed on in `peerList`;
a value of the wrong type is dropped. A host is offline when all its
entries are.

`proposed.warning` (since 0.5.69, absent when there is none) tells the
agent what the last `peers` says about a target on another host; never for
this host's own sessions, for a host not in the list, or before any list
came. The proposal is created and queued as without it; the app decides at
release. Values: `host-offline` (the host is in the list and all its
entries are offline; `proposed.seenAt` is the latest `seenAt` of them, if
any) and `unknown-session` (the host is online in the list, the target names
a session and it is neither an id nor a label there). `pvai propose` prints
it as a sentence and still exits 0; the daemon log line carries it too.

What to share is the app's choice: a host the owner does not trust with
the list of the others gets none, or only host names without `cwd`.

`pvai peers` (loopback only, `{"type": "listPeers"}`, answered with
`peerList`: `self`, `local`, `peers`, `at`) prints this host's sessions and
then the list, each line starting with the target for `pvai propose`
(an offline entry ends with `(offline, last seen 12 min ago)`, or `(offline)`
without `seenAt`; ages go in min, then h from 1 hour, days from 2 days):

```
this host (taifun):
  taifun/wb4c7dc28  claude  busy  "phi-claude-voice"  /root/projects  (this session)
other hosts (from the app, 2 min ago):
  M4/w97dde1bd  claude  idle  "Projekte"  /Users/m/Projekte
  M4/w290e2a02  "Docs"  (offline, last seen 12 min ago)
write to one with: pvai propose HOST/SESSION "TEXT" (a label works instead of the id when only one session has it)
```

The context every session gets (the SessionStart hook, Codex's developer
instructions) mentions `pvai peers` and `pvai propose`, so an agent told
"ask M4" knows what to do.

## Codex sessions

On a host with Codex (`codex` on the PATH or in `~/.local/bin`) the daemon
connects to Codex's shared app server (its per-user daemon, which `pvai`
starts with `codex app-server daemon start` when it does not run) and
shows its threads as sessions with `assistant: "codex"`: the ones `start`
made and those of Codex TUIs on the host. The app sees the same messages as
for Claude Code; the differences:

- `state` comes from the thread: `busy` while a turn runs, `waiting` while
  Codex waits for an approval (`dialog: "permission"`: a command, a file
  change, more permissions) or an answer (`"question"`: a question of the
  model, an MCP server's form). Never `starting`; `draft` is always
  `false`.
- `prompt` starts a turn; while one runs, prompts are queued as for Claude.
  Slash commands are Claude Code's: Codex gets them as plain text.
- A failed turn is never silent: a turn/completed with an error (or status
  `failed`), an `error` notification that is not a retry (`willRetry:
  false`; the retries, "Reconnecting... 2/5", are skipped), and a
  turn/start that the app server refuses all end the turn the same way:
  a `text` entry `Codex: <the message>` in the history (for a refused
  turn/start also the `prompt` entry, which never became a turn), `say`
  with the same text, the session idle again with the next queued prompt
  going on. When `error` and turn/completed report the same turn it is one
  entry and one `say`. Codex sends no turn/completed after a final `error`
  of some failures (checked with codex 0.166 and no login: retries, then
  one `error` with `willRetry: false` and the thread's status
  `systemError`), so the `error` ends the turn. A refused `thread/start`
  (no session exists to show it in) is `rejected` with `bad-start` and in the
  daemon's log. A model the account may not use ("The 'gpt-6.1-sol' model
  is not supported when using Codex with a ChatGPT account.") is such an
  ordinary error, not a login problem. A login problem is told apart by
  `codexErrorInfo` (`unauthorized`, or a variant with `httpStatusCode: 401`
  such as `httpConnectionFailed`), else "401 Unauthorized" in the message;
  its entry and `say` read `Codex is not logged in.` and it also sends the
  `login` attention (see "Login problems").
- `interrupt` interrupts the running turn (an open approval is refused
  first).
- Subagents in the history (since 0.12.1). A `collabAgentToolCall`
  item shows as Claude Code's Agent tool does: `spawnAgent` as a `tool`
  entry with tool `Agent` and the task (`prompt`) as `text`; a call whose
  `agentsStates` holds the answer of a subagent that completed or failed
  (`wait`, `closeAgent`, ...) as a `tool` entry `Agent` with the call's name
  (unless it is the `spawnAgent`), then a `result` entry `Agent` with those
  answers, separated by a blank line.
- Subagent results (since 0.12.0). Codex puts a finished subagent's
  result into its parent's context but starts no turn for it, so the
  daemon does. A subagent counts when the parent's `spawnAgent`
  item (`collabAgentToolCall`, `receiverThreadIds`) names it, its
  `thread/started` (with `parentThreadId`) arrives while the daemon runs,
  it becomes active again, or a periodic rescan other than the first after
  a (re)connect finds it new (Codex v2 children come in no `thread/started`;
  one found already finished counts as finished). Children found by the
  first scan after a daemon or app-server restart are never waited for. When such a subagent finishes (its status
  leaves `active`, its turn completes, or it closes) while the parent has
  no turn running or starting, the daemon starts ONE turn on the parent
  with the input `[pvai] Subagent <name> finished. Its result is in your
  context; continue with it.` (several finished subagents, `Subagents A, B
  finished. Their results are in your context; continue with them.`; the
  name is `agentNickname`, else the thread id). It waits while the parent
  shows a dialog (an approval, a question, an async question card), has a
  `draft` or a queued prompt, and goes out when that is over; it never
  interrupts or steers a running turn. A subagent that finishes while the
  parent has a turn running is consumed by that turn and starts nothing
  later; so are finished ones when any other turn (the owner's prompt)
  starts first, and when a turn ends interrupted or failed. The
  continuation's own end starts nothing; only subagents it spawns itself
  and that finish later count. The turn is an ordinary one for the apps
  (`busy`, entries, `say`); its `prompt` entry carries `from: "pvai"`
  (the app may show it as pvai's, not the owner's) and its text is
  treated as a machine prompt: it does not change whether the owner's
  last prompt counts as spoken.
- Questions of the model reach the owner as `question` dialogs with the
  same `dialogInfo.questions` as Claude Code's (see "Claude Code's
  questions": `question`, `header`, `multiSelect` always `false`, `options`
  `[{label, description}]`, and `current`), plus Codex's own `id` (the key
  of its answer), `isOther` (free text is allowed) and `isSecret`. Two kinds:
  - A blocking `item/tool/requestUserInput`: the thread is `waiting`. The
    owner answers one question at a time: `option:<n>` picks the n-th
    option (from 1) and moves `current` on; `text:<words>` (up to 2000
    bytes) is an own answer, `not-supported` when the question has options
    and no `isOther`; `allow` takes the first option of every question not
    answered yet, `deny` refuses and ends the turn. After the last
    question the answers go to Codex together, keyed by question id.
    A number out of range is `bad-choice`.
  - An async question (the model's `request_user_input_async`, which Codex
    answers itself at once; clients only see an `agentMessage` item with
    `delivery: "async"` and `questions: [{title, options: [string]}]`):
    Codex does not wait, so the `state` stays `busy` or `idle`, but the
    session shows a `question` dialog whose `dialogInfo` has `"async": true`
    (free text is always allowed) and an `attention` of kind `question` is
    sent. `option:<n>`, `text:<words>` or `allow` (the first option) answer
    the current question; after the last, the answers go to the thread as an
    ordinary prompt (queued while a turn runs), one line per question:
    `Answer to your question "<question>": <label or text>`. `deny` only
    closes the card. A new async question replaces an open one; the end of a
    turn does not close it; a new prompt from the owner does.
- `answer`: `allow` accepts the approval (for a question: the first option
  of each); `deny` refuses it and ends the turn. Codex may ask for several
  approvals at once: the first is the session's dialog, the others wait
  behind it (at most 16) and come up one at a time as each is answered, a
  new `attention` for each; one that the app server resolves meanwhile
  (`serverRequest/resolved`) drops out. `deny` also refuses the waiting
  ones, as it ends the turn. A server request of a kind pvai does not
  handle is answered with the JSON-RPC error `-32601`.
- `stop` on a thread this daemon started (`detached: true`) archives it,
  which unloads it from the app server; `codex resume` no longer lists it,
  but it is kept: `conversations` lists it and `start.resume` unarchives
  it. On another client's thread that no `pvai codex` TUI holds
  (`stoppable: true`, `detached: false`) it only lets go: the daemon
  unsubscribes, the thread leaves `sessions` and is not taken on again
  while it stays loaded (a TUI without pvai or the Codex app may still
  have it open and goes on); it stays in `codex resume`. On a thread a
  `pvai codex` TUI holds it is `rejected` with `not-detached`.
- After the app server restarts, the daemon takes on what it reports as
  loaded (`thread/loaded/list`); a thread that another client loads again
  shows up again. TUI threads are not `detached`. Since 0.6.0 the threads
  the daemon started (`start`, `start.resume`) stay `detached` across daemon
  restarts and crashes: their ids are kept in `~/.config/pvai/codex-threads.json`
  until the thread is stopped, archived or deleted, or no longer loaded in
  the app server (then `start.resume` makes it detached again), so `stop`
  still archives them. A thread the app server holds that the daemon did
  not start (a plain `codex`, a `pvai codex` TUI) stays not `detached`.
- When a TUI started with `pvai codex` ends, its threads leave `sessions`:
  the daemon unsubscribes them (which unloads them unless another client
  holds them) and does not take them on again while they stay loaded. A
  TUI's threads are the one `codex resume <id>` named and every thread the
  daemon takes on while that TUI is the only `pvai codex` running in the
  thread's folder; with two TUIs in one folder, new threads belong to
  neither. Detached threads never leave this way. Threads of a plain
  `codex` (without pvai) stay loaded and stay sessions until `stop` or the
  app server unloads them.
- `usage`: `model`, `context` from Codex's token count of the last request
  (`tokens` its total, `size` the model's context window; for a thread that
  ran before the daemon saw it, the last count in its rollout file; `0` and
  `null` before the first turn), `fiveHour`/`sevenDay` from the account's rate
  limits (the app server's windows go by `windowDurationMins`: 300 is
  `fiveHour`, 10080 `sevenDay`; a window of another or no length takes the
  slot of its position, `primary` the five-hour one, `secondary` the
  seven-day one, when the length left it free), `resets` the account's
  rate-limit reset credits (see "Reset credits"), `costUsd` always `null`, no `cache`, `version` the app server's (from its
  user agent). The app server updates itself, apart from the `codex` CLI
  that `update` updates, so its version can differ from
  `installed.codex` either way: compare versions, not strings, before
  calling a session out of date.
- Entries: `prompt`, `text` (commentary and the final answer), `tool`
  (`shell` with the command, `edit` with the paths, `web_search`, MCP tools
  as `server.tool`), `result` (command output, failed edits and tools),
  `interrupted`, `command` (`/compact` for a context compaction).
- Slash commands are Codex TUI features and reach a thread as plain text,
  except a prompt that is exactly `/compact`: it compacts the thread
  (`thread/compact/start`) and runs as a turn.
- Spoken turns: threads `pvai` starts get the 🔊 convention as developer
  instructions. TUI threads do not; their `say` falls back to the first
  sentence.
- A plain `codex` TUI runs its threads in the shared app server only when
  its version matches the server's (the server updates itself); otherwise
  it runs them in its own process and the daemon does not see them.
  `pvai codex [ARGS...]` (or `pvai run -- codex ...`) starts the TUI as
  `codex --remote unix:// -C "$PWD" ...`, which always uses the shared
  server, and starts the server and the daemon first when they do not run.
  It runs the TUI as its child and stays connected to the daemon with
  `{"type": "attach", "assistant": "codex", "cwd", "resume", "pid"}`
  (local only, nothing is answered) until the TUI ends.
  A TUI thread shows up with its first prompt (within about 15 s); prompts
  from the app go into it like the owner's.

## Force stop

Since 0.10.0. `stop` ends what the daemon started and lets go of what
nobody holds; a session in a terminal is the owner's (`not-detached`). With
`force` the app can end it anyway, and end a hung one:

```json
{"type": "stop", "ref": 7, "session": "w1a2b3c4d", "force": true}
{"type": "stopping", "ref": 7, "session": "w1a2b3c4d", "force": true}
{"type": "rejected", "ref": 7, "session": "w1a2b3c4d", "reason": "not-verified"}
```

Only for paired owner devices and local clients (a guest gets
`guest-denied`). The request has no pid and a `pid` in it is ignored: the
daemon acts on the process it recorded for the session, and only where
`killable` is `true`:

- Claude Code (under `pvai run` in a terminal, or started by the daemon):
  the wrapper gets `{"type": "terminate"}` first, as for a `stop` of a
  detached session, and the owner sees the session end in the terminal. If
  the wrapper still lives 3 s later it gets SIGTERM; 3 s after that SIGKILL,
  and so does its Claude Code child (a direct child of the wrapper that runs
  `claude`, or `node` running Claude Code's `cli.js`).
- Codex TUI under `pvai codex`: only that TUI process: SIGTERM at once,
  SIGKILL after 3 s if it is still there. The thread in the app server is
  released as when the TUI ends by itself. Never Codex's shared app server.
- Detached Codex threads, Kimi (its one `kimi acp` serves every session) and
  anything without a known process: `rejected` with `not-supported`. A pid
  that is 1 or lower, the daemon's own, or a shared process is refused the
  same way.

Before every signal the daemon checks that the pid still is the recorded
process: it has the start time noted when the session registered, attached
or was started (Linux: field 22 of `/proc/PID/stat`; macOS: the start time
from `proc_pidinfo`), and runs the expected program (the wrapper: the
daemon's own executable or one named `pvai`/`pvaiw`; the agent: `claude`,
`codex` or the configured program, or `node` running the package's script).
A pid that does not exist any more is `gone`; a pid that is another process
is `not-verified`, and nothing is signalled. A wrapper whose pid is not a
pvai wrapper at `register` is simply not `killable`. Every step goes to the
daemon's log with the device's name. The records are in memory only; a
daemon restart takes them again from the wrappers' `register`.

On Windows the start time is the process's creation time (`GetProcessTimes`),
the program is compared without case and without `.exe` (`pvai.exe`,
`pvaiw.exe`, `claude.exe`, `codex.exe`, `node.exe` running the package), and
there are no signals: the steps stay the same (`terminate` to the wrapper,
then 3 s later and 3 s after that), but each one ends the process
(`TerminateProcess`, through a handle on which the start time and program
were checked just before). Ending a wrapper ends its Claude Code child with it.
The log still names the steps SIGTERM and SIGKILL.

## Kimi sessions

Since 0.5.16. The daemon starts one `kimi acp` (Kimi Code's Agent Client
Protocol server, stdio) when `kimi` is installed and speaks to it for all
Kimi sessions; if it ends, its sessions end and it is started again.
When it ends before it has answered `initialize`, the daemon's log carries
the line it wrote about that error, and (since 0.16.0) `start`'s `rejected`
with `no-assistant` carries it as `text` (one line, at most 300 bytes;
absent when it wrote nothing).
Every Kimi session is the daemon's (`detached`, `stoppable`; `stop` closes
it in Kimi, where `conversations` still finds it). Sessions a `kimi` TUI
has open are Kimi's own and are not shown (Kimi locks them).

- `start` with `assistant: "kimi"` is `session/new` in `cwd`; `args` only
  `-m`/`--model <model>` (a value of `welcome.assistants[].models`). Without
  a login it is `rejected` with `not-logged-in`, and `loggedIn` turns
  `false`.
- A prompt is `session/prompt`; the first of a session carries the 🔊
  convention as embedded context (not part of the conversation Kimi keeps).
  The turn ends with Kimi's answer to it: `say` with the 🔊 line as usual;
  a cancelled turn is an `interrupted` entry. An entry of a replayed
  history has the stamp Kimi gave its update as `time`, or an empty `time`
  when Kimi gave none (live entries are stamped with the moment they came). A prompt that fails because
  the login is gone gets a text entry saying so, `attention` with `kind:
  "login"` (once per incident, see "Login problems") and `say`.
- Dialogs: Kimi's `session/request_permission`. A tool's approval is
  `permission` (`dialogInfo.tool` `shell`, `edit`, `read`, `search`,
  `fetch`, ... from the tool's kind, `text` the command or path, `message`
  Kimi's title for it); a question Kimi asks (its AskUserQuestion, bridged
  as a permission request) is `question` (`text` the question).
  `dialogInfo.options` lists Kimi's choices, in its order:
  `[{"id": "approve_once", "name": "Approve", "kind": "allow_once"},
  {"id": "approve_always", "name": "...", "kind": "allow_always"},
  {"id": "reject", "name": "Reject", "kind": "reject_once"}]` (a question's
  ids are `q1_opt_<i>` and `q1_skip`). `answer` takes `allow` (the first
  allow option), `deny` (the first reject option), `always` (the
  allow_always option: Kimi asks no more for that kind of call in this
  session) or `option:<id>` for any of them. `interrupt` cancels the
  dialog and the turn.
- `usage`: `model` the model's name, `context` from Kimi's `usage_update`
  after each turn (`tokens` the context used, `size` the model's window),
  `version` Kimi Code's; `fiveHour`, `sevenDay`, `costUsd` stay `null`
  (ACP has no limits or cost), there is no `cache`.
- `update` leaves Kimi alone (installed with npm): it is never in
  `changed` or `errors`.

## Assistants

`welcome.assistants` lists what `start` can start on this host, in the
order the app should offer them:

```json
[{"name": "claude", "title": "Claude Code", "models": ["opus", "sonnet", "haiku", "fable"], "installed": true},
 {"name": "codex", "title": "Codex", "models": ["<a Codex model>", "..."], "installed": true},
 {"name": "kimi", "title": "Kimi Code", "models": ["<a Kimi model>"], "installed": true, "loggedIn": false}]
```

Since 0.5.82 an assistant that has an effort setting also lists
`efforts`, the levels `effort` takes (see "Effort"; Claude Code
`["low", "medium", "high", "xhigh", "max"]`, Codex `["minimal", "low",
"medium", "high", "xhigh"]`); Kimi has none and omits the field.

`name` is what `start.assistant`, `conversations.assistant` and
`Session.assistant` carry; `title` is for people; `models` are the values
`start` takes as `args: ["--model", m]` (Claude Code's aliases; Codex's
non-hidden models from its app server, empty until it answered; Kimi's
values of its `model` option, empty until a session started). The app
knows no assistant by name: a new one shows up here and works without a
change to the app. `installed` (since 0.5.18): whether `start` can start it, its program
being on this host. Since 0.5.24 every assistant is listed, installed or
not (before, Codex and Kimi only when installed); see "Install and login". `start` of one
that is not is `rejected` with `not-installed`. `loggedIn` (Kimi since 0.5.16,
all since 0.5.24):
`true` or `false` once the assistant said, `null` before; `false` means
the owner has to log in (`login`, see "Install and login"; `start` is then
`rejected` with `not-logged-in`, see "Login problems").

`account` (every entry; string or `null`; always sent): the account's name,
read again like `loggedIn` (after the versions, every install, login and
logout, and when Codex says `account/updated`). Only a name, never a
token. Claude Code: the `email` of `claude auth status --json`; `null`
while a token is in effect (the stored fallback token or a
`CLAUDE_CODE_OAUTH_TOKEN` in the environment) since the status has none
then. Codex: `account/read` of its app server, the `email` of a ChatGPT
login; `null` for an API key (it has no name), without a login, or while the
app server does not answer. Kimi: always `null` (ACP says none). The Codex
app server keeps the account in memory and does not reliably take over a
login made by another process (the `codex` CLI), so since 0.6.1 Codex
logs in and out through the app server itself (see "Install and login"):
the account the app reads is the one the server holds, and the server is
not restarted for an account change.

### Login problems

Since the daemon cannot see a dead login in `loggedIn` alone, every
assistant also reports it as an `attention` of kind `login` (`text` a fixed
sentence) and a `start` refuses what it knows is not logged in:

- `attention` `login` once per incident per session: not again until a turn
  worked (Claude Code: an assistant reply in the transcript, Codex and Kimi:
  a turn that ended without error), the footer stopped saying so, or a login
  (also a `set-token`) went through on this host.
- Claude Code: from the transcript, an assistant line with
  `isApiErrorMessage: true` and `error: "authentication_failed"` (since 0.11.0
  `error` alone is enough; or
  `apiError` `authentication_failed`/`authentication_error`, or
  `apiErrorStatus: 401`) written in the last ten minutes; since 0.5.80 a
  numeric `apiErrorStatus` other than 401 (a Cloudflare 403 block page) is
  none, whatever `error` says; only these fields
  count, never what the text says, so an answer that quotes "Please run
  /login" is none. From the screen: the footer, the rows under the prompt
  box's bottom rule, says `Not logged in · Run /login`; the wrapper reports
  it as `login: true` in its `screen` message (added field; the
  conversation above the box is never read, so the same words in an answer
  do not count). This is how an expired or revoked token is noticed:
  `claude auth status --json` says `loggedIn: true` for any
  `CLAUDE_CODE_OAUTH_TOKEN`, even a made-up one.
  The `screen` message also carries `working` (added field):
  `true` while a status line such as `✻ Compacting conversation… (3s)`
  stands above a free prompt box, or (since 0.11.0) while the footer
  under the box says "esc to interrupt". A wrapper that does not send it never
  lets the daemon give up a silent slash command.
  The `StopFailure` hook with `error: "authentication_failed"` counts the
  same (the daemon logs `login problem: ...` for every report, also one it
  does not send again). The turn that failed on it ends at once (`idle`) and
  its prompt is kept in memory, never typed again by itself: when a login
  (or a `set-token`) goes through on this host and the session is `idle`, the
  prompt comes back as the `undelivered` dialog with `dialogInfo.reason`
  `login` (see "Delivery"), at the front of `queued`; `answer` `send` types it
  without the check, `deny` gives it up. A session that is busy by then
  reports the prompt as `dropped` instead. Slash commands are not kept.
- Codex: as above, from `codexErrorInfo` of a failed turn or a refused
  turn/start.
- Kimi: Kimi's authentication-required error to a prompt, as before.
- `start` is `rejected` with `not-logged-in` when the daemon's cached
  `loggedIn` for that assistant is `false`: Codex from `codex login status`,
  Claude Code from the cached `claude auth status` decision, only while no
  token takes over (the stored fallback is not active, there is no stored
  token file and no `CLAUDE_CODE_OAUTH_TOKEN` in the daemon's environment);
  no status run happens before a start (on a Mac with a damaged Keychain
  that call prompts). With `loggedIn` `null` it starts as before. Kimi
  answers it when Kimi itself says so on `session/new`.

## Ended conversations

The app can go back to a conversation whose session has ended (the tab was
closed, the host restarted):

1. `{"type": "conversations", "assistant": "claude", "cwd": "/root/projects/x"}`
   is answered with
   `{"type": "conversations", "assistant", "cwd", "conversations": [Conversation]}`,
   `assistant` and `cwd` echoed; newest first, at most 20:
   ```json
   {"id": "4f3b744c-...", "title": "the first prompt, about 80 characters", "at": 1793300000}
   ```
   `at` is the last activity (Unix time). An unknown or not installed
   assistant, or a `cwd` that is not absolute, gets an empty list. Right
   after a daemon restart a running Claude Code session can still show up
   here: the daemon learns its session id with its next hook.
   - Claude Code: the transcripts in `~/.claude/projects/<cwd with every
     character but ASCII letters and digits as ->/*.jsonl` (one `-` per UTF-16
     code unit; past 200 of them cut there and followed by `-` and a hash, as
     Claude Code does); `id` is the
     session id, `title` the first prompt the owner wrote (without a
     leading 🎙; transcripts with none, such as only a `/model`, are left
     out). Sessions that run now are left out.
   - Codex: the app server's threads with that `cwd`, archived ones
     included (`stop` puts them there); `title` the thread's name, else its
     first prompt. Loaded threads (live sessions) and subagents' threads
     are left out.
   - Kimi: its `session/list` for that `cwd` (title and `updatedAt` as
     Kimi keeps them); running sessions are left out.
2. `start` with `resume: "<id>"` (and `assistant`, `cwd`) goes on with it:
   Claude Code as `claude --resume <id>` plus `args` (a detached session
   that reads the transcript), Codex by unarchiving and resuming the
   thread (a detached session; a thread that is still loaded only becomes
   `detached`), Kimi with `session/load` (a detached session; Kimi plays
   the history back, its text only). An id that is not there is
   `rejected` with `unknown-conversation`. Claude Code (since 0.15.0): while
   the conversation runs, starts or is being restored, `start` is `rejected`
   with `already-running` (`session`: that session, when known), except with
   `--fork-session` in `args`. The same holds for a conversation named in
   `args` (`--resume <id>`, `-r <id>`, `--resume=<id>`); `--continue`, `-c`
   and `--resume` without an id are not checked.
3. `{"type": "forget", "ref", "assistant", "cwd", "id"}` deletes an ended
   conversation for good (since 0.5.31, `welcome.forget: true`), answered
   with `{"type": "forgotten", "ref", "assistant", "cwd", "id"}`; the app
   asks the owner first, nothing brings it back. Claude Code: the
   transcript `<id>.jsonl` and the folder beside it with the same name
   (subagents' transcripts, tool results). `rejected` (with `assistant`,
   `cwd`, `id` echoed): `unknown-conversation` (no such id there),
   `running` (a session goes on with it now), `not-supported` (Codex and
   Kimi, for now), `unknown-assistant`, `bad-cwd`, `failed` (the file
   could not be removed).

## Restoring sessions after a reboot

Since 0.12.0 (`welcome.restore: true`). A host reboot ends every session
on it. The daemon remembers what ran, and when it starts after a reboot it offers
those sessions to the owner's apps; nothing is ever resumed without the owner's
answer.

**What the daemon keeps.** `restore.json` in the config directory
(`~/.config/pvai`, written atomically on every change of the session list):
the host's boot identity (Linux `/proc/sys/kernel/random/boot_id`, macOS
`kern.boottime`, Windows the boot count `PrefetchParameters\BootId` with the time of the sign-in, so that a sign-out, also the
one of a shutdown with Fast Startup, counts as a reboot) and one record per running session
of pvai's own (a Codex thread that another client runs is not one):

```json
{"id": "w1a2b3c4d", "assistant": "claude", "cwd": "/root/projects/x", "label": "phi-core",
 "conversation": "4f3b744c-...", "ran": "terminal", "terminal": "konsole",
 "args": ["--model", "opus"], "since": 1793300000, "restored": false}
```

`conversation` is what `start.resume` takes (Claude Code's session id, the Codex thread id, the Kimi session id; for
a session a restore started it is the conversation it was resumed with until its first hook names one); `ran` is
`detached`, `terminal` (`pvai run`) or `tui` (`pvai codex`); `terminal` the program a terminal session ran in,
from the wrapper's `register`/`attach`: konsole, gnome-terminal, xfce4-terminal, xterm, kitty, alacritty, wezterm, foot,
ghostty, apple-terminal, iterm2, windows-terminal, conhost, vscode, or empty. The wrapper finds it from
`KONSOLE_VERSION`, `GNOME_TERMINAL_SERVICE`, `WT_SESSION`, `KITTY_WINDOW_ID`, `ALACRITTY_*`, `WEZTERM_*`,
`ITERM_SESSION_ID`, macOS `__CFBundleIdentifier` and `TERM_PROGRAM`, else the names of its parent processes. `args`
are the arguments carried over (see `register`; for Codex and Kimi `--model`). A session that ends normally leaves the
list: `stop`, `force` stop, Claude Code exiting by itself. One that ends without a word, or because the wrapper got a
signal (a reboot does that), stays for 2 minutes (and goes then; it is only there for a daemon that is not running to
prune it).

**Reboot or restart.** On start the daemon compares the stored boot identity with the host's. The same boot is a daemon
restart: the records wait 2 minutes for their wrappers to register again (terminal and detached wrappers survive a
daemon restart and do), those that do not come back are dropped, and **nothing is offered**. A different identity is a reboot: every
record that has a conversation (a Claude Code transcript that is still there, a folder that still exists) becomes
*restorable*, the list starts empty on the new boot. The restorables are kept in the same file, so they survive daemon
restarts; each expires after 7 days, or when the owner answers. A restorable whose conversation runs again (the owner
went on with it by hand) is dropped.

**Asking.** `restorable` is sent to every owner's app on every change (the whole list, empty when the last one
left) and after `welcome`, `sessions` and `proposals` while there are any (an app starts out knowing none):

```json
{"type": "restorable", "sessions": [
  {"id": "r1a2b3c4d", "assistant": "claude", "cwd": "/root/projects/x", "label": "phi-core",
   "conversation": "4f3b744c-...", "wasTerminal": true, "terminalAvailable": true,
   "terminal": "konsole", "expires": 1793904800}]}
```

`id` is only for `restore` and `restoreDismiss`. `wasTerminal`: it ran in a terminal (`pvai run` or `pvai codex`), not
detached. `terminalAvailable`: the daemon can open a terminal for it now (below). After each `hello`, while there are
any, the app also gets `{"type": "attention", "session": null, "kind": "restore", "count": 3, "text": "..."}`: the cue
to ask "resume 3 sessions?". Guests get neither (`welcome.restore` is false for them, and they are refused
`restore` and `restoreDismiss` with `guest-denied`).

**Answering.**

```json
{"type": "restore", "ref": 9, "sessions": [{"id": "r1a2b3c4d", "as": "terminal"}, {"id": "r5e6f7a8b", "as": "detached"}], "dismissRest": true}
{"type": "restored", "ref": 9, "results": [
  {"id": "r1a2b3c4d", "ok": true, "as": "terminal", "session": "w9a8b7c6d", "terminal": "konsole"},
  {"id": "r5e6f7a8b", "ok": true, "as": "detached", "session": "wd4c3b2a1", "fellBack": true, "note": "no-graphical-session"},
  {"id": "r0000", "ok": false, "reason": "unknown-restorable"}]}
{"type": "restoreDismiss", "ref": 10, "sessions": ["r1a2b3c4d"]}
{"type": "restoreDismissed", "ref": 10, "count": 1}
```

`as` is `terminal` or `detached`; missing means terminal when `wasTerminal` and the daemon can open one, else
detached. `dismissRest` (default `true`) forgets the restorables the request does not name: the question is
answered; `false` keeps them for another answer. `restoreDismiss` without `sessions` (or `null`) forgets all of them;
an empty list is `bad-request`.

- **Detached** is `start` with `resume` (Claude Code `claude --resume <conversation>`, Codex thread/resume, Kimi
  `session/load`) in the old `cwd` with the old `label` and `args`. The new session's `id` is in `session`; a session
  a restore started detached is noted as `restored` in the records (variant B below).
- **In a terminal**, for Claude Code and Codex: when a graphical session of the daemon's own user is there, the daemon opens
  the terminal program the session ran in (an unknown one, or one that is not installed: the system's default
  terminal, `x-terminal-emulator` on Linux, else any known one) in the old folder running
  `pvai run --id <new id> --name <label> -- claude --resume <conversation> <args>` or
  `pvai codex resume <thread> -C <cwd>`. The result comes when that session registers (up to 20 s),
  then `ok: true`, `as: "terminal"`. Codex keeps its label through the thread itself.
  Linux: `konsole --workdir`, `gnome-terminal --working-directory=… --`, `xfce4-terminal`, `xterm`, `kitty --directory`,
  `alacritty --working-directory … -e`, `wezterm start --cwd`, `foot`. The graphical session is the daemon's own
  `DISPLAY` or `WAYLAND_DISPLAY`, else a Wayland socket in the user's own runtime directory or an X11 socket the user
  owns; never another user's. macOS: Terminal or iTerm (`osascript`), when the console is the daemon's user's.
  Windows: the program itself in a new console window
  (`CREATE_NEW_CONSOLE`, the folder as its current directory), which the default terminal shows; no `cmd` or `wt`
  reads the folder, label or arguments.
- **Fallback.** Without a graphical session, without a terminal program, when launching fails, or when no session registers within
  20 s (the late wrapper is told to terminate), the session is restored detached and the result says so:
  `as: "detached"`, `fellBack: true`, `note` one of `no-graphical-session`, `no-terminal-program`, `launch-failed`,
  `terminal-timeout`, `no-terminal-for-assistant` (Kimi has no terminal program).
- `ok: false` carries `reason`: `unknown-restorable` (no such id, or it is being restored),
  `already-running` (since 0.15.0: Claude Code only, the conversation is running, starting or being restored
  already; `session` names that session when known),
  or the `rejected` reasons of `start` (`not-installed`, `not-logged-in`, `unknown-conversation`, `bad-cwd`,
  `no-assistant`, `bad-start`, `unknown-assistant`). The restorable stays for another try, except for
  `unknown-conversation`, which leaves it.

**`pvai run` and `pvai codex` continue a restored session.** When the owner starts `pvai run` (Claude Code without
`--resume`, `--continue`, `-c`, `-r`, `--session-id`, `--print`) or `pvai codex` (a TUI without a subcommand) in a terminal in a
folder where a restorable session of that assistant exists, or (Claude Code only) one a restore started detached and that
still runs there, it continues that conversation with its label instead of starting new. The wrapper asks the
daemon over its own socket (not for apps; no `hello`): `{"type": "restore-here", "assistant", "cwd"}` is answered with
`{"type": "restore-here", "candidates": [{"kind": "restorable"|"running", "id", "label", "conversation", "ran"}]}`; for
one it says so on stderr and goes on, for several it asks which (or `n` for a new one); `restore-take`
`{"assistant", "cwd", "kind", "id"}` is answered with `{"type": "restore-take", "ok": true, "conversation", "label"}` or
`ok: false` and `reason` (`unknown`: gone meanwhile, the session starts new; `timeout`, `not-supported`: `pvai run` stops
and says so). A restorable that was taken leaves the list (the apps get `restorable`). A running detached one is first
ended cleanly (the wrapper is told to `terminate`, and its prompts are kept for the new session as for any ended Claude Code
session) and the answer comes when it is gone, up to 8 s. `pvai run --new` and `pvai codex --new` skip all of this, as does
anything without a terminal on stdin and stdout. Running detached Codex threads are not taken over: `stop` archives the
thread, and a TUI that attaches to a thread the daemon runs shares it already.

**Testing.** `PVAI_TEST_BOOT_ID` replaces the boot identity; `PVAI_TEST_GUI` (`0`, `1`) decides whether a graphical
session is there; `PVAI_TEST_TERMINAL` is a program run as `<program> <terminal> <cwd> <command...>` instead of a
terminal; `PVAI_TEST_RESTORE_WAIT_MS` replaces the 20 s a terminal gets.

## Permission modes

Since 0.5.25 every assistant lists its modes in `welcome.assistants[].modes`
as `[{"id", "name"}]`, the session shows its current one as `mode`, and
`{"type": "mode", "ref", "session", "mode"}` switches it:

- Claude Code: `default` (Ask), `acceptEdits` (Accept edits), `plan`
  (Plan), `auto` (Auto), `bypassPermissions` (Bypass); the names are kept
  short and alike across assistants, in English. The daemon presses Shift+Tab, as the owner would,
  until the footer shows the mode; at most once round Claude Code's
  cycle, so a mode this session does not offer (`auto` without the
  setting, `bypassPermissions` without its flag) ends `failed` with
  `unavailable`, back where it started minus the presses. Not while a
  dialog is open (`busy`), and only under a `pvai run` of 0.5.25 or later
  (`not-supported`), which reports the footer. It holds for that session;
  Claude Code's settings stay as they are.
- Codex (since 0.5.34): its three permission presets, approval policy and
  sandbox together: `read-only` (Read only: `on-request`, read-only
  sandbox), `auto` (Auto: `on-request`, writes in the workspace),
  `full-access` (Full access: `never`, no sandbox). They go with the next
  turn (`turn/start`) and hold from there; `done` at once. The session's
  `mode` follows the thread's settings (start, resume,
  `thread/settings/updated`); any other combination (`untrusted`, a
  granular policy) shows as `null`. The approval-only modes of 0.5.25
  (`untrusted`, `on-request`, `never`) are gone.
- Kimi: its ACP modes as it lists them (`default` Ask, `plan` Plan,
  `auto` Auto, `yolo` YOLO; Kimi's own name for any other), with
  `session/set_mode`.

## Models

Since 0.5.34 (`welcome.model: true`) `{"type": "model", "ref", "session",
"model"}` switches a running session's model; `model` is one of
`welcome.assistants[].models` or any name the assistant takes (letters,
digits, `.-_[]:/`, at most 80; else `rejected` with `bad-model`). The
answer is `{"type": "model", "ref", "session", "model", "state": "done" |
"failed", "error"?}` to every app; `usage.model` shows what runs.

- Since 0.5.57 a `/model` that shows no output and no dialog within 30 s
  after it went in fails with `error` `no answer`, and the session is idle
  again. A wrapper that reports no version (before 0.5.52) rejects `model`
  with `stale-wrapper`: restart the session, which takes the new model.
- Claude Code: its own `/model <name>`, queued like a prompt (it goes in
  when the prompt is free); since 0.5.41 `done` once Claude Code's
  `/model` answered "Set model to ..." in the transcript, `failed` with
  Claude Code's message (e.g. "Kept model as Opus 5.5") otherwise, and
  `rejected` with `busy` while another switch is pending. A usage-credits
  dialog Claude Code may show first arrives as a `screen` dialog
  (attention kind `screen`) the app answers like any screen dialog.
  `usage.model` follows from the status line.
- Codex: with the next turn (`turn/start` `model`), holding from there;
  `done` at once and `usage.model` is the new one.
- Kimi: its `model` option (`session/set_config_option`); `done` or
  `failed` with Kimi's error.

When the assistant changes the model on its own, `usage.model` follows and,
where the assistant says so, the apps get `{"type": "attention", "session",
"kind": "model", "text": "<old> → <new> (<reason>)"}`: Codex's
`model/rerouted` (a limit, a capacity or safety reason). Claude Code's
fallback shows in `usage.model` only (its status line).

## Effort

Since 0.5.82 (`welcome.effort: true`) `{"type": "effort", "ref",
"session", "effort"}` switches a running session's effort level (how
hard the assistant thinks); `effort` is one of the session's assistant's
`welcome.assistants[].efforts`, else `rejected` with `bad-effort`
(`not-supported` for an assistant that lists none, Kimi). The answer is
`{"type": "effort", "ref", "session", "effort", "state": "done" |
"failed", "error"?}` to every app; `Session.effort` shows what runs, with
a `sessions` update when it changes.

- As for models: a second switch while one is pending is `rejected` with
  `busy`; a wrapper that reports no version or one older than 0.5.44
  rejects it with `stale-wrapper`; a `/effort` that shows no output within
  30 s after it went in fails with `error` `no answer` and the session is
  idle again.
- Claude Code: its own `/effort <level>`, queued like a prompt (it goes in
  when the prompt is free); `done` once its output in the transcript is
  `Set effort level to <level> ...`, `failed` with Claude Code's message
  otherwise (e.g. `Invalid argument: ...`). Note that Claude Code saves
  the level as the owner's default for new sessions (`modelSettings` in
  `~/.claude/settings.json`), except `max`, which holds for the session
  only (its output says "(this session only)").
- Codex: with the next turn (`turn/start` `effort`), holding from there;
  `done` at once and `Session.effort` is the new level. The levels are the
  ones Codex's app server has advertised (`model/list`
  `supportedReasoningEfforts`); a model that does not take one fails the
  turn as any rejected `turn/start`.

## Reset credits

Since 0.11.0 (`welcome.usageReset`) a Codex session's `usage.resets`
shows the reset credits the account holds (Codex grants them now and then;
each resets the five-hour and the weekly window once and expires):

```json
"resets": {"available": 2,
           "credits": [{"id": "RateLimitResetCredit_faca...", "title": "Full reset (Weekly + 5 hr)",
                        "expiresAt": 1797112552, "status": "available"}]}
```

`resets` is `null` when the account has no credit (and always for Claude
Code and Kimi sessions). `available` is the number the server counts;
`credits` is its list, which can be shorter. `expiresAt` is Unix time or
`null`; `status` is `available`, `redeeming`, `redeemed` or `unknown`. Like
`fiveHour` and `sevenDay` it is the account's, the same in every Codex
session, and it is read again at the start, after every change of the login
and after every redeem; a `usage` event follows a change.

`usageReset` redeems one:

```json
{"type": "usageReset", "ref": 7, "session": "01a20ea9-...", "creditId": "RateLimitResetCredit_faca..."}
```

`creditId` is optional (without it the app server picks one). The daemon
sends the redeem with a new idempotency key (the same one if it has to
retry after an error), then reads the limits again, and answers every app
when that is done:

```json
{"type": "usageReset", "ref": 7, "session": "01a20ea9-...", "state": "done", "outcome": "reset"}
{"type": "usageReset", "ref": 7, "session": "01a20ea9-...", "state": "failed", "error": "..."}
```

`outcome` is `reset` (both windows are back at 0; the `usage` event with
the new `resetsAt` follows), `nothingToReset` (the limits were not used up
enough), `noCredit` or `alreadyRedeemed`; the app tells the owner in words.
A Claude Code or Kimi session is `rejected` with `not-supported`.

A redeem cannot be undone and uses up a credit that would expire anyway at
best: the app asks the owner to confirm before it sends `usageReset`, and
offers it only when `welcome.usageReset` is true and `usage.resets` has
`available` above 0.

## Files

Since 0.5.83 (`welcome.upload`) the app can put files into a session, for
instance by drag and drop. The file travels on a short-lived connection of
its own, so that a large file never holds up the main connection; the
prompt that uses it is the ordinary `prompt` with `files`.

**Upload connection.** The app opens a new connection to the same place as
its main connection (the loopback port or ssh forward, or the TLS direct
access port) and starts as always with `hello` (the token on loopback, none
over TLS, where the client certificate is the login). Then it sends one
line and, straight after it, the file:

```
{"type": "upload", "ref": "u1", "session": "w1a2b", "name": "report.pdf", "size": 48213, "sha256": "<64 lowercase hex digits>"}
<exactly size raw bytes>
```

From the end of that line the connection is no longer framed by lines:
the next `size` bytes are the file, whatever they hold (they may start in
the same packet as the line). The daemon reads them as they come and
writes them to disk, without waiting for the whole file; nothing else is
read from the connection, and bytes after the `size`th are ignored. It
answers with one line and closes the connection:

- `{"type": "uploaded", "ref", "session", "path", "name", "size"}`: the file is stored; `path` is absolute,
  `name` the file name as stored. The same message goes to every app on its
  main connection (so a second window sees it too).
- `{"type": "rejected", "ref", "session", "reason"}` with one of:
  `unknown-session` (no live session of that id), `bad-request` (a field is
  missing or has the wrong type, `sha256` is not 64 hex digits),
  `too-large` (`size` over `maxFile`, 500 MiB), `quota` (with this file the
  session's inbox would hold more than `maxSession`, 1 GiB, and deleting old
  files would not be enough, see "Making room"), `checksum` (the bytes are not those of `sha256`),
  `bad-name`, `short` (the connection ended or was silent for 60 s before
  `size` bytes came; the daemon answers a connection that only half-closed
  its sending side), `write-failed` (the disk refused). Nothing is kept of a
  failed upload. A rejection that is known before the bytes (all but `checksum`,
  `short` and a `write-failed` in the middle) is sent at once; the daemon then
  reads and drops up to 16 MiB of what the app still sends before it closes,
  so that the answer is not lost in a reset. An app that gets it may stop
  sending and close.

The daemon sends `welcome`, `sessions` and `proposals` on the upload
connection after its `hello`, as on any connection; the app ignores them.
Once the `upload` line is in, the connection counts as no app: it gets no
broadcast (no `sessions`, `say`, ...), and the keepalive does not apply, only
the 60 s of silence. A connection that sends `upload` before `hello` is
refused as any other request before `hello`.

**Storage.** `~/.cache/pvai/inbox/SESSIONID/` of the daemon's user, the
directories mode 0700, the files 0600. The bytes go to `NAME.part`, the size
and the SHA-256 are checked when they are all there, and the file takes its
name by a rename (a link, then the unlink of the `.part`, so that nothing is
overwritten); a half-written file never has its final name. The stored name
is the timestamp `YYYYMMDD-HHMMSS-` (the daemon's local time) and the
sanitised `name`: only what follows the last `/` or `\`, control characters
dropped, every `..` made `.`, leading dots and spaces dropped, at most 120
bytes (the extension is kept, a multi-byte character is never cut). A name
that is taken gets a counter before its extension
(`20261116-101530-report-2.pdf`). Spaces and other characters stay, so a
path can hold them.

**Making room (since 0.16.0).** An upload that would take the session's inbox
over `maxSession` is not refused for that: the daemon deletes the oldest
files of that inbox until the new one fits, once all its bytes are there and
the checksum holds (a failed upload deletes nothing). It never deletes a file
named by a prompt that has not gone into the session yet (queued, held, typed
and not yet confirmed, or kept until a login is done), a file written less
than 10 minutes ago (it may belong to a prompt somebody is still writing:
attachments are uploaded before their prompt), a file still being
received, or anything that is not a regular file of that inbox. When that is
not enough, the upload is `quota` and nothing is deleted. A guest's upload
makes no room at all: it is `quota` when it does not fit beside what is
there. A `size` over
`maxSession` is `quota` at once. The answer of an upload that made room is the
ordinary `uploaded`; the daemon's log gets one line with the session id, the
number of files and their bytes. A prompt sent later that names a deleted
file is `bad-file`. An agent message's files reach the inbox by this upload
too.

**In a prompt.** `prompt.files` is an array of up to 32 paths, taken from
`uploaded.path`. Each must be, after resolving links (`realpath`), a regular
file inside that session's own inbox directory; anything else rejects the
whole prompt with `bad-file`. A prompt may have files and an empty `text`.
How an assistant gets them:

- Claude Code: the paths are appended to the typed text, after a blank
  line, one per line; a path with a space, a quote or a backslash is put
  in double quotes with `"` and `\` escaped. A prompt of files only starts
  with the line `Attached:` (a path must not start the prompt: a leading `/`
  would read as a slash command). A slash or shell command (`/...`, `!...`)
  is typed as it is, its files are dropped. `pvai run` starts Claude Code
  with `--add-dir ~/.cache/pvai/inbox` (the inbox root, created when it is
  missing; placed after the other arguments, before a `--`), so it may read
  them without asking.
- Codex: pictures (`.png`, `.jpg`, `.jpeg`, `.gif`, `.webp`, any case) go
  into `turn/start` `input` as items `{"type": "localImage", "path"}` after
  the text item; other files are appended to the text as for Claude Code.
  A text item is left out when there is nothing to say.
- Kimi: the paths are appended to the text.

The `delivered`, `dropped` and history texts show what was typed (Claude
Code, Kimi) or sent as text. A `dropped` prompt does not carry its `files`,
and a prompt kept for a conversation (see "Kept prompts") loses its files
with the session's inbox; a kept prompt with nothing but files is not kept.

**Cleanup.** (The outbox of proposals has its own rules, see "Agent messages".) The inbox directory of a session is deleted when the session
ends (it leaves `sessions`; not for a restart that keeps the id). The daemon
also looks at the inbox when it starts and then once an hour: files older
than 24 hours (by modification time) and empty session directories go, so
the directory of a session that is not live goes once its files are older than
that (a live session's fresh files are never touched, and neither are those of
a session that has not come back yet).

**Download connection (since 0.6.0, `welcome.proposalFiles`).** The app
fetches a file of a proposal (see "Agent messages") from the sender's
daemon on a connection of its own, the same way as an upload: loopback with
the token, an ssh forward or TLS with the client certificate, starting with
`hello`. Only a peer that passed `hello` is served, exactly as for
`upload`: a `download` before `hello` is refused as any request before it
(`error` `auth`, the connection closes). Then it sends one line:

```
{"type": "download", "ref": "d1", "proposal": "p3f9a01c2", "file": "f1"}
```

Answer, then the connection closes:

- `{"type": "download", "ref", "proposal", "file", "name", "size", "sha256"}`
  and straight after that line exactly `size` raw bytes (no line framing:
  the bytes may hold anything). `name` is the sanitised name without the
  `NN-` prefix.
- `{"type": "rejected", "ref", "proposal", "file", "reason"}` with
  `busy` (since 0.9.3, see below), `unknown-proposal`, `unknown-file`, `bad-request` (`proposal` or `file`
  missing or no string) or `read-failed` (the copy cannot be read).
  `proposal` and `file` are `null` when they were no strings.

The daemon sends `welcome`, `sessions` and `proposals` after the `hello`, as
on any connection. Once the `download` line is in, the connection counts as
no app: no broadcasts, no keepalive; whatever the peer sends after the line
is dropped. The daemon streams the file without blocking its loop: it reads
one 64 KiB chunk at a time and writes it as the socket takes it (`POLLOUT`),
so a 500 MiB file is never in memory. A peer that takes no byte for 60 s is
dead and the connection is closed (`PVAI_UPLOAD_IDLE` seconds overrides this
for tests, as for uploads). The file is read from a descriptor opened at the
request: a proposal dismissed while the transfer runs still finishes it, and
a download after the `dismiss` is `unknown-proposal`. The app checks `size`
and `sha256` itself. Several downloads of one proposal may run at once, but
since 0.9.3 a device (the local side counts as one) has at most 4 downloads
and fetches open at the same time: the fifth is `rejected` with `busy` (also
for a `fetch`), and the connection closes; the app tries again when one is done.

`pvai download PROPOSAL FILE OUTPATH` does one on the daemon's Unix socket
(for tests and debugging): it writes the file, prints the header line and
exits 0 when size and SHA-256 match, 1 otherwise (a `rejected` line is
printed too).

**Fetch connection (since 0.6.2, `welcome.fetch`).** The app opens a file
link that a session printed (Codex prints `[Manifest](/opt/x/src/manifest.ts:60)`)
by fetching a read-only copy, on a connection of its own as for `download`,
starting with `hello`. It sends one line, `path` absolute with any `:60`,
`:60:5` or `#L60` already removed by the app:

```
{"type": "fetch", "ref": "f1", "session": "w1a2b3c4d", "path": "/opt/x/src/manifest.ts"}
```

Answer, then the connection closes:

- `{"type": "fetch", "ref", "session", "path", "name", "size", "sha256", "mtime"}`
  and straight after that line exactly `size` raw bytes. `path` is the real
  path (links resolved), `name` its last component, `sha256` is of the bytes
  sent and `mtime` the file's modification time in Unix seconds. The daemon
  hashes the file first (at most `welcome.fetch.maxFile`, 500 MiB), a slice
  per turn of its loop and with the file open, and only then sends the header;
  the bytes stream from the same open file, so nothing but a chunk is in
  memory (since 0.9.3; before, the whole file was read into memory). A file
  that changed or shrank while it was hashed is `read-failed`; one that changed
  after the header went out shows in the app's own `sha256` check.
- `{"type": "rejected", "ref", "session", "reason"}`, the reasons in the
  order they are checked: `busy` (since 0.9.3, see below), `unknown-session`,
  `bad-request`, `not-found`, `not-a-file`, `not-allowed`, `too-large`,
  `read-failed`.

**While the file is hashed (since 0.16.0).** Before the header the daemon
sends on this connection, every 10 seconds from the request on, the line

```
{"type": "wait", "hashed": 209715200, "size": 524288000}
```

`hashed` is the number of bytes hashed so far, `size` the file's size; a file
hashed in under 10 s gets none. Then the header and the bytes follow as above.
The line has no `ref`. A client skips it, as it skips any line that is not
its `fetch` or `rejected`; it only shows that the daemon is at work. (A
`read-failed` can still follow it.)

`not-allowed` means: the real path is protected, or it is outside the
session's reach. Protected, always, even inside the working directory or
when the session printed it: the assistants' own directories `~/.claude/`
(and `~/.claude.json`), `~/.codex/`, `~/.kimi/` and `~/.kimi-code/` as a
whole (credentials, settings, history), `~/.ssh/`, `~/.gnupg/`, `~/.aws/`,
`~/.kube/`, `~/.docker/`, `~/.netrc`, `~/.git-credentials`,
`~/.config/gcloud/`, `~/.config/gh/`, `~/.config/phi-secrets/`,
`~/.bash_history`, `~/.zsh_history`, `~/.local/share/fish/`, pvai's own
configuration directory `~/.config/pvai/` (device list, TLS key and
certificate, `token`, `claude-token`) and its runtime directory. Since
0.15.0 also `~/.azure/`, `~/.npmrc`, `~/.pypirc`, `~/.vault-token`,
`~/.cargo/credentials` (and `.toml`), `~/.gem/credentials`,
`~/.config/hub`, `~/.config/git/credentials`, `~/.config/rclone/`,
`~/.password-store/`, `~/.local/share/keyrings/`, `~/.local/share/kwalletd/`,
`~/.cache/pvai/outbox/`, `~/.terraform.d/`, `~/.gradle/gradle.properties`,
`~/.m2/settings.xml`, `~/.pgpass`, `~/.my.cnf`, `~/.config/op/`,
`~/.config/sops/`, and browser and mail profiles: `~/.mozilla/`,
`~/.thunderbird/`, Chrome, Chromium, Brave, Edge, Vivaldi and Opera under
`~/.config/`, Firefox and Chromium as snap, Firefox, Chromium, Chrome and
Brave as Flatpak; on macOS the keychains, cookies, the browsers'
directories, app containers, mail, messages, accounts, web storage and
Claude's application data under `~/Library/`, and `~/.appstoreconnect/`,
`~/.private_keys/`, `~/private_keys/`, `~/.fastlane/`, `~/.zsh_sessions/`
and `~/.bash_sessions/`; on Windows `gnupg`, `gcloud`, `GitHub CLI`,
Windows' credential and protection stores and the browser profiles under
`~/AppData/`. What lies in `~/.config/` is protected under
`$XDG_CONFIG_HOME` too. Protected files and directories are recognised by
file identity as well as by path, so another spelling of the path, or a
hard link to a protected file (not to a file inside a protected
directory), is refused like the file itself.
Within reach: the real path lies inside the session's working directory
(links resolved, compared by path components; a symlink that leads out of it
does not count) or inside the session's inbox; or the path as sent, or its
real path, occurs as a whole path (not as the middle of a longer one) in the
session's own history, the entries `history` returns (replies, tool calls
and tool results; Claude Code's transcript, Codex's and Kimi's buffered
entries: at most the last 500 entries, and texts as cut in the history; for a
guest (since 0.9.2) the prompts a guest wrote, the entries with `from`, do not
count: a guest cannot make a file fetchable by naming it). A
working directory of `/` or of the home directory does not grant the working
directory rule: then only the inbox and the history apply.

The connection is served like a download (no broadcasts, no keepalive,
bytes after the request dropped, 60 s without progress closes it). Every
fetch, accepted or rejected, is one line in `daemon.log` with the session,
the path and the size or the reason.

From the command line, `pvai upload SESSION FILE` does a whole upload on the
daemon's Unix socket, prints the answer line and exits 0 for `uploaded`, 1
for anything else.

## Sharing a session (since 0.7.0)

The owner can share **one** session with a guest who has their own app and
their own device certificate. The guest pairs over direct access (see
"Direct access"), works with that one session only, and the owner can end the
share at any time.

> **Warning, shown with every invitation (`warning`).** The guest works with
> the owner's rights: its prompts run as the owner's user, and the agent can
> run any command. Share only with people you would trust with your account.

**Invitation.** `pvai share SESSION [--name NAME] [--host HOST] [--port PORT] [--ttl DURATION|none] [--dialogs] [--link] [--json]` (`--json` since 0.13.0, see "Demo host")
(local only; `SESSION` is a session id, or a label that only one session
has) or, from an owner's app (`welcome.share`), the request

```json
{"type": "share", "ref": "s1", "session": "w1a2b3c4d", "name": "phi-core", "host": "192.168.1.10", "port": 7471, "ttl": 604800, "dialogs": false}
```

`session` is required. `name` and `host` are as for `pvai pair` (`name` the
host's name in the link, default the short hostname; `host` the address to
dial, default as for `pvai pair`). `port` (since 0.9.6, integer 1 to 65535,
else `rejected` with `bad-request`) is the port in the link instead of the
listening one, for a host behind a tunnel or forward (see "Pairing"). `ttl` is how long the share lasts, in
seconds, a duration string (`90s`, `30m`, `12h`, `7d`, `2w`) or the string
`"none"` for no expiry; without it 7 days. Unlimited is never the default.
`dialogs` (default false) lets the guest see and answer the session's
dialogs. Direct access must be on (`pvai listen`); otherwise nothing is made
and the answer is `rejected` with `reason` `not-listening` and `text`
`direct access is off; turn it on with: pvai listen 127.0.0.1 (this computer only) or pvai listen 0.0.0.0 (also other devices)`
(the text since 0.15.1). The answer:

```json
{"type": "shared", "ref": "s1", "id": "i3f9a01", "session": "w1a2b3c4d", "assistant": "claude", "label": "phi-core",
 "dialogs": false, "expires": 1795000000,
 "link": "pvai://share?host=192.168.1.10&port=7471&fp=<daemon fingerprint>&fp2=<P-256 fingerprint>&code=<secret>&name=<hostname>&session=w1a2b3c4d",
 "warning": "The guest works with your rights: ..."}
```

`expires` is Unix time, or null for `none`. The link has the fields of a pair
link (see "Pairing") and `session`; the guest's app pairs with it exactly as
for `pvai pair` (the same `pair` message and proof, with the guest's own
certificate). `pvai share` prints the warning, the link and a QR code (with
`--link` only the link on stdout and the warning on stderr). An invitation
is a pairing window of its own: it lasts until `expires` (or without limit
for `none`), is used up by the first device that proves its code, and is
**kept in memory only**, so a daemon restart cancels it. Up to 16 can be
open, next to the owner's ordinary pairing window. While one is open the port
completes the TLS handshake for any client, as it does in a pairing window; a
wrong proof does not spend an invitation (it counts against the sender's
address as ever). The conversation id is captured when the invitation is made;
when the session's conversation has moved on by the time the guest pairs, the
share starts as `scope-moved` (below).

**Guest pairing and the guest list.** The `paired` answer of such a pairing
carries `session` and `guest: true`. The daemon stores the device in
`devices.json` with the fields of any device (`fingerprint`, `name`, `added`,
`lastSeen`) and a `guest` object:

```json
{"fingerprint": "...", "name": "Anna phone", "added": 1794400000, "lastSeen": 1794400100,
 "guest": {"assistant": "claude", "session": "w1a2b3c4d", "conversation": "4f3b744c-...",
           "expires": 1795000000, "dialogs": false, "state": "active"}}
```

`name` is the device name the guest's app sent in `pair`, cleaned as always,
and made unique among the devices (`Anna phone 2`; `owner` is reserved).
**Whenever the daemon names a guest it uses this stored name, never a field
of a request.** `expires` is null for no expiry. `state` is `active`,
`scope-moved` or `ended`. A device with a `guest` object is a guest and no
owner device; a `guest` that is damaged is read as `ended`. `pvai devices`
marks guests; `pvai revoke NAME` removes one like any device.

`pvai share list` shows the guests and the open invitations, `pvai share revoke NAME|ID`
removes a guest (its entry is deleted and its connections are closed at once)
or cancels an invitation, and an owner's app uses:

| request | answer |
|---|---|
| `{"type": "shares", "ref"}` | `{"type": "shares", "ref", "shares": [Share], "invites": [Invite]}` |
| `{"type": "share-revoke", "ref", "name"}` | `{"type": "share-revoked", "ref", "shares": [names], "invites": [ids]}`; `name` is a guest's name or fingerprint, or an invitation's `id` |
| `{"type": "share-confirm", "ref", "name"}` | `{"type": "share-confirmed", "ref", "name", "session", "conversation"}` |
| `{"type": "share-move", "ref", "name", "session"}` | `{"type": "share-moved", "ref", "name", "session", "from"}` |

```json
Share:  {"name": "Anna phone", "fingerprint": "...", "added": 1794400000, "lastSeen": 1794400100,
         "session": "w1a2b3c4d", "assistant": "claude", "label": "phi-core", "conversation": "4f3b744c-...",
         "expires": 1795000000, "expired": false, "dialogs": false, "state": "active"}
Invite: {"id": "i3f9a01", "session": "w1a2b3c4d", "assistant": "claude", "label": "phi-core", "dialogs": false, "expires": 1795000000}
```

`label` is null while the session is not running. Guests can never create,
list, revoke, confirm or move shares: they get `guest-denied`.

**Scope.** A share is bound to the session's id, its `assistant` and the
**conversation id** captured when the share was made (never to the label or
the folder): for Claude Code `claudeSession` (from the hooks), for Codex the
thread id and for Kimi the session id, both equal to the session's id. It
survives `restart` and a daemon restart (the guest list is a file; a session
that is not there yet is waited for, see `ended`).

- `scope-moved`: the session's conversation id changed (`/clear`, or
  `/resume` inside the running session). Requests are refused with reason
  `scope-moved`, no events of the session reach the guest, its `sessions` list
  is empty, and every live connection gets
  `{"type": "share-state", "state": "scope-moved", "session"}`, until the
  owner confirms with `pvai share confirm NAME` or `share-confirm`, which binds
  the conversation as it is now and makes the share `active` (the guest gets
  `share-state` `active` and subscribes again; `share-confirm` answers
  `not-scope-moved` for a share in another state).
- `ended`: the session is gone for good: its wrapper exited, `stop`, `forget`
  of its conversation, a Codex thread archived, deleted or closed, Kimi or the
  Codex app server lost. A session that is not there after a daemon restart
  has 120 s to come back (`PVAI_SHARE_GRACE` seconds overrides this for tests),
  a `restart` is no end. Requests are refused with `ended`; the device stays
  paired, and nothing transfers by itself.
- `share-move` / `pvai share move NAME SESSION` moves a share, from any state,
  to another session of the same assistant that runs **the same conversation
  id as at grant** (a Claude `start.resume` of the conversation gives a new
  session id for it), else `conversation-mismatch`. The share becomes `active`.
- Expiry: `expires` is checked on every request (`expired`), and a timer
  sends `{"type": "share-state", "state": "expired", "session"}` to the
  guest's live connections when it passes, closes them, and (since
  0.13.0) **deletes the guest's entry from `devices.json`**, as `pvai share
  revoke` would; the device is unknown afterwards. (Before, the entry stayed
  until it was revoked and a later login got that notice.) A share that
  expired while the daemon was down is removed at its first tick. The sessions
  that went with the share are stopped (see "Demo host").

**What a guest may do.** After its TLS login a guest sends `hello` as any app
and gets a `welcome` without the owner's accounts and without the features it
cannot use (`conversations`, `peers`, `forget`, `model`, `effort`, `usageReset`, `logout`,
`rename`, `tokenLogin`, `proposalFiles` are false), but with:

```json
"guest": {"session": "w1a2b3c4d", "assistant": "claude",
          "rights": ["sessions", "subscribe", "history", "prompt", "interrupt", "upload", "fetch"],
          "dialogs": false, "expires": 1795000000, "state": "active"}
```

`rights` has `answer` too when `dialogs` is true. On a demo host (since 0.13.0, `welcome.demo`) it has no `upload` and no `fetch` (both are refused with `guest-denied`, and `welcome.upload` and `welcome.fetch` are left out) but `answer`, `start` and `stop`, see "Demo host". Allowed, for its session
only: `hello`, `ping` (always), `subscribe` and `unsubscribe` (the `history`
and the `entry` events), `prompt` (also with `files`; not a slash or shell
command, `/...` and `!...` are refused: they would do what the guest may not
ask, `/exit`, `/model`, `/logout`; the guest's `from`, `fromLabel`, `proposal`
and `replyTo` fields are ignored, its prompt is never an agent message and
never gets the `[Message ...]` header), `interrupt`, `upload` into that
session's inbox (the limits of "Files"), `fetch` (the rules of "Files" for that
session, nothing more), and `answer` only when the share has `dialogs` on.
Everything else, and any other session, is refused with `guest-denied`: `start`,
`stop` (both are allowed on a demo host, see "Demo host"), `restart`, `forget`, `rename`, `mode`, `model`, `effort`, `usageReset`, `clearInput`,
`install`, `login`, `logout`, `set-token`, `login-code`, `login-cancel`,
`peers`, `propose`, `download`, `update`, `projects`, `browse`,
`conversations`, `dismiss`, `pair`, `listen`, `revoke`, `share`,
`shares`, `share-revoke`, `share-confirm`, `share-move`, and any type the
daemon does not know. The `rejected` answer carries `ref` and `session` as
sent; a refused `upload`, `fetch` or `download` closes its connection.

A guest's `welcome` also lacks what is the owner's: `user`, `installed`,
`skill`, `installedVersion`, `installedBy`, `home`, `share` and `report`.

A guest hears the events of its session only, and only while the share is
`active`: `sessions` (its one session, with `dialog` and `dialogInfo` null
while `dialogs` is off), `history`, `entry`, `say`, `usage`, `delivered`,
`uploaded`, `dropped` (its session's prompts), `model`, `effort`, `mode`,
`dialog-answered`, `attention` (not of a dialog while `dialogs` is off) and
`share-state`. The `origin` of its `say` and `attention` and of its `queue`
entries never names another device (see `say`). It never gets `proposals` (an empty list at `hello`),
`assistants`, `install`, `login`, `logout`, `updated` or anything of another
session. A dialog with `dialogs` on reaches the owner and the guest; the first
`answer` wins, and the other gets the ordinary `rejected` `no-dialog`.

**Who did it.** The daemon never takes a name from a request.

- A prompt entry in the history that a guest sent has `from`: the guest's
  name. The daemon matches the prompt it typed to the entry (Claude Code's
  transcript, or Codex's and Kimi's buffer) by the normalised text (Claude
  Code's paste frame and the `🎙 ` mark removed, trimmed) and a time not before
  the prompt was typed (not more than 24 h after it); several prompts with the
  same words are matched first come, first served, and once matched an entry
  keeps its record. A prompt of the owner's with the same words that was
  written earlier gets no `from`. The record is `~/.config/pvai/guest-prompts.json`
  (mode 0600, written through a temp file and renamed), keyed by conversation
  id, at most 500 entries per conversation, each `{"hash", "fileHash"?, "time", "from", "entry"?}`,
  a hash of the text, never the text; it is removed with the conversation
  (`forget`), and a daemon restart keeps it. The matching is done where
  entries are sent (`entry`, `history`), not in the transcript reader.
- An answered dialog (`answer` accepted, for a guest, an owner device, the CLI
  or a local app) is sent to every app as `dialog-answered` with `session`,
  `choice` and `answeredBy`: the guest's name, an owner device's name, or
  `owner` for an owner without a device (loopback, the app socket, `pvai answer`).
  The history gets an entry `{"kind": "answer", "text": <choice>, "answeredBy", "id", "time"}`
  from the daemon (in memory, the last 100 per session; it is lost when the
  daemon stops). A dialog answered in the terminal leaves no trace.

**Log.** `daemon.log` has a line for a share made (session, invitation, `dialogs`,
lifetime), a guest paired, a share confirmed, moved, revoked, expired, ended or
`scope-moved`, every guest prompt (the guest, the session, the size and the
number of files, never the text), every answer with `answeredBy`, and every
refusal with its reason.

## Demo host (since 0.13.0)

`pvai daemon --demo` (or `PVAI_DEMO=1` in the daemon's environment; Linux and macOS, refused on Windows) is the
public host for App Review and for customers who test a connection. It
has nothing of an owner's: `welcome.demo` is `true`, and `welcome.assistants`
and `installed` list only the assistant **`demo`**. Claude Code, Codex and Kimi
are not there (`start` for them, or without `assistant`, is `rejected` with
`unknown-assistant`), nothing is installed into the home folder, no session is
restored after a reboot, and nothing is announced on the network (mDNS).
Without `--demo` there is no assistant `demo`.

**The demo agent.** `pvai demo-agent` is a harmless ACP agent (the same
subset as `kimi acp`, see "Assistants") that the daemon starts by executing its
own binary, never through a shell. It runs nothing, opens no network connection
and reads and writes no file. Every prompt gets a canned answer in German when
it has an umlaut or common German words, else English, streamed in pieces over
3 to 5 seconds, explaining that this is the demo and quoting the start of the
prompt; the last line is a `🔊` line, which is said. Every third prompt of a
session first asks a permission (a pretended `echo hello`, options `allow` and
`deny`) and goes on with a text that depends on the answer. `interrupt` ends a
turn at once. The sessions are `detached`, run in an empty folder of their own
under `~/.config/pvai/demo/` (removed with the session) and are not restorable.

**Starting.** `pvai daemon --demo --listen ADDR[:PORT]` makes the server key
when it is missing, stores the listen setting (as `pvai listen ADDR --no-announce`)
and listens; it runs in the foreground, so it can be a container's first process,
and `pvai listen` is never needed. The CLI never starts a daemon for `pvai
share`: without one it fails with `no-daemon`. Writable: `$HOME`
(`.config/pvai`: key, certificate, token, device list, listen setting, demo
folders; `.cache/pvai/inbox`) and the runtime directory (`$XDG_RUNTIME_DIR/pvai`:
the sockets, the lock, the logs). The device list and key survive a restart; if the key is
deleted, every link made before names the old fingerprint and fails. The
daemon makes no connection of its own accord (no update or version check, no
login check; it only runs `pvai --version`); it listens on the one port, and a
visitor's session needs no network on the host.

**`pvai share --new demo [--ttl D] [--dialogs] [--host H] [--port N] [--name N] [--json]`**
(the request `share` with `"new": "demo"` instead of `session`; owner only) starts a
session of the demo assistant, waits until it can be shared and makes the
invitation as `share` does; the answer is the same `shared`, with `"owned": true`
and the link's parts `host`, `port`, `fp` (the daemon's fingerprint), `fp2` (the P-256 one) and `code`
(also with a plain `share`). `host` and `port` default to `PVAI_PUBLIC_HOST` and
`PVAI_PUBLIC_PORT` (of the CLI, else of the daemon) before the listening address.
Other assistants, and any daemon not started with `--demo`, are `rejected` with
`unknown-assistant`. The session **belongs to the share**: it is stopped when the
invitation runs out unused or is cancelled, and when the guest's entry is gone
(its share expired or was revoked). With `--json` (also for `pvai share
SESSION`) stdout is exactly one line,
`{"id", "session", "link", "code", "host", "port", "fp", "fp2", "expires"}` (`expires`
in Unix seconds, `null` for `none`), and the exit status 0; a failure is one line
`{"error": REASON, "text": MESSAGE}` and exit status 1 (`no-daemon` among the reasons).

**Limits.** At most `PVAI_DEMO_MAX` (default 20) sessions exist, started for a
share or by a guest (an open invitation counts through its session; the usual
cap of 16 open invitations is raised to that number): beyond it `share --new` and
a guest's `start` are `rejected` with `too-many`.

**What a guest may do here.** As in "Sharing a session", but without `upload` and
`fetch`, and with `start` and `stop` (`welcome.guest.rights` lists `start`,
`stop` and `answer`):

- `{"type": "start", "ref", "assistant": "demo", "label"?}` (`cwd` and everything else
  is ignored) answers `{"type": "started", "ref", "session"}`; another assistant
  is `unknown-assistant`, more than 3 live sessions started by this guest are
  `too-many`, a full host `too-many` too.
- `{"type": "stop", "ref", "session"}` (not with `force`) ends such a session
  (`stopping`); the shared session, any other and a `force` stop are `guest-denied`.
- The guest's `sessions` list has its shared session and its own, and it gets
  the events of those (and of nothing else), under the rules for the shared
  one; the dialogs of its own sessions are always its to see and `answer`.
- The sessions it started are stopped when its share ends (`ended`, expired,
  revoked).

## Usage limit

Since 0.5.50 a Claude Code session that runs into its usage limit shows it.
Claude Code ends the turn with an API error (a 429) in the transcript and
goes on by itself at the reset, without a hook, so the session stays
`busy` and `Session.limited` says why: `{"resetsAt": 1791826200, "type":
"five_hour", "text": "You've hit your session limit · resets 7:30pm
(Europe/Zurich)"}`. When the limit is hit the apps get once `{"type":
"attention", "session", "kind": "limited", "text": "<text>"}` (to show and
to speak), and the conversation view a `limited` history entry.

A model's own quota (Fable's, `apiError` `model_requires_usage_credits`,
since 0.5.57) is read the same way from `apiErrorParams.rate_limit_info`,
but Claude Code does not go on by itself at its reset: the session goes
`idle` at once, `limited` stays `null`, the apps get the one `attention`
`kind: "limited"` (its `text`, to offer a model switch), and the history
entry carries `"model": true`.

Since 0.15.0 `apiError` `usage_limit_reached` with
`apiErrorParams.limit_kind` `model` is such a model quota too; its reset is
read from `quotaLimits`, else from `apiErrorParams.rate_limit_info`.
`usage_limit_reached` without that `limit_kind` is the account's limit, as
above. Since 0.15.0 a dequeue alone does not count as going on: it does
once a user row, an API request or an answer follows it. A user row that
Claude Code only records (`queueTranscriptOnly`) starts no turn.

Also since 0.15.0, a session that went back to `busy` because a screen
dialog closed goes `idle` when the wrapper has shown a free prompt box with
no work for 30 seconds and no reply and no hook has come since the dialog
closed. The daemon logs that, and for a screen dialog its option labels
(with its first line) and the label chosen with `key:<id>`, never the rest
of the dialog.

`limited` goes back to `null`, with a `sessions` update, when the turn
goes on or ends: Claude Code's resumption (a `resumed` history entry), an
answer that is no API error, UserPromptSubmit, the session ending or
restarting, or the owner's Esc. A Stop hook that comes while the reset is
still ahead is ignored, since Claude Code continues anyway; a limit still
set 3 minutes after `resetsAt` is given up and the session goes `idle`. A
limit with no `resetsAt` (`null`) is given up when the wrapper has shown a
free prompt box with no work on the screen for 2 minutes, and at the
latest after 5 hours (`type` `seven_day`: 7 days) plus the same 3 minutes. A
daemon that takes a session on again after a restart shows it `busy` and
`limited` when the limit is still ahead.

## Install and login

Since 0.5.24 the app can install an assistant that is missing and log one
in, without a terminal. Both run only when the owner asks (a click), for
the user the daemon runs as (with `root`, in `/root`), never system wide,
one task per assistant at a time.

- `{"type": "install", "ref", "assistant"}` (`rejected`: `unknown-assistant`,
  `already-installed`, `busy`). Claude Code comes from its official
  installer (`curl -fsSL https://claude.ai/install.sh | bash`, into
  `~/.local/bin/claude`). Codex (`@openai/codex`) and Kimi Code
  (`@moonshot-ai/kimi-code`) come from npm into a prefix of their own
  under `~/.local/share/pvai/`, with the system's Node when it is new
  enough (Codex 20, Kimi 22.19), else Node 22 from nodejs.org, checked
  against its `SHASUMS256.txt`, beside them; a wrapper in `~/.local/bin`
  starts each with that Node. The system's Node is never touched. Events
  `install` follow (`running` with `step` and the last line of output,
  then `done` or `failed`), at most 15 minutes. Then `assistants` with the
  new `installed`. Since 0.16.0 they also say how far the install is, see
  "Install progress".
  On Windows (since 0.16.0) the same events come from a PowerShell script
  (Windows PowerShell 5.1), everything in the user's profile and without
  administrator rights. Claude Code comes from
  `https://claude.ai/install.ps1` (downloaded to a file, then run with
  TLS 1.2), into `%USERPROFILE%\.local\bin\claude.exe`. Codex and Kimi
  Code come from npm into `%LOCALAPPDATA%\pvai\n\<name>`, with the
  system's Node when it is new enough, else the Node 22 zip from
  nodejs.org for x64 or ARM64, checked and unpacked into
  `%LOCALAPPDATA%\pvai\`. Their launcher is
  `%USERPROFILE%\.local\bin\codex.cmd` or `kimi.cmd`; pvai knows it by
  its lines and starts its Node with the package's program itself, without
  cmd.exe, also for `--version`. pvai looks in that folder whatever its
  `PATH` is, and does not change the `PATH`. Kimi Code on Windows needs
  Git for Windows (Git Bash): without it the install says so and stops,
  before it loads anything. A group policy that forbids
  PowerShell scripts fails the install with a message that says so. A
  timeout or the daemon stopping ends the whole process tree (a job
  object).
- `{"type": "login", "ref", "assistant"}` (`rejected`: `unknown-assistant`,
  `not-installed`, `busy`) runs the assistant's own login in a
  pseudo-terminal, without a browser on the host, and reads link and code
  off its output:
  - Codex (since 0.6.1 through the app server, not the CLI):
    `account/login/start` with `chatgptDeviceCode` gives the `url`
    (`https://auth.openai.com/codex/device`) and a `code` such as
    `ABCD-12345`. When the server says `account/login/completed` the
    daemon asks `account/read`; `done` is sent only when that shows an
    account, else `failed` with the server's reason as `error`. If the
    app server is not ready within 30 seconds, the login is `failed`
    ("the Codex app server is not reachable"). `login-cancel` cancels it
    in the server too (`failed`, `error: "cancelled"`).
  - Kimi: `kimi login`: `url` with the code in it, and the `code`
    (30 minutes).
  - Claude Code: `claude auth login`: `url` only, then `code-needed`: the
    page shows a code after the sign-in, which the app sends with
    `{"type": "login-code", "ref", "assistant", "code"}` (`rejected`
    `no-login` when none waits for it); `waiting` again until it is through.
  - Claude Code with `"method": "token"`: `claude setup-token`, see
    "Claude token login".
  `login-cancel` ends it; after 30 minutes it ends by itself. The output's
  forms are the assistants' own and may change with their versions: `text`
  always carries the last line as it came.
- `{"type": "logout", "ref", "assistant"}` (since 0.5.39; `welcome.logout:
  true`) runs the assistant's own logout as a child process, `claude auth
  logout` (Codex: `account/logout` of its app server, then `account/read`). `rejected`: `unknown-assistant`, `not-installed`,
  `busy` (a login or logout of that assistant is running), `not-logged-in`
  (`loggedIn` is `false`), `not-supported` (Kimi Code has no logout
  command). Events `logout` follow (`running` with the last line of output
  as `text`, then `done` or `failed`; at most 1 minute), then `assistants`
  with `loggedIn` read again. Running sessions of that assistant are left
  as they are. For Claude Code the stored fallback token is deleted too,
  even when `claude auth logout` fails (see "Claude token login").
- `loggedIn` in `welcome.assistants` for all three: Claude Code from
  `claude auth status --json`, Codex from `codex login status` (exit status 0: a ChatGPT login or an API key), Kimi from
  its ACP answers (and `true` after a login went through); read with the
  versions, after every install, login and logout. `null` when not known.
- `welcome.assistants` lists every assistant pvai knows, installed or not
  (`installed: false`), so the app can offer to install it. The `claude`
  entry also has `loginMethod` and `tokenStored` (see "Claude token login").

### Install progress

Since 0.16.0 an `install` event of state `running` that has a `step` also
carries, so that the app can draw a moving bar:

- `steps`: how many steps this install has in all, the same number for the
  whole install. Only steps that happen are counted: `download`, `check` for
  Claude Code; `node`, `npm`, `check` for Codex and Kimi Code, or `npm`,
  `check` when a Node that is new enough is there already.
- `stepIndex`: the running step, 1 to `steps`.
- `expectSeconds`: how long this step typically takes on an ordinary machine
  and line. An estimate for a smooth bar, not a limit: a step may take far
  less or far longer.
- `percent`: a whole number, 0 to 100, only while a step runs whose size
  pvai knows. Today that is the download of the Node tarball in `node`; it
  stays at 100 while the file is checked and unpacked. An event follows when
  the whole percent has changed (values may be skipped), it never goes back,
  and other events of that step repeat the current value. When the server
  does not tell the size, there is no `percent`.

A field that does not apply is left out, never `null` or a placeholder 0.
Events of state `done` and `failed` have none of the four.

### Claude token login

Claude Code on macOS can fall back to the Keychain (`/usr/bin/security`),
and every session then risks a prompt. A long-lived token in the
environment (`CLAUDE_CODE_OAUTH_TOKEN`) beats the Keychain, so pvai can keep
one itself and hand it to Claude Code, also with no app running and on a
host that has no app. It is only a fallback: where the account login works
it is not used. `welcome.tokenLogin: true` says the daemon knows both
requests below.

- `{"type": "login", "ref", "assistant": "claude", "method": "token"}` runs
  `claude setup-token` in the login terminal (1000 columns wide, so that it
  does not wrap its link; a wrapped link or token is put together anyway).
  Same events as `claude auth login`: `url`, then `code-needed` (the page's
  code goes back with `login-code`), then `done` or `failed`. The token it
  prints is recognized (`sk-ant-oat` and URL-safe characters), stored and
  never sent on: with this method `text` holds fixed words only (`Waiting
  for the sign-in`, `Waiting for the code`, `Token stored`), never the
  output. `setup-token` exiting successfully without a recognized token is
  `failed` with `error: "token-not-recognized"`; the app then offers the
  paste field (`set-token`). A failing exit is `failed` with `error:
  "setup-token failed"`. `rejected`: as for `login`, and `bad-method` for an
  unknown `method` (or `token` for another assistant). The login code is
  typed into the terminal and logged nowhere. On macOS this method may
  prompt once for the Keychain (`claude setup-token` itself touches it).
- `{"type": "set-token", "ref", "assistant": "claude", "token"}` stores a
  token the owner pasted. The only check is local: a non-empty string of up
  to 1024 printable characters without whitespace, else `rejected` with
  `bad-token`. Claude Code is not started to check it, so a paste never
  causes a Keychain prompt. `rejected` also: `unknown-assistant`,
  `not-supported` (not Claude), `busy` (a login or logout of Claude runs),
  `cannot-store-token`. Answer: `{"type": "token-set", "ref", "assistant":
  "claude"}`, then `assistants`. Set only: no message, log line or event
  ever returns the token. What else happens depends on the decision below:
  with the account login missing the token is the fallback at once and
  `claude auth status --json` runs once with it (never one without it);
  with the account logged in, or a token in the daemon's environment, the
  token is on standby and nothing runs.
- Where: the file `claude-token` in pvai's config directory
  (`~/.config/pvai`, `$XDG_CONFIG_HOME/pvai`), mode 0600, one line, written
  to a 0600 temp file in that directory and renamed: never readable by
  others, not even briefly. Next to it the empty marker file
  `claude-token-active` (0600) says that the fallback is active.
- The decision, cached: the daemon runs `claude auth status --json` without
  the token only where it checks the login anyway (at its start, on a `hello`
  when the versions are old, after every install, login and logout), never
  before a session start and not on a timer (on a Mac with a damaged
  Keychain that very call prompts). `loggedIn: true`: the fallback is
  inactive (marker removed), starts get no token. `loggedIn: false` and a
  token file: the fallback is active (marker created) and the status is read
  again with the token, whose answer is the `loggedIn` shown. `loggedIn:
  false` and no file: inactive, `loginMethod: "none"`. An unreadable answer
  leaves the decision as it was.
- Who gets it, while the fallback is active: every Claude Code start as
  `CLAUDE_CODE_OAUTH_TOKEN` in its environment, never on a command line.
  All sessions are `pvai run` wrappers, the app's detached ones and the
  owner's in a terminal, and a wrapper does not talk to the daemon for this:
  at every launch of claude (a `restart`'s relaunch too) it adds the token
  when the marker exists, the file exists and its own environment has no
  `CLAUDE_CODE_OAUTH_TOKEN`. The daemon's status run with the token gets it
  in its environment likewise. Only Claude Code gets it: the wrapper adds it
  when the basename of the command is `claude` or the command is the
  program `PVAI_CLAUDE` / the search finds; `pvai run -- COMMAND` with
  another command never gets the token.
- Since 0.10.0: the wrapper also sets `CLAUDE_CODE_ENABLE_PROMPT_SUGGESTION=false`
  for Claude Code unless its own environment already has that variable.
- Precedence: a `CLAUDE_CODE_OAUTH_TOKEN` that is already in a process's
  environment (the daemon's or the wrapper's shell) is left alone and the
  file is never applied over it. Without it the file is a fallback as
  above.
- `loginMethod` of the `claude` entry in `welcome.assistants` and
  `assistants`: the login in effect, `"token"` (the fallback is active, or
  the daemon's environment has a token), `"account"`, or `"none"` (the account
  is not logged in and there is no token to fall back to). `tokenStored`:
  whether a token file exists (standby or not). The token itself is never
  sent.
- `logout` of Claude deletes the token file and the marker, and forgets the
  decision, even when `claude auth logout` fails; the status is read again
  afterwards. A token in the daemon's own environment is not removed by it.
- Limit: `claude auth status --json` does not check a token against the
  server. Any value in `CLAUDE_CODE_OAUTH_TOKEN` reads as `loggedIn: true`
  (`authMethod: "oauth_token"`, tried with an obviously fake token on Claude
  Code 2.1.319). So an expired or revoked token is never seen as `loggedIn:
  false`; it shows through the `login` attention of the session that
  needed it (see "Login problems": Claude Code writes an
  `authentication_failed` API error with status 401 into the transcript and
  shows "Not logged in" in its footer). pvai does not probe the network
  for it.

## Agent skill (since 0.8.0)

The daemon installs its embedded skill `skills/pvai/SKILL.md` on start, to
`~/.claude/skills/pvai/SKILL.md` and `~/.agents/skills/pvai/SKILL.md`. A
file is written when missing or an outdated copy of ours, i.e. its
frontmatter holds `managed-by: pvai`. A file without that marker (the
owner's own) and a symlink are never touched.

- `welcome.skill` says what happened at start:
  ```json
  {"name": "pvai", "summary": "pvai skill: voice prompts and \ud83d\udd0a, copyable ! commands, ...",
   "targets": [{"path": "/home/x/.claude/skills/pvai/SKILL.md", "status": "written"},
               {"path": "/home/x/.agents/skills/pvai/SKILL.md", "status": "user file"}]}
  ```
  `status` is `written`, `up to date`, `user file`, `symlink` or `error`
  (the target then also has `"error": "reason"`). `summary` is one short
  line (it fits a status bar).
  A guest's `welcome` has no `skill`.
  Nor has it `user` or `installed` (the owner's login name and installed
  assistant versions), and a guest never gets the owner's directories: its
  `sessions` entries have no `cwd`, and the `uploaded` events it gets (an upload
  into its own session by someone else) have no `path`, only `name` and `size`
  (the answer to a guest's own upload keeps the `path` it needs for `files`).
- An app may show `summary` briefly when it creates or connects to a
  session. `pvai run` prints it too (stderr, only on a terminal), plus a
  line for each target that is a user file, a symlink or an error.

## Versions and updates

- `welcome.installed`: the version of each assistant installed on this
  host, by `name`, e.g. `{"claude": "2.1.314", "codex": "0.166.0"}` (from
  `claude --version` and `codex --version`, read at start and again on a
  `hello` when older than 10 minutes). A missing key means unknown. The
  field's presence means the daemon understands `update`.
- `Session.usage.version`: the version the session runs (see "Sessions"
  and "Codex sessions").
- `welcome.version` is the running daemon's version. An update of pvai does
  not restart the daemon: `welcome.installedVersion` (since 0.15.0) is what
  `--version` of the file at the daemon's own path says, when that differs.
  The daemon asks only after that file changed (noticed at a `hello` or
  within its periodic work), in the background, so the `welcome` of the
  `hello` that notices it does not carry it yet. The `pvai` commands a person
  reads say on stderr that the daemon should be restarted
  (`pvai daemon restart`), except when they are run inside a session.
- `welcome.installedBy` (since 0.16.1): how pvai was installed on this host,
  so that an app can show the command that updates it; looked up once at the
  daemon's start. `homebrew`; `apt` (Debian package, with the package list of
  apt.phisys.com) or `deb` (Debian package without it, such as a downloaded
  file); `zypper` or `dnf` (a host with an rpm database); `pkg` (the macOS
  installer package); `msi` (the Windows installer). Absent means not known,
  such as a build or a copy by hand; an app takes a value it does not know the
  same way.
- `{"type": "update", "ref"}` runs `claude update` and `codex update` (one
  at a time per assistant; a second `update` while one runs only reports)
  and answers
  ```json
  {"type": "updated", "ref": 1, "installed": {"claude": "2.1.314", "codex": "0.166.0"},
   "changed": {"codex": ["0.162.1", "0.166.0"]}, "errors": {"claude": "..."}}
  ```
  `changed` and `errors` are `{}` when nothing happened; an error is the
  last line of the updater's output (e.g. "needs root"), "timed out" after
  10 minutes, or "not installed". Running sessions are never stopped or
  restarted for an update: they keep the version they started with until
  they end, and new sessions get the new one.

## Renaming a session

`{"type": "rename", "ref", "session", "label"}` (since 0.5.74, `welcome.rename:
true`) renames a running session. The daemon trims the label (spaces, tabs,
CR, LF at both ends) and answers `{"type": "renamed", "ref", "session",
"label"}` with the trimmed label; every app then hears the new label in
`sessions`. Otherwise `{"type": "rejected", "ref", "session", "reason"}`:

- `unknown-session`: no such session on this host (or it has ended).
- `bad-label`: empty after trimming, not a string, longer than 64 bytes, or
  holding a control character (below 0x20, or 0x7f; a newline inside counts).
- `taken`: another session on this host already has exactly that label.
  Renaming a session to the label it has is a success and changes nothing.

A rename stays over restarts:

- Claude sessions: the daemon sends the wrapper `{"type": "label", "label"}`
  (daemon to `pvai run`, since 0.5.74); the wrapper keeps it and sends it as
  `label` in every later `register`, so a wrapper that registers again after
  a daemon restart brings the new name, not the one from its command line.
  Nothing else sets a Claude session's label afterwards. A session the daemon
  replaces for a `restart` starts with the current label.
- Codex and Kimi sessions are rebuilt from the assistant's own state, which
  does not know the name. The daemon keeps these renames in
  `~/.config/pvai/labels.json` (`$XDG_CONFIG_HOME/pvai`; mode 0600), a JSON
  object from `"<assistant>/<session id>"` (such as `"codex/019a..."`) to the
  label. The name is put on the session whenever it is created again, and
  from then on a label from the assistant's title or from `start.label` does
  not replace it. `forget` of the conversation removes the entry.

## Restart

A session whose `usage.version` is older than `welcome.installed` gets the
new version by starting again; `restart` does that without losing the
conversation or the tab:

- Only a `restartable` session in `idle` without a `draft`; a running turn,
  an open dialog or the owner's unsent words are refused with `busy`. The one
  dialog that may be left is the `screen` of a failed Return with
  `dialogInfo.reason` `update-installed` (since 0.11.0, 0.5.80).
- The wrapper ends Claude Code (SIGHUP, after 5 s SIGKILL) and starts it
  again in a fresh pseudo-terminal of the same `pvai run`, with the same
  arguments except that `--continue` and `--resume [id]` give way to
  `--resume <claudeSession>`. In a terminal the owner sees Claude Code
  start again; `pvai attach` viewers stay attached. The session keeps its
  queue.
- In a `detached` session whose `pvai run` is older than the daemon (`stale`)
  the wrapper is replaced instead (since 0.5.61): it ends, the session leaves
  the list for a moment, and a new `pvai run` of the installed version takes
  its `id`, label and folder and resumes the conversation. `pvai attach`
  viewers end ("the session ended"); attach again. Prompts still queued are
  `dropped` with `kept` and queued again once the conversation is back,
  without their files (see "Kept prompts"). The `args` of its `start` are not
  passed on. A wrapper newer than the daemon is not replaced: it restarts
  Claude Code inside itself, as above.
- The session keeps its `id` and label. It is `starting` until
  Claude Code's `SessionStart` (then `idle`, and what was queued goes in);
  if Claude Code writes the resumed conversation into a new transcript,
  subscribers get `history` again. `usage.version` follows with the first
  status line.
- An initial prompt given as an argument of `pvai run -- claude "..."`
  would be sent again; sessions the app starts never have one.

## Support report (since 0.16.0)

For a bug report: one request for what helps to understand a problem. The
daemon sends it nowhere else; the owner reads it and decides what to share.

- `welcome.report` is `true` for owner devices and local apps. A guest's
  `welcome` does not have it.
- Request, on the normal connection: `{"type": "report", "ref": R}`.
- Answer, one line:

  ```json
  {"type": "report", "ref": R, "version": 1, "time": "2026-01-02T17:40:12+01:00",
   "sections": [{"id": "system", "title": "System", "text": "..."}]}
  ```

  `time` is local time with its offset from UTC. `title` is English and
  `text` is plain text. The whole line stays under 512 KiB.
- `{"type": "rejected", "ref": R, "reason": "guest-denied"}` for a guest,
  `"reason": "busy"` while another report is being built.
- The answer comes within about 15 seconds. The daemon goes on with its other
  work meanwhile. A part that cannot be read, or not in time, says so in its
  section; a section is never left out.
- The answer holds no link to where a problem is reported.

The sections, in this order. Later versions may add more, and a client shows
whatever comes.

| `id` | holds |
|---|---|
| `system` | the pvai version, the operating system, architecture and kernel or build, where the program is and how it was probably installed, the time zone offset, the host name, and whether it runs as root (not the user's name) |
| `service` | whether the daemon runs, since when and how it was started, the protocol version, the app port, direct access, whether the pvai on disk is another version, and the sessions (id, assistant, state, working directory; no prompts, no titles) |
| `assistants` | each assistant: installed or not, version, program, logged in (yes, no, not known) |
| `access` | the paired devices (name, added, last seen, guest or owner, the TLS 1.2 mark, fingerprint), how many addresses are blocked, whether a pairing window or an invitation is open (never a code or a link) |
| `log` | the end of the daemon's log: at most 500 lines and at most 256 KiB, cut at the start of a line; when it was shortened the first line says so, such as `(the last 500 lines)`. From `daemon.log` and `daemon.log.old`, under systemd from the journal of the daemon's unit (`journalctl -o short-iso --no-hostname`) |

Every section's text goes through these replacements, and only these:

- the home directory of the daemon's user becomes `~`, also where a folder
  is named after it with `-` for every other character (`-home-ann-proj`
  becomes `~-proj`; Claude Code names its project folders so);
- a fingerprint (52 characters of base32) becomes its first 8 characters and `…`;
- what has the shape of a token or key becomes `<token>`: `sk-` and `sk-ant-`
  keys, a `Bearer` value, a JSON Web Token, and any run of 40 or more letters,
  digits, `-` and `_` that has both letters and digits;
- a URL with a query string or fragment keeps scheme, host and path and gets
  `?…` for the rest; a user and password before the host are left out; a
  `pvai://` or `pvai:` pairing link becomes `<pairing link>`.

They do not make the text anonymous. It can name folders, devices and hosts,
and the log can hold the first words of prompts and parts of a screen.

`pvai report` prints the same as plain text. Without a daemon it says so and
tells what it can from the files and the log.

## Testing (since 0.11.0)

A hidden command lets an app developer see the `undelivered` dialog on a real
Claude Code session: `pvai test-undelivered SESSION [--reason CODE] [--in-box]`
(not in the usage text). `CODE` is one of the reasons above (`drawing`,
`no-box`, `draft`, `typing`, `held`, `paste-not-shown`,
`return-ignored`, `update-installed`; default `paste-not-shown`). It sends the
daemon `{"type": "testUndelivered", "ref", "session", "reason", "inBox"}` and
answers `{"type": "testArmed", "ref", "session", "reason", "inBox"}`, or
`rejected` with `unknown-session`, `not-supported` (not Claude Code, a
wrapper that does not verify, or `--in-box` without `clear` or with a wrapper of another version), `bad-reason` (also `dialog`: a real dialog never ends as `undelivered`),
or `not-local` (from an app connection or a guest; only the local socket may).

The next prompt delivered to that session then ends undelivered at once, as a
real give-up: the `undelivered` dialog with that `reason`, the prompt at the
front of `queued`, attention `undelivered`. Without `--in-box` nothing is
typed and `inBox` is `false`. With `--in-box` the wrapper pastes the prompt
without pressing Return (`type` with `noReturn: true`, answered by `typed`
`ok: true`, `how: "pasted"` and the screen) and the dialog has `inBox: true`;
`allow`, `deny` and `send` then behave as for a real prompt in the box. The
flag is one shot, kept in memory only, and gone after use, `interrupt`,
`restart` or a daemon restart. `--in-box` is `not-supported` unless the session's wrapper has the daemon's own version (an older one would press the Return).

## Conversation entries

The daemon follows the session's transcript (Claude Code's own file, whose
format is internal and changes) and passes on what the owner should see, in
this stable shape. Entries arrive when Claude Code writes them: a text block
or a tool call when it is complete, not token by token, usually within half
a second.

```json
{"id": "886a7876-...", "time": "2026-10-28T20:19:35.872Z", "kind": "text",
 "text": "Done: the echo printed `pvai-ok`.", "tool": "Bash", "error": false}
```

| `kind` | fields | what it is |
|---|---|---|
| `prompt` | `text`, `from` | what the owner sent, typed or spoken (with its `🎙 `); also one submitted while a turn runs, which Claude Code 2.1.x writes only as a `queued_command` attachment; `from` (since 0.7.0, optional) is the name of the guest who sent it (see "Sharing a session") |
| `text` | `text` | Claude's words, markdown (up to 64 KiB) |
| `tool` | `tool`, `text`, `file`, `files`, `call` | a tool call; `text` is one line saying what it does; `file`, when present, names the file whose content the result shows (a `Read`, or a shell command that names exactly one file), so an app can colour it by its extension; `files` (since 0.12.1) instead of `file` when a shell command names several: each word that looks like a file (a name with an extension; no options, patterns or variables), once, in order, at most 8; some may be no file at all (`com.example.App`), so an app takes the ones whose extension it knows and, when they differ in language, picks by the output; `call` (since 0.15.0) is an opaque string (at most 128 bytes), the same on a `tool` entry and on the `result` that answers it; absent when the assistant gave none. With parallel calls it is the only way to pair them |
| `result` | `tool`, `text`, `error`, `call` | what the tool returned, cut at 4 KiB (since 0.12.1 32 KiB for a subagent's report, tool `Agent` or `Task`, and for an edit's diff; a `history` answer keeps the newest results whole up to 1 MiB together and cuts older ones to 4 KiB); for an edit that went through (Claude Code's Edit, MultiEdit, Write; Codex's file changes; since 0.12.1) a unified diff of what it changed instead of the assistant's "file updated" note: `--- path`, `+++ path`, hunks, a new file as added lines, a deleted one as removed lines (since 0.12.1 also Kimi's edits: its `diff` contents, an absent `oldText` is a new file; a whole added or deleted file has `@@ -0,0 +1,N @@` or `@@ -1,N +0,0 @@`, N always given) |
| `interrupted` | | the owner stopped the turn |
| `limited` | `text`, `resetsAt`, `type`, `model` | since 0.5.50: the usage limit was hit; `resetsAt` (Unix seconds) and `type` (`five_hour`, `seven_day`) are null when the line has none; since 0.5.57 `model` is true for a model's own quota (Fable), which does not hold the session busy |
| `resumed` | | since 0.5.50, internal and optional: Claude Code went on by itself after a `limited`; an app that does not know the kind skips it |
| `command` | `text` | a slash command that ran in Claude Code itself (`/compact`, `/context`, `/model opus`), a shell command the owner typed with `!` (`! git status`), or `/compact` for a compaction Claude Code started itself (the context ran full, or idle before the prompt cache expired) |
| `answer` | `text`, `answeredBy` | since 0.7.0, the daemon's own entry, not from the transcript: a dialog was answered through pvai; `text` is the choice (cut at 200 bytes), `answeredBy` who (see "Sharing a session"); an app that does not know the kind skips it |
| `output` | `text` | what such a command printed (for `!`: stdout, then stderr), terminal colours removed, cut at 4 KiB (empty output is not passed on); since 0.11.0, the `output` that follows a `/compact` `command` (manual or started by Claude Code) is the compaction summary, cut at 64 KiB (see below) |

- Since 0.9.7 a compaction's summary follows its `/compact` `command`
  entry as an `output` entry (command first, then output; the output's `id` is
  the id of the summary line in the transcript, so it is stable across
  history reloads). Its text is the summary without Claude Code's wrapper (the
  "This session is being continued..." paragraph and the `<system-reminder>`
  tool list), starting at `Summary:`; cut at 64 KiB, like `text`. It is never a
  `prompt` and starts no turn. Codex compactions pass no summary (the
  app server does not give one).
- `id` is unique per transcript; an app that reconnects and subscribes again
  replaces its view with the `history`.
- The `say` of a turn may arrive before that turn's last `text` entry.
- Thinking, subagents' inner turns and Claude Code's own bookkeeping are not
  passed on.

## What gets spoken

- A prompt with `voice: true` reaches Claude prefixed with `🎙 ` (not a slash
  command, which must start with `/`). For such
  turns Claude ends its answer with one line that starts with `🔊 `: one or
  two plain sentences for the ear, in the chat language, no code, no paths.
- (Since 0.5.36) A turn the owner did not type counts as spoken when the
  owner's last own prompt was: a turn a finished background task or agent
  started, and an agent message the owner released (`[Message …]`). A
  prompt the owner typed ends that. The 🔊 convention says the same.
  (Since 0.5.54) A prompt the daemon typed itself decides by what it is,
  not by its text: a `voice: true` prompt is spoken, an agent message
  (`from`) leaves the state as it is, any other app prompt ends it. Only a
  prompt typed in the terminal (or after a daemon restart) is judged by its
  text, and Claude Code's `<pasted_content id="...">` frame around a long
  prompt is ignored there, in the transcript's `prompt` entries too.
- At the end of every turn the daemon sends `say`. `text` is the last `🔊 `
  line of the turn's final answer, without the marker. Without such a line:
  empty for a voice turn (the app speaks its own "done, details in the
  terminal" phrase), the first sentence of the answer (up to 200 chars,
  markdown stripped) otherwise.
- `voice` is `true` when the turn counts as spoken, and also whenever the
  final answer has a `🔊 ` line, even for a turn the owner typed: the line
  is written for the ear, so the app speaks it. `text` is that line, as
  before. Without a `🔊 ` line (or with an empty one) nothing changes:
  `voice` is whether the turn counts as spoken. This holds for every
  assistant (Claude Code, Codex, Kimi), they all end a turn through the same
  `say`.
- The app speaks `say` with `voice: true`; `voice: false` only when the user
  turned on "speak every turn".
- `attention` is spoken as the app's "<host>: Claude asks for permission"
  (or "… asks you something", "… asks to trust a folder") phrase unless
  muted.
- Fixed phrases belong to the app: English in the source, German through its
  translation, like every phi UI string. The daemon never sends prose of its
  own.

## Shared constants

Values both implementations must agree on, so neither drifts on its own.

- Config directory: `$XDG_CONFIG_HOME/pvai`, or `~/.config/pvai` when the
  variable is empty or unset. `token`, `server.key`, `devices.json` live
  there. Whoever creates it makes the base directory 0755 and `pvai` 0700.
- base32 (fingerprints, pairing codes): RFC 4648 alphabet in lower case
  (`a`-`z`, `2`-`7`), no padding. A decoder accepts upper case as lower
  case; it rejects every other character, a trailing group of 5 or more
  bits, and non-zero leftover bits. The daemon and the app decode the same string to the same
  bytes or both refuse it.
- Pairing proof: 32 bytes of TLS exporter output (RFC 8446 7.5) with the
  label `EXPORTER-pvai-pair` and an empty context.
- Environment of an assistant process (the daemon's wrapper, the app's login
  check): remove every `CLAUDE_CODE_*` variable except
  `CLAUDE_CODE_OAUTH_TOKEN` and `CLAUDE_CODE_GIT_BASH_PATH` (Windows), and
  `CLAUDECODE`, `PVAI_ID`, `PVAI_SOCK`. The
  prefix marks a nested session and would make Claude Code refuse to start;
  the OAuth token is the owner's login and stays, the path is where their Git
  Bash is.
- Finding `pvai`, `claude`, `codex`: the directories of `PATH` first (empty
  entries skipped), then `~/.local/bin`, `/usr/local/bin`,
  `/opt/homebrew/bin`; the first regular executable file wins, symlinks
  followed. An app started from Finder has a short `PATH`, which is what the
  three fixed directories are for. The daemon takes `PVAI_CLAUDE` as the
  path of `claude` before any search, with no fallback when it is set but
  not executable.
