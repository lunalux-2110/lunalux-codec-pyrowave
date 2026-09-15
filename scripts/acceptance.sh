#!/bin/sh
# The C-03 acceptance run, start to finish, unattended.
#
#   scripts/acceptance.sh
#
# It builds the dylib, drops it in a temporary codec directory the way a host
# would find it, and drives every acceptance criterion in the brief:
#
#   1. The dylib loads in a minimal dlopen harness and describe_v1 validates.
#   2. A 1080p 10-bit 4:4:4 round trip hits C-01's quality floor (worst error
#      3-4 codes of 1023 on generator-class content) and C-01's encode cost.
#   3. Loss tolerance: every Nth packet dropped before decode, up to all of
#      them. The output is the contracted fill, never a crash, never a stall.
#   4. Both frame paths are exercised -- IOSurface and host planes -- and both
#      are declared in describe.
#   5. The ABI discipline: null refused, double destroy a no-op, wrong-size
#      buffers failed by name.
#   6. Exactly ONE symbol is exported from the dylib (ruling 2).
#   7. A 4:2:2 frame through the 4:4:4 codec, at the same quality floor
#      (ruling 1: the conversion is exact, so it may not be worse).
#   8. The same frame encodes to the same wire bytes (ADR 0026's
#      consequence: no uninitialised memory reaches a packet).
#
# Where the engine's half is concerned: this script finds
# `$LUNALUX_ENGINE/scripts/codec-acceptance.sh` and runs it with `pyrowave`
# substituted for the null codec. Which of the two ran is printed at the end,
# plainly, because the difference matters.
#
# Nothing outside this repo's build/ directory and one mktemp directory is
# written, and the temp directory is removed on every exit path.
set -eu

cd "$(dirname "$0")/.."
REPO="$PWD"
ENGINE="${LUNALUX_ENGINE:-$REPO/../lunalux-engine}"

CODEC_DIR="$(mktemp -d)"
trap 'rm -rf "$CODEC_DIR"' EXIT INT TERM

DYLIB="$REPO/build/lunalux-codec-pyrowave.dylib"
PROBE="$REPO/build/lunalux-codec-probe"

echo "=== build ==="
"$REPO/scripts/build.sh" >/dev/null
echo "built $DYLIB"

# A host finds plugins in a directory and loads each one; this is that
# directory. The engine's own override flag is --codec-dir.
cp "$DYLIB" "$CODEC_DIR/"
INSTALLED="$CODEC_DIR/$(basename "$DYLIB")"
echo "installed into a temporary codec dir: $CODEC_DIR"

run() {
    echo
    echo "=== $1 ==="
    shift
    "$PROBE" --plugin "$INSTALLED" "$@"
}

run "describe" describe
run "ABI discipline" landmines

# C-01 measured 1.45-2.31 ms/frame encoding 1080p 4:4:4 10-bit through the
# IOSurface path on prawnstar, an M2 Air -- 1.98 ms on the scrolling grid and
# 2.24 ms on camera content at 4 bpp. The ceiling here is that band plus the
# brief's ~20%, which is 2.8 ms. It is a ceiling on a fanless machine: a
# fanned one does better, and a thermally loaded one is a real failure, not a
# benchmark quirk (P-06 applies to GPU work too).
run "1080p 10-bit 4:4:4, IOSurface path" \
    roundtrip --width 1920 --height 1080 --depth 10 --chroma 444 \
              --frames 40 --path gpu --max-encode-ms 2.8

# The same picture through host planes. It must be pixel-identical and it is
# expected to be slower: the staging copy C-01 priced at ~1.5 ms/frame is
# exactly what ADR 0025 exists to let a GPU producer avoid.
run "1080p 10-bit 4:4:4, host-planes path" \
    roundtrip --width 1920 --height 1080 --depth 10 --chroma 444 \
              --frames 40 --path planes

run "8-bit 4:2:0" \
    roundtrip --width 1280 --height 720 --depth 8 --chroma 420 --frames 20

run "loss tolerance" loss
run "known answer" golden --golden "$REPO/tests/golden.txt"

# Ruling 1's crossing, across the real ABI. The engine's wire is 4:2:2 and
# this bitstream has no 4:2:2 at all; the plugin advertises it and converts,
# and because ST 2110's 4:2:2 is left-sited the conversion is exactly
# invertible -- so this must land at the same floor as the 4:4:4 run above,
# not merely at some floor of its own.
run "4:2:2 through a 4:4:4 codec" \
    chroma422 --width 1920 --height 1080 --depth 10

# ADR 0026's 2026-09-14 consequence. C-03 measured identical input producing
# identical pictures and different wire bytes; the padding was uninitialised
# threadgroup memory, and uninitialised process memory in a datagram is an
# information leak even on a private network. This fails without
# vendor/patches/zero-sign-bank-padding.patch.
run "wire determinism" determinism --width 1280 --height 720 --depth 10

echo
echo "=== the engine's half ==="
HOST_ACCEPTANCE="$ENGINE/scripts/codec-acceptance.sh"
if [ -x "$HOST_ACCEPTANCE" ]; then
    echo "found $HOST_ACCEPTANCE -- running the engine's codec path with"
    echo "pyrowave substituted for the null codec."
    # C-01's floor on generator-class content is 3-4 codes of 1023.
    "$HOST_ACCEPTANCE" --codec-dir "$CODEC_DIR" --codec pyrowave --max-worst-error 4
    RAN="the engine's own acceptance path (the two halves met)"
else
    echo "no codec host acceptance script at $HOST_ACCEPTANCE."
    echo "Set LUNALUX_ENGINE to an engine checkout that has one."
    RAN="this repo's own harness only (no engine acceptance script found)"
fi

echo
echo "=================================================================="
echo "acceptance: PASS"
echo "what ran:   $RAN"
echo "=================================================================="
