# LunaLux PyroWave codec plugin

A codec plugin for [LunaLux 2110](https://github.com/lunalux2110): one
library file that a LunaLux engine loads at runtime and uses to turn frames
into ST 2110-22 payload bytes and back.

It wraps **[PyroWave](https://github.com/Themaister/pyrowave)** — an
MIT-licensed, entropy-coder-free CDF 9/7 wavelet codec — vendored here at a
pinned revision.

**Two backends, one ABI** (ADR 0028). Which one a machine builds is decided
at build time and nowhere else:

| platform | backend | why |
|---|---|---|
| arm64 macOS | PyroWave's **Metal** port | measured faster than Vulkan-over-MoltenVK on an M2 — 2.601 ms against 4.671 for a 1080p encode — so it stays the Mac primary as a documented choice (ADR 0028 §3) |
| Linux | PyroWave's own **Vulkan** implementation | the maintained upstream path, and native on Linux with no translation layer (ADR 0028 §2) |

arm64 only on macOS: PyroWave's Metal port needs the Apple7 GPU family, so
Intel and AMD Macs are out. x86-64 Linux with any Vulkan 1.3 driver is
expected to work; what has been measured is an RTX A6000.

A host sees no difference between the two beyond what `describe` says. The
one place it shows is the currency of a GPU-resident frame: on Darwin a plane
is an `IOSurfaceRef` (ruling 5), on Linux it is a **dma-buf** (ruling 10 /
ADR 0029). Both builds claim `CAP_SURFACE` — on Linux only where the driver
can actually import one, which `describe` checks at load time.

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
- **Takes a frame from the GPU or from host memory.** A GPU-resident frame
  costs no staging copy at all: ~1.9 ms/frame at 1080p on macOS, and rather
  more than that on a discrete GPU — a 4K 4:4:4 10-bit encode on an A6000 is
  **4.1 ms through a dma-buf against 61 ms through host planes**, for the
  same bitstream byte for byte. That is what ADR 0025 exists to stop a GPU
  producer paying.
- **Reports the packet count before any packet is taken**, because the
  ST 2110-21 pacer needs N at frame start.
- **Tolerates loss by contract.** Packets arrive in any order, or not at all;
  the decoder always produces a frame and never waits for one that is gone.

What it does **not** do, deliberately: the RTP payload format and the SDP.
Those are the engine's, on the other side of the boundary — that separation
is ADR 0015.

## Measured

### macOS, Metal backend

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

### Linux, Vulkan backend

On an RTX A6000. GPU interval is the codec's own cost; the two wall-clock
columns are what a host actually waits for, through each frame kind:

| | GPU encode | encode, dma-buf | encode, host planes |
|---|---|---|---|
| 1080p 4:2:0 8-bit | 0.135 ms | 0.596 ms | 1.101 ms |
| 1080p 4:4:4 10-bit | **0.184 ms** | **0.647 ms** | 3.331 ms |
| 2160p 4:2:0 8-bit | 0.324 ms | 3.842 ms | 14.427 ms |
| 2160p 4:4:4 10-bit | **0.447 ms** | **4.143 ms** | 61.233 ms |

The two right-hand columns produce **identical bitstreams**, byte for byte:
the frame kind is a transport, not a codec change. Decode at 4K is 0.338 ms
through a dma-buf against 25.960 through host planes.

C-10 measured only the right-hand column and concluded, correctly for the
time, that "this backend is a 1080p part on Linux". It is not any more: at
60 fps a 4K 4:4:4 10-bit encode is 25 % of a frame interval.
`research/c11-dmabuf.md` has the before/after tables, where the 60 ms
actually went, what a dma-buf import costs, and why a 10-bit plane is
imported as `R8G8_UNORM`; `research/c10-linux-vulkan.md` has the per-stage
GPU breakdown.

`scripts/acceptance.sh` re-measures all of it on whichever backend this
machine builds, and fails if the quality floor or (on macOS) the encode
ceiling moves.

## Build

```sh
scripts/build.sh          # cmake + ctest, about a second of tests
scripts/acceptance.sh     # the whole acceptance run, unattended
scripts/license-check.sh  # the vendored trees' licences, asserted
```

and from a Mac, for the other backend:

```sh
scripts/linux-build.sh [host]   # rsync to a Linux box, build and test there
```

No network and no fetch step: both PyroWave trees are committed under
`vendor/`, at under 7 MB against the 1.5 GB a full checkout of them would be.
See [vendor/VENDORING.md](vendor/VENDORING.md) for the pinned revisions, the
patches carried on top of them, what was dropped and why, and what to do when
moving to a new revision.

The build is CMake because both vendored trees are CMake projects with
generated shader headers and compile settings of their own — a Makefile would
mean re-authoring upstream's build and then keeping the two in step forever.
What this repo does *not* do is build upstream's own shared-library target:
that produces a second file, and a codec plugin should be one. Upstream's
sources are compiled into static archives and linked in, so the plugin is
self-contained and exports exactly one symbol, the ABI entry point —
enforced on Linux with a version script and asserted on both platforms by
`scripts/build.sh`.

## Install

A host looks for plugins in `~/Library/Application Support/LunaLux/codecs/`,
with `--codec-dir` as an override for tests.

```sh
mkdir -p ~/Library/Application\ Support/LunaLux/codecs
cp build/lunalux-codec-pyrowave.dylib ~/Library/Application\ Support/LunaLux/codecs/
```

On Linux the folder is `~/.local/share/lunalux/codecs/`
(`$XDG_DATA_HOME/lunalux/codecs` when that is set), and a build produces
`build/lunalux-codec-pyrowave.so`. From a Mac, `scripts/linux-build.sh`
builds and tests this tree on a Linux box ($LUNALUX_LINUX by default; the engine's `scripts/fleet.env` names it). The build
lands in `~/lunalux/gate/codec-<worktree>`, where the engine's gate prunes
it, and installs nothing. `--install` makes a green build the installed
plugin, in the places the engine's `docs/linux-dev-box.md` names:

```sh
bash scripts/linux-build.sh --install      # from the Mac
# on the box: ~/lunalux/codec-pyrowave is the tree it came from, and
# ~/.local/share/lunalux/codecs/lunalux-codec-pyrowave.so the plugin
lunalux-probe codecs                       # says what loaded, and why anything did not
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
include/lunalux_codec.h   the ABI, a copy of the engine's (see CLAUDE.md), ruling 10 included
src/                      the plugin shim -- everything not platform-specific
src/backend.h             where the line between the two backends is drawn
src/metal/                the Darwin half: IOSurfaces, MTLTextures, readback
src/vulkan/               the Linux half: device, dma-buf import, encode/decode
tools/probe.c             a minimal host: dlopen, dlsym, drive, measure
tools/dmabuf_producer.c   Linux: a GPU producer for the probe to hand over
tests/                    the chroma unit test and one known answer per backend
vendor/pyrowave/metal/    PyroWave's Metal port, pinned and patched
vendor/pyrowave/vulkan/   PyroWave's Vulkan implementation + Granite, ditto
research/                 what each measurement brief actually found
scripts/                  build, acceptance, licence audit, re-vendor
```

## Licence

MIT — see [LICENSE](LICENSE), and [NOTICE](NOTICE) for the vendored code's
provenance and terms.
