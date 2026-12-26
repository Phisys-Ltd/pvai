# RPM packaging for pvai

One binary RPM, built on Rocky 9, serves every RPM distribution; there are no
per-distribution builds. Like `debian/rules` the spec builds Release with tests
off. It installs `/usr/bin/pvai`, the licenses and notices, the docs, the
firewalld service (`/usr/lib/firewalld/services/pvai.xml`) and the fail2ban
filter and jail (`/etc/fail2ban/`, the jail is off), as the Debian package does;
firewalld and fail2ban are not required. The ufw profile only goes to the docs.
`Source0` is the GitHub tag archive
(`https://github.com/Phisys-Ltd/pvai/archive/refs/tags/vVERSION.tar.gz`, the
same one the Homebrew formula uses). `.copr/Makefile` is COPR's hook that makes
the source RPM from a checkout.

## Build

In a `rockylinux:9` container. `json-devel` comes from EPEL and `ninja-build`
from CRB, so both must be enabled. From the top of a checkout (replace
`0.15.1` by the spec's `Version`):

```
mkdir -p /tmp/pvai-rpm
git archive --prefix=pvai-0.15.1/ -o /tmp/pvai-rpm/pvai-0.15.1.tar.gz HEAD
cp packaging/rpm/pvai.spec /tmp/pvai-rpm/
podman run --rm -v /tmp/pvai-rpm:/w:Z rockylinux:9 bash -ec '
    dnf -y install rpm-build dnf-plugins-core epel-release
    crb enable
    dnf -y builddep /w/pvai.spec
    rpmbuild -ba --define "_sourcedir /w" --define "_topdir /tmp/rb" /w/pvai.spec
    cp /tmp/rb/RPMS/*/pvai-[0-9]*.rpm /tmp/rb/SRPMS/*.rpm /w/'
```

For a release, take the tag instead of `HEAD`, or download `Source0` with
`spectool -g -C /tmp/pvai-rpm /tmp/pvai-rpm/pvai.spec` (package `rpmdevtools`).

RHEL 9's GCC 11 builds it as it is, no gcc-toolset.

## Where the el9 package runs

Tested 2026-12-23, aarch64 tested, x86_64 not yet. Install, `pvai --version`,
the daemon with its token and `pvai listen`, and removal:

| built on | runs on                      | result |
|----------|------------------------------|--------|
| Rocky 9  | Rocky 9 (el9)                | ok     |
| Rocky 9  | AlmaLinux 10 (el10)          | ok     |
| Rocky 9  | Fedora 45 (pulls openssl3-libs) | ok  |
| Rocky 9  | openSUSE Leap 16.0           | ok     |
| Rocky 9  | openSUSE Tumbleweed          | ok     |

Do not ship a build made on Fedora: Fedora 45 builds against OpenSSL 4, and
that package needs `libcrypto.so.4`, which openSUSE Leap 16.0 and Tumbleweed do
not have. An el10 build needs a newer glibc than el9 has.

To install a built package: `sudo dnf install ./pvai-*.rpm`, on openSUSE
`sudo zypper --no-gpg-checks install ./pvai-*.rpm` (the package is not signed).

## COPR (owner steps)

1. Fedora Account System account (https://accounts.fedoraproject.org),
   accept the Fedora Project license agreement.
2. https://copr.fedorainfracloud.org: sign in, "New Project". Name `pvai`
   (user or group project, for example `phisys/pvai`). Chroots: `epel-9`
   only, for `x86_64` and `aarch64` (one build for all, see above). The
   sources come from the SCM step, so builds need no internet access.
3. API token: https://copr.fedorainfracloud.org/api (shows the config
   block) and save it as `~/.config/copr` (mode 600). Install the client:
   `sudo dnf install copr-cli` or `pip install copr-cli`. Never commit or
   paste the token.
4. Register the package once (SCM, built with `.copr/Makefile`):

   ```
   copr-cli add-package-scm phisys/pvai --name pvai \
       --clone-url https://github.com/Phisys-Ltd/pvai.git \
       --commit main --spec packaging/rpm/pvai.spec --method make_srpm
   ```

## What a release does

The spec's `Version` must equal the tag, so a release bumps
`packaging/rpm/pvai.spec` (Version, a `%changelog` entry) together with
`debian/changelog` and CMake, and the tag `vX.Y.Z` points at that commit.

- By hand, after pushing the tag:

  ```
  copr-cli buildscm phisys/pvai \
      --clone-url https://github.com/Phisys-Ltd/pvai.git \
      --commit vX.Y.Z --spec packaging/rpm/pvai.spec --method make_srpm
  ```

  (`copr-cli build-package phisys/pvai --name pvai` rebuilds the registered
  package from its configured commit.)
- Automatic: in the COPR project, Settings, Integrations, copy the GitHub
  webhook URL, add it as a webhook (content type JSON) on
  Phisys-Ltd/pvai, and give the package `--webhook-rebuild on`
  (`copr-cli edit-package-scm ... --webhook-rebuild on`). COPR then rebuilds
  on pushes to the configured commit; to build exactly the tag, set the
  package's commit to empty or use the by-hand command in the release
  script. Check on the first release that the webhook builds the tag and not
  only the branch.

Users then run, on RHEL 9 and its rebuilds:

```
sudo dnf copr enable phisys/pvai
sudo dnf install pvai
```

On Fedora and el10, where the project has no chroot of their own, name the
chroot: `sudo dnf copr enable phisys/pvai epel-9-$(uname -m)`. On openSUSE,
install the `epel-9` package from the project's results with zypper. Neither
way can be tested before the project exists.
