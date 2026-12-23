# pvai: Claude Code and Codex sessions reachable by voice from the PhiVoice AI app.
# Builds on Fedora, EPEL/RHEL 9 and 10 and openSUSE Tumbleweed (x86_64, aarch64).
# Mirrors debian/rules: Release build, tests off. The Debian package also puts
# the firewalld service and the fail2ban filter/jail in place; here they go to
# %%{_docdir}/pvai/contrib (docs/INSTALL.md says how to use them).

Name:           pvai
%global upstream_version 0.14.0
Version:        0.14.0
Release:        1%{?dist}
Summary:        Claude Code and Codex sessions reachable by voice (PhiVoice AI host side)
License:        Apache-2.0 AND MIT
URL:            https://github.com/Phisys-Ltd/pvai
Source0:        https://github.com/Phisys-Ltd/pvai/archive/refs/tags/v%{upstream_version}.tar.gz#/%{name}-%{upstream_version}.tar.gz

BuildRequires:  cmake >= 3.21
BuildRequires:  gcc-c++
BuildRequires:  openssl-devel >= 3
%if 0%{?suse_version}
%global __builder ninja
BuildRequires:  ninja
BuildRequires:  nlohmann_json-devel
%else
BuildRequires:  ninja-build
# Fedora and EPEL: the source package is "json"; json-devel also provides
# nlohmann-json-devel.
BuildRequires:  json-devel
%endif

%description
The host side of PhiVoice AI. "pvai run -- claude" runs Claude Code in a
pseudo-terminal, "pvai codex" runs the Codex TUI on Codex's shared app
server; the daemon (started on demand) knows the host's live sessions and
lets the PhiVoice AI app on the Mac send prompts, answer dialogs, follow
the conversation and hear the end of each turn, directly over TLS once it
is paired (pvai listen, pvai pair) or over an ssh port forward.

Per user, once: "pvai install-hooks" adds the hooks and the status line to
~/.claude/settings.json.

%prep
%autosetup -n %{name}-%{upstream_version}
# The three license files share one name in the tree.
cp third_party/qrcodegen/LICENSE LICENSE-qrcodegen
cp third_party/mdns/LICENSE LICENSE-mdns

%build
%cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
%cmake_build

%install
%cmake_install
# Shipped by %%license below.
find %{buildroot} -name THIRD-PARTY-NOTICES -delete
install -d %{buildroot}%{_docdir}/%{name}/contrib
cp -a contrib/firewalld contrib/fail2ban contrib/ufw %{buildroot}%{_docdir}/%{name}/contrib/

%files
%license LICENSE LICENSE-qrcodegen LICENSE-mdns THIRD-PARTY-NOTICES
%doc README.md docs/INSTALL.md docs/PROTOCOL.md
%{_docdir}/%{name}/contrib
%{_bindir}/pvai

%changelog
* Mon Dec 21 2026 Marius Schumacher <marius.schumacher@phisys.com> - 0.14.0-1
- New upstream release 0.14.0

* Sat Dec 19 2026 Marius Schumacher <marius.schumacher@phisys.com> - 0.13.0-1
- New upstream release 0.13.0

* Thu Dec 17 2026 Marius Schumacher <marius.schumacher@phisys.com> - 0.12.1-1
- New upstream release 0.12.1

* Tue Dec 15 2026 Marius Schumacher <marius.schumacher@phisys.com> - 0.12.0-1
- New upstream release 0.12.0

* Mon Dec 14 2026 Marius Schumacher <marius.schumacher@phisys.com> - 0.11.0-1
- Initial RPM package
