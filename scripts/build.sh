#!/bin/sh
# Build the plugin and run its tests.
#
#   scripts/build.sh [extra cmake -D flags...]
#
# Everything the build needs is in this repo: both PyroWave implementations
# are vendored under vendor/ at a pinned revision, so there is no fetch step
# and no network. Which one this machine gets is ADR 0028's answer and
# `CMakeLists.txt` decides it -- Metal on arm64 macOS, Vulkan on Linux.
# Output:
#   build/lunalux-codec-pyrowave.dylib   (macOS)
#   build/lunalux-codec-pyrowave.so      (Linux)
set -eu

cd "$(dirname "$0")/.."

case "$(uname -s)" in
Darwin)
    if [ "$(uname -m)" != "arm64" ]; then
        echo "error: the Metal backend builds for arm64 macOS only." >&2
        echo "       PyroWave's Metal port needs the Apple7 GPU family." >&2
        exit 1
    fi
    PLUGIN="build/lunalux-codec-pyrowave.dylib"
    BACKEND="Metal"
    ;;
Linux)
    PLUGIN="build/lunalux-codec-pyrowave.so"
    BACKEND="Vulkan"
    ;;
*)
    echo "error: no PyroWave backend for $(uname -s)." >&2
    echo "       This plugin builds on macOS (Metal) and Linux (Vulkan); see ADR 0028." >&2
    exit 1
    ;;
esac

command -v cmake >/dev/null 2>&1 || {
    echo "error: cmake is not on PATH" >&2
    exit 1
}

echo "backend: $BACKEND"
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release "$@"
cmake --build build

# **One symbol.** Ruling 2 (`codec-plugin.md`): `lunalux_codec_v1` carries
# the function pointers, so a host calls `dlsym` exactly once and everything
# else hangs off the struct it gets back. C-03 exported twelve ABI-named
# functions and this assertion named all twelve; C-04 put them behind the
# vtable as hidden `llp_*` symbols, and the assertion is now the stronger
# claim: anything else exported -- a stray PyroWave symbol, an internal that
# lost its hidden visibility -- is a name a host can collide with, and it
# fails the build rather than shipping.
#
# The two platforms are asked the same question in their own dialect. On
# Darwin, `nm -gU` lists the external defined symbols and hidden visibility
# alone keeps the list to one. On Linux the question is asked of the dynamic
# symbol table, and the answer is one only because `src/exports.map` is a
# version script: a shared object otherwise carries the linker's own names
# (`_init`, `_end`, `__bss_start`) and whatever vague-linkage C++ symbols the
# vendored static archives contributed.
EXPECTED="lunalux_codec_describe_v1"

if [ "$(uname -s)" = "Darwin" ]; then
    ACTUAL="$(nm -gU "$PLUGIN" | awk '{print $3}' | sed 's/^_//' | sort)"
else
    ACTUAL="$(nm -D --defined-only "$PLUGIN" | awk '{print $3}' | sort)"
fi

if [ "$ACTUAL" != "$EXPECTED" ]; then
    echo "error: the plugin must export exactly one symbol, and does not." >&2
    echo "--- expected ---" >&2; echo "$EXPECTED" >&2
    echo "--- actual ---" >&2;   echo "$ACTUAL" >&2
    exit 1
fi
echo "exports: exactly one symbol, $EXPECTED"

# The header here is a copy of the engine's, which is the definition. A copy
# that has drifted is the failure this whole brief exists to prevent -- two
# halves that compile against different ideas of the same struct load each
# other happily and read different bytes.
#
# The comparison is of the DECLARATIONS, from the include guard down: the
# prose above it differs by one block saying this file is the copy, and that
# block is the only difference there is ever allowed to be. Checked when the
# engine is beside us, skipped with a word when it is not -- a release
# tarball has no engine checkout, and that is not a build failure.
CANON="${LUNALUX_ENGINE:-$PWD/../lunalux-engine}/crates/lunalux-codec-host/include/lunalux_codec.h"
if [ -f "$CANON" ]; then
    HDR_A="$(mktemp)"; HDR_B="$(mktemp)"
    trap 'rm -f "$HDR_A" "$HDR_B"' EXIT INT TERM
    sed -n '/^#ifndef LUNALUX_CODEC_H/,$p' "$CANON" > "$HDR_A"
    sed -n '/^#ifndef LUNALUX_CODEC_H/,$p' include/lunalux_codec.h > "$HDR_B"
    if diff -u "$HDR_A" "$HDR_B" > /dev/null; then
        echo "header: declarations match the engine's canonical copy"
    else
        echo "error: include/lunalux_codec.h has drifted from the engine's." >&2
        echo "       $CANON is the definition. Copy it here; do not edit this one." >&2
        diff -u "$HDR_A" "$HDR_B" >&2 || true
        exit 1
    fi
else
    echo "header: no engine checkout at $CANON -- not cross-checked"
fi

ctest --test-dir build --output-on-failure

echo
echo "built: $PLUGIN  ($BACKEND backend)"
echo "try it: scripts/acceptance.sh"
