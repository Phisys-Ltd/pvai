#!/usr/bin/env bash
# Build the universal (arm64 + x86_64) macOS installer package for pvai.
# Runs on macOS only. Needs the Xcode command line tools and cmake (any
# source; Ninja is used when present). OpenSSL and nlohmann-json are built
# from pinned, checksummed tarballs; nothing from Homebrew is linked.
set -euo pipefail

OPENSSL_VERSION="3.5.9"
OPENSSL_URL="https://github.com/openssl/openssl/releases/download/openssl-${OPENSSL_VERSION}/openssl-${OPENSSL_VERSION}.tar.gz"
OPENSSL_SHA256="603f5602e2eef00d77fbd429d34dcd5822bb301757a1bc9cdb24c670f1eb859a"

JSON_VERSION="3.12.0"
JSON_URL="https://github.com/nlohmann/json/releases/download/v${JSON_VERSION}/json.tar.xz"
JSON_SHA256="42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa"

DEPLOYMENT_TARGET="13.0"
PKG_ID="com.phisys.pvai"

usage() {
    cat <<USAGE
Usage: scripts/macos-pkg.sh (--source DIR | --tag vX.Y.Z) [options]

Builds a universal pvai binary (static OpenSSL, macOS ${DEPLOYMENT_TARGET}+) and
wraps it into out/pvai-VERSION.pkg, which installs /usr/local/bin/pvai.

  --source DIR              build from a pvai source tree
  --tag vX.Y.Z              download and build that release from GitHub
  --out DIR                 output directory (default: ./dist); build caches
                            live in OUT/work, so reruns are fast
  --app-identity NAME       codesign the binary, e.g.
                            "Developer ID Application: Name (TEAMID)"
                            (hardened runtime + secure timestamp)
  --installer-identity NAME productsign the package, e.g.
                            "Developer ID Installer: Name (TEAMID)"
  -h, --help                this text

Without identities the binary is ad-hoc signed and the package is unsigned.
Notarization is not done here. Afterwards run:
  xcrun notarytool submit OUT/pvai-VERSION.pkg --keychain-profile PROFILE --wait
  xcrun stapler staple OUT/pvai-VERSION.pkg

Environment: JOBS (parallel jobs, default: CPU count).
USAGE
}

die() { echo "macos-pkg: $*" >&2; exit 1; }
say() { echo "==> $*"; }

[ "$(uname -s)" = Darwin ] || die "this script runs on macOS only"

SOURCE="" TAG="" OUT="./dist" APP_ID="" INST_ID=""
while [ $# -gt 0 ]; do
    case "$1" in
        --source) [ $# -ge 2 ] || die "--source needs a value"; SOURCE="$2"; shift 2 ;;
        --tag) [ $# -ge 2 ] || die "--tag needs a value"; TAG="$2"; shift 2 ;;
        --out) [ $# -ge 2 ] || die "--out needs a value"; OUT="$2"; shift 2 ;;
        --app-identity) [ $# -ge 2 ] || die "--app-identity needs a value"; APP_ID="$2"; shift 2 ;;
        --installer-identity) [ $# -ge 2 ] || die "--installer-identity needs a value"; INST_ID="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; die "unknown argument: $1" ;;
    esac
done
{ [ -n "$SOURCE" ] || [ -n "$TAG" ]; } || { usage >&2; die "give --source or --tag"; }
{ [ -z "$SOURCE" ] || [ -z "$TAG" ]; } || die "--source and --tag are exclusive"

# cmake from Homebrew is fine as a build tool (non-interactive shells often
# lack it in PATH); libraries are never taken from there, see below.
# The system directories too: pkgutil is in /usr/sbin.
for d in /opt/homebrew/bin /usr/local/bin /usr/bin /bin /usr/sbin /sbin; do
    case ":$PATH:" in *":$d:"*) ;; *) [ -d "$d" ] && PATH="$PATH:$d" ;; esac
done
export PATH
for t in cmake curl shasum tar lipo otool vtool strip pkgbuild productbuild codesign pkgutil xcrun make perl; do
    command -v "$t" >/dev/null || die "missing tool: $t"
done
GENERATOR="Unix Makefiles"
command -v ninja >/dev/null && GENERATOR="Ninja"
JOBS="${JOBS:-$(sysctl -n hw.ncpu)}"

mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
WORK="$OUT/work"
mkdir -p "$WORK/dl"

fetch() { # url sha256 file
    local url="$1" sha="$2" file="$3"
    if [ -f "$file" ] && [ "$(shasum -a 256 "$file" | cut -d' ' -f1)" = "$sha" ]; then return 0; fi
    say "downloading $url"
    curl -fsSL --retry 5 --retry-all-errors -o "$file.part" "$url"
    mv "$file.part" "$file"
    local got; got="$(shasum -a 256 "$file" | cut -d' ' -f1)"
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
SUFFIX="$(sed -n 's/^set(PVAI_VERSION_SUFFIX[[:space:]]*"\([^"]*\)").*/\1/p' "$SRC/CMakeLists.txt" | head -n1)"
[ -n "$VERSION" ] || die "cannot read the version from $SRC/CMakeLists.txt"
PKG_VERSION="$VERSION"   # pkgbuild wants digits only
VERSION="$VERSION$SUFFIX"
if [ -n "$TAG" ] && [ "v$VERSION" != "$TAG" ]; then rm -rf "$SRC"; die "tag $TAG but CMakeLists says $VERSION"; fi
say "pvai $VERSION, source $SRC"

# --- OpenSSL, one static build per arch -------------------------------------
fetch "$OPENSSL_URL" "$OPENSSL_SHA256" "$WORK/dl/openssl-$OPENSSL_VERSION.tar.gz"
# OpenSSL compiles its prefix in, as the place of openssl.cnf, engines and
# modules. So that is a folder that does not exist and that only root could
# create, and DESTDIR puts the files into the work folder.
OPENSSL_PREFIX="/var/empty/pvai-openssl"
openssl_dir() { echo "$WORK/openssl-$OPENSSL_VERSION-$DEPLOYMENT_TARGET-$1-neutral"; } # arch
build_openssl() { # arch target
    local arch="$1" target="$2" dest prefix
    dest="$(openssl_dir "$arch")"
    prefix="$dest$OPENSSL_PREFIX"
    if [ -f "$prefix/lib/libcrypto.a" ] && [ -f "$prefix/lib/libssl.a" ]; then
        say "OpenSSL $arch cached"; return 0
    fi
    say "building OpenSSL $OPENSSL_VERSION ($arch)"
    local b="$WORK/openssl-build-$arch"
    rm -rf "$b" "$dest"; mkdir -p "$b"
    tar -xzf "$WORK/dl/openssl-$OPENSSL_VERSION.tar.gz" -C "$b" --strip-components=1
    ( cd "$b"
      export MACOSX_DEPLOYMENT_TARGET="$DEPLOYMENT_TARGET"
      { ./Configure "$target" no-shared no-tests no-docs --prefix="$OPENSSL_PREFIX" --openssldir="$OPENSSL_PREFIX/ssl" --libdir=lib \
            "-mmacosx-version-min=$DEPLOYMENT_TARGET" \
        && make -j"$JOBS" && make install_sw DESTDIR="$dest"; } >"$WORK/openssl-$arch.log" 2>&1 ) \
        || { tail -n 30 "$WORK/openssl-$arch.log" >&2; die "OpenSSL $arch build failed (log: $WORK/openssl-$arch.log)"; }
    rm -rf "$b"
}
build_openssl arm64 darwin64-arm64-cc
build_openssl x86_64 darwin64-x86_64-cc

# --- nlohmann-json (header only), installed with its CMake config -----------
JSON_PREFIX="$WORK/json-$JSON_VERSION"
if [ ! -f "$JSON_PREFIX/share/cmake/nlohmann_json/nlohmann_jsonConfig.cmake" ]; then
    fetch "$JSON_URL" "$JSON_SHA256" "$WORK/dl/json-$JSON_VERSION.tar.xz"
    say "installing nlohmann-json $JSON_VERSION"
    rm -rf "$WORK/json-src" "$JSON_PREFIX"; mkdir -p "$WORK/json-src"
    tar -xJf "$WORK/dl/json-$JSON_VERSION.tar.xz" -C "$WORK/json-src" --strip-components=1
    cmake -S "$WORK/json-src" -B "$WORK/json-src/_b" -DCMAKE_INSTALL_PREFIX="$JSON_PREFIX" \
        -DJSON_BuildTests=OFF -DJSON_Install=ON >/dev/null
    cmake --install "$WORK/json-src/_b" >/dev/null
    rm -rf "$WORK/json-src"
fi
JSON_DIR="$(dirname "$(find "$JSON_PREFIX" -name nlohmann_jsonConfig.cmake | head -n1)")"
[ -d "$JSON_DIR" ] || die "nlohmann_jsonConfig.cmake not found in $JSON_PREFIX"

# --- pvai per arch ----------------------------------------------------------
build_pvai() { # arch
    local arch="$1" b
    b="$WORK/build-$arch"
    say "building pvai ($arch)"
    rm -rf "$b"
    cmake -S "$SRC" -B "$b" -G "$GENERATOR" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES="$arch" \
        -DCMAKE_OSX_DEPLOYMENT_TARGET="$DEPLOYMENT_TARGET" \
        -DOPENSSL_ROOT_DIR="$(openssl_dir "$arch")$OPENSSL_PREFIX" \
        -DOPENSSL_USE_STATIC_LIBS=TRUE \
        -Dnlohmann_json_DIR="$JSON_DIR" \
        -DBUILD_TESTING=OFF \
        -DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=TRUE \
        "-DCMAKE_IGNORE_PREFIX_PATH=/opt/homebrew;/usr/local" >/dev/null
    # No library or header from Homebrew may have been picked up (the cmake
    # and ninja tool paths themselves are fine).
    if grep -E '/(opt/homebrew|usr/local)/(Cellar|opt|lib|include)' "$b/CMakeCache.txt" >&2; then
        die "the $arch configure picked up Homebrew libraries"
    fi
    cmake --build "$b" -j "$JOBS" --target pvai >/dev/null
    [ -x "$b/pvai" ] || die "no $b/pvai after the build"
}
build_pvai arm64
build_pvai x86_64

BIN="$WORK/pvai-universal"
rm -f "$BIN"
lipo -create "$WORK/build-arm64/pvai" "$WORK/build-x86_64/pvai" -output "$BIN"
strip "$BIN"
if [ -n "$APP_ID" ]; then
    say "codesigning with: $APP_ID"
    codesign --force --options runtime --timestamp --sign "$APP_ID" "$BIN"
else
    codesign --force --sign - "$BIN"   # ad-hoc; arm64 binaries must carry a signature
fi

# --- checks -----------------------------------------------------------------
say "checks"
archs="$(lipo -archs "$BIN")"
echo "lipo -archs: $archs"
case " $archs " in *" x86_64 "*) ;; *) die "x86_64 missing" ;; esac
case " $archs " in *" arm64 "*) ;; *) die "arm64 missing" ;; esac

for arch in arm64 x86_64; do
    libs="$(otool -arch "$arch" -L "$BIN" | tail -n +2 | awk '{print $1}')"
    echo "otool -L ($arch):"; echo "$libs" | sed 's/^/  /'
    bad="$(echo "$libs" | grep -Ev '^(/usr/lib/|/System/)' || true)"
    [ -z "$bad" ] || die "non-system libraries linked ($arch): $bad"
done

got="$("$BIN" --version)"
echo "pvai --version: $got"
[ "$got" = "$VERSION" ] || die "binary says '$got', source says '$VERSION'"

for arch in arm64 x86_64; do
    minos="$(vtool -arch "$arch" -show-build "$BIN" | awk '$1=="minos"{print $2}' | head -n1)"
    echo "minos ($arch): $minos"
    [ "$minos" = "$DEPLOYMENT_TARGET" ] || die "minos $minos for $arch, want $DEPLOYMENT_TARGET"
done

# No folder of this Mac in the program: they hold the builder's name.
for folder in "$HOME" "$WORK" "$SRC"; do
    if LC_ALL=C grep -a -q -F "$folder/" "$BIN"; then
        LC_ALL=C grep -a -o -E "/[A-Za-z0-9._/-]{8,160}" "$BIN" | grep -F "$folder/" | sort -u | head -n 10 >&2
        die "the binary holds paths of the build under $folder"
    fi
done

# --- package ----------------------------------------------------------------
say "packaging"
PK="$WORK/pkg"
rm -rf "$PK"; mkdir -p "$PK/root/usr/local/bin" "$PK/scripts"
install -m 0755 "$BIN" "$PK/root/usr/local/bin/pvai"
DOC="$PK/root/usr/local/share/doc/pvai"
mkdir -p "$DOC"
install -m 0644 "$SRC/LICENSE" "$DOC/LICENSE"
[ ! -f "$SRC/THIRD-PARTY-NOTICES" ] || install -m 0644 "$SRC/THIRD-PARTY-NOTICES" "$DOC/THIRD-PARTY-NOTICES"

cat > "$PK/scripts/preinstall" <<'PREINSTALL'
#!/bin/sh
# Refuse to install over a Homebrew-managed pvai. PVAI_PKG_ROOT only
# prefixes the paths below, for tests.
R="${PVAI_PKG_ROOT:-}"
brewed=""
for p in "$R/opt/homebrew/Cellar/pvai" "$R/usr/local/Cellar/pvai" "$R/opt/homebrew/bin/pvai"; do
    if [ -e "$p" ] || [ -L "$p" ]; then brewed="$p"; break; fi
done
if [ -z "$brewed" ] && [ -L "$R/usr/local/bin/pvai" ]; then
    case "$(readlink "$R/usr/local/bin/pvai")" in
        */Cellar/*) brewed="$R/usr/local/bin/pvai" ;;
    esac
fi
if [ -n "$brewed" ]; then
    msg="pvai is installed with Homebrew; update it with: brew upgrade pvai"
    echo "$msg ($brewed)" >&2
    logger -t pvai-installer "$msg ($brewed)" 2>/dev/null || true
    exit 1
fi
exit 0
PREINSTALL
chmod 0755 "$PK/scripts/preinstall"

cat > "$PK/scripts/postinstall" <<'POSTINSTALL'
#!/bin/sh
# Sets up the LaunchAgent for the user logged in at the Mac, in their GUI
# session (the Keychain needs it). Never fails the installation: the service
# can be set up later with `pvai install-service` in Terminal.
note() { echo "pvai postinstall: $*" >&2; logger -t pvai-installer "$*" 2>/dev/null || true; }
PVAI="${PVAI_PKG_ROOT:-}/usr/local/bin/pvai"
user="$(stat -f %Su /dev/console 2>/dev/null)"
case "$user" in
    ""|root|loginwindow|_mbsetupuser) note "no user logged in; run 'pvai install-service' in Terminal"; exit 0 ;;
esac
uid="$(id -u "$user" 2>/dev/null)"
if [ -z "$uid" ] || [ "$uid" = 0 ]; then
    note "cannot resolve user $user; run 'pvai install-service' in Terminal"
    exit 0
fi
# pvai reads HOME and TMPDIR, and sudo from root may keep root's values, so
# both are set explicitly. DARWIN_USER_TEMP_DIR is the per-user temp dir
# (/var/folders/..../T/) that launchd also gives the daemon as TMPDIR, so the
# log path in the plist matches the daemon's own runtime directory.
home="$(dscl . -read "/Users/$user" NFSHomeDirectory 2>/dev/null | sed -n 's/^NFSHomeDirectory: //p')"
[ -d "$home" ] || home="$(eval echo "~$user" 2>/dev/null)"
if [ ! -d "$home" ]; then
    note "no home directory for $user; run 'pvai install-service' in Terminal"
    exit 0
fi
tmp="$(sudo -u "$user" getconf DARWIN_USER_TEMP_DIR 2>/dev/null)"
if launchctl asuser "$uid" sudo -H -u "$user" /usr/bin/env -i HOME="$home" USER="$user" LOGNAME="$user" \
        PATH=/usr/bin:/bin:/usr/sbin:/sbin TMPDIR="$tmp" "$PVAI" install-service; then
    note "LaunchAgent set up for $user"
else
    note "install-service failed for $user; run 'pvai install-service' in Terminal"
fi
exit 0
POSTINSTALL
chmod 0755 "$PK/scripts/postinstall"

COMPONENT="$PK/pvai-component.pkg"
pkgbuild --root "$PK/root" --identifier "$PKG_ID" --version "$PKG_VERSION" \
    --install-location / --scripts "$PK/scripts" "$COMPONENT" >/dev/null

cat > "$PK/distribution.xml" <<DIST
<?xml version="1.0" encoding="utf-8"?>
<installer-gui-script minSpecVersion="2">
    <title>pvai</title>
    <options customize="never" require-scripts="false" hostArchitectures="arm64,x86_64"/>
    <volume-check>
        <allowed-os-versions>
            <os-version min="${DEPLOYMENT_TARGET}"/>
        </allowed-os-versions>
    </volume-check>
    <choices-outline>
        <line choice="default">
            <line choice="${PKG_ID}"/>
        </line>
    </choices-outline>
    <choice id="default"/>
    <choice id="${PKG_ID}" visible="false">
        <pkg-ref id="${PKG_ID}"/>
    </choice>
    <pkg-ref id="${PKG_ID}" version="${PKG_VERSION}" onConclusion="none">pvai-component.pkg</pkg-ref>
</installer-gui-script>
DIST

FINAL="$OUT/pvai-$VERSION.pkg"
rm -f "$FINAL"
if [ -n "$INST_ID" ]; then
    productbuild --distribution "$PK/distribution.xml" --package-path "$PK" "$PK/unsigned.pkg" >/dev/null
    productsign --sign "$INST_ID" "$PK/unsigned.pkg" "$FINAL" >/dev/null
else
    productbuild --distribution "$PK/distribution.xml" --package-path "$PK" "$FINAL" >/dev/null
fi

say "done: $FINAL ($(du -h "$FINAL" | cut -f1))"
if [ -z "$APP_ID" ] || [ -z "$INST_ID" ]; then
    echo "note: not fully signed (binary: $([ -n "$APP_ID" ] && echo Developer ID || echo ad-hoc), package: $([ -n "$INST_ID" ] && echo signed || echo unsigned)); not for distribution"
fi
echo "next, notarize and staple (needs a notarytool keychain profile):"
echo "  xcrun notarytool submit '$FINAL' --keychain-profile PROFILE --wait && xcrun stapler staple '$FINAL'"
