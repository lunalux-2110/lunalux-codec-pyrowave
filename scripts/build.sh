#!/bin/sh
# Build the plugin and run its tests. arm64 macOS.
#
#   scripts/build.sh [extra cmake -D flags...]
#
# Everything the build needs is in this repo: PyroWave's Metal port is
# vendored under vendor/ at a pinned revision, so there is no fetch step and
# no network. Output:
#   build/lunalux-codec-pyrowave.dylib
set -eu

cd "$(dirname "$0")/.."

if [ "$(uname -s)" != "Darwin" ] || [ "$(uname -m)" != "arm64" ]; then
    echo "error: this plugin builds for arm64 macOS only." >&2
    echo "       PyroWave's Metal port needs the Apple7 GPU family." >&2
    exit 1
fi

command -v cmake >/dev/null 2>&1 || {
    echo "error: cmake is not on PATH (brew install cmake)" >&2
    exit 1
}

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release "$@"
cmake --build build

DYLIB="build/lunalux-codec-pyrowave.dylib"

# The plugin's whole exported surface is the ABI. Anything else -- a stray
# PyroWave symbol, a helper that lost its `static` -- is a name the host can
# collide with, so it fails the build rather than shipping.
EXPECTED="lunalux_codec_create_error
lunalux_codec_decode_finish
lunalux_codec_decode_packet
lunalux_codec_decoder_create
lunalux_codec_decoder_destroy
lunalux_codec_decoder_last_error
lunalux_codec_describe_v1
lunalux_codec_encode_begin
lunalux_codec_encode_take
lunalux_codec_encoder_create
lunalux_codec_encoder_destroy
lunalux_codec_encoder_last_error"

ACTUAL="$(nm -gU "$DYLIB" | awk '{print $3}' | sed 's/^_//' | sort)"

if [ "$ACTUAL" != "$EXPECTED" ]; then
    echo "error: the dylib's exported symbols are not the ABI and nothing else." >&2
    echo "--- expected ---" >&2; echo "$EXPECTED" >&2
    echo "--- actual ---" >&2;   echo "$ACTUAL" >&2
    exit 1
fi
echo "exports: $(echo "$ACTUAL" | wc -l | tr -d ' ') symbols, all lunalux_codec_*"

ctest --test-dir build --output-on-failure

echo
echo "built: $DYLIB"
echo "try it: scripts/acceptance.sh"
