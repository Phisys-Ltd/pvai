#include "setup.h"

#include "session.h" // trim, cut, oneLine

#include "sys.h"

#if defined(__APPLE__)
#include <util.h>
#elif !defined(_WIN32)
#include <pty.h>
#endif

#ifdef _WIN32
#include <shlobj.h>
#endif

#include <algorithm>
#include <filesystem>
#include <thread>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <regex>
#include <sstream>

namespace pvai {

namespace {

constexpr auto kInstallTime = std::chrono::minutes(15);
constexpr auto kLoginTime = std::chrono::minutes(30);
constexpr auto kLogoutTime = std::chrono::minutes(1);
// A stopped login or install gets this long after SIGTERM before SIGKILL.
constexpr auto kKillAfter = std::chrono::seconds(2);
constexpr std::size_t kMaxOutput = 64 * 1024;
// The marker lines of the install script (never an event's output line).
constexpr const char *kSteps = "pvai-steps: ";   // the plan: the names of all steps of this install
constexpr const char *kStep = "pvai-step: ";     // the step that runs now
constexpr const char *kPercent = "pvai-percent: "; // of a step whose size is known

// How long a step typically takes on an ordinary machine and line: estimates
// for a smooth bar in the app (`expectSeconds`), not limits. 0: not known.
int expectSeconds(const std::string &assistant, const std::string &step)
{
    if (step == "download")
        return assistant == "claude" ? 30 : 0; // Claude Code's official installer
    if (step == "node")
        return 20; // the Node 22 tarball from nodejs.org, checked and unpacked
    if (step == "npm")
        return assistant == "codex" || assistant == "kimi" ? 40 : 0; // `npm install` of the package
    if (step == "check")
        return 3; // `--version`
    return 0;
}
// `claude setup-token` is run in a terminal this wide, so that it does not
// wrap its link or its token; wraps are put together anyway.
constexpr int kTokenCols = 1000;
constexpr std::size_t kWrapMin = 40; // a line this long may go on in the next one
constexpr std::size_t kTokenMin = 40;

#ifndef _WIN32
// For claude: the official installer. For codex and kimi: npm into a
// prefix of their own under ~/.local/share/pvai, with a Node of the
// system's when new enough, else Node 22 from nodejs.org (checked against
// its SHASUMS256.txt) beside it; a wrapper in ~/.local/bin starts it with
// that Node. Nothing outside the home directory is touched.
// It finds out first whether Node has to be downloaded and then prints its
// plan. The tarball's size is asked for with a HEAD request; when it is
// known, the growing file is looked at while curl runs.
const char *const kInstall = R"SH(set -eu
step() { echo "pvai-step: $1"; }
a="$1"
tmp=""
trap '[ -z "$tmp" ] || rm -rf "$tmp"' EXIT
mkdir -p "$HOME/.local/bin"
case "$a" in
claude)
  echo "pvai-steps: download check"
  step download
  # To a file first, then run: a failed curl in a pipe would hand bash half a script (sh has no pipefail).
  tmp=$(mktemp -d)
  curl -fsSL https://claude.ai/install.sh -o "$tmp/install.sh"
  bash "$tmp/install.sh"
  ;;
codex|kimi)
  if [ "$a" = kimi ]; then need=22.19.0; pkg=@moonshot-ai/kimi-code; else need=20.0.0; pkg=@openai/codex; fi
  newEnough() {
    v=$("$1" -v 2>/dev/null | sed 's/^v//') || return 1
    [ -n "$v" ] || return 1
    printf '%s\n%s\n' "$need" "$v" | sort -t. -k1,1n -k2,2n -k3,3n -C
  }
  dir="$HOME/.local/share/pvai"
  node=""
  for c in "$dir/node/bin/node" "$(command -v node || true)"; do
    if [ -n "$c" ] && [ -x "$c" ] && newEnough "$c"; then node="$c"; break; fi
  done
  if [ -z "$node" ]; then
    echo "pvai-steps: node npm check"
    step node
    case "$(uname -s)" in Linux) os=linux;; Darwin) os=darwin;; *) echo "no Node for $(uname -s)"; exit 1;; esac
    case "$(uname -m)" in x86_64|amd64) m=x64;; aarch64|arm64) m=arm64;; *) echo "no Node for $(uname -m)"; exit 1;; esac
    base=https://nodejs.org/dist/latest-v22.x
    mkdir -p "$dir"
    tmp=$(mktemp -d)
    curl -fsSL "$base/SHASUMS256.txt" -o "$tmp/SHASUMS256.txt"
    file=$(awk -v want="-$os-$m.tar.gz" '{ if (substr($2, length($2) - length(want) + 1) == want) { print $2; exit } }' "$tmp/SHASUMS256.txt")
    [ -n "$file" ] || { echo "no Node 22 for $os-$m"; exit 1; }
    echo "downloading $file"
    size=$(curl -fsSLI --max-time 20 "$base/$file" 2>/dev/null | tr -d '\r' | awk '/^HTTP\// { n = "" } tolower($1) == "content-length:" { n = $2 } END { print n }') || size=""
    case "$size" in 0*|*[!0-9]*|?????????????*) size="";; esac
    if [ -z "$size" ]; then
      curl -fsSL "$base/$file" -o "$tmp/$file"
    else
      curl -fsSL "$base/$file" -o "$tmp/$file" &
      pid=$!
      last=""
      while kill -0 "$pid" 2>/dev/null; do
        if [ -f "$tmp/$file" ]; then
          p=$(( $(wc -c < "$tmp/$file") * 100 / size ))
          [ "$p" -le 100 ] || p=100
          [ "$p" = "$last" ] || { echo "pvai-percent: $p"; last=$p; }
        fi
        sleep 0.5 2>/dev/null || sleep 1
      done
      wait "$pid"
      [ "$last" = 100 ] || echo "pvai-percent: 100"
    fi
    if command -v sha256sum >/dev/null 2>&1; then sum=$(sha256sum "$tmp/$file" | awk '{print $1}'); else sum=$(shasum -a 256 "$tmp/$file" | awk '{print $1}'); fi
    grep -q "^$sum  $file\$" "$tmp/SHASUMS256.txt" || { echo "checksum mismatch for $file"; exit 1; }
    tar -xzf "$tmp/$file" -C "$dir"
    ln -sfn "$dir/${file%.tar.gz}" "$dir/node"
    rm -rf "$tmp"
    node="$dir/node/bin/node"
  else
    echo "pvai-steps: npm check"
  fi
  nodebin=$(dirname "$node")
  npm="$nodebin/npm"
  [ -x "$npm" ] || npm=$(command -v npm || true)
  [ -n "$npm" ] || { echo "Node $("$node" -v) has no npm"; exit 1; }
  step npm
  echo "npm install $pkg"
  PATH="$nodebin:$PATH" "$npm" install -g --prefix "$dir/$a" "$pkg"
  printf '#!/bin/sh\nPATH="%s:$PATH" exec "%s" "$@"\n' "$nodebin" "$dir/$a/bin/$a" > "$HOME/.local/bin/$a"
  chmod 755 "$HOME/.local/bin/$a"
  ;;
*)
  echo "unknown assistant $a"; exit 1
  ;;
esac
step check
"$HOME/.local/bin/$a" --version
)SH";
#else
// Windows: the same steps and marker lines from a PowerShell script (Windows
// PowerShell 5.1, which every Windows has). Written to
// <data>/install/<assistant>.ps1, fresh each time, run from there and removed
// with its folder <data>/t/<assistant> when the task ends. For claude: the
// official installer, to a file first, then run by a PowerShell of its own
// with TLS 1.2 switched on (the installer loads with Invoke-WebRequest); it
// installs %USERPROFILE%\.local\bin\claude.exe. For codex and kimi: npm into a prefix
// of their own, <data>/n/<name> (short, for the 260 character limit), with a Node as above (a zip, unpacked by
// the system's tar.exe); the launcher %USERPROFILE%\.local\bin\<name>.cmd starts
// the package's program with that Node. It names the folders by %USERPROFILE%
// and %LOCALAPPDATA%, as cmd.exe reads a batch file in the OEM code page, and
// spawnChild() (process_win.cpp) knows it by these lines and starts Node
// itself. Keep the two in step. curl.exe is System32's; PVAI_INSTALL_TOOLS_DIR
// in the daemon's environment names another folder (the tests only).
// Kimi Code on Windows needs Git for Windows: without its bash.exe the script
// stops before it loads anything. PVAI_INSTALL_GIT_ROOTS (';' between them)
// replaces the two Git folders under Program Files (the tests only).
// ASCII only: 5.1 reads the file as such.
const char *const kInstallPs = R"PS(param([string]$Assistant)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
# A daemon started from PowerShell 7 hands down its module path, which breaks 5.1.
$env:PSModulePath = "$PSHOME\Modules"
# Without .EXE in PATHEXT 5.1 opens a program like a document: no output, no exit code, and `exit` with none is a success.
if (";$env:PATHEXT;" -notmatch ';\.EXE;') { $env:PATHEXT = '.COM;.EXE;.BAT;.CMD' }
[Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false)
function Say($text) { [Console]::Out.WriteLine($text) }
trap { Say $_.Exception.Message; exit 1 }
# pvai's data folder: this script is in its install folder.
$data = Split-Path -Parent $PSScriptRoot
$tools = $env:PVAI_INSTALL_TOOLS_DIR
if (-not $tools) { $tools = "$env:SystemRoot\System32" }
$curl = Join-Path $tools 'curl.exe'
$tmp = Join-Path $data "t\$Assistant"
function New-Temp() {
    # Emptied first: a run that was ended may have left something.
    if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Recurse -Force }
    $null = [IO.Directory]::CreateDirectory($tmp)
    # Relative names in there: curl.exe and tar.exe take no character outside the ANSI code page.
    Set-Location -LiteralPath $tmp
}

# Kimi Code on Windows runs its commands in Git Bash and does not start without it. True when bash.exe is
# where Kimi Code (2.11.1) looks: KIMI_SHELL_PATH, beside each git.exe on the PATH and where that one's
# --exec-path points, then the usual folders.
function Find-GitBash {
    function Under($root) {
        foreach ($sub in 'bin\bash.exe', 'usr\bin\bash.exe') {
            if ([IO.File]::Exists($root.TrimEnd('\') + '\' + $sub)) { return $true }
        }
        return $false
    }
    $own = "$env:KIMI_SHELL_PATH".Trim()
    if ($own -and [IO.File]::Exists($own)) { return $true }
    foreach ($entry in "$env:PATH".Split(';')) {
        $dir = $entry.Trim().Replace('/', '\')
        if ($dir -notmatch '^(\\|[A-Za-z]:\\)') { continue }
        $dir = $dir.TrimEnd('\')
        $git = "$dir\git.exe"
        if (-not [IO.File]::Exists($git)) { continue }
        try {
            if (([IO.Path]::GetFileName($dir) -in 'cmd', 'bin') -and (Under ([IO.Path]::GetDirectoryName($dir)))) { return $true }
            $exec = "$(@(& $git --exec-path) | Where-Object { "$_".Trim() } | Select-Object -First 1)".Trim().Replace('/', '\')
            if ($LASTEXITCODE -ne 0 -or -not $exec) { continue }
            $parts = $exec.Split('\')
            $root = $null
            for ($i = $parts.Length - 1; $i -gt 0; $i--) {
                if ($parts[$i] -in 'mingw32', 'mingw64', 'ucrt64', 'clang64', 'clangarm64') {
                    $root = $parts[0..($i - 1)] -join '\'
                    break
                }
            }
            if (-not $root) { $root = [IO.Path]::GetFullPath("$exec\..\..") }
            if (Under $root) { return $true }
        } catch {
            continue
        }
    }
    $roots = @('C:\Program Files\Git', 'C:\Program Files (x86)\Git')
    if ($env:PVAI_INSTALL_GIT_ROOTS) { $roots = @($env:PVAI_INSTALL_GIT_ROOTS.Split(';')) }
    if ("$env:LOCALAPPDATA".Trim()) { $roots += "$env:LOCALAPPDATA".Trim().TrimEnd('\') + '\Programs\Git' }
    foreach ($root in $roots) {
        if ($root -and (Under $root)) { return $true }
    }
    return $false
}

switch ($Assistant) {
    'claude' {
        Say 'pvai-steps: download check'
        Say 'pvai-step: download'
        New-Temp
        # To a file first, then run: never half a script.
        & $curl -fsSL https://claude.ai/install.ps1 -o install.ps1
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        $script = Join-Path $tmp 'install.ps1'
        if (-not (Test-Path -LiteralPath $script) -or (Get-Item -LiteralPath $script).Length -eq 0) {
            Say 'the installer download is empty'
            exit 1
        }
        # Windows PowerShell 5.1 may not offer TLS 1.2 by itself: set it in the process that runs the installer.
        $run = @'
[Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false)
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
$global:LASTEXITCODE = 0
try { & "$PSScriptRoot\install.ps1" } catch { [Console]::Out.WriteLine($_.Exception.Message); exit 1 }
exit $LASTEXITCODE
'@
        [IO.File]::WriteAllText((Join-Path $tmp 'run.ps1'), $run, [Text.Encoding]::ASCII)
        # Its note on the PATH is left out: pvai finds claude.exe in there without it.
        & "$PSHOME\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File (Join-Path $tmp 'run.ps1') |
            ForEach-Object { if ($_ -notmatch 'is not in your PATH|^\W*Setup notes:\s*$') { Say $_ } }
        $code = $LASTEXITCODE
        if ($code -ne 0) { exit $code }
        $program = Join-Path $env:USERPROFILE '.local\bin\claude.exe'
    }
    { $_ -eq 'codex' -or $_ -eq 'kimi' } {
        if ($Assistant -eq 'kimi') {
            # Before anything is loaded: there is no use in an install that cannot start.
            if (-not (Find-GitBash)) {
                Say 'Kimi Code needs Git for Windows (Git Bash), which is not installed: https://git-scm.com/downloads/win'
                exit 1
            }
            $need = [version]'22.19.0'
            $package = '@moonshot-ai/kimi-code'
        } else {
            $need = [version]'20.0.0'
            $package = '@openai/codex'
        }
        # A path as the launcher writes it, or nothing when a batch file cannot name it.
        function Batch($path) {
            $path = [IO.Path]::GetFullPath($path)
            foreach ($name in 'LOCALAPPDATA', 'USERPROFILE') {
                $root = [Environment]::GetEnvironmentVariable($name)
                if (-not $root) { continue }
                $root = [IO.Path]::GetFullPath($root).TrimEnd('\') + '\'
                if ($path.StartsWith($root, [StringComparison]::OrdinalIgnoreCase)) {
                    $rest = $path.Substring($root.Length)
                    if ($rest -match '[^\x20-\x7E]|%') { return $null }
                    return "%$name%\$rest"
                }
            }
            if ($path -match '[^\x20-\x7E]|%') { return $null }
            return $path
        }
        function Fits($exe) {
            if (-not (Batch $exe)) { return $false }
            try {
                $v = (& $exe -v) -replace '^v', '' -replace '-.*$', ''
                return ($LASTEXITCODE -eq 0 -and [version]$v -ge $need)
            } catch {
                return $false
            }
        }
        function Invoke-Curl {
            & $curl @args
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        }
        $node = $null
        $candidates = @()
        if (Test-Path -LiteralPath $data) {
            $candidates += @(Get-ChildItem -LiteralPath $data -Directory -Filter 'node-v22*' | Sort-Object Name -Descending |
                ForEach-Object { Join-Path $_.FullName 'node.exe' })
        }
        $found = Get-Command node.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($found) { $candidates += $found.Source }
        foreach ($c in $candidates) {
            if ((Test-Path -LiteralPath $c) -and (Fits $c)) { $node = $c; break }
        }
        if ($node) {
            Say 'pvai-steps: npm check'
        } else {
            Say 'pvai-steps: node npm check'
            Say 'pvai-step: node'
            # The machine's own architecture, also when this process is an emulated one.
            $cpu = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment' -ErrorAction SilentlyContinue).PROCESSOR_ARCHITECTURE
            if (-not $cpu) { $cpu = $env:PROCESSOR_ARCHITEW6432 }
            if (-not $cpu) { $cpu = $env:PROCESSOR_ARCHITECTURE }
            if ($cpu -eq 'AMD64') { $arch = 'x64' } elseif ($cpu -eq 'ARM64') { $arch = 'arm64' } else { Say "no Node for $cpu"; exit 1 }
            $base = 'https://nodejs.org/dist/latest-v22.x'
            New-Temp
            Invoke-Curl -fsSL "$base/SHASUMS256.txt" -o SHASUMS256.txt
            $sum = $null
            foreach ($line in Get-Content -LiteralPath (Join-Path $tmp 'SHASUMS256.txt')) {
                if ($line -cmatch "^([0-9a-f]{64})  (node-v22\.[0-9.]+-win-$arch\.zip)$") {
                    $sum = $Matches[1]
                    $file = $Matches[2]
                    break
                }
            }
            if (-not $sum) { Say "no Node 22 for win-$arch"; exit 1 }
            Say "downloading $file"
            $size = [long]0
            foreach ($line in @(& $curl -fsLI --max-time 20 "$base/$file")) {
                if ($line -match '^HTTP/') { $size = [long]0 }
                elseif ($line -match '^content-length:\s*([1-9][0-9]{0,11})\s*$') { $size = [long]$Matches[1] }
            }
            $zip = Join-Path $tmp $file
            if ($size -eq 0) {
                Invoke-Curl -fsSL "$base/$file" -o $file
            } else {
                $info = New-Object System.Diagnostics.ProcessStartInfo
                $info.FileName = $curl
                $info.Arguments = "-fsSL `"$base/$file`" -o `"$file`""
                $info.WorkingDirectory = $tmp
                $info.UseShellExecute = $false
                $process = [System.Diagnostics.Process]::Start($info)
                $last = -1
                while (-not $process.WaitForExit(500)) {
                    # Opened to read the length: the folder's entry of a growing file is behind.
                    try {
                        $stream = [IO.File]::Open($zip, 'Open', 'Read', 'ReadWrite, Delete')
                        $length = $stream.Length
                        $stream.Close()
                    } catch {
                        continue
                    }
                    $percent = [int][Math]::Min(100, [Math]::Floor($length * 100 / $size))
                    if ($percent -ne $last) { Say "pvai-percent: $percent"; $last = $percent }
                }
                if ($process.ExitCode -ne 0) { exit $process.ExitCode }
                if ($last -ne 100) { Say 'pvai-percent: 100' }
            }
            if ((Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLower() -cne $sum) {
                Say "checksum mismatch for $file"
                exit 1
            }
            & "$env:SystemRoot\System32\tar.exe" -xf $file
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
            # Unpacked beside, then moved: never half a Node under the name that is looked for.
            $name = $file -replace '\.zip$', ''
            $dir = Join-Path $data $name
            if (Test-Path -LiteralPath $dir) { Remove-Item -LiteralPath $dir -Recurse -Force }
            Move-Item -LiteralPath (Join-Path $tmp $name) -Destination $dir
            $node = Join-Path $dir 'node.exe'
        }
        $node = [IO.Path]::GetFullPath($node)
        $nodeDir = Split-Path -Parent $node
        Say 'pvai-step: npm'
        Say "npm install $package"
        Set-Location -LiteralPath $PSScriptRoot
        $env:PATH = "$nodeDir;$env:PATH"
        $prefix = [IO.Path]::GetFullPath((Join-Path $data "n\$Assistant"))
        $npm = Join-Path $nodeDir 'node_modules\npm\bin\npm-cli.js'
        if (Test-Path -LiteralPath $npm) {
            & $node $npm install -g --prefix $prefix $package
        } else {
            $found = Get-Command npm.cmd -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
            if (-not $found) { Say "the Node in $nodeDir has no npm"; exit 1 }
            & $found.Source install -g --prefix $prefix $package
        }
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        # The launcher: what the package's package.json names as its program.
        $root = Join-Path $prefix ('node_modules\' + $package.Replace('/', '\'))
        $bin = (Get-Content -LiteralPath (Join-Path $root 'package.json') -Raw -Encoding UTF8 | ConvertFrom-Json).bin
        if ($bin -isnot [string]) { $bin = $bin.$Assistant }
        if (-not $bin) { Say "$package has no program $Assistant"; exit 1 }
        $entry = [IO.Path]::GetFullPath((Join-Path $root $bin))
        if (-not (Test-Path -LiteralPath $entry)) { Say "$package has no $bin"; exit 1 }
        $from = Batch $nodeDir
        $to = Batch $entry
        if (-not $from -or -not $to) { Say "a batch file cannot name $entry"; exit 1 }
        $binDir = Join-Path $env:USERPROFILE '.local\bin'
        $null = [IO.Directory]::CreateDirectory($binDir)
        $program = Join-Path $binDir "$Assistant.cmd"
        $text = "@echo off`r`nrem pvai-launcher`r`nsetlocal`r`nset `"PATH=$from;%PATH%`"`r`n`"$from\node.exe`" `"$to`" %*`r`n"
        [IO.File]::WriteAllText($program, $text, [Text.Encoding]::ASCII)
    }
    default {
        Say "unknown assistant $Assistant"
        exit 1
    }
}
Say 'pvai-step: check'
if (-not (Test-Path -LiteralPath $program)) {
    Say "the installer left no $program"
    exit 1
}
& $program --version
exit $LASTEXITCODE
)PS";

// pvai's data folder in the profile: XDG_DATA_HOME as on Linux (the tests set
// it), else %LOCALAPPDATA%, which does not roam. Empty when not to be found.
std::string dataDir()
{
    if (const char *xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg)
        return sys::slashes(xdg) + "/pvai";
    PWSTR path = nullptr;
    std::string out;
    if (SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &path) == S_OK)
        out = sys::slashes(sys::narrow(path)) + "/pvai";
    CoTaskMemFree(path);
    return out;
}

// The command that runs `script` (written to a file first) for `assistant`;
// empty when the file cannot be written. `scratch`: what to remove afterwards.
std::vector<std::string> installCommand(const std::string &assistant, const std::string &script, std::vector<std::string> &scratch)
{
    const std::string data = dataDir();
    wchar_t system[MAX_PATH];
    if (data.empty() || !GetSystemDirectoryW(system, MAX_PATH))
        return {};
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(sys::widen(data + "/install")), ec);
    const std::string file = data + "/install/" + assistant + ".ps1";
    // With a byte order mark: without one 5.1 reads UTF-8 as the ANSI code page.
    if (ec || writeAtomically(file, "\xEF\xBB\xBF" + script) != Written::Ok)
        return {};
    scratch = {file, data + "/t/" + assistant};
    return {sys::slashes(sys::narrow(system)) + "/WindowsPowerShell/v1.0/powershell.exe",
            "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", file, assistant};
}

// PowerShell reports what keeps it from running a script in the console's OEM
// code page: such a line as UTF-8.
std::string fromOem(const std::string &line)
{
    if (line.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, line.data(), static_cast<int>(line.size()), nullptr, 0) > 0)
        return line;
    std::wstring wide(line.size(), L'\0');
    wide.resize(MultiByteToWideChar(CP_OEMCP, 0, line.data(), static_cast<int>(line.size()), wide.data(), static_cast<int>(wide.size())));
    return sys::narrow(wide);
}

void removeAll(const std::vector<std::string> &paths)
{
    for (const std::string &path : paths) {
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(sys::widen(path)), ec);
    }
}
#endif

// Without escape sequences and carriage returns.
std::string plain(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    AnsiStripper().feed(text.data(), text.size(), [&](char c) { out += c; });
    return out;
}

std::string lastLine(const std::string &text)
{
    std::string out;
    std::size_t end = text.size();
    while (end > 0) {
        const std::size_t start = text.rfind('\n', end - 1);
        const std::size_t from = start == std::string::npos ? 0 : start + 1;
        out = trim(text.substr(from, end - from));
        if (!out.empty())
            break;
        if (start == std::string::npos)
            break;
        end = start;
    }
    return cut(out, 300);
}

bool hasSpace(const std::string &text)
{
    return std::any_of(text.begin(), text.end(), [](unsigned char c) { return std::isspace(c) || c == '\'' || c == '"' || c == '<' || c == '>'; });
}

// The first link in `text`, put together when the terminal wrapped it over
// lines (a long line goes on in a next one without a space). `closed` is
// false while more of it may still come.
std::string findLink(const std::string &text, bool &closed)
{
    closed = false;
    const std::size_t at = text.find("https://");
    if (at == std::string::npos)
        return {};
    const std::size_t found = text.rfind('\n', at);
    std::size_t lineStart = found == std::string::npos ? 0 : found + 1;
    std::size_t end = at;
    while (end < text.size() && !std::isspace(static_cast<unsigned char>(text[end])) && std::strchr("'\"<>", text[end]) == nullptr)
        ++end;
    std::string link = text.substr(at, end - at);
    for (;;) {
        if (end >= text.size())
            return link;
        if (text[end] != '\n') {
            closed = true;
            return link;
        }
        if (end - lineStart < kWrapMin) {
            closed = true;
            return link;
        }
        const std::size_t nextEnd = text.find('\n', end + 1);
        const std::string next = trim(text.substr(end + 1, (nextEnd == std::string::npos ? text.size() : nextEnd) - end - 1));
        if (nextEnd == std::string::npos && next.empty())
            return link; // the next line has not started yet
        if (next.empty() || hasSpace(next)) {
            closed = true;
            return link;
        }
        if (nextEnd == std::string::npos)
            return link; // may be a word of the prompt; wait for more
        link += next;
        lineStart = end + 1;
        end = nextEnd;
    }
}

// The token `claude setup-token` printed, or empty: `sk-ant-oat` and
// URL-safe characters, put together when the terminal wrapped it. Anything
// else is not taken (an unrecognized output is "token-not-recognized").
std::string findToken(const std::string &text)
{
    static const std::string prefix = "sk-ant-oat";
    auto tokenChar = [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; };
    for (std::size_t at = text.find(prefix); at != std::string::npos; at = text.find(prefix, at + 1)) {
        if (at > 0 && tokenChar(static_cast<unsigned char>(text[at - 1])))
            continue;
        const std::size_t found = text.rfind('\n', at);
        std::size_t lineStart = found == std::string::npos ? 0 : found + 1;
        std::size_t end = at;
        while (end < text.size() && tokenChar(static_cast<unsigned char>(text[end])))
            ++end;
        std::string token = text.substr(at, end - at);
        while (end < text.size() && text[end] == '\n' && end - lineStart >= kWrapMin) {
            const std::size_t nextEnd = text.find('\n', end + 1);
            const std::string next = trim(text.substr(end + 1, (nextEnd == std::string::npos ? text.size() : nextEnd) - end - 1));
            if (next.empty() || !std::all_of(next.begin(), next.end(), [&](unsigned char c) { return tokenChar(c); }))
                break;
            token += next;
            lineStart = end + 1;
            end = nextEnd == std::string::npos ? text.size() : nextEnd;
        }
        if (token.size() >= kTokenMin && claudeTokenProblem(token).empty())
            return token;
    }
    return {};
}

} // namespace

std::string installScript(const std::string &assistant)
{
    std::string name = assistant;
    for (char &c : name)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (const char *own = std::getenv(("PVAI_INSTALL_" + name).c_str()))
        return own; // a sh script; on Windows the text of a PowerShell script
    if (assistant != "claude" && assistant != "codex" && assistant != "kimi")
        return {};
#ifdef _WIN32
    return kInstallPs;
#else
    return kInstall;
#endif
}

Setup::Setup(Emit emit, Finished finished)
    : emit_(std::move(emit))
    , finished_(std::move(finished))
{
}

Setup::~Setup()
{
    // The daemon is going down: a short, bounded wait, then SIGKILL.
    for (auto &[name, task] : tasks_) {
        sys::kill(-task.pid, SIGTERM);
        sys::close(task.fd);
    }
    const auto until = Clock::now() + std::chrono::milliseconds(500);
    for (auto &[name, task] : tasks_) {
        while (sys::waitpid(task.pid, nullptr, WNOHANG) == 0) {
            if (Clock::now() >= until) {
                sys::kill(-task.pid, SIGKILL);
                sys::waitpid(task.pid, nullptr, 0); // SIGKILL cannot be ignored
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
#ifdef _WIN32
        removeAll(task.scratch);
#endif
    }
}

std::string Setup::install(const std::string &assistant, const json &ref)
{
    if (busy(assistant))
        return "busy";
    const std::string script = installScript(assistant);
    if (script.empty())
        return "unknown-assistant";
    Task task;
    task.install = true;
    task.ref = ref;
    task.until = Clock::now() + kInstallTime;
#ifdef _WIN32
    std::vector<std::string> scratch;
    const std::vector<std::string> argv = installCommand(assistant, script, scratch);
    if (argv.empty())
        return "cannot-start";
    task.scratch = scratch;
    spawn(assistant, std::move(task), argv, false);
    if (!tasks_.count(assistant))
        removeAll(scratch);
#else
    spawn(assistant, std::move(task), {"/bin/sh", "-c", script, "pvai-install", assistant}, false);
#endif
    return tasks_.count(assistant) ? "" : "cannot-start";
}

std::string Setup::login(const std::string &assistant, const std::string &binary, const json &ref, const std::string &method)
{
    if (busy(assistant))
        return "busy";
    const bool token = method == "token";
    if (!method.empty() && method != "account" && !token)
        return "bad-method";
    if (token && assistant != "claude")
        return "bad-method";
    std::vector<std::string> argv;
    if (assistant == "claude")
        argv = token ? std::vector<std::string>{binary, "setup-token"} : std::vector<std::string>{binary, "auth", "login"};
    else if (assistant == "kimi")
        argv = {binary, "login"};
    else
        return "unknown-assistant";
    Task task;
    task.ref = ref;
    task.token = token;
    task.state = "waiting";
    task.until = Clock::now() + kLoginTime;
    spawn(assistant, std::move(task), argv, true);
    return tasks_.count(assistant) ? "" : "cannot-start";
}

// Claude Code `auth logout`; Kimi Code has no logout command (Codex logs in and
// out through its app server, not here).
std::string Setup::logout(const std::string &assistant, const std::string &binary, const json &ref)
{
    if (busy(assistant))
        return "busy";
    std::vector<std::string> argv;
    if (assistant == "claude")
        argv = {binary, "auth", "logout"};
    else if (assistant == "kimi")
        return "not-supported";
    else
        return "unknown-assistant";
    Task task;
    task.logout = true;
    task.ref = ref;
    task.until = Clock::now() + kLogoutTime;
    spawn(assistant, std::move(task), argv, false);
    return tasks_.count(assistant) ? "" : "cannot-start";
}

std::string Setup::loginCode(const std::string &assistant, const std::string &code)
{
    const auto it = tasks_.find(assistant);
    if (it == tasks_.end() || it->second.install || it->second.logout || it->second.ending)
        return "no-login";
    std::string joined = code; // a code pasted over two lines is one code
    std::erase_if(joined, [](char c) { return c == '\n' || c == '\r' || c == '\t'; });
    const std::string clean = oneLine(joined, 512);
    if (clean.empty())
        return "empty";
    const std::string keys = clean + "\r";
    if (sys::write(it->second.fd, keys.data(), keys.size()) < 0)
        return "no-login";
    it->second.state = "waiting";
    event(assistant, it->second, "waiting");
    return {};
}

std::string Setup::loginCancel(const std::string &assistant)
{
    const auto it = tasks_.find(assistant);
    if (it == tasks_.end() || it->second.install || it->second.logout || it->second.ending)
        return "no-login";
    // The task ends (`failed`, "cancelled") when the process has gone: the
    // daemon's tick looks, it never waits here.
    stopTask(assistant, it->second, "cancelled");
    return {};
}

void Setup::spawn(const std::string &assistant, Task task, const std::vector<std::string> &argv, bool pty)
{
    int fd = -1;
    int out[2] = {-1, -1};
    ChildOptions options;
    options.argv = argv;
    options.search = true;
    options.cwd = homeDir();
    options.cwdFailure = 127;
    options.env = {{"BROWSER", "true"}, // no browser on this host: the link goes to the app
                   {"TERM", "dumb"}};
    if (pty) {
        options.ptyRows = 40;
        options.ptyCols = task.token ? kTokenCols : 200; // a long link on one line
        options.ptyMaster = &fd;
    } else if (sys::pipe(out) == 0) {
        fd = out[0];
        options.ownGroup = true;
        options.in = Stdio::null();
        options.out = Stdio::descriptor(out[1]);
        options.err = Stdio::sameAsOut();
    }
    const pid_t pid = pty || out[0] >= 0 ? spawnChild(options) : -1;
    if (pid < 0) {
        if (out[0] >= 0) {
            sys::close(out[0]);
            sys::close(out[1]);
        }
        return;
    }
    if (!pty)
        sys::close(out[1]);
    setNonBlocking(fd);
    setCloseOnExec(fd);
    task.pid = pid;
    task.fd = fd;
    Task &stored = tasks_[assistant] = std::move(task);
    event(assistant, stored, stored.install || stored.logout ? "running" : "waiting");
}

std::vector<int> Setup::fds() const
{
    std::vector<int> out;
    for (const auto &[name, task] : tasks_)
        if (!task.ending)
            out.push_back(task.fd);
    return out;
}

void Setup::service(int fd)
{
    const auto it = std::find_if(tasks_.begin(), tasks_.end(), [&](const auto &entry) { return entry.second.fd == fd; });
    if (it == tasks_.end())
        return;
    const std::string assistant = it->first;
    Task &task = it->second;
    // A pty reads EIO once the child has gone.
    const bool eof = readAvailable(fd, task.buffer);
    if (task.install || task.logout) {
        for (auto nl = task.buffer.find('\n'); nl != std::string::npos; nl = task.buffer.find('\n')) {
            line(assistant, task, plain(task.buffer.substr(0, nl)));
            task.buffer.erase(0, nl + 1);
        }
        // An installer that only redraws with '\r' never ends a line.
        if (task.buffer.size() > kMaxOutput)
            task.buffer.erase(0, task.buffer.size() - kMaxOutput);
    } else {
        if (task.output.size() < kMaxOutput)
            task.output += plain(task.buffer);
        task.buffer.clear();
        loginOutput(assistant, task);
    }
    if (eof) {
        if ((task.install || task.logout) && !task.buffer.empty())
            line(assistant, task, plain(task.buffer));
        task.ending = true; // its output is over: the tick reaps it
        task.killAt = Clock::now() + kKillAfter;
        reapEnding(assistant);
    }
}

void Setup::stopTask(const std::string &assistant, Task &task, const std::string &why)
{
    (void)assistant;
    sys::kill(-task.pid, SIGTERM);
    task.ending = true;
    task.forced = why;
    task.killAt = Clock::now() + kKillAfter;
    task.output.clear();
}

void Setup::reapEnding(const std::string &assistant)
{
    const auto it = tasks_.find(assistant);
    if (it == tasks_.end() || !it->second.ending)
        return;
    Task &task = it->second;
    int status = 0;
    const pid_t got = sys::waitpid(task.pid, &status, WNOHANG);
    if (got == 0) {
        if (task.killAt && Clock::now() >= *task.killAt && !task.killed) {
            sys::kill(-task.pid, SIGKILL);
            task.killed = true;
        }
        return;
    }
    if (!task.forced.empty()) {
        end(assistant, -1, std::string(task.forced)); // a copy: end() moves the task away
        return;
    }
    finishNatural(assistant, got < 0 ? -1 : WIFEXITED(status) ? WEXITSTATUS(status) : -1);
}

void Setup::finishNatural(const std::string &assistant, int status)
{
    const auto it = tasks_.find(assistant);
    if (it == tasks_.end())
        return;
    Task &task = it->second;
    std::string why;
    if (task.token && status == 0) {
        // Whole `setup-token` output is read; the token goes to its file
        // and nowhere else.
        const std::string found = findToken(task.output);
        if (found.empty()) {
            status = -1;
            why = "token-not-recognized";
        } else if (!storeClaudeToken(found)) {
            status = -1;
            why = "cannot-store-token";
        }
    } else if (task.token && status != 0) {
        why = "setup-token failed";
    }
    task.output.clear();
#ifdef _WIN32
    // Blocked before the script's first step: say that instead of PowerShell's last line.
    if (task.blocked && task.step.empty() && status != 0)
        why = "a group policy forbids running PowerShell scripts (execution policy)";
#endif
    end(assistant, status, why);
}

void Setup::line(const std::string &assistant, Task &task, const std::string &text)
{
#ifdef _WIN32
    const std::string clean = fromOem(trim(text));
#else
    const std::string clean = trim(text);
#endif
    if (clean.empty())
        return;
    if (clean.rfind(kSteps, 0) == 0) {
        std::istringstream names(clean.substr(std::strlen(kSteps)));
        task.plan.assign(std::istream_iterator<std::string>(names), {});
        return;
    }
    if (clean.rfind(kStep, 0) == 0) {
        task.step = clean.substr(std::strlen(kStep));
        task.percent = -1;
        event(assistant, task, "running");
        return;
    }
    if (clean.rfind(kPercent, 0) == 0) {
        const std::string number = clean.substr(std::strlen(kPercent));
        if (number.empty() || number.size() > 3 || number.find_first_not_of("0123456789") != std::string::npos)
            return;
        const int percent = std::stoi(number);
        // Once per whole percent, never back.
        if (task.step.empty() || percent > 100 || percent <= task.percent)
            return;
        task.percent = percent;
        event(assistant, task, "running");
        return;
    }
#ifdef _WIN32
    // What PowerShell says when a policy lets it run no script file (-ExecutionPolicy
    // does not beat a group policy). The message is translated, these words are not.
    if (clean.find("FullyQualifiedErrorId : UnauthorizedAccess") != std::string::npos || clean.find("about_Execution_Policies") != std::string::npos)
        task.blocked = true;
#endif
    task.last = cut(clean, 300);
    event(assistant, task, "running");
}

// A login's link and code, as the three show them: Claude Code a link and
// then "Paste code here", Codex a device link and a code such as
// ABCD-12345, Kimi a link that holds its code and the code again.
void Setup::loginOutput(const std::string &assistant, Task &task)
{
    static const std::regex url("https://[^\\s'\"<>]+");
    static const std::regex code("\\b[A-Z0-9]{4}-[A-Z0-9]{4,5}\\b");
    bool news = false;
    std::smatch m;
    if (task.url.empty() && assistant == "claude" && task.token) {
        // `setup-token` runs in a wide terminal; a link it wrapped anyway is
        // put together, and taken when whole. The account login prints its
        // link and then waits with no more output, so it cannot be waited
        // on for "closed": it takes the plain match below.
        bool closed = false;
        const std::string link = findLink(task.output, closed);
        if (closed && !link.empty()) {
            task.url = link;
            news = true;
        }
    } else if (task.url.empty() && std::regex_search(task.output, m, url)) {
        task.url = m.str();
        news = true;
    }
    if (assistant != "claude" && task.code.empty()) {
        const std::string afterUrl = task.url.empty() ? task.output : task.output.substr(task.output.find(task.url) + task.url.size());
        if (std::regex_search(afterUrl, m, code)) {
            task.code = m.str();
            news = true;
        }
    }
    if (assistant == "claude" && task.state != "code-needed" && task.output.find("Paste code") != std::string::npos) {
        task.state = "code-needed";
        task.output.clear(); // what comes after the code is what counts now
        news = true;
    }
    // The raw output of `setup-token` may hold the token: never passed on.
    if (const std::string last = lastLine(task.output); !task.token && !last.empty() && last != task.last) {
        task.last = last;
        news = true;
    }
    if (news)
        event(assistant, task, task.state);
}

void Setup::end(const std::string &assistant, int status, const std::string &why)
{
    const auto it = tasks_.find(assistant);
    if (it == tasks_.end())
        return;
    Task task = std::move(it->second);
    tasks_.erase(it);
    sys::close(task.fd);
#ifdef _WIN32
    removeAll(task.scratch);
#endif
    const bool ok = status == 0;
    std::string error;
    if (!ok)
        error = !why.empty() ? why : !task.last.empty() ? task.last : "exit status " + std::to_string(status);
    event(assistant, task, ok ? "done" : "failed", error);
    // A login's last line is raw output and may hold a secret.
    const bool loggable = task.install || (!task.logout && (!why.empty() || task.last.empty()));
    finished_(assistant, kindOf(task), ok, loggable ? error : std::string());
}

void Setup::event(const std::string &assistant, const Task &task, const std::string &state, const std::string &error)
{
    json text = task.last.empty() ? json() : json(task.last);
    if (task.token) {
        // Fixed words only: the output of `setup-token` is never passed on.
        text = state == "waiting" ? "Waiting for the sign-in" : state == "code-needed" ? "Waiting for the code"
               : state == "done" ? "Token stored" : json();
    }
    json message = {{"type", kindOf(task)}, {"ref", task.ref}, {"assistant", assistant}, {"state", state}, {"text", text}};
    if (task.logout) {
        // text only
    } else if (task.install) {
        message["step"] = task.step.empty() ? json() : json(task.step);
        if (state == "running" && !task.step.empty()) {
            // Only what the script told: no plan, or a step not in it, gives no numbers.
            if (const auto at = std::find(task.plan.begin(), task.plan.end(), task.step); at != task.plan.end()) {
                message["steps"] = task.plan.size();
                message["stepIndex"] = at - task.plan.begin() + 1;
                if (const int seconds = expectSeconds(assistant, task.step))
                    message["expectSeconds"] = seconds;
            }
            if (task.percent >= 0)
                message["percent"] = task.percent;
        }
    } else {
        message["url"] = task.url.empty() ? json() : json(task.url);
        message["code"] = task.code.empty() ? json() : json(task.code);
    }
    if (!error.empty())
        message["error"] = error;
    emit_(message);
}

void Setup::tick(Clock::time_point now)
{
    std::vector<std::string> late, ending;
    for (const auto &[name, task] : tasks_) {
        if (task.ending)
            ending.push_back(name);
        else if (now >= task.until)
            late.push_back(name);
    }
    for (const auto &name : late) {
        stopTask(name, tasks_[name], "timed out");
        ending.push_back(name);
    }
    for (const auto &name : ending)
        reapEnding(name);
}

std::optional<Setup::Clock::time_point> Setup::deadline() const
{
    std::optional<Clock::time_point> next;
    for (const auto &[name, task] : tasks_) {
        // A process on its way out is looked at every 20 ms.
        const auto at = task.ending ? Clock::now() + std::chrono::milliseconds(20) : task.until;
        if (!next || at < *next)
            next = at;
    }
    return next;
}

} // namespace pvai
