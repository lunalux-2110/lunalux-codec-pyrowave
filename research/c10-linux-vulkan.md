# C-10 — the Linux native-Vulkan backend, measured

*Machine names: see `docs/bench.md` in lunalux-engine.*

What PyroWave's **Vulkan** implementation costs on an RTX A6000 when it is
driven through **this plugin's own ABI** rather than through upstream's C API
directly, which is the gap C-09 left: its numbers came from a bench of its
own, and `describe_v1` had no Vulkan behind it at all.

Machine: the-brain, RTX A6000 (49140 MiB, driver 595.84), Ubuntu, Vulkan
1.4.341. Codec revision `d2997ac`, Granite `9d44761d` — the same revisions
C-09 named and the same revision the Metal port ships from, so the two
backends are two implementations of one codec at one commit.

Content is the probe's built-in picture (luma ramp, hard-edged bars, a
one-sample grid, a two-dimensional gradient) at the probe's default 6 bpp
ceiling, which the rate control does not reach on this content — the
bitstreams below land at 2.2–2.7 bpp.

## 1. GPU cost per frame, per stage

**These are per-dispatch figures, and getting that right is half of what
this section is.**

`pyrowave_device_report_performance_stats` reported one number per stage and
called it "ms per frame". It is not: it is Granite's `time_per_frame_context`
— GPU time divided by how many times the device advanced its frame ring. The
two coincide only when an application advances the ring once per video frame,
and a round trip through the C API advances it twice, once encoding and once
decoding. So the reported figure was **half** the real per-dispatch cost.

C-10 found that by measuring 0.069 ms for a 1080p 4:2:0 encode that C-09 had
measured at 0.142 through upstream's own bench and refusing to believe the
plugin had made the codec twice as fast.
`vendor/patches/vulkan/report-per-dispatch-timings.patch` now reports all
three of Granite's figures — per dispatch, per frame context, and the ratio —
so the reading cannot be ambiguous again. Everything below is **per
dispatch**, which for each of these stages is once per frame it processes.

**1080p (1920×1080)**

| stage | 4:2:0 8-bit | 4:4:4 10-bit |
|---|---|---|
| DWT | 0.035 ms | 0.058 ms |
| Quant | 0.051 | 0.061 |
| Analyze | 0.017 | 0.026 |
| Resolve | 0.003 | 0.004 |
| Packing | 0.029 | 0.035 |
| **encode total** | **0.135 ms** | **0.184 ms** |
| Dequant | 0.034 | 0.065 |
| iDWT | 0.032 | 0.050 |
| **decode total** | **0.066 ms** | **0.115 ms** |

**2160p (3840×2160)**

| stage | 4:2:0 8-bit | 4:4:4 10-bit |
|---|---|---|
| DWT | 0.083 ms | 0.159 ms |
| Quant | 0.122 | 0.143 |
| Analyze | 0.035 | 0.060 |
| Resolve | 0.003 | 0.004 |
| Packing | 0.081 | 0.081 |
| **encode total** | **0.324 ms** | **0.447 ms** |
| Dequant | 0.117 | 0.226 |
| iDWT | 0.080 | 0.141 |
| **decode total** | **0.197 ms** | **0.367 ms** |

Run to run these repeat to ±0.002 ms over three runs of 30 frames.

**LX-01 §4 and C-09 §2 are confirmed through the plugin's ABI.** C-09
measured 1080p 4:2:0 encode at 0.142 ms with a bench of its own against
upstream's C API; the same content through `describe_v1` measures 0.135 ms.
Same order, same conclusion, one more layer of indirection.

**ADR 0028 section 4's 4K is real on this hardware.** 2160p 4:4:4 10-bit
encodes in 0.447 ms of GPU time — 2.4× the 1080p figure for 4× the pixels,
which is what you expect from a wavelet whose cost is dominated by bandwidth
rather than by per-block work.

## 2. The honest per-stream GPU share

At 60 fps a frame is 16.667 ms, so one stream's share of the A6000 is:

| | encode | decode | a full round trip |
|---|---|---|---|
| 1080p 4:2:0 8-bit | 0.81 % | 0.40 % | 1.21 % |
| 1080p 4:4:4 10-bit | 1.10 % | 0.69 % | 1.79 % |
| 2160p 4:2:0 8-bit | 1.94 % | 1.18 % | 3.13 % |
| 2160p 4:4:4 10-bit | 2.68 % | 2.20 % | 4.88 % |

Read as stream counts, **GPU time alone** would fit roughly 90 1080p 4:4:4
10-bit encodes or 37 of the same at 4K on one A6000 at 60 fps. That is a
ceiling on one resource and not a capacity claim: it charges nothing for
getting the frame to the GPU, and section 3 is about why that matters here.

For comparison, C-09's same-units figure for the Mac was ~16 % of the GPU per
1080p encode on the Metal port — about six streams. The A6000 is a different
class of part and the Metal port is a different implementation; the ratio is
not a fair codec comparison and is not offered as one.

## 3. What a sender actually pays today, and why it is not that

Wall clock through `describe_v1`, host-planes path, median of the settled
frames:

| | encode | decode | GPU work in that encode |
|---|---|---|---|
| 1080p 4:2:0 8-bit | 1.081 ms | 0.961 ms | 0.135 ms |
| 1080p 4:4:4 10-bit | 3.338 ms | 2.573 ms | 0.184 ms |
| 2160p 4:2:0 8-bit | 14.471 ms | 6.531 ms | 0.324 ms |
| 2160p 4:4:4 10-bit | **60.916 ms** | 25.960 ms | 0.447 ms |

**1080p is comfortable and 4K is not**, and the gap is not the codec. At
2160p 4:4:4 10-bit the GPU does 0.447 ms of work inside a 60.9 ms call: 136×
overhead, all of it getting a 49.8 MB frame to the device and back.

This is the shape C-09 recorded as a trap and it is worth restating as a
property of the *platform*, not of a bench: **the Linux backend has no
zero-copy frame path, because the ABI has no frame kind for one.** Ruling 5
numbered `LUNALUX_CODEC_FRAME_IOSURFACE` 1 and said the next platform takes
the next number; Linux has not taken one, so `describe` does not claim
`CAP_SURFACE` and every frame crosses the boundary as host memory. On a Mac
that costs ~1.5 ms/frame (C-01) because the memory is unified. On a discrete
GPU it costs this.

### It is not plain bandwidth, and the evidence points somewhere specific

1080p 4:4:4 10-bit and 2160p 4:2:0 8-bit move **the same 12.44 MB per
frame**. They do not cost the same: 3.34 ms against 14.47 ms. So the cost is
not linear in bytes, and something about the larger image is expensive beyond
the transfer.

The encode and decode columns say where to look. Both directions move the
same bytes, and at 1080p 4:4:4 10-bit encode is only 1.3× decode, while at
2160p 4:4:4 10-bit it is 2.3×. The asymmetry grows with image size, and the
one structural difference between the two paths is that
`pyrowave_decoder_decode_cpu_buffer_synchronous` **caches** its three plane
images on the decoder and reuses them, while
`pyrowave_encoder_encode_cpu_synchronous` calls `create_image` for three
fresh images on every single encode. At 4K 4:4:4 10-bit that is three
16.6 MB device allocations per frame.

**That is a hypothesis with evidence behind it, not a measurement**, and it
is written down here so the next session does not have to re-derive it.
Upstream's own header says the CPU path is "mostly for bringup testing", so
this is a fair thing for it to be.

### What would actually fix it

Not optimising the CPU path. The fix is a **GPU-resident frame kind for
Linux** — `dma-buf` or a `VkImage` handle crossing the ABI the way an
`IOSurfaceRef` does on Darwin — which is the thing ruling 5 explicitly left
room for and which PyroWave already supports on its side
(`pyrowave_image_create` takes an external handle;
`pyrowave_encoder_encode_gpu_synchronous` takes image views). That is an
addition to `interfaces/codec-plugin.md`, which is STABLE, so it is the
architect's to rule on and was out of C-10's scope by name.

Until then the honest statement is: **this backend is a 1080p part on Linux**
through host planes, with 4K available and measured but not real-time at
60 fps through this path.

## 4. Quality, and the two golden files

The round trips land inside C-01's floor on every combination measured —
worst error 3–4 codes of 1023 at 10-bit, 1 code of 255 at 8-bit — which is
the same floor the Metal port is held to and is the FP16 wavelet storage
floor rather than a visible artefact.

The two backends do **not** agree byte for byte, and there is no reason they
should: the same 640×360 4:4:4 10-bit frame at the same ceiling comes out
114952 bytes through Metal and 114960 through Vulkan. `tests/golden.txt`
therefore became `tests/golden-metal.txt` and `tests/golden-vulkan.txt`. A
single file would have had to be loosened until it caught nothing.

## 5. The bitstream had the same leak on this side

`lunalux-codec-probe determinism` failed on the first Linux build, with the
signature C-03 described on the Metal side: identical input, identical
decoded picture, identical packet count and byte total, and **three different
wire hashes**. The cause is the same and it is upstream's: `shared_sign_bank`
in `block_packing.comp` is never initialised and is updated with atomics that
preserve bits outside their write mask, so leftover threadgroup memory goes
out on the wire as the unused tail of each coded block's final sign word.

ADR 0026's 2026-09-14 consequences cover why that is not cosmetic —
uninitialised process memory in a datagram is an information leak even on a
private network — so C-10 ported C-04's fix rather than documenting the
defect and moving on.

The awkward part is that the Vulkan build compiles **pre-generated SPIR-V**,
so patching the shader source does not reach it.
`scripts/vendor-spirv.py` closes that: it compiles the patched shader and
splices the module into the committed bank, and the result is committed so
that a clean clone still needs no shader toolchain. `vendor/VENDORING.md`
records what that costs a future re-vendor. With it, the three wire hashes
are one:

    run 1   338 packets  327928 bytes  wire 2036bce3d6cf4ffe
    run 2   338 packets  327928 bytes  wire 2036bce3d6cf4ffe
    run 3   338 packets  327928 bytes  wire 2036bce3d6cf4ffe

## 6. What this does not say

- **The Mac Vulkan backend still does not exist.** ADR 0028 section 3 made it
  insurance rather than critical path and C-10 did not build it. The platform
  select this brief added makes it cheap — `src/backend.h` would need a third
  case and `src/vulkan/` would need an IOSurface-to-`VkImage` import — but
  "cheap" is not "free" and it was out of scope by name.
- **Nothing here is measured under load.** Every figure is one process with
  one stream on an idle GPU. The per-stream shares in section 2 are
  arithmetic on those figures, not a measuredmulti-stream envelope, and the
  `machines-have-roles-not-defects` discipline says an envelope has to be
  measured before it is claimed.
- **The engine's own `codec-acceptance` has not run on Linux.** There is no
  engine checkout beside this one on the-brain, so
  `scripts/acceptance.sh` reported "this repo's own harness only" there. It
  ran with the engine's half on the Mac, against the Metal backend, which is
  the regression that mattered for this brief.
- **`LUNALUX_PYROWAVE_GPU_STATS` is how section 1 was produced.** It is off
  unless the environment variable is set, it writes to stderr, and it reports
  at device teardown. It is a measurement lever, not telemetry.

## Reproducing it

    # from a Mac, with the-brain reachable over ssh
    bash scripts/linux-build.sh

    # on the-brain, the numbers in section 1 and 3
    cd ~/lunalux-codec/<worktree>
    LUNALUX_PYROWAVE_GPU_STATS=1 ./build/lunalux-codec-probe \
        --plugin build/lunalux-codec-pyrowave.so \
        roundtrip --width 3840 --height 2160 --depth 10 --chroma 444 \
                  --frames 20 --path planes
