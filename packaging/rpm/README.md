# RPM packaging for pvai

`pvai.spec` builds pvai for Fedora, EPEL/RHEL 9 and 10 and openSUSE
Tumbleweed (x86_64 and aarch64) from the GitHub tag archive
(`https://github.com/Phisys-Ltd/pvai/archive/refs/tags/vVERSION.tar.gz`, the
same one the Homebrew formula uses). Like `debian/rules` it builds Release
with tests off. It installs `/usr/bin/pvai`, the licenses, the docs, and the
firewalld service, fail2ban filter/jail and ufw profile under
`/usr/share/doc/pvai/contrib` (the Debian package puts those in place itself;
see `docs/INSTALL.md`). `.copr/Makefile` is COPR's hook that makes the source
RPM from a checkout.

Status: the spec has not been built yet (nobody has run rpmbuild or mock on
it); treat the first COPR build as its test.

Build dependencies per distribution: `cmake` (3.21 or newer; RHEL 9 has
3.26), `ninja-build`, `gcc-c++`, `openssl-devel` (3), and
`json-devel` (Fedora and EPEL, provides `nlohmann-json-devel`) or
`nlohmann_json-devel` (openSUSE). The spec picks the right one.

RHEL 9 ships GCC 11. A read of `src/` found no C++20 feature beyond what
GCC 11 has (`std::filesystem`, `std::erase_if`, `<chrono>`, no `<format>`,
`<ranges>`, `<span>`, concepts, `<=>` or designated initializers), so the
spec does not use gcc-toolset. If the COPR build on `epel-9` fails on a
compiler error, add `BuildRequires: gcc-toolset-13-gcc-c++` under
`%if 0%{?rhel} == 9` and run the build with
`source /opt/rh/gcc-toolset-13/enable` at the top of `%build`.

## Local test (Codex or the owner)

```
mock -r fedora-rawhide-x86_64 --buildsrpm --spec packaging/rpm/pvai.spec --sources /tmp/pvai-src
mock -r fedora-rawhide-x86_64 --rebuild /var/lib/mock/fedora-rawhide-x86_64/result/pvai-*.src.rpm
```

with the tag archive downloaded into `/tmp/pvai-src` first
(`spectool -g -C /tmp/pvai-src packaging/rpm/pvai.spec`). Without mock, in a
container: `podman run --rm -v $PWD:/src:Z fedora:latest bash -c 'dnf -y
install rpm-build rpmdevtools dnf-plugins-core && cd /src && dnf -y
builddep packaging/rpm/pvai.spec && spectool -g -R packaging/rpm/pvai.spec
&& rpmbuild -ba packaging/rpm/pvai.spec'`. Repeat with `rockylinux:9`
(enable `crb` and `epel-release` first), `almalinux:10` and
`opensuse/tumbleweed`.

## COPR (owner steps)

1. Fedora Account System account (https://accounts.fedoraproject.org),
   accept the Fedora Project license agreement.
2. https://copr.fedorainfracloud.org: sign in, "New Project". Name `pvai`
   (user or group project, for example `phisys/pvai`). Chroots:
   `fedora-rawhide`, the two newest `fedora-NN`, `epel-9`, `epel-10`,
   `opensuse-tumbleweed`, each for `x86_64` and `aarch64`. Turn "Follow
   Fedora branching" on. The sources come from the SCM step, so builds
   need no internet access.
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

Users then run, on Fedora and EPEL:

```
sudo dnf copr enable phisys/pvai
sudo dnf install pvai
```

and on openSUSE the repo file from the project's page (Repos, "opensuse-
tumbleweed"), followed by `sudo zypper install pvai`.
