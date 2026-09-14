# CLAUDE.md — lunalux-codec-pyrowave

The first codec plugin for LunaLux 2110: PyroWave behind ADR 0015's C ABI, in
its own repo because that is what ADR 0015 says a codec is.

## Hard rules
- **MIT** for everything here. This repo distributes a derivative of
  MIT-licensed code (PyroWave, vendored) and matches its terms — not the
  engine's "MIT OR Apache-2.0". Any new dependency must be permissive
  (ADR 0003) and must keep `NOTICE` true.
- **No AI attribution in git** — no `Co-Authored-By: Claude`, no "Generated
  with Claude Code". Project policy across all LunaLux repos.
- **The ABI is consumed, never invented.** The contract is
  `../lunalux-meta/interfaces/codec-plugin.md`, and the canonical header is
  the engine's (`crates/lunalux-codec-host/include/lunalux_codec.h`, C-02's
  to write). `include/lunalux_codec.h` here is a **provisional copy** with
  every gap in the DRAFT marked `ABI-GAP`. If the two disagree: stop, write
  it in SESSION-NOTES on your brief, and do the parts that do not depend on
  it. Do not "fix" the contract from this side.
- **`../lunalux-meta` is read-only**, except appending SESSION-NOTES to your
  own brief.
- **Do not touch `../lunalux-engine`'s tree.** Read it freely; the C-01 spike
  under `spikes/c01/` is this plugin's reference implementation.
- **Hardware and bench runs are capped at 45 seconds** unless your brief
  authorises longer in writing. The whole test suite runs in about a second;
  keep it that way, and never start a multi-minute measurement on your own
  initiative.
- Done = acceptance criteria demonstrated + `scripts/build.sh` green from a
  clean clone + all work committed.

## Orientation
- **The reference implementation is `../lunalux-engine/spikes/c01/`** —
  `bench/pwbench.m` in particular, which is where the IOSurface shape, the
  10-to-16-bit scaling and the packetization loop were first proved. C-01's
  SESSION-NOTES on its brief carry every measured number this repo's
  acceptance thresholds come from.
- The decisions: **ADR 0015** (codecs are plugins; the engine ships none) and
  its 2026-09-14 amendment, **ADR 0026** (2110-22 carriage, 4:4:4 never
  4:2:0, oversized blocks are the payload's problem), **ADR 0025** (a frame
  may live on the GPU, which is why the IOSurface path exists).
- `vendor/VENDORING.md` before touching anything under `vendor/`.

## Three things that are not obvious
- **`encode_begin` does all the work and `encode_take` is a memcpy.** That
  split is the pacer's, not the codec's: ST 2110-21 shaping needs the packet
  count at frame start, before any bytes move, and
  `pyrowave_encoder_compute_num_packets` answers before packetization. Do not
  "optimize" it into a single streaming call.
- **A packet may be bigger than the boundary that was asked for.** A coded
  32x32 block is the smallest unit a packet can carry, so a block larger than
  the request comes back whole — C-01 measured 1592 bytes against a 1200-byte
  ask, and this repo's own round trip sees 1516. That is the payload format's
  problem to split (ADR 0026 section 2), not this plugin's to hide.
- **10-bit samples cross the ABI as full-range 16-bit**, not as
  right-justified codes: `c << 6 | c >> 4` in, `>> 6` out. It is the only
  layout that costs nothing on either side, because it is what an `R16Unorm`
  texture and a 2-byte-element IOSurface already mean. A host that hands over
  right-justified codes gets a picture at 1/64 amplitude — loud, not subtle,
  which is the point. This is one of the ABI-GAPs; see the header.
