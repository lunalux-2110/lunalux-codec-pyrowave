#!/bin/sh
# Re-vendor PyroWave's Metal port from upstream, at the pinned revision, with
# this repo's patches applied.
#
#   scripts/vendor-pyrowave.sh [--rev <sha>]
#
# This is the script behind vendor/VENDORING.md. It does not run as part of a
# build: vendor/ is committed, and a clean clone builds with no network. Run
# this only to move to a new upstream revision, and read vendor/VENDORING.md
# first -- moving the revision is a decision, not a chore.
set -eu

cd "$(dirname "$0")/.."
REPO="$PWD"

REV="d2997ac172bdc00e29c58e3f2938acb7e94580bf"
while [ $# -gt 0 ]; do
    case "$1" in
        --rev) REV="$2"; shift 2 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo "fetching Themaister/pyrowave at $REV"
git clone --quiet https://github.com/Themaister/pyrowave.git "$WORK/pyrowave"
git -C "$WORK/pyrowave" checkout --quiet "$REV"

for patch in "$REPO"/vendor/patches/*.patch; do
    echo "applying $(basename "$patch")"
    git -C "$WORK/pyrowave" apply "$patch"
done

echo "replacing vendor/pyrowave"
rm -rf "$REPO/vendor/pyrowave"
mkdir -p "$REPO/vendor/pyrowave"
cp -R "$WORK/pyrowave/metal" "$REPO/vendor/pyrowave/metal"
cp -R "$WORK/pyrowave/bitstream" "$REPO/vendor/pyrowave/bitstream"
cp "$WORK/pyrowave/LICENSE" "$REPO/vendor/pyrowave/LICENSE"
cp "$WORK/pyrowave/README.md" "$REPO/vendor/pyrowave/README.md"

# The Xcode project is upstream's convenience and not part of our build.
rm -rf "$REPO/vendor/pyrowave/metal/pyrowave.xcodeproj"

echo
echo "vendored $REV. Now:"
echo "  1. update the revision in vendor/VENDORING.md, NOTICE and this script"
echo "  2. scripts/build.sh"
echo "  3. if the golden test fails, the bitstream moved -- say so in the"
echo "     commit message and regenerate with:"
echo "       ./build/lunalux-codec-probe --plugin build/lunalux-codec-pyrowave.dylib \\"
echo "           golden --golden tests/golden.txt --write-golden"
