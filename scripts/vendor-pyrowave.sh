#!/bin/sh
# Re-vendor PyroWave from upstream, at the pinned revisions, with this repo's
# patches applied. Both trees: the Metal port and the Vulkan implementation.
#
#   scripts/vendor-pyrowave.sh [--rev <sha>] [--granite-rev <sha>]
#
# This is the script behind vendor/VENDORING.md. It does not run as part of a
# build: vendor/ is committed, and a clean clone builds with no network. Run
# this only to move to a new upstream revision, and read vendor/VENDORING.md
# first -- moving the revision is a decision, not a chore.
#
# It needs network and about 1.5 GB of scratch. What it leaves behind is under
# 7 MB, and the drop list below is why; VENDORING.md explains each line.
set -eu

cd "$(dirname "$0")/.."
REPO="$PWD"

REV="d2997ac172bdc00e29c58e3f2938acb7e94580bf"
GRANITE_REV="9d44761debb9ac31d8d800cac8b030a7a0390b7e"
while [ $# -gt 0 ]; do
    case "$1" in
        --rev) REV="$2"; shift 2 ;;
        --granite-rev) GRANITE_REV="$2"; shift 2 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo "fetching Themaister/pyrowave at $REV"
git clone --quiet https://github.com/Themaister/pyrowave.git "$WORK/pyrowave"
git -C "$WORK/pyrowave" checkout --quiet "$REV"

# --- the Metal tree -------------------------------------------------------
for patch in "$REPO"/vendor/patches/*.patch; do
    echo "applying $(basename "$patch")"
    git -C "$WORK/pyrowave" apply "$patch"
done

echo "replacing vendor/pyrowave/metal and vendor/pyrowave/bitstream"
rm -rf "$REPO/vendor/pyrowave/metal" "$REPO/vendor/pyrowave/bitstream"
cp -R "$WORK/pyrowave/metal" "$REPO/vendor/pyrowave/metal"
cp -R "$WORK/pyrowave/bitstream" "$REPO/vendor/pyrowave/bitstream"
cp "$WORK/pyrowave/LICENSE" "$REPO/vendor/pyrowave/LICENSE"
cp "$WORK/pyrowave/README.md" "$REPO/vendor/pyrowave/README.md"

# The Xcode project is upstream's convenience and not part of our build.
rm -rf "$REPO/vendor/pyrowave/metal/pyrowave.xcodeproj"

# --- the Vulkan tree ------------------------------------------------------
# `checkout_granite.sh` is upstream's own, and fetching exactly the two
# submodules it names is what keeps this under 7 MB instead of 1.4 GB.
echo "fetching Granite at $GRANITE_REV and its two submodules"
( cd "$WORK/pyrowave" && GRANITE_COMMIT="$GRANITE_REV" ./checkout_granite.sh >/dev/null )

for patch in "$REPO"/vendor/patches/vulkan/*.patch; do
    echo "applying vulkan/$(basename "$patch")"
    git -C "$WORK/pyrowave" apply "$patch"
done

echo "replacing vendor/pyrowave/vulkan"
rm -rf "$REPO/vendor/pyrowave/vulkan"
mkdir -p "$REPO/vendor/pyrowave/vulkan"
# `git archive` rather than `cp -R`, so no .git, no build directories and
# nothing untracked comes across. Submodules are not in a git archive, so
# they are taken from their own.
git -C "$WORK/pyrowave" archive --format=tar HEAD | tar -x -C "$REPO/vendor/pyrowave/vulkan"
V="$REPO/vendor/pyrowave/vulkan"
mkdir -p "$V/Granite"
git -C "$WORK/pyrowave/Granite" archive --format=tar HEAD | tar -x -C "$V/Granite"
for sub in third_party/volk third_party/khronos/vulkan-headers; do
    mkdir -p "$V/Granite/$sub"
    git -C "$WORK/pyrowave/Granite/$sub" archive --format=tar HEAD | tar -x -C "$V/Granite/$sub"
done

# The drop list. Every line of it is explained in vendor/VENDORING.md under
# "What was dropped, and what that came to"; the one rule is that nothing
# dropped here is reached by the library-only configuration this plugin
# builds.
rm -rf "$V/metal" "$V/bitstream" "$V/assets" "$V/eval-results"
rm -f  "$V/sandbox.cpp" "$V/viewer.cpp" "$V/evaluator.cpp" "$V/encode.cpp" \
       "$V/decode.cpp" "$V/encode_desktop.cpp" "$V/bench.cpp" "$V/psnr.cpp" \
       "$V/pyrowave-eval-gen.py"
# An INTERFACE target points an include path here, so the directory has to
# exist even though nothing in it does.
mkdir -p "$V/eval-results" && touch "$V/eval-results/.gitkeep"
rm -rf "$V/Granite/assets" "$V/Granite/audio" "$V/Granite/network" \
       "$V/Granite/physics" "$V/Granite/renderer" "$V/Granite/scene-export" \
       "$V/Granite/tests" "$V/Granite/tools" "$V/Granite/ui" "$V/Granite/video" \
       "$V/Granite/viewer" "$V/Granite/slangmosh"
H="$V/Granite/third_party/khronos/vulkan-headers"
rm -rf "$H/registry" "$H/tests"
rm -f "$H"/include/vulkan/*.hpp "$H"/include/vulkan/*.cppm

# Upstream's own .gitignore files, in all four trees. Not a size decision:
# `pyrowave/.gitignore` ignores `/Granite`, a nested .gitignore beats this
# repo's for paths beneath it, and an excluded directory cannot be re-included
# by a negation -- so leaving them here silently keeps most of the vendored
# tree out of the commit. See vendor/VENDORING.md.
find "$V" -name .gitignore -delete

echo
echo "vendored pyrowave $REV, Granite $GRANITE_REV. Now, in order:"
echo "  1. scripts/vendor-spirv.py block_packing"
echo "     (a fresh Vulkan tree has upstream's SPIR-V, which does not carry"
echo "      the sign-bank fix; without this, 'determinism' fails on Linux)"
echo "  2. update the revisions in vendor/VENDORING.md, NOTICE and this script"
echo "  3. scripts/build.sh          (here)"
echo "     scripts/linux-build.sh    (the other backend)"
echo "  4. scripts/license-check.sh"
echo "  5. if a golden test fails, the bitstream moved -- say so in the commit"
echo "     message and regenerate the file for THAT backend only:"
echo "       ./build/lunalux-codec-probe --plugin <plugin> golden \\"
echo "           --golden tests/golden-metal.txt --write-golden"
