# pvai: Claude Code, Codex and Kimi Code sessions reachable by voice from the PhiVoice AI app.
# One build on RHEL 9 (or Rocky/Alma 9) serves every RPM distribution; see
# packaging/rpm/README.md for how to build it and where it was tested.
# Mirrors debian/rules: Release build, tests off, and the firewalld service and
# fail2ban filter/jail in place. The ufw profile only goes to the docs: the RPM
# distributions do not use ufw.

Name:           pvai
Version:        0.16.1
Release:        1%{?dist}
Summary:        Claude Code, Codex and Kimi Code sessions by voice (PhiVoice AI host side)
License:        Apache-2.0 AND MIT AND Unlicense
URL:            https://github.com/Phisys-Ltd/pvai
Source0:        https://github.com/Phisys-Ltd/pvai/archive/refs/tags/v%{version}.tar.gz#/%{name}-%{version}.tar.gz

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

Suggests:       openssh-server

%description
The host side of PhiVoice AI. "pvai run -- claude" runs Claude Code in a
pseudo-terminal, "pvai codex" runs the Codex TUI on Codex's shared app
server; the daemon (started on demand) knows the host's live sessions and
lets the PhiVoice AI app send prompts, answer dialogs, follow
the conversation and hear the end of each turn, directly over TLS once it
is paired (pvai listen, pvai pair) or over an ssh port forward.

Per user, once: "pvai install-hooks" adds the hooks and the status line to
~/.claude/settings.json.

%prep
%autosetup -n %{name}-%{version}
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
install -Dpm0644 contrib/firewalld/pvai.xml %{buildroot}%{_prefix}/lib/firewalld/services/pvai.xml
install -Dpm0644 contrib/fail2ban/filter.d/pvai.conf %{buildroot}%{_sysconfdir}/fail2ban/filter.d/pvai.conf
install -Dpm0644 contrib/fail2ban/jail.d/pvai.conf %{buildroot}%{_sysconfdir}/fail2ban/jail.d/pvai.conf
install -d %{buildroot}%{_docdir}/%{name}/contrib
cp -a contrib/ufw %{buildroot}%{_docdir}/%{name}/contrib/

%files
%license LICENSE LICENSE-qrcodegen LICENSE-mdns THIRD-PARTY-NOTICES
%doc README.md docs/INSTALL.md docs/PROTOCOL.md
%{_docdir}/%{name}/contrib
%{_bindir}/pvai
# firewalld and fail2ban are not required, so their directories are co-owned.
%dir %{_prefix}/lib/firewalld
%dir %{_prefix}/lib/firewalld/services
%{_prefix}/lib/firewalld/services/pvai.xml
%dir %{_sysconfdir}/fail2ban
%dir %{_sysconfdir}/fail2ban/filter.d
%dir %{_sysconfdir}/fail2ban/jail.d
%config(noreplace) %{_sysconfdir}/fail2ban/filter.d/pvai.conf
%config(noreplace) %{_sysconfdir}/fail2ban/jail.d/pvai.conf

%changelog
* Tue Dec 29 2026 Marius Schumacher <marius.schumacher@phisys.com> - 0.16.1-1
- New upstream release 0.16.1

* Sun Dec 27 2026 Marius Schumacher <marius.schumacher@phisys.com> - 0.16.0-1
- New upstream release 0.16.0

* Sat Dec 26 2026 Marius Schumacher <marius.schumacher@phisys.com> - 0.15.1-1
- New upstream release 0.15.1

* Fri Dec 25 2026 Marius Schumacher <marius.schumacher@phisys.com> - 0.15.0-1
- New upstream release 0.15.0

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
