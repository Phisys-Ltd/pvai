#!/usr/bin/env bash
# Build the Windows installer (MSI, per user, x64) for pvai.
# Runs in an MSYS2 UCRT64 shell. Needs from MSYS2: mingw-w64-ucrt-x86_64-gcc,
# -cmake and -ninja, make, perl and curl; and WiX v5 (`dotnet tool install
# --global wix --version 5.0.2`) with WixToolset.UI.wixext and
# WixToolset.Util.wixext 5.0.2. OpenSSL and nlohmann-json are built from
# pinned, checksummed tarballs (as in macos-pkg.sh); nothing from MSYS2's own
# libraries is linked, and the programs are linked statically (PVAI_STATIC),
# so they need no DLL beside them.
set -euo pipefail

OPENSSL_VERSION="3.5.9"
OPENSSL_URL="https://github.com/openssl/openssl/releases/download/openssl-${OPENSSL_VERSION}/openssl-${OPENSSL_VERSION}.tar.gz"
OPENSSL_SHA256="603f5602e2eef00d77fbd429d34dcd5822bb301757a1bc9cdb24c670f1eb859a"

JSON_VERSION="3.12.0"
JSON_URL="https://github.com/nlohmann/json/releases/download/v${JSON_VERSION}/json.tar.xz"
JSON_SHA256="42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa"

WIX_VERSION="5.0.2"

usage() {
    cat <<USAGE
Usage: scripts/windows-msi.sh (--source DIR | --tag vX.Y.Z) [options]

Builds pvai.exe and pvaiw.exe (static, x64) and wraps them into
OUT/pvai-VERSION-x64.msi, with OUT/pvai-VERSION-x64.msi.sha256 beside it.
The MSI installs per user into %LOCALAPPDATA%\\Programs\\pvai, without admin.

  --source DIR              build from a pvai source tree
  --tag vX.Y.Z              download and build that release from GitHub
  --out DIR                 output directory (default: ./dist); build caches
                            live in OUT/work, so reruns are fast
  --test                    also build the tests and run them (ctest)
  --msi-version X.Y.Z       the MSI's version and file name instead of the
                            one in CMakeLists.txt (for upgrade tests only;
                            the programs keep theirs)
  -h, --help                this text

The MSI is unsigned. Signing, when it comes, is Artifact Signing in the
release workflow through OIDC federation, with no stored secret.

Environment: JOBS (parallel jobs, default: CPU count), WIX (the wix
program, default: wix on PATH or ~/.dotnet/tools/wix.exe).
USAGE
}

die() { echo "windows-msi: $*" >&2; exit 1; }
say() { echo "==> $*"; }

[ "${MSYSTEM:-}" = UCRT64 ] || die "this script runs in an MSYS2 UCRT64 shell (MSYSTEM=UCRT64)"

SOURCE="" TAG="" OUT="./dist" TEST=0 MSI_VERSION=""
while [ $# -gt 0 ]; do
    case "$1" in
        --source) [ $# -ge 2 ] || die "--source needs a value"; SOURCE="$2"; shift 2 ;;
        --tag) [ $# -ge 2 ] || die "--tag needs a value"; TAG="$2"; shift 2 ;;
        --out) [ $# -ge 2 ] || die "--out needs a value"; OUT="$2"; shift 2 ;;
        --test) TEST=1; shift ;;
        --msi-version) [ $# -ge 2 ] || die "--msi-version needs a value"; MSI_VERSION="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; die "unknown argument: $1" ;;
    esac
done
{ [ -n "$SOURCE" ] || [ -n "$TAG" ]; } || { usage >&2; die "give --source or --tag"; }
{ [ -z "$SOURCE" ] || [ -z "$TAG" ]; } || die "--source and --tag are exclusive"

for t in cmake ninja gcc g++ make perl curl sha256sum tar objdump strip cygpath; do
    command -v "$t" >/dev/null || die "missing tool: $t"
done
WIX="${WIX:-}"
if [ -z "$WIX" ]; then
    if command -v wix >/dev/null; then WIX=wix
    elif [ -n "${USERPROFILE:-}" ] && [ -x "$(cygpath -u "$USERPROFILE")/.dotnet/tools/wix.exe" ]; then WIX="$(cygpath -u "$USERPROFILE")/.dotnet/tools/wix.exe"
    else die "missing tool: wix (dotnet tool install --global wix --version $WIX_VERSION)"
    fi
fi
case "$WIX" in *:*|*\\*) WIX="$(cygpath -u "$WIX")" ;; esac
# wix is a .NET tool: its launcher finds a .NET installed per user (the
# dotnet-install script's ~/.dotnet) only through DOTNET_ROOT. A .NET
# installed for the whole machine it finds by itself, and it stays the one.
if [ -z "${DOTNET_ROOT:-}" ] && [ -n "${USERPROFILE:-}" ] && [ -x "$(cygpath -u "$USERPROFILE")/.dotnet/dotnet.exe" ] \
    && ! [ -x "$(cygpath -u "${ProgramW6432:-${PROGRAMFILES:-C:\\Program Files}}")/dotnet/dotnet.exe" ]; then
    export DOTNET_ROOT="$(cygpath -w "$USERPROFILE")\\.dotnet"
fi
JOBS="${JOBS:-$(nproc)}"

mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
WORK="$OUT/work"
mkdir -p "$WORK/dl"

fetch() { # url sha256 file
    local url="$1" sha="$2" file="$3"
    if [ -f "$file" ] && [ "$(sha256sum "$file" | cut -d' ' -f1)" = "$sha" ]; then return 0; fi
    say "downloading $url"
    curl -fsSL --retry 5 --retry-all-errors -o "$file.part" "$url"
    mv "$file.part" "$file"
    local got; got="$(sha256sum "$file" | cut -d' ' -f1)"
    [ "$got" = "$sha" ] || { rm -f "$file"; die "sha256 mismatch for $url (got $got, want $sha)"; }
}

# --- source tree -----------------------------------------------------------
if [ -n "$TAG" ]; then
    case "$TAG" in v[0-9]*.[0-9]*.[0-9]*) ;; *) die "tag must look like vX.Y.Z" ;; esac
    SRC="$WORK/src-$TAG"
    # The marker is written after a complete extraction: a tree left by an
    # interrupted download is extracted again.
    if [ ! -f "$SRC/.pvai-extracted" ] || [ ! -f "$SRC/CMakeLists.txt" ]; then
        say "downloading pvai $TAG"
        rm -rf "$SRC"; mkdir -p "$SRC"
        curl -fsSL --retry 5 --retry-all-errors -o "$WORK/dl/pvai-$TAG.tar.gz.part" \
            "https://github.com/Phisys-Ltd/pvai/archive/refs/tags/$TAG.tar.gz" \
            || { rm -rf "$SRC"; die "cannot download pvai $TAG"; }
        tar -xzf "$WORK/dl/pvai-$TAG.tar.gz.part" -C "$SRC" --strip-components=1 \
            || { rm -rf "$SRC"; die "cannot extract pvai $TAG"; }
        rm -f "$WORK/dl/pvai-$TAG.tar.gz.part"
        : > "$SRC/.pvai-extracted"
    fi
else
    SRC="$(cd "$SOURCE" && pwd)"
    [ -f "$SRC/CMakeLists.txt" ] || die "$SRC is not a pvai source tree"
fi
VERSION="$(sed -n '/^project(pvai/,/)/{s/^[[:space:]]*VERSION[[:space:]]*\([0-9][0-9.]*\).*/\1/p;}' "$SRC/CMakeLists.txt" | head -n1)"
[ -n "$VERSION" ] || die "cannot read the version from $SRC/CMakeLists.txt"
MSI_DEFAULT="$VERSION"   # an MSI version is digits only
SUFFIX="$(sed -n 's/^set(PVAI_VERSION_SUFFIX[[:space:]]*"\([^"]*\)").*/\1/p' "$SRC/CMakeLists.txt" | head -n1)"
VERSION="$VERSION$SUFFIX"
if [ -n "$TAG" ] && [ "v$VERSION" != "$TAG" ]; then rm -rf "$SRC"; die "tag $TAG but CMakeLists says $VERSION"; fi
MSI_VERSION="${MSI_VERSION:-$MSI_DEFAULT}"
case "$MSI_VERSION" in
    [0-9]*.[0-9]*.[0-9]*) ;;
    *) die "--msi-version must look like X.Y.Z" ;;
esac
case "$MSI_VERSION" in *[!0-9.]*) die "--msi-version must look like X.Y.Z" ;; esac
say "pvai $VERSION (MSI $MSI_VERSION), source $SRC"

# --- OpenSSL, static -----------------------------------------------------------
fetch "$OPENSSL_URL" "$OPENSSL_SHA256" "$WORK/dl/openssl-$OPENSSL_VERSION.tar.gz"
OPENSSL_PREFIX="$WORK/openssl-$OPENSSL_VERSION-mingw64"
if [ -f "$OPENSSL_PREFIX/lib/libcrypto.a" ] && [ -f "$OPENSSL_PREFIX/lib/libssl.a" ]; then
    say "OpenSSL cached"
else
    say "building OpenSSL $OPENSSL_VERSION (mingw64, static)"
    b="$WORK/openssl-build"
    rm -rf "$b" "$OPENSSL_PREFIX"; mkdir -p "$b"
    tar -xzf "$WORK/dl/openssl-$OPENSSL_VERSION.tar.gz" -C "$b" --strip-components=1
    ( cd "$b"
      { perl Configure mingw64 no-shared no-tests no-docs --prefix="$OPENSSL_PREFIX" --libdir=lib \
        && make -j"$JOBS" && make install_sw; } >"$WORK/openssl.log" 2>&1 ) \
        || { tail -n 30 "$WORK/openssl.log" >&2; die "OpenSSL build failed (log: $WORK/openssl.log)"; }
    rm -rf "$b"
fi

# --- nlohmann-json (header only), installed with its CMake config -----------
JSON_PREFIX="$WORK/json-$JSON_VERSION"
if [ ! -f "$JSON_PREFIX/share/cmake/nlohmann_json/nlohmann_jsonConfig.cmake" ]; then
    fetch "$JSON_URL" "$JSON_SHA256" "$WORK/dl/json-$JSON_VERSION.tar.xz"
    say "installing nlohmann-json $JSON_VERSION"
    rm -rf "$WORK/json-src" "$JSON_PREFIX"; mkdir -p "$WORK/json-src"
    tar -xJf "$WORK/dl/json-$JSON_VERSION.tar.xz" -C "$WORK/json-src" --strip-components=1
    cmake -S "$WORK/json-src" -B "$WORK/json-src/_b" -G Ninja -DCMAKE_INSTALL_PREFIX="$JSON_PREFIX" \
        -DJSON_BuildTests=OFF -DJSON_Install=ON >/dev/null
    cmake --install "$WORK/json-src/_b" >/dev/null
    rm -rf "$WORK/json-src"
fi
JSON_DIR="$(dirname "$(find "$JSON_PREFIX" -name nlohmann_jsonConfig.cmake | head -n1)")"
[ -d "$JSON_DIR" ] || die "nlohmann_jsonConfig.cmake not found in $JSON_PREFIX"

# --- pvai -----------------------------------------------------------------------
B="$WORK/build"
say "building pvai"
rm -rf "$B"
cmake -S "$SRC" -B "$B" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DPVAI_STATIC=ON \
    -DOPENSSL_ROOT_DIR="$OPENSSL_PREFIX" \
    -DOPENSSL_USE_STATIC_LIBS=TRUE \
    -Dnlohmann_json_DIR="$JSON_DIR" \
    -DBUILD_TESTING="$([ "$TEST" = 1 ] && echo ON || echo OFF)" >/dev/null
# OpenSSL must be the one built above, never MSYS2's (FindOpenSSL keeps the
# libraries as SSL_EAY and LIB_EAY on Windows, with drive-letter paths).
mixed="$(cygpath -m "$OPENSSL_PREFIX")"
libs="$(sed -n 's/^\(SSL_EAY\|LIB_EAY\|OPENSSL_SSL_LIBRARY\|OPENSSL_CRYPTO_LIBRARY\):FILEPATH=//p' "$B/CMakeCache.txt")"
echo "$libs" | sed 's/^/OpenSSL: /'
[ -n "$libs" ] || die "no OpenSSL libraries in $B/CMakeCache.txt"
while read -r lib; do
    case "$lib" in "$mixed"/lib/*.a) ;; *) die "the configure picked up $lib, not the OpenSSL in $mixed" ;; esac
done <<<"$libs"
if [ "$TEST" = 1 ]; then
    cmake --build "$B" -j "$JOBS" >/dev/null
    say "ctest"
    # One at a time: some tests take the port next to their daemon's, which a
    # neighbour's daemon may hold. In the user's temp directory, not MSYS2's
    # /tmp, whose inherited ACL fails the owner-only checks (upload). Under
    # LOCALAPPDATA when that is set, so that a run with a private profile
    # stays in it.
    if [ -n "${LOCALAPPDATA:-}" ]; then tmp="$(cygpath -u "$LOCALAPPDATA")/Temp"; else tmp="$(cygpath -u -F 28)/Temp"; fi
    mkdir -p "$tmp"
    ( cd "$B" && TMPDIR="$tmp" TMP="$(cygpath -w "$tmp")" TEMP="$(cygpath -w "$tmp")" ctest --output-on-failure ) \
        || die "tests failed"
else
    cmake --build "$B" -j "$JOBS" --target pvai pvaiw >/dev/null
fi

STAGE="$WORK/stage"
rm -rf "$STAGE"; mkdir -p "$STAGE"
for exe in pvai.exe pvaiw.exe; do
    [ -f "$B/$exe" ] || die "no $B/$exe after the build"
    cp "$B/$exe" "$STAGE/$exe"
    strip "$STAGE/$exe"
done
# The license, as text beside the programs and as RTF for the installer's dialog.
sed 's/$/\r/' "$SRC/LICENSE" > "$STAGE/LICENSE.txt"
[ ! -f "$SRC/THIRD-PARTY-NOTICES" ] || sed 's/$/\r/' "$SRC/THIRD-PARTY-NOTICES" > "$STAGE/THIRD-PARTY-NOTICES.txt"
{
    printf '{\\rtf1\\ansi\\ansicpg1252\\deff0{\\fonttbl{\\f0\\fmodern Consolas;}}\\f0\\fs16\n'
    sed -e 's/\\/\\\\/g' -e 's/{/\\{/g' -e 's/}/\\}/g' -e 's/$/\\par/' "$SRC/LICENSE"
    printf '}\n'
} > "$WORK/license.rtf"

# --- checks -----------------------------------------------------------------
say "checks"
for exe in pvai.exe pvaiw.exe; do
    echo "$exe imports:"
    dlls="$(objdump -p "$STAGE/$exe" | sed -n 's/^[[:space:]]*DLL Name: //p' | sort -u)"
    echo "$dlls" | sed 's/^/  /'
    # Only DLLs every Windows 10 has: those in System32 and the UCRT's API sets.
    while read -r dll; do
        [ -n "$dll" ] || continue
        case "$dll" in api-ms-win-*) continue ;; esac
        [ -f "/c/Windows/System32/$dll" ] || die "$exe needs $dll, which Windows does not bring"
    done <<<"$dlls"
done
got="$("$STAGE/pvai.exe" --version)"
echo "pvai --version: $got"
[ "$got" = "$VERSION" ] || die "pvai --version says $got, want $VERSION"

# --- MSI ----------------------------------------------------------------------
# The actions around the files (packaging/windows/pvai-msi.ps1), one
# powershell -EncodedCommand (UTF-16LE, base64) per mode.
PS1="$SRC/packaging/windows/pvai-msi.ps1"
encoded() { # mode
    { printf "\$Mode = '%s'\r\n" "$1"; cat "$PS1"; } | perl -MEncode -MMIME::Base64 -0777 -ne 'print encode_base64(encode("UTF-16LE", decode("UTF-8", $_)), "")'
}
{
    echo '<Wix xmlns="http://wixtoolset.org/schemas/v4/wxs"><Fragment>'
    echo "  <Property Id=\"PvaiBeforeCommand\" Value=\"$(encoded before)\" />"
    echo "  <Property Id=\"PvaiUninstallCommand\" Value=\"$(encoded uninstall)\" />"
    echo "  <Property Id=\"PvaiRollbackCommand\" Value=\"$(encoded rollback)\" />"
    echo '</Fragment></Wix>'
} > "$WORK/commands.wxs"

MSI="pvai-$MSI_VERSION-x64.msi"
say "building $MSI"
winpath() { cygpath -w "$1"; }
"$WIX" build "$(winpath "$SRC/packaging/windows/pvai.wxs")" "$(winpath "$WORK/commands.wxs")" \
    -arch x64 \
    -ext "WixToolset.UI.wixext/$WIX_VERSION" -ext "WixToolset.Util.wixext/$WIX_VERSION" \
    -d "Version=$MSI_VERSION" -d "BinDir=$(winpath "$STAGE")" -d "LicenseRtf=$(winpath "$WORK/license.rtf")" \
    -o "$(winpath "$OUT/$MSI")"
"$WIX" msi validate "$(winpath "$OUT/$MSI")"
rm -f "$OUT/${MSI%.msi}.wixpdb"
printf "%s  %s\n" "$(sha256sum "$OUT/$MSI" | cut -d" " -f1)" "$MSI" > "$OUT/$MSI.sha256"
cat "$OUT/$MSI.sha256"
say "done: $OUT/$MSI"
