# The vendored PyroWave

`vendor/pyrowave/` is a committed copy of upstream's Metal port, not a
submodule and not a fetch step. A clean clone builds with no network, which is
the point: ADR 0015's amendment accepts one named risk — that upstream's own
README says this port "may be removed entirely at some point" — and the
mitigation is that we already have it.

## What is here

| path | what |
|---|---|
| `pyrowave/metal/` | The port: Objective-C++, MSL shaders already transpiled and committed upstream, and `pyrowave_metal.h`, the C API this plugin calls. Upstream's `pyrowave.xcodeproj` is dropped — it is not part of this build. |
| `pyrowave/bitstream/bitstream.md` | The format description. Kept because it is the thing a re-port would be written from, and because it is where "chroma_resolution is one bit" is actually written down. |
| `pyrowave/LICENSE` | MIT, Hans-Kristian Arntzen. |
| `pyrowave/README.md` | Upstream's own, including the disclaimer on the Metal port. |
| `patches/` | Our divergence, as diffs. |

Not copied, and not used: the Vulkan implementation, Granite, the shader
transpiler, upstream's evaluator, viewer and benchmarks.

## The pinned revision

    https://github.com/Themaister/pyrowave
    d2997ac172bdc00e29c58e3f2938acb7e94580bf   2026-09-10
    "Add test for planar YCbCr writes."

This is the revision C-01 measured every number in its table against, which is
why it is the revision this plugin ships: the quality floor and the timing
ceiling in `scripts/acceptance.sh` are meaningless against a different one.

## The patches

All three live in `patches/` and all three apply cleanly to the pinned
revision.

**`10bit-metal-input.patch`** — 46 added lines, no shader changes. The Metal
port hardwired `R8Unorm` on its inputs while the bitstream itself is
depth-agnostic ("There is no distinction for 8-bit and 10-bit. The decoding
process is defined in floating-point."). The patch makes the input textures
`R16Unorm`/`RG16Unorm` when the source is 16-bit, adds `YUV420P16` and
`YUV444P16` CPU buffer formats, and has the IOSurface wrapper pick its format
from the surface's element size. ADR 0026 section 4 carries 10-bit end to
end, so this is load-bearing, not a nicety. Written and measured by C-01;
offered upstream is a separate question from carrying it.

**`zero-sign-bank-padding.patch`** — 21 added lines in the block-packing
shader (both `shaders/block_packing.metal` and the committed transpiler
output `shaders/pyrowave_msl.h`, which is what the build actually compiles),
plus a corrected comment in `pyrowave_encoder.mm`.

`shared_sign_bank` is a threadgroup array that was never initialised, and
`append_sign_plane`/`flush_sign_plane` update it with atomic and/or that by
construction **preserve bits outside their write mask**. The surviving bits
were leftover threadgroup memory from a previous dispatch, and they were
written into the bitstream as the unused tail of each coded block's final
sign word — bytes that go out on the wire and that no decoder reads.
Upstream knew and documented it (the comment this patch corrects says in
terms that the bitstream is not byte-for-byte reproducible); the Vulkan
encoder behaves the same way.

C-03 measured the consequence: identical input, identical decoded picture,
identical packet count and byte total, and a **different wire hash every
run**. ADR 0026's 2026-09-14 consequences record both halves of why that
matters — byte-exact goldens are impossible against such a codec, and
uninitialised process memory in a datagram is an information leak even on a
private network. The patch zeroes the array at the top of the kernel behind
a threadgroup barrier. 64 threads, 4 banks of 32 uints, two entries each.

With it applied the bitstream **is** byte-for-byte reproducible:
`lunalux-codec-probe determinism` encodes one frame through three separate
encoder instances and asserts the wire hashes match. Without it, that test
fails with three different hashes — which is how C-04 confirmed this was the
actual source rather than a plausible one. Nothing about decoding changes: a
decoder reads only as many sign bits as there are significant coefficients.

**`quiet-bitstream-log.patch`** — 4 changed lines. `pyrowave_bitstream.cpp`
writes every parse failure to `stderr` with `fprintf`. Every one of those is
reached by a packet that did not parse, which on a lossy receive path is
normal input arriving by the thousand, and a plugin loaded into someone
else's process may not narrate their `stderr` about it. The patch puts those
calls behind `PYROWAVE_BITSTREAM_QUIET`, which this build defines; upstream's
behaviour is unchanged when it is not defined. The host reads
`LUNALUX_CODEC_ERR_CORRUPT_PACKET` instead, and can count it.

## Moving to a new revision

`scripts/vendor-pyrowave.sh --rev <sha>` fetches, patches and replaces the
tree. It is not a chore — read this first:

1. **A patch that no longer applies is the news, not the obstacle.** If
   upstream took the 10-bit change, delete our patch and say so here. If
   upstream restructured around it, that is the fork-or-re-port decision ADR
   0015's amendment named, and it wants an architect, not a fixup.
2. **Re-run `scripts/build.sh`.** The golden test compares the decoded
   picture for a fixed input against `tests/golden.txt`. If it fails, the
   codec's output moved: say so in the commit message, look at whether the
   quality floor still holds, and only then regenerate the file.
3. **Update the revision in three places**: this file, `NOTICE`, and the
   default in `scripts/vendor-pyrowave.sh`.
4. **Re-measure.** `scripts/acceptance.sh` enforces C-01's numbers. A new
   revision that misses them is a finding for SESSION-NOTES, not a ceiling to
   raise.

## Build coupling

This repo does **not** `add_subdirectory` upstream's `metal/CMakeLists.txt`,
because that builds a second `.dylib` and a codec plugin is one file a host
dlopens out of a directory. The top-level `CMakeLists.txt` instead compiles
upstream's four source files into a static archive, mirroring upstream's
compile settings in a block marked as such. Two deliberate differences:
`PYROWAVE_EXPORT_SYMBOLS` is not defined, so nothing of PyroWave's is exported
from our dylib, and `PYROWAVE_BITSTREAM_QUIET` is. Those twelve lines are the
only build coupling a re-vendor has to check; `scripts/build.sh` fails if the
exported symbol list ever stops being the ABI and nothing else.
