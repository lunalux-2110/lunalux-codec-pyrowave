# PyroWave for LunaLux

**An intra-frame wavelet codec plugin for SMPTE ST 2110-22, on Metal (Mac) and Vulkan (Linux).**

It lets a [LunaLux](https://github.com/lunalux-2110/lunalux-engine) machine send and receive compressed video.
One raw 1080p60 stream fills about a quarter of a 10 GbE link.
With PyroWave, the same link carries 11 to 170 of them, depending on the picture.
4K60 fits easily.

It wraps [PyroWave](https://github.com/Themaister/pyrowave) by Hans-Kristian Arntzen:
an MIT-licensed CDF 9/7 wavelet codec with no entropy coder, built for low latency on the GPU.
Each frame stands alone, so a lost packet costs part of one frame, never the next.

## What it is

- **One library file** the LunaLux engine loads at run time, through LunaLux's codec plugin C ABI.
  The engine itself contains no codec; it does the ST 2110-22 framing and the SDP.
- **Two backends, one plugin.** PyroWave's Metal port on an Apple Silicon Mac. PyroWave's own Vulkan implementation on Linux.
- **4:4:4 and 4:2:0, 8-bit and 10-bit**, up to 16384 × 16384.
- **Frames straight from the GPU** (IOSurface on a Mac, dma-buf on Linux), with no copy through host memory.
- **Loss-tolerant.** Packets may arrive in any order or not at all. The decoder always makes a frame and never waits.

## Measured

| | Mac: M2 MacBook Air, Metal | Linux: NVIDIA RTX A6000, Vulkan |
|---|---|---|
| Encode, 1080p 4:4:4 10-bit | 2.06 ms | 0.65 ms |
| Decode, 1080p 4:4:4 10-bit | 1.39 ms | — |
| Encode, 2160p 4:4:4 10-bit | — | 4.14 ms |
| Decode, 2160p | — | 0.34 ms |
| Worst error, 1080p test picture | 4 codes of 1023 | — |
| PSNR, 1080p test picture | Y 69.9 dB · Cb 75.8 · Cr 76.1 | — |

Times are what the host waits for, with frames passed on the GPU, on an otherwise idle machine.
At 4 bits per pixel, 1080p60 test pictures took 70–150 Mbit/s.
`scripts/acceptance.sh` measures all of it again on your machine, and fails if quality drops.
[research/](research/) has the full tables and how they were taken.

## Interop, honestly

PyroWave over ST 2110-22 uses a **private SDP mapping**, `video/pyrowave`.
No other vendor implements it. It is LunaLux to LunaLux only.

- Right for: test patterns to a multiviewer, monitoring, machine-to-machine links, 4K on 10 GbE.
- Not for: a converter path, contribution, or archive.

The quality is honest too.
It is transparent on graphics and test patterns at very low rates, and expensive on film grain.
That is what a codec without an entropy coder buys and costs.

A LunaLux controller never offers a PyroWave stream to a receiver that has not said it can decode one.

## Install

The plugin goes in LunaLux's codec folder. Every LunaLux app on the machine then finds it.

| | File | Folder |
|---|---|---|
| Mac | `lunalux-codec-pyrowave.dylib` | `~/Library/Application Support/LunaLux/codecs/` |
| Linux | `lunalux-codec-pyrowave.so` | `~/.local/share/lunalux/codecs/` |

**Mac:** download the `.dylib` from the [release page](https://github.com/lunalux-2110/lunalux-codec-pyrowave/releases).
It is not notarized, so clear the download flag before copying it in:

```sh
xattr -d com.apple.quarantine lunalux-codec-pyrowave.dylib
mkdir -p ~/Library/Application\ Support/LunaLux/codecs
cp lunalux-codec-pyrowave.dylib ~/Library/Application\ Support/LunaLux/codecs/
```

**Linux:** build it (below), then copy `build/lunalux-codec-pyrowave.so` into the folder.

Check it with `lunalux-probe codecs`. It says what loaded, and why anything did not.

**Requirements:** an Apple Silicon Mac (the Metal port needs the Apple7 GPU family; Intel Macs are out),
or x86-64 Linux with a Vulkan 1.3 driver. Only the RTX A6000 has been measured on Linux.

## Build

Needs CMake and a C/C++ compiler. Nothing is fetched: both PyroWave trees are vendored under `vendor/`.

```sh
scripts/build.sh          # build and run the tests (about a second)
scripts/acceptance.sh     # the full acceptance run, unattended
scripts/license-check.sh  # the vendored code's licences, checked
```

The same command builds the Metal plugin on a Mac and the Vulkan one on Linux.
`scripts/linux-build.sh <host>` builds and tests on a Linux machine from a Mac, over SSH.
[vendor/VENDORING.md](vendor/VENDORING.md) has the pinned revisions and the patches carried on them.

The plugin exports exactly one symbol, the ABI entry point. `scripts/build.sh` checks that.

## Licence

MIT ([LICENSE](LICENSE)). The vendored PyroWave and its dependencies keep their own licences: see [NOTICE](NOTICE).
