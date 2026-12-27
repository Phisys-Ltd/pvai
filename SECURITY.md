# Security

## Supported versions

The latest release of pvai is supported. Please check that the problem is
still there with it.

## Reporting a vulnerability

Report it privately through GitHub's "Report a vulnerability":
https://github.com/Phisys-Ltd/pvai/security/advisories/new

Do not open a public issue for it.

Please include:

- the pvai version (`pvai --version`) and the operating system;
- what an attacker needs (a paired device, a guest invitation, an account on
  the host, only the network) and what they get;
- the steps to reproduce it, and a proof of concept if you have one.

Remove tokens, pairing links and other secrets from what you send.

## What pvai trusts

These are decisions. A report that shows only one of them is not a
vulnerability; one that gets around them is.

- **Programs that run as the daemon's user.** The daemon's local socket and
  the token for the local TCP port are readable by that user only, and the
  daemon does not ask which program is at the other end. Such a program can
  send a prompt to a session, mark it as spoken or as coming from another
  session, and propose a message under any sender's name (the owner still
  releases each proposed message in the app). A program that runs as you can
  read your files and type into your terminals anyway.
- **A paired owner device stands for the owner.** It can start an assistant
  in any directory and with any arguments (`start.args`), also ones that
  switch off the assistant's own questions. A guest of a shared session
  cannot start anything with arguments. Pair only devices that are yours, and
  remove a lost one with `pvai revoke`.
- **A pairing window can be used up by others on the network.** While
  `pvai pair` waits, a device that reaches the port can ask to pair by
  comparison code: one request at a time, 5 per address and 20 per window.
  It cannot pair unless the owner confirms its code on the host, but it can
  make the owner's own request by comparison code fail until `pvai pair` is
  run again. The link and the QR code of `pvai pair` do not use these
  requests.
