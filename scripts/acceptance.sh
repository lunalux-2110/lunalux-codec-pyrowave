#!/bin/sh
# The acceptance run, start to finish, unattended, on either backend.
#
#   scripts/acceptance.sh
#
# ADR 0028 ships two implementations behind one ABI -- Metal on arm64 macOS,
# Vulkan on Linux -- and this script runs whichever one this machine builds.
# Two things below are the platform's answer rather than a preference, and
# both are marked where they appear: which zero-copy frame kind there is to
# exercise (an IOSurface under ruling 5, a dma-buf under ruling 10), and which
# known-answer file the golden test is held to (a known answer is per build,
# and there are two builds).
#
# It builds the dylib, drops it in a temporary codec directory the way a host
# would find it, and drives every acceptance criterion in the brief:
#
#   1. The dylib loads in a minimal dlopen harness and describe_v1 validates.
#   2. A 1080p 10-bit 4:4:4 round trip hits C-01's quality floor (worst error
#      3-4 codes of 1023 on generator-class content) and C-01's encode cost.
#   3. Loss tolerance: every Nth packet dropped before decode, up to all of
#      them. The output is the contracted fill, never a crash, never a stall.
#   4. Every frame path this platform's ABI has is exercised, and each one is
#      declared in describe. Since C-11 that is two on both platforms: host
#      planes, and the platform's GPU-resident kind.
#   9. On Linux, the 4K pair that C-11 exists for -- the same frame through a
#      dma-buf and through host planes -- and the acquire fence.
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

case "$(uname -s)" in
Darwin) PLUGIN="$REPO/build/lunalux-codec-pyrowave.dylib"
        GOLDEN="$REPO/tests/golden-metal.txt"
        SURFACE="IOSurface" ;;
Linux)  PLUGIN="$REPO/build/lunalux-codec-pyrowave.so"
        GOLDEN="$REPO/tests/golden-vulkan.txt"
        SURFACE="dma-buf" ;;
*)      echo "error: no PyroWave backend for $(uname -s); see ADR 0028." >&2; exit 1 ;;
esac
PROBE="$REPO/build/lunalux-codec-probe"

echo "=== build ==="
"$REPO/scripts/build.sh" >/dev/null
echo "built $PLUGIN"

# A host finds plugins in a directory and loads each one; this is that
# directory. The engine's own override flag is --codec-dir.
cp "$PLUGIN" "$CODEC_DIR/"
INSTALLED="$CODEC_DIR/$(basename "$PLUGIN")"
echo "installed into a temporary codec dir: $CODEC_DIR"

run() {
    echo
    echo "=== $1 ==="
    shift
    "$PROBE" --plugin "$INSTALLED" "$@"
}

# A whole run, discarded, before anything a ceiling judges.
#
# **C-04's cold-run finding.** The first run after any pause is
# consistently ~2x slower than the settled figure -- 1080p 10-bit measured
# at encode 3.85 / decode 2.06 ms cold against 1.77 / 0.98 warm, and it
# takes until roughly the third run to settle. That is the GPU clocking up,
# not thermals, and the probe's own 10% warm-up frame discard does not
# reach it: the ramp outlasts a 40-frame run.
#
# So the 2.8 ms ceiling below would fail on an idle machine for a reason
# that has nothing to do with the codec, which is a false failure waiting
# to happen. This primes the GPU and throws the numbers away. Its output is
# suppressed because it is not evidence of anything -- a reader comparing
# two runs in the log would be comparing a cold one with a warm one -- but
# its exit status is still checked, because a priming run that *crashes* is
# real news.
prime() {
    echo
    echo "=== priming run (discarded: C-04's cold-run finding) ==="
    if "$PROBE" --plugin "$INSTALLED" "$@" >/dev/null 2>&1; then
        echo "  GPU primed; the timings below are settled figures"
    else
        echo "error: the priming run failed, which is a real failure." >&2
        echo "       Re-run it visibly to see why:" >&2
        echo "       $PROBE --plugin $INSTALLED $*" >&2
        exit 1
    fi
}

run "describe" describe
run "ABI discipline" landmines

# C-01 measured 1.45-2.31 ms/frame encoding 1080p 4:4:4 10-bit through the
# IOSurface path on prawnstar, an M2 Air -- 1.98 ms on the scrolling grid and
# 2.24 ms on camera content at 4 bpp. The ceiling here is that band plus the
# brief's ~20%, which is 2.8 ms. It is a ceiling on a fanless machine: a
# fanned one does better, and a thermally loaded one is a real failure, not a
# benchmark quirk (P-06 applies to GPU work too).
# The same run the ceiling judges, thrown away. See `prime`.
prime roundtrip --width 1920 --height 1080 --depth 10 --chroma 444 \
                --frames 40 --path gpu

if [ "$SURFACE" = "IOSurface" ]; then
    run "1080p 10-bit 4:4:4, IOSurface path" \
        roundtrip --width 1920 --height 1080 --depth 10 --chroma 444 \
                  --frames 40 --path gpu --max-encode-ms 2.8
else
    run "1080p 10-bit 4:4:4, dma-buf path" \
        roundtrip --width 1920 --height 1080 --depth 10 --chroma 444 \
                  --frames 40 --path gpu
fi

# The same picture through host planes. It must be pixel-identical and it is
# expected to be slower: the staging copy is exactly what ADR 0025 exists to
# let a GPU producer avoid -- ~1.5 ms/frame on a Mac (C-01), and rather more
# than that on a discrete GPU (C-11: 55 ms of a 61 ms 4K encode).
run "1080p 10-bit 4:4:4, host-planes path" \
    roundtrip --width 1920 --height 1080 --depth 10 --chroma 444 \
              --frames 40 --path planes

if [ "$SURFACE" = "dma-buf" ]; then
    # **4K, both ways, and this pair is the whole point of C-11.** ADR 0028
    # section 4 put 4K in scope; C-10 measured it at a 60.9 ms wall through
    # host planes with 0.447 ms of GPU work inside. Twenty frames, not forty:
    # the quality floor is proved on the first one.
    #
    # The ceiling is on the dma-buf run only, and it is deliberately loose.
    # It is not policing milliseconds -- it is there so that the host-transfer
    # wall coming back cannot pass unnoticed, and 8 ms is comfortably above
    # the 4.1 ms measured and an order of magnitude below the wall.
    run "2160p 10-bit 4:4:4, dma-buf path" \
        roundtrip --width 3840 --height 2160 --depth 10 --chroma 444 \
                  --frames 20 --path gpu --max-encode-ms 8

    run "2160p 10-bit 4:4:4, host-planes path (the cost C-11 removed)" \
        roundtrip --width 3840 --height 2160 --depth 10 --chroma 444 \
                  --frames 20 --path planes

    # Ruling 10's acquire fence: a frame handed over while the producer is
    # still writing it encodes what the producer wrote.
    run "dma-buf acquire fence" dmabuf-fence --width 1920 --height 1080 --depth 10
fi

run "8-bit 4:2:0" \
    roundtrip --width 1280 --height 720 --depth 8 --chroma 420 --frames 20

run "loss tolerance" loss
run "known answer" golden --golden "$GOLDEN"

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
