#!/usr/bin/env bash
# Build fully static pvai binaries for Linux (musl, OpenSSL linked statically)
# that run on any distribution, and pack them as
#   OUT/pvai-X.Y.Z-linux-amd64.tar.gz
#   OUT/pvai-X.Y.Z-linux-arm64.tar.gz
#
# How: the release source (git archive of the tag) is built inside an Alpine
# Linux root file system (musl libc, openssl-libs-static) with chroot. The
# root file system is the official minirootfs tarball, checked against the
# sha256 in Alpine's latest-releases.yaml. No container engine is needed.
#
# The Alpine release is pinned (ALPINE_VERSION below); move it to the current one
# with a release. ALPINE_BRANCH=latest-stable or v3.xx overrides it.
#
# Needs: root (chroot, mount), git, curl, tar, gzip, sha256sum, readelf, network. Another
# architecture than the host's runs under qemu-user: install qemu-user-static
# (provides /usr/bin/qemu-x86_64-static or qemu-aarch64-static and registers
# binfmt_misc) on a Debian host; the host's own architecture needs nothing.
set -euo pipefail

ALPINE_MIRROR="${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine}"
ALPINE_VERSION="3.25"
ALPINE_BRANCH="${ALPINE_BRANCH:-v$ALPINE_VERSION}"

usage() {
    cat <<USAGE
Usage: scripts/linux-static.sh --tag vX.Y.Z [--arch amd64|arm64|all] [--out DIR] [--work DIR]

  --tag vX.Y.Z   release tag of this repository to build (git archive; works
                 before the tag is pushed)
  --arch ARCH    amd64, arm64 or all (default: all)
  --out DIR      where the tarballs go (default: ./dist)
  --work DIR     Alpine root file systems and build trees (default: OUT/work);
                 kept between runs so a second run is fast
USAGE
}

TAG=""; ARCHES="all"; OUT="dist"; WORK=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --tag) TAG="$2"; shift 2 ;;
        --arch) ARCHES="$2"; shift 2 ;;
        --out) OUT="$2"; shift 2 ;;
        --work) WORK="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done
[[ -n "$TAG" ]] || { usage >&2; exit 2; }
[[ "$TAG" =~ ^v[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.]+)?$ ]] || { echo "Tag must look like v1.2.3 or v1.2.3-alpha.1: $TAG" >&2; exit 2; }
[[ $EUID -eq 0 ]] || { echo "Run as root (chroot and mount)." >&2; exit 1; }
VERSION="${TAG#v}"

# Before anything is downloaded. chroot is in /usr/sbin, which a root shell
# from plain `su` does not have in PATH.
for tool in chroot mount umount git curl tar gzip sha256sum readelf awk; do
    command -v "$tool" >/dev/null || { echo "Missing tool: $tool (not found in PATH=$PATH)" >&2; exit 1; }
done

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
mkdir -p "$OUT"; OUT="$(cd "$OUT" && pwd)"
WORK="${WORK:-$OUT/work}"; mkdir -p "$WORK"; WORK="$(cd "$WORK" && pwd)"
[[ "$ARCHES" == all ]] && ARCHES="amd64 arm64"

git -C "$REPO" rev-parse --verify --quiet "refs/tags/$TAG^{commit}" >/dev/null \
    || { echo "No tag $TAG in $REPO" >&2; exit 1; }
EPOCH="$(git -C "$REPO" log -1 --format=%ct "$TAG")"

SRC="$WORK/pvai-$VERSION"
rm -rf "$SRC"
git -C "$REPO" archive --prefix="pvai-$VERSION/" "$TAG" | tar -x -C "$WORK"

MOUNTS=()
cleanup() {
    for ((i = ${#MOUNTS[@]} - 1; i >= 0; i--)); do umount -l "${MOUNTS[i]}" 2>/dev/null || true; done
}
trap cleanup EXIT

build_arch() {
    local arch="$1" alpine host qemu=""
    case "$arch" in
        amd64) alpine=x86_64 ;;
        arm64) alpine=aarch64 ;;
        *) echo "Unknown architecture: $arch" >&2; exit 2 ;;
    esac
    host="$(uname -m)"
    if [[ "$host" != "$alpine" ]]; then
        qemu="/usr/bin/qemu-$alpine-static"
        [[ -x "$qemu" ]] || { echo "Building $arch on a $host host needs $qemu (apt install qemu-user-static)." >&2; exit 1; }
    fi

    local root="$WORK/alpine-$ALPINE_BRANCH-$alpine"
    if [[ ! -x "$root/sbin/apk" ]]; then
        echo "== $arch: fetching the Alpine minirootfs"
        local yaml file sum tarball
        yaml="$(curl -fsS "$ALPINE_MIRROR/$ALPINE_BRANCH/releases/$alpine/latest-releases.yaml")"
        file="$(awk '/flavor: alpine-minirootfs/{f=1} f&&/file:/{print $2; exit}' <<<"$yaml")"
        sum="$(awk '/flavor: alpine-minirootfs/{f=1} f&&/sha256:/{print $2; exit}' <<<"$yaml")"
        [[ -n "$file" && -n "$sum" ]] || { echo "Cannot read the minirootfs entry for $alpine" >&2; exit 1; }
        tarball="$WORK/$file"
        curl -fsS -o "$tarball" "$ALPINE_MIRROR/$ALPINE_BRANCH/releases/$alpine/$file"
        echo "$sum  $tarball" | sha256sum -c -
        rm -rf "$root"; mkdir -p "$root"
        tar -xzf "$tarball" -C "$root"
    fi
    [[ -z "$qemu" ]] || install -D -m 755 "$qemu" "$root$qemu"

    mkdir -p "$root/proc" "$root/dev" "$root/src"
    mount -t proc proc "$root/proc"; MOUNTS+=("$root/proc")
    mount --bind /dev "$root/dev"; MOUNTS+=("$root/dev")
    mount --bind "$SRC" "$root/src"; MOUNTS+=("$root/src")
    cp /etc/resolv.conf "$root/etc/resolv.conf"

    echo "== $arch: building"
    chroot "$root" /bin/sh -eu -c '
        apk add --no-cache g++ musl-dev linux-headers cmake ninja openssl-dev openssl-libs-static nlohmann-json
        rm -rf /build
        cmake -S /src -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF \
            -DOPENSSL_USE_STATIC_LIBS=ON -DCMAKE_EXE_LINKER_FLAGS=-static-pie
        cmake --build /build --target pvai
        strip /build/pvai
        /build/pvai --version
    '
    umount -l "$root/src" "$root/dev" "$root/proc" 2>/dev/null || true
    MOUNTS=()

    local bin="$root/build/pvai"
    # A static binary has no interpreter and no needed libraries.
    if readelf -l "$bin" | grep -q INTERP || readelf -d "$bin" 2>/dev/null | grep -q NEEDED; then
        echo "$arch: the binary is not static" >&2; exit 1
    fi

    # Nor any folder of the build (the chroot's /src and /build, and this host's).
    if LC_ALL=C grep -a -q -E '(^|[^A-Za-z0-9._/-])/(src|build)/' "$bin" || LC_ALL=C grep -a -q -F "$WORK/" "$bin"; then
        echo "$arch: the binary holds paths of the build" >&2; exit 1
    fi

    local name="pvai-$VERSION-linux-$arch" stage="$WORK/stage"
    rm -rf "$stage"; mkdir -p "$stage/$name"
    install -m 755 "$bin" "$stage/$name/pvai"
    install -m 644 "$SRC/LICENSE" "$stage/$name/LICENSE"
    install -m 644 "$SRC/third_party/qrcodegen/LICENSE" "$stage/$name/LICENSE-qrcodegen"
    install -m 644 "$SRC/third_party/mdns/LICENSE" "$stage/$name/LICENSE-mdns"
    [[ ! -f "$SRC/THIRD-PARTY-NOTICES" ]] || install -m 644 "$SRC/THIRD-PARTY-NOTICES" "$stage/$name/THIRD-PARTY-NOTICES"
    cat > "$stage/$name/README.txt" <<README
pvai $VERSION, static Linux binary ($arch)

Built against musl libc and a statically linked OpenSSL; it needs no
libraries and runs on any Linux distribution with a reasonably recent kernel (4.x or newer).

Install:   sudo install -m 755 pvai /usr/local/bin/pvai
           or without sudo:
           mkdir -p ~/.local/bin && install -m 755 pvai ~/.local/bin/pvai
           (INSTALL.md, "Without sudo", has the PATH line for that)
Check:     pvai --version

Setup, pairing and removal: https://github.com/Phisys-Ltd/pvai/blob/main/docs/INSTALL.md
Licenses: LICENSE (Apache-2.0); LICENSE-qrcodegen (MIT) and LICENSE-mdns
(public domain) cover the code bundled in the binary. OpenSSL 3 is Apache-2.0
and musl libc is MIT. THIRD-PARTY-NOTICES has every component's notice.
README
    tar --sort=name --owner=0 --group=0 --numeric-owner --mtime="@$EPOCH" -C "$stage" -cf - "$name" \
        | gzip -9n > "$OUT/$name.tar.gz"
    echo "== $arch: $OUT/$name.tar.gz"
}

for a in $ARCHES; do build_arch "$a"; done
