# Changelog

What changed in each release of the PyroWave codec plugin for LunaLux.
The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).
Each release matches the LunaLux engine release of the same number.

## [Unreleased]

Nothing yet.

## [0.4.0] — 2026-12-24

### Added

- **Linux**, on PyroWave's own Vulkan implementation. The same single-symbol plugin, as a `.so`.
- **Frames from the GPU on Linux** (dma-buf). A 4K 4:4:4 10-bit encode on an RTX A6000 takes 4.1 ms this way, against 61 ms through host memory, for the same bitstream.

### Changed

- The Metal encoder uses less GPU: it no longer clears 33.5 MB of rate-control state every frame.
- Decoders on Linux each wait on their own GPU work, and reuse imported frames.

### Fixed

- The payload buffer is sized for the true worst case. An overrun in upstream PyroWave, on both backends, is patched here.
- The encoder refuses a frame past 65,536 coded blocks, and the decoder checks every packet's bounds.
- Several PyroWave Vulkan instances in one process no longer race on the shared device.
- The Vulkan device lives as long as the process, so opening and closing streams many times no longer exhausts the NVIDIA driver.

## [0.3.0] — 2026-09-19

The first release, alongside LunaLux 0.3.0.

### Added

- PyroWave behind LunaLux's codec plugin ABI, on Metal for Apple Silicon Macs.
- Encode and decode of 4:4:4 and 4:2:0, 8-bit and 10-bit, from host memory or from IOSurfaces.
- The packet count is known before packetization, as ST 2110-21 pacing needs.
