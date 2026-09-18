# LunaLux PyroWave codec plugin

A codec plugin for [LunaLux 2110](https://github.com/lunalux2110): one
`.dylib` that a LunaLux engine loads at runtime and uses to turn frames into
ST 2110-22 payload bytes and back.

It wraps **[PyroWave](https://github.com/Themaister/pyrowave)** — an
MIT-licensed, entropy-coder-free CDF 9/7 wavelet codec — through its Metal
port, vendored here at a pinned revision.

**arm64 macOS only.** PyroWave's Metal port needs the Apple7 GPU family, so
Intel and AMD Macs are out.

## Why this is a separate repo

ADR 0015: **the LunaLux engine ships no codec implementations at all.** What
is open, LunaLux implements openly — the ST 2110-22 RTP framing, the SDP
signalling, the packetization all live in the engine and are codec-agnostic,
so LunaLux can receive, identify and measure any conformant -22 stream. Only
turning bits into pixels needs a plugin, and a plugin's author carries their
own licence and their own patent exposure.

PyroWave is MIT and patent-clear, so it did not have to be kept at arm's
length — and the rule holds anyway, because the boundary is the ecosystem
play, not only the licensing firewall. Anyone can write a codec plugin for
LunaLux without asking us. This repo is the first one, and the worked example.

## What it does

- **Encodes and decodes** 4:4:4 and 4:2:0, 8-bit and 10-bit, up to 16384
  square (the bitstream's own limit).
- **Takes a frame from the GPU or from host memory.** An IOSurface-backed
  frame costs no staging copy at all, which is the ~1.9 ms/frame at 1080p
  4:4:4 10-bit that ADR 0025 exists to stop a GPU producer paying.
- **Reports the packet count before any packet is taken**, because the
  ST 2110-21 pacer needs N at frame start.
- **Tolerates loss by contract.** Packets arrive in any order, or not at all;
  the decoder always produces a frame and never waits for one that is gone.

What it does **not** do, deliberately: the RTP payload format and the SDP.
Those are the engine's, on the other side of the boundary — that separation
is ADR 0015.

## Measured

1920x1080, 4:4:4, 10-bit, on an M2 Air (fanless, otherwise idle), through the
IOSurface path, on the probe's own test picture:

| | |
|---|---|
| encode | 2.06 ms/frame |
| decode | 1.39 ms/frame |
| host-planes encode | 3.94 ms/frame (the staging copy, priced) |
| worst error | **4 codes of 1023** |
| PSNR | Y 69.9 dB, Cb 75.8, Cr 76.1 |
| largest packet | **1516 bytes**, against a 1200-byte request |

The last row is not a defect and it is not rare: a coded 32x32 block is the
smallest thing a packet can carry, so a block bigger than the boundary comes
back whole. C-01 measured 1592 bytes. The payload format splits it
(ADR 0026 section 2); this plugin reports it honestly.

`scripts/acceptance.sh` re-measures all of it and fails if the quality floor
or the encode ceiling moves.

## Build

```sh
scripts/build.sh          # cmake + ctest, about a second of tests
scripts/acceptance.sh     # the whole acceptance run, unattended
```

No network and no fetch step: PyroWave is committed under `vendor/`. See
[vendor/VENDORING.md](vendor/VENDORING.md) for the pinned revision, the two
patches carried on top of it, and what to do when moving to a new one.

The build is CMake because the vendored port is a CMake project whose sources
are Objective-C++ with ARC and a generated MSL header — a Makefile would mean
re-authoring upstream's build and then keeping the two in step forever. What
this repo does *not* do is build upstream's own target: that produces a second
`.dylib`, and a codec plugin should be one file. The port is compiled into a
static archive and linked in, so `lunalux-codec-pyrowave.dylib` is
self-contained and exports exactly one symbol, the ABI entry point.

## Install

A host looks for plugins in `~/Library/Application Support/LunaLux/codecs/`,
with `--codec-dir` as an override for tests.

```sh
mkdir -p ~/Library/Application\ Support/LunaLux/codecs
cp build/lunalux-codec-pyrowave.dylib ~/Library/Application\ Support/LunaLux/codecs/
```

## Interop, honestly

PyroWave over ST 2110-22 rides a **private mapping**: `video/pyrowave` in the
SDP (ADR 0026 section 3). No third party implements it, so this is
LunaLux-to-LunaLux only, the same way MAXUDP jumbo frames are. It is exactly
right for generator to multiviewer and for machine-to-machine monitoring, and
it is never right on a converter path.

The quality picture is equally honest. This codec reaches transparency very
cheaply on synthetic content and expensively on film grain, which is what an
entropy-coder-free design buys and costs. For monitoring, multiviewing and
machine-to-machine transport it is the right codec. For contribution or
archive it is not, and nothing here pretends otherwise.

## Layout

```
include/lunalux_codec.h   the ABI, provisional (see CLAUDE.md)
src/                      the plugin shim
tools/probe.m             a minimal host: dlopen, dlsym, drive, measure
tests/                    the chroma unit test and the known answer
vendor/                   PyroWave's Metal port, pinned and patched
scripts/                  build, acceptance, re-vendor
```

## Licence

MIT — see [LICENSE](LICENSE), and [NOTICE](NOTICE) for the vendored code's
provenance and terms.
