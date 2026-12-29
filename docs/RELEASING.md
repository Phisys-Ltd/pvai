# Releasing

A release bumps the version in `CMakeLists.txt`, `debian/changelog` and
`packaging/rpm/pvai.spec`, and tags that commit `vX.Y.Z`.

Pushing the tag starts two workflows:

- `release.yml`: debs (trixie and noble, amd64 and arm64), EL9 rpms, static
  Linux tarballs, `SHA256SUMS`, and the GitHub release.
- `windows-package.yml`: the MSI, added to the same release.

The release appears at once, as a pre-release, and fills up when the builds are
done. It stays a pre-release until the packages are published everywhere (last
step below), so `releases/latest` keeps pointing at the previous version.

If the MSI fails, the other files are still uploaded and the `release` job ends
red; re-run `windows-package`, then that job.

The packages are built with tests off, as the hand builds are, and only the
Windows workflow runs the test suite. Run it before tagging.

## Trying it on an existing tag

Actions, `release`, "Run workflow", with the tag. With "publish" unticked
nothing leaves the workflow artifacts; ticked, it replaces same-named files of
the release.

## After the workflow (owner's host)

### apt repository

For each distribution and architecture, download the artifact
`deb-DIST-ARCH` into its own directory:

    gh run download RUN-ID -n deb-trixie-amd64 -D trixie-amd64

It holds what publishing needs: the `.deb`, the debug symbols (`.deb` on
trixie, `.ddeb` on noble), `.buildinfo` and `.changes`. The last two are
unsigned: `debsign` the `.changes` (it signs the `.buildinfo` with it), then
publish as usual.

### rpm repository

The artifacts `rpm-x86_64` and `rpm-aarch64` hold the unsigned binary rpms.
Sign and publish them as usual, then replace the two rpms of the release with
the signed ones and renew `SHA256SUMS`. A repeated run keeps signed rpms.

### macOS package

The workflow only checks that it builds. Build, sign and notarize it with
`scripts/macos-pkg.sh`. To add it, rebuild `SHA256SUMS` over the whole release:

    gh release download vX.Y.Z -D release
    cp dist/pvai-X.Y.Z.pkg release/
    GITHUB_TOKEN=... scripts/github-release.sh --tag vX.Y.Z --artifacts release

Run this after the workflow has finished, from a checkout of the tag.

### Latest

When the packages are in the stable repositories:

    gh release edit vX.Y.Z --prerelease=false --latest

## Not part of the workflow

The Homebrew tap and winget need tokens of their own and are updated by hand.
