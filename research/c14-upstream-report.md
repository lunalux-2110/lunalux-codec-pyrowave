# PyroWave: five bounds problems, with frames and fixes

*Machine names: see `docs/bench.md` in lunalux-engine.*

*A report for PyroWave's maintainer, drafted 2026-09-30 by the LunaLux 2110
project, which ships PyroWave as a codec plugin (Metal on macOS, the Vulkan
implementation on Linux). Not sent; the owner sends it.*

Everything below is against `d2997ac` ("Add test for planar YCbCr writes.",
2026-09-10), on both the Vulkan implementation and the Metal port, which share
the code involved line for line. Measured on an RTX A6000 (driver 595.84,
Ubuntu 26.04) and Apple M1/M2. Sizes are 10-bit 4:4:4 unless stated.

| # | Where | What happens | Since we fixed or guarded it |
|---|---|---|---|
| 1 | encoder: `wavelet_quant` payload buffer | writes past the buffer at 4K on noise | patched (below) |
| 2 | encoder: rate control's RD operations | 16-bit block index; past 65 536 blocks the wrong blocks are trimmed and the bitstream overruns | our plugin refuses such encoders |
| 3 | decoder: `push_packet` | a 16-byte packet hangs the calling thread | our plugin checks packets first |
| 4 | decoder: `wavelet_dequant` | reads sized by code words, never by `payload_words`; up to ~2.4 KB past the block | our plugin checks the bit planes |
| 5 | encoder: `analyze_rate_control` | lanes 16+ read `shared_rate_cost[lane]`, a 16-entry array | not changed (value unused) |

Plus one thing checked and found safe: `errors[msb + 1]` in `wavelet_quant`.

---

## 1. The quantizer's payload buffer is smaller than its worst case

`Encoder::Impl::init_block_meta` sizes `payload_data` as a "worst case
estimate" of 2 bytes a pixel (`pyrowave_encoder.cpp`; the Metal port the
same). The quantizer codes an 8x8 block with 8 threads, and each writes one
sign byte and then one byte per bit plane: up to 15 quality planes
(`Q_PLANES_BITS` is 4) plus up to 3 from its 2-bit plane code. That is 152
bytes a block, 2.375 a pixel. The writes are not bounds-checked, and the
default device enables no robust buffer access.

**The frame:** 3840x2160, every sample a pseudo-random 10-bit code, 4 bpp.

| | before | after |
|---|---|---|
| Vulkan | 0.01-0.05 bpp of garbage, different bytes every run (the overrun lands in the quant and bucket buffers) | 4.000 bpp, the same bytes every run |
| Metal | the command buffer faults; every such frame fails to encode | 4.000 bpp |

Every picture that fitted before keeps its exact wire bytes.

**The fix** (Vulkan; the Metal port's `pyrowave_encoder.mm` takes the same
line):

```diff
-	// Worst case estimate.
-	info.size = aligned_width * aligned_height * 2;
+	// Each 8x8 block is quantized by 8 threads, and each writes one sign byte and
+	// then one byte per bit plane: up to 15 quality planes and 3 from the plane code.
+	info.size = 8 + VkDeviceSize(block_count_8x8) * 8 * (1 + 15 + 3);
```

59 MB at 4K 4:4:4 against 16.7 MB. Section 6 shows a quantized
coefficient never passes 2^14 from in-range input, which would allow
`8 x (1 + 14)` = 120 bytes a block. We kept 152 because it follows from the
format rather than from today's quant resolutions.

## 2. The rate control's block index is 16 bits

`analyze_rate_control` stores each RD operation as
`RDOperation(quant, block_index | (saving << 16))`, and `resolve_rate_control`
takes the block back with `bitfieldExtract(op.block_offset_saving, 0, 16)`.
A frame with more than 65 536 32x32 blocks wraps: a trim meant for a fine
level-0 block (high indices) lands on a coarse block at the front of the
frame (levels 4 and 3). The frame misses its budget, and the coarse bands lose
the picture. Block packing allocates its output with an `atomicAdd` and does
not check it against the bitstream buffer, which is sized at the budget. So a
frame over budget writes past it.

| 4:4:4 frame | 32x32 blocks |
|---|---|
| 3840x2160 | 24 669 |
| 6400x3456 | 65 055 |
| 6464x3456 | 65 910 |
| 7680x4320 | 98 085 |

**The frame:** full-scale +/- in the sign pattern of the level-4 HH filter
(section 6), encoded on a fresh encoder at each rate.

| | 6400x3456, both backends | 6464x3456, both backends |
|---|---|---|
| asked 1 bpp, coded | 1.000 | **1.073** |
| asked 4 bpp, coded | 4.000 | **4.029** |
| asked 16 bpp: luma level-4 HH, most bit planes | 14 | **11** |

At 7680x4320 4:4:4 on an M2, the first frame fails in
`pyrowave_encoder_compute_num_packets` (the command buffer faulted), and a
later one segfaults in `PyroWave::packetize` (`_platform_memmove`, a read of an
invalid address). 7680x4320 4:2:0 (49 125 blocks) encodes correctly at every
rate. We did not run 8K on the A6000.

**A fix:** the saving is at most ~650 words (a 32x32 block's cost at 19
bits a coefficient, plus its headers), so 12 bits hold it, which leaves 20 for
the block: 1 048 575, enough for 16384x16384 4:4:4 (786 432).

```diff
 // analyze_rate_control.comp (and .metal)
-RDOperation(int(gl_SubgroupInvocationID), block_index | (saving << 16));
+RDOperation(int(gl_SubgroupInvocationID), block_index | (min(saving, 4095u) << 20));
 // resolve_rate_control.comp (and .metal)
-uint saving = bitfieldExtract(op.block_offset_saving, 16, 16);
-uint block_offset = bitfieldExtract(op.block_offset_saving, 0, 16);
+uint saving = bitfieldExtract(op.block_offset_saving, 20, 12);
+uint block_offset = bitfieldExtract(op.block_offset_saving, 0, 20);
```

Not applied or measured by us; a clamp on the bitstream allocation in block
packing would be the second half. Until a fix lands, our plugin refuses an
encoder past 65 536 blocks by name.

## 3. A 16-byte packet hangs `push_packet`

In `Decoder::Impl::push_packet` (`pyrowave_decoder.cpp`; the Metal port's
`pyrowave_bitstream.cpp` is the same code), the loop advances by
`header->payload_words * 4` after `decode_packet`. `decode_packet` checks
`payload_words` against the header's size, but only for a `block_index` it has
not seen this frame. For one it has, it returns `true` first. A repeat with
`payload_words` 0 then advances by 0 bytes, forever.

**The packet** (little-endian, sequence 1):

```
00 00 02 10  00 01 00 00     block 1: ballot 0, payload_words 2
00 00 00 10  00 01 00 00     block 1 again: payload_words 0
```

Our test gives the call 5 s. On the Metal port, without a guard, it never
returned. We read the same loop in the Vulkan `push_packet`, but did not run
the packet there. A receiver needs no malice to meet this: a second sender on the same
multicast group, or a corrupted datagram, will do.

**A fix:** check the size before the duplicate test, in `push_packet`:

```diff
 		size_t packet_size = header->payload_words * sizeof(uint32_t);
+		if (header->payload_words < sizeof(*header) / sizeof(uint32_t))
+			return false;
```

## 4. The dequant reads what the code words say, not what the block holds

`wavelet_dequant` sizes every read from the block's ballot, code words and
QScale: the bit planes at `offset*4 + 8 + 3N + scan(byte_cost)`, then the sign
words after them. It never reads `payload_words`, and nothing on the CPU
compares the size the code words imply with `payload_words`. A block that
claims 18 planes in all 128 subblocks (2 304 bytes) in 14 words is accepted.
The shader then reads on into the next block, and when the block is the
frame's last, past the payload buffer, which is padded by 16 bytes. Writes are
not affected: every `imageStore` coordinate comes from the workgroup ID.

**The block:** `ballot 0xffff, payload_words 14`, 32 bytes of code words
`0xff`, 16 bytes of QScale `0x0f`.

**A fix:** in the CPU parser, before accepting a block, sum the planes its
code words claim (`((cw >> 2*sub) & 3) + (q & 0xf)` over every subblock) and
reject it if `8 + 3N + planes` exceeds `payload_words * 4`. That reads only
the 3N code-word bytes. Bounding the sign bits as well needs their count (the
OR of each subblock's plane bytes, popcounted), or a clamp in the shader.
Without it, a crafted block can still send the sign reads up to ~133 bytes
past its end.

## 5. `analyze_rate_control` reads past `shared_rate_cost` on wide subgroups

`emit_rdo_operations` gives lanes 16 and up dummy values, but reads
`shared_rate_cost[gl_SubgroupInvocationID]` to do it, and the array has 16
entries. The pass runs at a subgroup size of 16-64 (`set_subgroup_size_log2(true, 4, 6)`),
so on 32-wide hardware (NVIDIA, Apple) lanes 16-31 read past it. Their values
are never used: their results are neither stored nor shuffled down to lanes
below 16. So this is undefined behaviour with no effect we could see. `min(gl_SubgroupInvocationID, 15u)`
would make it defined.

## 6. Checked and safe: `errors[msb + 1]` in `wavelet_quant`

`BlockStats::errors` has 15 entries, and the quantizer writes `errors[q]` for
`q <= msb` and `errors[msb + 1]`. So `msb` must stay at or below 13, which
means no quantized coefficient may reach 2^14.

Every coefficient is a linear function of the input. With `DCShift` the input
is in [-0.5, 0.5], so a coefficient's largest magnitude is half the L1 norm of
its equivalent filter. From `dwt.comp`'s own lifting steps (`1/K` on even
samples, `K` on odd), times the band's `quant_resolution`:

| band (level 4) | max coefficient | quant resolution | max quantized |
|---|---|---|---|
| luma LL | 0.845 | 4096 | 3 462 |
| luma HL / LH | 1.601 | 4096 | 6 557 |
| **luma HH** | **3.032** | **4096** | **12 418 (2^13.6)** |
| chroma HH | 3.032 | 2048 | 6 209 |

Every other level and band is lower. The per-block `quant_scale` cannot push a
block across the next power of two: `encode_quant_scale` rounds the scale up
"so that the quantizer scale effectively rounds down", so a block's maximum
lands at most at `2^e - 0.25`. The `quant_resolution` code is exact for these
powers of two. So `msb <= 13` at every precision (precision 0 caps the
resolution at 512 and peaks at 1 552), and the margin is 2^14 / 12 418 = 1.32x.

**Driven, both backends:** the frame of full-scale +/- in the sign pattern of
the level-4 HH filter (period 256), encoded at 64 bpp so the rate control
leaves it whole. Luma level-4 HH comes back with 14 bit planes in its
largest subblocks: msb 13, exactly the bound, and `errors[14]` is the highest
entry written. A zone plate, full-scale steps (1 and 32 px) and noise, at 1-64
bpp, never pass 14 planes. It is safe today, by a margin that a raised
`quant_resolution` cap (8192 would do it) or one more decomposition level
would erase without a word.
