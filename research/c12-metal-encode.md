# C-12 — the PyroWave Metal encode, measured and cut

*Machine names: see `docs/bench.md` in lunalux-engine.*

What a 4K 4:4:4 PyroWave encode costs on the Mac GPU, stage by stage. What was
cut, what that bought the multiview wall on lab-brat, and what is left.

Machines: **lab-brat** (M1 Mini, fan, idle apart from these runs) and
**prawnstar** (M2 Air, with a screen share running, so noisier). Codec at the
vendored revision `d2997ac`. All encodes are 3840x2160, 10-bit 4:4:4, at the
wall's 4 bpp ceiling.

## How to measure it now

- `LUNALUX_CODEC_TIMING=1` in the host's environment: once a second, stderr
  gets wavelet / quant / analyse / resolve / pack GPU ms per frame, their sum,
  and the command buffer (`src/timing.c`). The wall's stderr is its
  `wall.txt`, so the lines land beside the wall's own figures.
- `LUNALUX_CODEC_TIMING=total`: the command buffer alone, with the encode
  left as one pass. Splitting the stages costs ~0.2 ms a frame on the M1.
- `lunalux-codec-probe roundtrip --encode-only --host-textures --image FILE`:
  back-to-back encodes of a real frame, with the probe holding a texture over
  each input surface the way the wall does (see §2), and the last frame's
  wire hash for byte-identity checks.

Three test pictures: the probe's synthetic gradient, a full-screen bars frame,
and a bench-day wall snapshot (bars plus burnt-in words), both scaled to 4K.
The last two are what the wall actually sends.

## 1. The encode, isolated

Command buffer and stages in ms per frame, mean over 8-10 s of back-to-back
encodes after a 2 s warm-up. "Stock" is the plugin with stage timing added
and nothing else.

**lab-brat (M1), wall picture** (repeats within 1-2 %):

| | wavelet | quant | analyse | resolve | pack | stages | command buffer |
|---|---|---|---|---|---|---|---|
| stock | 3.01 | 2.24 | 0.70 | 0.01 | 0.70 | 6.66 | 6.92 |
| C-12 | 2.80 | 2.08 | 0.80 | 0.01 | 0.76 | 6.43 | 6.66 |

Bars: 5.80-5.95 → 5.21-5.40. Synthetic: 7.29-7.72 → 7.22-7.28.

**prawnstar (M2)**, where identical runs swing ±30 % with the GPU clock:

| | wavelet | quant | analyse | pack | command buffer |
|---|---|---|---|---|---|
| stock, synthetic | 1.90 | 1.62 | 0.41 | 0.70 | 4.79-5.42 |
| C-12, synthetic | 1.66 | 1.41 | 0.44 | 0.73 | 4.20-4.43 |
| stock, wall (best of 3) | 2.02 | 1.54 | 0.48 | 0.46 | 4.73 |
| C-12, wall (best of 3) | 1.62 | 1.24 | 0.41 | 0.42 | 3.84 |

Isolated, C-12 is worth 4-10 %. The wire hashes of all three pictures are
the same before and after.

## 2. A trap in the isolated number: IOSurface mappings

Without `--host-textures`, the same stock encode measured **10.6 ms, not
6.9**. The extra 3.7 ms sits inside the command buffer but outside every
compute stage. It is the GPU mapping of the caller's IOSurfaces being torn
down when the plugin's per-frame wrap textures are released, and rebuilt on
the next frame. The probe CPU went from 1.2 to 4.7 ms a frame, and kernel_task
from 0.29 to 0.87 ms a frame.

A host that keeps any texture over its surfaces does not pay it. The wall's
compositor does keep one, over each of its 5 pool slots, for its whole life
(`lunalux-view` `compose.rs` `bind_slot`). So **the wall never paid this**, and
a surface-wrap cache in the plugin (built, measured, removed) buys the wall
nothing. Two consequences:
- A probe figure measured without `--host-textures` can carry the remap. At
  4K it is 3.7 ms of 10.6. At 1080p, where this repo's acceptance holds a
  2.8 ms ceiling, the difference measured 0.05-0.6 ms on prawnstar and was
  not consistent.
- A host that encodes from surfaces it does not otherwise wrap would pay it.
  The cache is cheap to add back if one appears.

## 3. The quantiser

MV-19 measured the quantiser at 3.8 ms in the wall, as much as the wavelet.
Shader variants, timed as a ratio to the (unchanged) wavelet to cancel the
clock:

| variant | quant / wavelet |
|---|---|
| stock | 0.74-0.90 (wall picture) |
| every block takes the all-zero path (the floor) | 0.37-0.57 |
| that, with no stores at all | 0.34-0.38 |
| no per-plane statistics loop | 0.53-0.60 |
| xor-butterfly reductions | 0.64-0.72 |
| `read()` instead of gather | 0.96-0.98 (slower) |
| no `[[clang::optnone]]` on the `precise` multiply, no payload byte stores | unchanged |

About a third of the quantiser is a floor every block pays: 3.1M threads
launching and gathering 8 coefficients each. Most of the rest is the
per-plane statistics loop, three 8-lane reductions per plane. MV-19's shape
of cost, linear planes read in the wrong pattern, is not here: the
coefficients are a private, twiddled texture, and gathering beats reading.

What was cut (`quant-cluster-ops.patch`): the reductions are plain
butterflies, and a block's 8 lanes store their plane statistics together
instead of lane 0 alone. Quant 2.25 → 1.97 ms on the M1. For the float sum a
butterfly gives the same rounding as the generic helper: 268M random lanes
compared on an M1 and an M2, zero mismatches.

In the wall this patch alone did nothing measurable (§5). It is kept because
it is exact and cheaper.

## 4. The cut that mattered: 33.5 MB cleared every frame

The rate control's bucket buffer is ~8 KB of counters followed by a
direct-mapped (block, bucket) table of RD operations. At 4K 4:4:4 that table
is 128 buckets × 2048 blocks × 16 subdivisions × 8 bytes = **33.5 MB**.
Upstream cleared all of it every frame (~2 GB/s at 60 fps), because
`resolve_rate_control` reads a zero saving as an empty slot.

`rdo-frame-tag.patch` tags each operation with the frame (23 bits above its
quant level), and resolve treats another frame's tag as empty. The counters
are still cleared every frame. The table is cleared on the first frame and
when the tag wraps (~39 hours at 60 fps). The bitstream is unchanged by
construction. `determinism` now checks a picture's bytes after a noise frame
against its bytes after itself; without the tag check, the stale operations
make the encode fail outright.

Isolated, this is worth ~0.1 ms on the M1: the blit is efficient. In the
wall it is worth ~4 ms of every frame (§5).

## 5. In the wall (lab-brat, R-44's wall + 4K60 PyroWave output)

`r47-wall-envelope.sh --wall r44`, patterns from prawnstar. The 45 s runs
used a scratch copy of the script that passes `LUNALUX_CODEC_TIMING=1` to
the remote wall; the 5-minute run used the engine's script unchanged, with
timing off.

**45 s runs:**

| codec | command buffer | wavelet | quant | analyse | pack | sender encode | page GPU | per-tile loss |
|---|---|---|---|---|---|---|---|---|
| stock | 11.71 | 3.76 | 4.25 | 0.94 | 1.68 | 12.8 | 78.0 % | 2.7-4.1 % |
| stock | 10.98 | 5.12 | 3.11 | 0.78 | 1.06 | 12.0 | 75.5 % | 3.2-4.9 % |
| quant patch only | 11.24 | 3.75 | 3.72 | 1.00 | 1.84 | 12.4 | 74.8 % | 4.1-4.9 % |
| C-12 | 6.90 | 2.93 | 2.23 | 0.61 | 0.99 | 7.9 | 71.2 % | 2.5-4.1 % |
| C-12 | 6.73 | 2.88 | 2.19 | 0.60 | 0.93 | 7.5 | 69.6 % | 0.4-0.9 % |
| C-12 | 9.94 | 4.70 | 2.45 | 0.78 | 1.11 | 10.9 | 70.9 % | 1.0-2.2 % |
| C-12 without the bitstream clear (throwaway) | 6.82 | 2.85 | 2.26 | 0.60 | 0.96 | 7.6 | 69.3 % | 0.6-1.1 % |

- **In the wall, stock stages run ~60 % slower than isolated, and with the
  frame tag they mostly don't.** With the quant patch alone the wall looks
  like stock. The 33.5 MB clear was costing the whole encode under
  contention, not just its own blit. That is the strongest evidence so far
  for MV-19's "the loss follows memory traffic" hypothesis.
- **In-wall pass times are bimodal.** The third C-12 run's wavelet took 4.7
  ms instead of 2.9. A pass's duration in the wall depends on how it lands
  against the wall's own GPU work. The page's GPU % is the comparable column.
- Dropping the 4.3 MB bitstream clear as well (the packer would have to zero
  each block's last word itself) was worth ~1 point at most: within noise.
  Not done.

**5 minutes** (18:35:27-18:40:59 EDT, build `47f4381`,
`fixtures/validation/r47-20260929-183527-r44-4kon` in the engine,
untracked), against MV-20's baseline (`r47-20260929-050723-r44-4kon`, build
`de38354`):

| | per-tile loss | per 30 s | page GPU | sender encode | kernel_task |
|---|---|---|---|---|---|
| before | 0.94-1.70 % | 2.3-4.2 % → 0.1-0.3 % from 180 s | 78-79 % | 8.55 ms | 197 % |
| after | 0.84-1.17 % | 1.5-2.5 % → 0.2-0.5 % from 180 s | 68.5-70.7 %, mean 69.9 % | 9.0 ms | 200 % |

## 6. What is left, and what 4:2:2 would buy

- **The GPU is at the line, not under it.** 78 % → 69.9 % mean.
- **The loss is not near 0.** It improved in the first minutes, and it keeps
  the shape MV-19 saw: ~2 % for 90 s, decaying to ~0.3 % by 3 minutes. The
  same shape at 78 % and at 70 % GPU says the early loss is not the codec's
  GPU time alone. MV-20 measured the same wall with the output at 30 fps
  clean (0.02-0.04 %) at 59 %.
- **The encode's own floor.** The command buffer fits cost ≈ 3.2 ms fixed +
  1.3 ms per plane-equivalent (M1, C-12 build, 4:4:4 7.17 ms, 4:2:0 5.20 ms).
  The fixed part is dispatch and barrier overhead across ~200 small
  dispatches in five dependent stages. It does not shrink with the picture.
- **A native 4:2:2 mode would cost ~5.9 ms**, ~18 % below 4:4:4: another
  ~7-8 points of the M1 at 60 fps, as much as C-12 bought. It would also
  halve the wall's chroma compose. But the PyroWave bitstream has no 4:2:2
  (one bit: 4:2:0 or 4:4:4), so it is a bitstream extension in encoder *and*
  decoder, on both backends. That is a fork-or-upstream decision under ADR
  0015's amendment and ADR 0026 decision 4, not a patch.

## 7. Linux, in passing

- **The Vulkan encoder put old memory on the wire**
  (`zero-bitstream-tail.patch`). Its GPU bitstream buffer comes fresh per
  encode from Granite's recycling allocator and was never cleared, so the
  unwritten tail of each block's last word carried an earlier buffer's bytes.
  The new cross-frame check caught it once, on a loaded the-brain. On a quiet
  box it passed 12 of 12 without the clear, so it is intermittent. The
  clear is cheap, and decoding is unchanged.
- The Vulkan encoder clears the same 33.5 MB bucket buffer every frame.
  Porting the frame tag there would be the same change for the-brain's wall
  (LX-11).
- the-brain, 4K dma-buf encode on a quiet box: 4.1-4.2 ms with or without
  the clear (6.8 ms in the acceptance run's 18 frames). Under another
  session's wall it read 9.3 ms, and identical builds swung 5.7-8.0 ms.
