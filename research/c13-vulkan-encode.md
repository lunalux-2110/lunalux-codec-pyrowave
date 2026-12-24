# C-13 — the Vulkan encode: the frame tag, a buffer overrun, and the lock

*Machine names: see `docs/bench.md` in lunalux-engine.*

This covers C-12's frame-tag cut ported to the Vulkan encoder, and what it
bought the-brain's wall. It also covers an upstream buffer overrun the port
exposed, which both backends had. Then the Vulkan encode's per-stage timing,
and the encode's GPU wait moved out of the device lock.

Machines: **the-brain** (i7-5960X, RTX A6000, driver 595.84, Ubuntu 26.04)
and **lab-brat** (M1 Mini) for the Metal check and as a 4K source. Codec at
the vendored revision `d2997ac`. Encodes are 3840x2160, 10-bit 4:4:4.

## 1. The quantizer wrote past its payload buffer (both backends, on `main`)

Found because the ported frame tag hung the GPU on one picture: a frame of
10-bit noise (NVRM Xid 109, `CTX SWITCH TIMEOUT`).

- **The buffer.** Upstream sizes it with a "worst case estimate" of 2 bytes
  a pixel (16.7 MB at 4K). The quantizer codes each 8x8 block with 8
  threads, and each writes 1 sign byte and up to 15 + 3 plane bytes: 152
  bytes a block. High-entropy 10-bit 4:4:4 needs more than 2 bytes a pixel.
- **The writes are not bounds-checked**, and PyroWave's default device turns
  on no robust buffer access.
- **On `main`, Vulkan:** the overrun ran into the quant and bucket buffers
  allocated after it. The noise frame came out at 0.01-0.05 bpp against a
  4 bpp budget, with different bytes every run.
- **On `main`, Metal:** the command buffer faulted. `encode_begin` failed on
  every such frame ("compute_num_packets: generic error").
- **With the frame tag, Vulkan:** the overrun also overwrote the tag. The
  rate control then threw away every operation, block packing got
  unquantized payload, and the GPU hung. The shared device went with it,
  which on a wall means every decoder in the process.
- **The fix** (`payload-worst-case.patch`, both trees) sizes the buffer at
  `8 + block_count_8x8 x 152` bytes: 59 MB at 4K 4:4:4. The noise frame now
  encodes to exactly its budget (4.000 bpp), the same bytes every run, and
  the same bytes with and without the frame tag. Every other picture keeps
  its wire hash on both platforms.

How the bisection went wrong for an hour, for whoever bisects on this box
next: **a CMake build directory copied with `cp -a` still builds its original
source tree**, because the cache holds the source path absolute. Seven
"variants" were one build. Configure each variant fresh (`cmake -S X -B
X/b`), and check that the `.so` sizes differ.

## 2. The frame tag on Vulkan (`rdo-frame-tag.patch`)

The same cut as C-12's. Each RD operation carries the frame's tag above its
quant level. Resolve treats another frame's tag as empty and masks the tag
off. The counters are cleared every frame, and the 33.5 MB table only on the
first frame and when the tag wraps.

**One difference from Metal.** The tag rides in the bucket buffer's header
(an unused word at byte 8, written by the clear), not in a push constant.
Push ranges are Granite's serialised reflection, which `vendor-spirv.py`
does not regenerate, and a wider push is silently cut to the range (analyse
44 bytes, resolve 8).

**Byte-identical.** The comparison encodes 10 frames on one encoder and takes
the last frame's wire hash, at 4, 2 and 1 bpp. The pictures are the
synthetic gradient, two bench captures, and a bench capture with +/-16 codes
of grain (at 1-2 bpp the rate control is trimming these).

| comparison | result |
|---|---|
| branch against `main`, four pictures x three rates | every hash equal |
| noise against `main` with the payload buffer sized | equal (the only `main` it can be compared with) |
| tag maximum set to 3 (a wrap and clear every third frame) | every hash equal |
| control: `main`'s two shaders through `vendor-spirv.py` | every hash equal, so the recompile is neutral |
| branch without resolve's tag check | **still equal**, see below |

**The last row is a finding about the test.** With the same picture every
frame, a stale operation equals the fresh one, so these hashes cannot see
staleness. `determinism` (a picture after a noise frame against the same
picture after itself) can, but only when the rate control has to trim the
picture. At its default 6 bpp it does not, and the build without the tag
check passed. At 1 bpp it fails, and the real build passes. `determinism`
now runs at 1 bpp in `ctest` on both platforms. C-12's Metal tag passes it.

## 3. Stage timing on Vulkan (`gpu-intervals.patch`)

C-12 recorded that Vulkan "cannot split stages". That is Metal's constraint,
not Vulkan's: Apple GPUs sample time only at pass boundaries, while Vulkan
writes a timestamp between any two commands. Upstream's encoder already
writes one around each stage, in the product's own command buffer. The patch
adds one around the whole command buffer and a call that reads Granite's
tallies. `LUNALUX_CODEC_TIMING=1` now prints the same line on Linux as on the
Mac.

Isolated, back-to-back 4K encodes with the probe:

| | wavelet | quant | analyse | resolve | pack | stages | command buffer |
|---|---|---|---|---|---|---|---|
| before (`main` + timing) | 0.20 | 0.38 | 0.07 | 0.04 | 0.09 | 0.78 | 1.19-1.20 |
| after | 0.20 | 0.38 | 0.07 | 0.04 | 0.09 | 0.79 | 1.15 |

The command buffer is the only figure that sees the clears. The difference is
0.04-0.05 ms: 33.5 MB at the A6000's 768 GB/s is 0.044 ms. The A6000 barely
notices a clear that cost the M1's wall ~4 ms.

## 4. In the wall (the-brain, `lx11-linux-resend.sh --resend-size 3840x2160 --no-raw`, 45 s)

**At default clocks the GPU leaves P0 about 6 s in and settles in P3**, with
the SM at ~330 MHz instead of 1800-1905 and memory at 5001 MHz instead of
8001 (`nvidia-smi`, once a second). The encode's GPU time climbs as the clock
falls, and utilisation settles near 35-40% whatever the work. The driver picks the
clock to keep utilisation in its band. So "the GPU's share" at default clocks
mostly measures the driver, and before/after is compared at locked clocks
(`nvidia-smi -lgc 1800,1800 -lmc 8001,8001`, reset with `-rgc` / `-rmc`
after).

| the-brain, 4 x 1080p tiles + 4K PyroWave output | before (`main` + timing) | after |
|---|---|---|
| **locked clocks:** codec stages / command buffer, mean of 43 s | 0.446 / **0.859 ms** | 0.445 / **0.812 ms** |
| locked: the wall's encode (wall clock), mean / worst | 4.71 / 10.4 ms | 4.99 / 11.9 ms |
| locked: GPU utilisation (`nvidia-smi`) | 11 % | 11 % |
| default clocks: command buffer, P3 plateau | 3.2-4.1 ms, still climbing | 2.5-2.9 ms |
| default clocks: the wall's encode, mean | 7.46 ms | 6.86, 6.31 ms (two runs) |
| default clocks: GPU utilisation | 33 % | 33 %, 30 % |

- **At full clocks the 4K encode is ~0.8 ms of GPU, ~5% of a 60 fps frame.**
  LX-11's "7.2 ms a frame" is not GPU work. It is the P3 clock plus the
  encode's CPU side (the dma-buf import, the wait, packetize).
- The cut is 0.047 ms at locked clocks. At P3 it is larger, and noisier.
- Late packets swing between runs (1.5 k to 73 k of ~3.5 M) with no pattern
  by build, so they are not attributed to anything here.
- **The first run of a new build had one 86.8 ms encode** in its first
  second. That was the driver compiling the new SPIR-V cold. The next run of
  the same build had none (worst 20.6 ms, like `main`'s 20.4). A fresh
  install pays it once per machine.

## 5. The encode's GPU wait, out of the device lock (`encoder-wait.patch`)

LX-10's finding 2. `encode_begin` held the process-wide device lock through
`compute_num_packets`, which waits for the encode's GPU work, so every decode
submission queued behind it. Now it submits under the lock, waits without
it, and takes the lock back for the packet count, as the dma-buf decode
does.

The wall: lab-brat's 4K60 PyroWave re-send (converter A SDI 1-2, 60 fps,
standard packets, the SDP LX-10 used) into four tiles on the-brain, plus
the-brain's own 4K PyroWave re-send. 45 s each, default clocks. "Before" is
the frame tag with the lock still held through the wait (`01e3658`).

| per tile, four 4K tiles | lock held through the wait | wait outside the lock |
|---|---|---|
| **decode, mean** | **5.82-5.90 ms** | **2.98-3.01 ms** |
| decode, worst (start-up) | 105-107 ms | 92-95 ms |
| waited for the decoder (hand-off), mean / worst | 0.05 / 40-42 ms | 0.06 / 43-45 ms |
| packets lost, frames damaged | 0, 0 | 0, 0 |
| frames skipped, decoder behind (start-up) | 3 a tile | 2 a tile |
| the wall's encode, mean | 3.85 ms | 3.62 ms |

Half of every decode was queueing behind the encode. The hand-off wait was
already small and has not moved. One run each.

## 6. The Metal side, checked in lab-brat's wall

`r47-wall-envelope.sh --wall r44`, 45 s. The patterns come from prawnstar,
and the codec timing is passed with the new `--remote-env`. The only Metal
change here is `payload-worst-case.patch`.

| lab-brat, r44 wall + 4K60 output | `main` (installed) | branch, run 1 | branch, run 2 |
|---|---|---|---|
| codec command buffer | 9.86-9.93 ms | 9.02-9.56 ms | 9.77-9.95 ms |
| page GPU | 66-71 % | 64-71 % | 63-71 % |
| per-tile loss | 1.66-3.89 % | 3.39-4.52 % | 2.79-3.93 % |

No regression. **But this wall's loss is not C-12's any more.** Since MV-22
the 4K output sends whole frames (3,115-3,140 packets a frame), where C-12's
runs were truncated from about frame 210. Same-day `main` loses 1.7-3.9% a
tile, not 0.84-1.17%.

## 7. What is left

- There is one more candidate overrun beside it, read in the code and not
  tested. The quantizer writes `errors[msb + 1]` into a 15-entry array
  (`wavelet_quant.comp`), so a block whose largest quantized coefficient
  reaches 2^14 would write one entry past its stats. The noise frame did
  not visibly trip it (its output is now correct and repeats), and nothing
  here shows whether real input can reach it.
- The 4.3 MB bitstream clear (C-12's leftover idea) is another ~0.006 ms on
  the A6000. Not worth a patch here.
