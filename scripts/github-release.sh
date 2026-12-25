#!/usr/bin/env bash
# Create or update the GitHub release for a tag and upload its assets.
#
#   GITHUB_TOKEN=... scripts/github-release.sh --tag v0.11.0 --artifacts DIR
#
# The token (a fine-grained token with "Contents: read and write" on
# Phisys-Ltd/pvai, or a classic one with repo scope) is read from the
# environment only and never stored. The release notes are the matching
# debian/changelog entry. Assets uploaded from DIR:
#   pvai_X.Y.Z-1_{amd64,arm64}.deb              (trixie; dbgsym excluded)
#   pvai_X.Y.Z-1~noble1_{amd64,arm64}.deb       (noble, local name)
#   pvai-X.Y.Z-linux-{amd64,arm64}.tar.gz   (scripts/linux-static.sh)
#   pvai-X.Y.Z-1.el9.{x86_64,aarch64}.rpm   (packaging/rpm; no source or debug rpm)
#   pvai-X.Y.Z.pkg and pvai-X.Y.Z-x64.msi[.sha256]
# plus a SHA256SUMS over them. GitHub renames "~" to "." in asset names, so
# the noble debs are uploaded as pvai_X.Y.Z-1.noble1_ARCH.deb and SHA256SUMS
# lists those names (the files in DIR are left alone). Re-running replaces
# assets of the same GitHub name.
# Needs: curl, jq, sha256sum.
set -euo pipefail

REPO_SLUG="${PVAI_GITHUB_REPO:-Phisys-Ltd/pvai}"
API="https://api.github.com/repos/$REPO_SLUG"
UPLOADS="https://uploads.github.com/repos/$REPO_SLUG"

usage() {
    cat <<USAGE
Usage: GITHUB_TOKEN=... scripts/github-release.sh --tag vX.Y.Z --artifacts DIR [--draft] [--dry-run]

  --tag vX.Y.Z      the tag (must exist on GitHub, or be created by the
                    release from the default branch's head when it does not)
  --artifacts DIR   directory with .deb files, Linux tarballs, macOS package,
                    Windows installer and checksum sidecar (also found one folder
                    down, e.g. build-artifacts/pvai-X-noble/raw)
  --draft           create the release as a draft (an existing one is kept as is)
  --dry-run         preview assets, SHA256SUMS and notes; do not upload
USAGE
}

TAG=""; DIR=""; DRAFT=false; DRY=false
while [[ $# -gt 0 ]]; do
    case "$1" in
        --tag) TAG="$2"; shift 2 ;;
        --artifacts) DIR="$2"; shift 2 ;;
        --draft) DRAFT=true; shift ;;
        --dry-run) DRY=true; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done
[[ -n "$TAG" && -n "$DIR" ]] || { usage >&2; exit 2; }
[[ "$TAG" =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]] || { echo "Tag must look like v1.2.3: $TAG" >&2; exit 2; }
[[ -d "$DIR" ]] || { echo "No such directory: $DIR" >&2; exit 1; }
VERSION="${TAG#v}"
$DRY || [[ -n "${GITHUB_TOKEN:-}" ]] || { echo "Set GITHUB_TOKEN in the environment." >&2; exit 1; }

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# Assets: versioned debs (no dbgsym, which is .ddeb), static tarballs, rpms, macOS
# package, Windows installer and its checksum sidecar, found in DIR or one
# folder below it (raw/ of a build artifacts dir).
ASSETS=()
while IFS= read -r f; do ASSETS+=("$f"); done < <(
    find "$DIR" -maxdepth 2 -type f ! -name '*dbgsym*.deb' \( -name "pvai_$VERSION-*.deb" \
        -o -name "pvai-$VERSION-linux-amd64.tar.gz" -o -name "pvai-$VERSION-linux-arm64.tar.gz" \
        -o -name "pvai-$VERSION-*.x86_64.rpm" -o -name "pvai-$VERSION-*.aarch64.rpm" \
        -o -name "pvai-$VERSION.pkg" -o -name "pvai-$VERSION-x64.msi" \
        -o -name "pvai-$VERSION-x64.msi.sha256" \) | sort)
[[ ${#ASSETS[@]} -gt 0 ]] || { echo "No assets for $VERSION in $DIR" >&2; exit 1; }
# The name GitHub keeps for an asset: it turns "~" into ".".
ghname() { local n; n="$(basename "$1")"; printf '%s\n' "${n//\~/.}"; }

# File names carry the distribution (.noble1) and the architecture;
# GitHub needs them unique per release.
dups="$(for f in "${ASSETS[@]}"; do ghname "$f"; done | sort | uniq -d)"
[[ -z "$dups" ]] || { echo "Duplicate asset names: $dups" >&2; exit 1; }

# Notes: the changelog entry of this version, without its trailer line.
NOTES="$(awk -v v="($VERSION-" '
    /^pvai \(/ { if (on) exit; on = (index($0, v) > 0); next }
    on && /^ -- / { next }
    on { print }' "$REPO/debian/changelog" | sed -e 's/^  \* /- /' -e 's/^    /  /' | sed -e :a -e '/^\n*$/{$d;N;ba' -e '}' | sed '/./,$!d')"
[[ -n "$NOTES" ]] || { echo "No debian/changelog entry for $VERSION" >&2; exit 1; }

# SHA256SUMS over the assets under their GitHub names (checked with
# sha256sum -c next to the downloaded assets).
WORKTMP="$(mktemp -d)"
trap 'rm -rf "${WORKTMP:-}" /tmp/pvai-release.$$' EXIT
SUMS="$WORKTMP/SHA256SUMS"
for f in "${ASSETS[@]}"; do
    read -r sum _ < <(sha256sum "$f")
    printf '%s  %s\n' "$sum" "$(ghname "$f")"
done > "$SUMS"
ASSETS+=("$SUMS")

echo "Release $TAG of $REPO_SLUG, assets:"
for f in "${ASSETS[@]}"; do printf '  %s\n' "$(ghname "$f")"; done
if $DRY; then echo "--- SHA256SUMS ---"; cat "$SUMS"; echo "--- notes ---"; echo "$NOTES"; exit 0; fi

# The token goes in a curl config on stdin, not on the command line.
gh_curl() { curl -fsS -K <(printf 'header = "Authorization: Bearer %s"\n' "$GITHUB_TOKEN") \
    -H "Accept: application/vnd.github+json" -H "X-GitHub-Api-Version: 2022-11-28" "$@"; }

body() { jq -n --arg tag "$TAG" --arg name "pvai $VERSION" --arg notes "$NOTES" --argjson draft "$DRAFT" \
    '{tag_name: $tag, name: $name, body: $notes, draft: $draft}'; }

# Existing release for the tag? (404 is the normal "no" answer.)
# (Without -f: curl refuses -f together with --fail-with-body, and a 404 must not fail.)
code="$(curl -sS -K <(printf 'header = "Authorization: Bearer %s"\n' "$GITHUB_TOKEN") \
    -H "Accept: application/vnd.github+json" -H "X-GitHub-Api-Version: 2022-11-28" \
    -o /tmp/pvai-release.$$ -w '%{http_code}' "$API/releases/tags/$TAG" 2>/dev/null || true)"
if [[ "$code" == 200 ]]; then
    id="$(jq -r .id /tmp/pvai-release.$$)"
    echo "Updating release $id"
    # Name and notes follow the changelog; draft state is left alone.
    release="$(body | jq 'del(.draft)' | gh_curl -X PATCH --data @- "$API/releases/$id")"
else
    echo "Creating release"
    release="$(body | gh_curl -X POST --data @- "$API/releases")"
    id="$(jq -r .id <<<"$release")"
fi
[[ "$id" =~ ^[0-9]+$ ]] || { echo "No release id in the answer" >&2; exit 1; }

existing="$(gh_curl "$API/releases/$id/assets?per_page=100")"
for f in "${ASSETS[@]}"; do
    name="$(ghname "$f")"
    old="$(jq -r --arg n "$name" '.[] | select(.name == $n) | .id' <<<"$existing")"
    if [[ -n "$old" ]]; then
        echo "Replacing $name"
        gh_curl -X DELETE "$API/releases/assets/$old" >/dev/null
    else
        echo "Uploading $name"
    fi
    ctype="application/octet-stream"
    [[ "$name" == SHA256SUMS ]] && ctype="text/plain"
    gh_curl -X POST -H "Content-Type: $ctype" --data-binary @"$f" \
        "$UPLOADS/releases/$id/assets?name=$name" >/dev/null
done
echo "Done: $(jq -r .html_url <<<"$release")"
