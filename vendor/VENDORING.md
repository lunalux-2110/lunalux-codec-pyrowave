# The vendored PyroWave

`vendor/pyrowave/` is a committed copy of upstream, not a submodule and not a
fetch step. A clean clone builds with no network, which is the point: ADR
0015's amendment accepts one named risk — that upstream's own README says the
Metal port "may be removed entirely at some point" — and the mitigation is
that we already have it.

Since C-10 there are **two** trees here, because ADR 0028 ships two
implementations of the same codec behind one ABI and a machine builds one of
them:

| path | what | built on |
|---|---|---|
| `pyrowave/metal/` | The Metal port: Objective-C++, MSL shaders already transpiled and committed upstream, and `pyrowave_metal.h`, the C API this plugin calls. Upstream's `pyrowave.xcodeproj` is dropped — it is not part of this build. | arm64 macOS |
| `pyrowave/vulkan/` | Upstream's own tree at the same revision, which is where the maintained Vulkan implementation lives, plus the Granite subset it links. | Linux |
| `pyrowave/bitstream/bitstream.md` | The format description. Kept because it is the thing a re-port would be written from, and because it is where "chroma_resolution is one bit" is actually written down. Shared by both — it is the same format. |  |
| `pyrowave/LICENSE` | MIT, Hans-Kristian Arntzen. | |
| `pyrowave/README.md` | Upstream's own, including the disclaimer on the Metal port. | |
| `patches/` | Our divergence from the Metal tree, as diffs. | |
| `patches/vulkan/` | Our divergence from the Vulkan tree, as diffs. | |

Not copied, and not used: the shader transpiler, upstream's evaluator, viewer
and benchmarks, and the great majority of Granite. What that comes to is in
"The Vulkan tree" below.

## The pinned revision

    https://github.com/Themaister/pyrowave
    d2997ac172bdc00e29c58e3f2938acb7e94580bf   2026-09-10
    "Add test for planar YCbCr writes."

This is the revision C-01 measured every number in its table against, which is
why it is the revision this plugin ships: the quality floor and the timing
ceiling in `scripts/acceptance.sh` are meaningless against a different one.

**Both trees are that same revision.** `pyrowave/metal/` is the `metal/`
subdirectory of it and `pyrowave/vulkan/` is the rest of it, so the two
backends are two implementations of one codec at one commit rather than two
codecs. Granite and its two submodules are pinned separately, below.

## The patches

All seven live in `patches/`, and all seven apply cleanly to the pinned
revision in the order `scripts/vendor-pyrowave.sh` applies them (the glob's,
alphabetical). C-12 checked that the six it left, applied to pristine
upstream, reproduce the committed tree byte for byte, and C-13 checked it
again with the seventh. The three C-12 added are Metal performance work and
change no bitstream; the note under each says how that was shown. C-13's
fixes a buffer that was too small.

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

**`encode-stage-timing.patch`** (C-12) — GPU time per encode stage, off by
default. Adds `pyrowave_encoder_set_stage_timing` and
`pyrowave_encoder_get_stage_times` to `pyrowave_metal.h`. With timing on,
each of the five stages (wavelet, quantise, analyse, resolve, pack) is its
own compute pass with a timestamp at each end, because Apple GPUs sample only
at pass boundaries; the pass boundary stands in for the barrier that was
there. Off, the encode is the same single concurrent pass as before, and the
command buffer's own GPU time is still reported. The plugin reads it behind
`LUNALUX_CODEC_TIMING` (`src/timing.c`). Splitting the passes measured at
~0.2 ms on a 4K frame on an M1, which is why it stays a measuring mode. One
caution for whoever reads the numbers: two timed passes with no data
dependency may overlap on the GPU, and then the stages add up to more than
the command buffer. The real pipeline has a dependency at every boundary, so
it does not happen there.

**`quant-cluster-ops.patch`** (C-12) — the quantiser
(`shaders/wavelet_quant.metal`, and its copy in `pyrowave_msl.h`, which is
what the build compiles), ~12 % cheaper on an M1 at 4K with the bitstream
unchanged. Two changes:
- SPIRV-Cross's generic clustered reductions check which lanes are active
  before every shuffle. Every reduction here is over the 8 lanes of one 8x8
  block, which are always all active together, so a plain xor butterfly does
  the same sum. For the float sum that is also the same rounding: C-12
  compared the two over 268M random lanes on an M1 and an M2 and found no
  difference, and the wire hashes of three 4K pictures did not move.
- A block's per-plane statistics were stored by lane 0 alone, one plane per
  loop iteration, with the other 7 lanes idle. Now lane q%8 keeps plane q's
  and the 8 lanes store together after the loop. Same values, same
  addresses.

**`rdo-frame-tag.patch`** (C-12) — stops clearing 33.5 MB every frame at 4K
4:4:4. The rate control's bucket buffer holds ~8 KB of counters and then a
direct-mapped (block, bucket) table of RD operations. `resolve_rate_control`
reads a slot whose saving is zero as empty, so upstream cleared the whole
buffer every frame, about 2 GB/s of memory traffic at 60 fps. Now each
operation carries a frame tag above its quant level (the level is 1-15), and
resolve treats any other tag as empty, which is what the clear gave it. The
counters are still cleared every frame. The table is cleared on the first
frame, because a new buffer's contents are undefined, and when the 23-bit
tag wraps, once every ~39 hours at 60 fps. Touches
`shaders/analyze_rate_control.metal`, `shaders/resolve_rate_control.metal`,
both of their copies in `pyrowave_msl.h`, and the push constants in
`pyrowave_encoder.mm` (the analyse push's padding word carries the tag).
The bitstream is unchanged by construction. `lunalux-codec-probe
determinism` now also encodes a noise frame and then its picture on one
encoder, and checks the picture's bytes match a second frame after itself.
Without the tag check in resolve, the stale operations make the encode fail
outright. The Vulkan patch of the same name (C-13) is the same cut for the
Vulkan encoder.

**`payload-worst-case.patch`** (C-13) — the quantizer's payload buffer is
sized for its true worst case, in `pyrowave_encoder.mm`. Upstream sized it
with a "worst case estimate" of 2 bytes a pixel, the same as the Vulkan
encoder. The quantizer codes each 8x8 block with 8 threads, and each writes
one sign byte and then one byte per bit plane: up to 15 quality planes
(`Q_PLANES_BITS` is 4) and up to 3 more from the block's 2-bit plane code. So
a block can take 8 x 19 = 152 bytes, and 10-bit 4:4:4 with enough entropy
takes more than 2 bytes a pixel. The quantizer does not check its writes
against the buffer, so at 4K a frame of 10-bit noise wrote past the end. On
Metal, the command buffer faulted and `encode_begin` failed on every such
frame. The buffer is now `8 + block_count_8x8 x 152` bytes: 59 MB at 4K
4:4:4 against 16.7 MB before. Nothing changes for any picture that fitted
before. The wire hashes of the synthetic gradient, a bench picture and a
grained bench picture are unchanged. The noise frame now encodes to its
budget and repeats run to run. The Vulkan patch of the same name is the same
fix, and is where this was found.

## The Vulkan tree

ADR 0028 makes upstream's **Vulkan** implementation the reference, and section
2 makes it the primary on Linux outright. C-09 answered the question that was
blocking the ADR (it runs on macOS over MoltenVK, and the Metal port is still
faster there — see `research/c09-vulkan-measurements.md`) and vendored
nothing. C-10 vendored it, Linux-first.

### The revisions

| tree | revision | why |
|---|---|---|
| `pyrowave/vulkan` | `d2997ac` — the same revision pinned above | the codec |
| `pyrowave/vulkan/Granite` | `9d44761d` | `pyrowave` links `granite-vulkan` and `granite-math`; there is no smaller unit |
| `.../Granite/third_party/volk` | `47cddf7e` | Vulkan entry-point loader, and the only part of the Khronos subtree that becomes object code |
| `.../Granite/third_party/khronos/vulkan-headers` | `11d68983` | Apache-2.0 OR MIT; headers only |

`checkout_granite.sh` fetches exactly those two submodules and no more, which
is what keeps this tractable. Everything else Granite carries — SDL3,
Fossilize, glslang, spirv-tools, FSR2, astc-encoder, oboe — is a submodule
this build never initialises, and a full recursive checkout is 1.4 GB.

### What was dropped, and what that came to

A checkout of all four trees is about 1.5 GB of working tree and 900 MB of
git objects. What is committed here is **under 7 MB**, and the difference is
all things the plugin does not compile:

| dropped | size | why |
|---|---|---|
| Granite's uninitialised submodules | ~1.4 GB | never fetched; see above |
| `Granite/{renderer,ui,scene-export,video,audio,physics,tests,tools,viewer,slangmosh,assets,network}` | ~9 MB | none is reached at this configuration. The `add_subdirectory` calls for them are inside `if()`s this build turns off, and `tests`/`viewer`/`tools` are behind `if (TARGET granite-renderer)`, which is off. |
| `vulkan-headers/{registry,tests}` and the C++ bindings (`include/vulkan/*.hpp`, `*.cppm`) | ~41 MB | the build includes `vulkan_core.h` and the other C headers. `vulkan.hpp` and friends are the C++ bindings and nothing here uses them. |
| `pyrowave/{eval-results,assets}` and the DEVEL-only tools (`bench.cpp`, `viewer.cpp`, `evaluator.cpp`, `encode.cpp`, `decode.cpp`, `encode_desktop.cpp`, `psnr.cpp`, `sandbox.cpp`) | ~6 MB | `PYROWAVE_DEVEL=ON` wants Granite's SDL3 and FSR2 trees, which are not fetched, so none of this can build here anyway. `eval-results` is kept as an empty directory because an INTERFACE target points an include path at it. |
| `pyrowave/vulkan/metal` and `pyrowave/vulkan/bitstream` | ~0.5 MB | already vendored once, as `pyrowave/metal` and `pyrowave/bitstream`. Two copies of a tree are two things to keep in step. |
| upstream's own `.gitignore` files, in all four trees | — | **This one is not about size.** `pyrowave/vulkan/.gitignore` contains `/Granite`, because upstream creates that directory with a script rather than committing it. A nested `.gitignore` wins over the repository's own for paths beneath it and a parent directory's exclusion cannot be undone by a negation, so leaving them in place silently kept 341 of the 396 vendored files out of the commit. A vendored tree is committed content, not a working checkout; it has no use for upstream's build hygiene. `.gitignore` at the top of this repo covers the one case that mattered — a build directory left inside a vendored tree by someone running upstream's conformance tests. |

`pyrowave_c_test.cpp`, `pyrowave_c_interop_test.cpp` and
`pyrowave_device_validation.cpp` are **kept** even though this plugin's build
never compiles them: they are upstream's own conformance tests, and
`VENDORING`'s advice on a re-vendor is to run them. Building the vendored tree
standalone (`cmake -S vendor/pyrowave/vulkan -B /tmp/pw && cmake --build
/tmp/pw && /tmp/pw/pyrowave-c-test`) is what produces them.

### The patches

`patches/vulkan/` carries nine, and all nine apply cleanly to the pinned
revisions in `scripts/vendor-pyrowave.sh`'s order (the glob's, alphabetical;
the names are chosen so that no locale's collation reorders them). C-13
checked that they reproduce the committed tree byte for byte. Six touch
`pyrowave_c.cpp` and/or `pyrowave.h`, two touch `pyrowave_encoder.cpp`, and
two touch shaders and have a build step behind them.

**`p16-cpu-buffers.patch`** — the same gap C-01's `10bit-metal-input.patch`
closed on the Metal side, in the Vulkan C API's CPU-buffer entry points. They
hardwired 8-bit planes while the bitstream is depth-agnostic ("There is no
distinction for 8-bit and 10-bit. The decoding process is defined in
floating-point."). The patch adds `PYROWAVE_CPU_BUFFER_FORMAT_YUV420P16` and
`YUV444P16` — deliberately the same names and the same values (3 and 4) the
Metal patch uses, so the plugin's shared encoder file picks a format with one
expression on both platforms — and makes the staged images `R16_UNORM` when
the format is one of them. It also fixes a latent unit bug that only a 16-bit
plane can reach: the decode readback passed a byte stride to
`copy_image_to_buffer`'s `row_length`, which is counted in texels.

ADR 0026 section 4 carries 10-bit end to end, so without this patch the Linux
backend could not carry a LunaLux frame at all.

**`capture-log-message.patch`** — the one C-09 asked for. The C API installs
a logger that discards every message, so a failure inside the implementation
reaches the caller as a bare result code with the sentence explaining it
thrown away; C-09 lost most of a day to `ERROR_GENERIC` while the line naming
the failed device check was being dropped on the floor. The patch keeps the
last error or warning in thread-local storage and adds
`pyrowave_get_last_log_message` / `pyrowave_clear_last_log_message` to read
it. **Nothing is printed** — that matters, because a plugin loaded into
someone else's process may not narrate their stderr, and on a lossy receive
path the parse failures arrive by the thousand. `src/vulkan/errors.c` appends
the line to the error string the ABI already promised (ruling 6).

This is also why the Vulkan tree needs no equivalent of
`quiet-bitstream-log.patch`: the Vulkan decoder reports parse failures
through the same logger rather than with `fprintf`, so capturing it is
already the quiet behaviour.

**`report-per-dispatch-timings.patch`** — `pyrowave_device_report_performance_stats`
labelled its figure "ms per frame" when it was Granite's
`time_per_frame_context`: GPU time divided by how many times the device
advanced its frame ring. Those coincide only if the application advances the
ring once per video frame, and a round trip through the C API advances it
twice — once encoding, once decoding — so every number it produced was half
the real per-dispatch cost. C-10 caught this by measuring 0.069 ms for a
1080p 4:2:0 encode that C-09 had measured at 0.142 and refusing to believe
the plugin was twice as fast as the bench. The patch reports all three of
Granite's figures and names them.

**`zero-sign-bank-padding.patch`** — the same defect and the same fix as the
Metal patch of that name, in `shaders/block_packing.comp`. `shared_sign_bank`
is never initialised and is updated with `atomicAnd`/`atomicOr`, which by
construction preserve bits outside their write mask, so leftover threadgroup
memory was written into the bitstream as the unused tail of each coded block's
final sign word. `lunalux-codec-probe determinism` fails without it on Linux
exactly as it did on macOS before C-04: same input, same picture, three
different wire hashes.

**`zero-bitstream-tail.patch`** (C-12) — the same class of leak, one layer
out. Block packing never writes the leftover bytes of a block's final word,
and they go out on the wire. The Metal port clears its bitstream buffer every
frame for that reason. The Vulkan C API allocates the GPU bitstream buffer
fresh per encode from Granite's allocator, which recycles memory, and never
cleared it. So those bytes were whatever an earlier buffer held. C-12's new
`determinism` check caught it once, on a loaded the-brain: a picture encoded
after a noise frame came out different from the same picture encoded after
itself. On a quiet box the same build passed 12 of 12, so it depends on which
recycled buffer comes back, and that depends on timing. Three fresh encoders
always agreed, because fresh memory happens to be zero. The patch clears the buffer
before `Encoder::encode`, whose barrier after the DWT orders the clear before
block packing, as it does its own clears. Decoding is unchanged, since no
decoder reads those bytes. It costs one fill of the frame's byte budget per
frame, which is what the Metal side already paid.

**`payload-worst-case.patch`** (C-13) — the quantizer's payload buffer, in
`pyrowave_encoder.cpp`, is sized for its true worst case: `8 +
block_count_8x8 x 152` bytes, 59 MB at 4K 4:4:4 against the 16.7 MB of
upstream's "worst case estimate". The Metal patch of the same name gives the
arithmetic. The quantizer's writes are not bounds-checked and the default
device enables no robust buffer access. So at 4K a frame of 10-bit noise
wrote past the buffer into the allocations after it, the quant and bucket
buffers. The encode came out at 0.01-0.05 bpp against a 4 bpp budget, with
different bytes every run. With `rdo-frame-tag.patch` the same overrun also
overwrote the frame tag, and the rate control then threw away every
operation. That left block packing with unquantized payload, and the GPU
hung (NVRM Xid 109, `CTX SWITCH TIMEOUT`) and took the process's shared
device with it. That is how this was found. With the buffer sized, the noise
frame encodes to its budget, with the same bytes every run and the same
bytes with and without the frame tag. Every picture that fitted before keeps
its wire hash.

**`rdo-frame-tag.patch`** (C-13) — the same cut as the Metal patch of that
name. The Vulkan rate control stops clearing its 33.5 MB table of RD
operations every frame at 4K 4:4:4. Each operation carries the frame's tag
above its quant level, and resolve treats any other tag as empty and masks
the tag off before the quant is used. The counters are cleared every frame.
The table is cleared on the first frame (and whenever the buffer is made
again) and when the 23-bit tag wraps. Touches `pyrowave_encoder.cpp` and
`shaders/analyze_rate_control.comp` / `resolve_rate_control.comp`, whose
SPIR-V is rebuilt by `scripts/vendor-spirv.py` (below).

**One difference from Metal: the tag travels in the bucket buffer, not in a
push constant.** Each program's push-constant range is part of Granite's
serialised reflection in `slangmosh.hpp` (44 bytes for analyse, 8 for
resolve), which `vendor-spirv.py` does not regenerate, and Granite pushes
only the range. A wider push block would silently lose the tag. The buffer
has 14 unused words between its two counters and the savings table at byte
64. The encoder's per-frame clear writes the tag into the one at byte 8,
with three fills over disjoint ranges, and both shaders read it from there.
No binding and no push range changes.

**Byte-identical, shown on the-brain.** 10 frames on one encoder, the last
frame's wire hash, 4K 4:4:4 10-bit, at 4, 2 and 1 bpp. The pictures are the
synthetic gradient, two bench captures and a bench capture with +/-16 codes
of grain; at 1-2 bpp the rate control is trimming. Every hash matches `main`,
and so does `determinism`. A 10-bit noise frame matches `main` with the
payload buffer sized (`payload-worst-case.patch`), which is the only `main`
it can be compared with. A scratch build with the tag's maximum set to 3
wraps every third frame and gave the same hashes. Without its tag check,
resolve reads the stale operations: `determinism` then fails, a picture
after a noise frame coming out different from the same picture after itself,
but only when the rate control has to trim the picture. At the default 6
bpp it does not, and the check passed without the tag. So the test now runs
at 1 bpp (`CMakeLists.txt`), on both platforms. A control build, `main`'s own two shaders through `vendor-spirv.py`, matched
`main` on every hash, so the recompile is neutral.

**`encoder-wait.patch`** (C-13) — `pyrowave_encoder_wait`, the wait that
`pyrowave_encoder_compute_num_packets` starts with, on its own. The plugin
holds a process-wide lock around everything that touches the shared device
(LX-10), and `compute_num_packets` blocks until the encode's GPU work is
done, so the lock was held for the whole of the encode's GPU time and every
other instance's submission (on a wall that re-sends, every decode) queued
behind it. With this call the plugin submits under the lock, waits without
it, and takes it back to read the result, as LX-10's dma-buf decode already
does for its own wait. It is safe outside the lock because
`FenceHolder::wait` takes the fence's own mutex and calls only
`vkWaitSemaphores` / `vkWaitForFences`, which need no external
synchronisation of the device; it also records the wait, so the packet call
after it does not wait again.

**`gpu-intervals.patch`** (C-13) — the encode's GPU time per stage, for
`LUNALUX_CODEC_TIMING` on Linux. Upstream's encoder already writes a Vulkan
timestamp around each of its five stages in the one command buffer, and
Granite tallies them. The patch adds an interval around the whole command
buffer ("Encode", which includes the clears and read-back copies no stage
covers) and `pyrowave_device_read_intervals`, which returns the tallies as
numbers rather than the sentences `report_performance_stats` prints. So
Vulkan needs no pass split to time stages, unlike Metal, whose GPUs sample
time only at pass boundaries (C-12 recorded that Vulkan "cannot split
stages", which was the Metal port's constraint). A tally lands a few frames
late, when Granite recycles the frame context, and it is the shared
device's, so reading with a reset clears every instance's.

### The shader that has a build step behind it

`zero-sign-bank-padding.patch` and `rdo-frame-tag.patch` are the two things
in this repository that break the no-toolchain property, and it is worth
being explicit about.

Upstream commits `pyrowave/vulkan/shaders/slangmosh.hpp` as **pre-generated
SPIR-V**, which is why a clean clone needs no `slangc` and no `glslang`: the
shaders are already compiled. A patch to a `.comp` file therefore does not
reach the build on its own. `scripts/vendor-spirv.py` closes that gap: it
compiles the patched shader with `glslangValidator`, appends the module to
`spirv_bank` and rewrites the one `request_program` call that names it. The
result is committed, so everyone who clones afterwards still needs no shader
toolchain.

    scripts/vendor-spirv.py block_packing
    scripts/vendor-spirv.py analyze_rate_control
    scripts/vendor-spirv.py resolve_rate_control

Three things a re-vendorer needs to know:

1. **The committed header is an artifact of one glslang.** The version in the
   tree now was produced by **glslang 11:16.2.0** (Ubuntu's `glslang-tools`)
   on the-brain. SPIR-V from two glslang versions is not byte-identical, so
   regenerating will move `tests/golden-vulkan.txt`'s byte total if the
   compiler's output differs enough to change packing — and that is a real
   finding to write down, not a file to quietly rewrite.
2. **The module is appended, not spliced in place**, so no other shader's
   offset in the bank moves. The superseded words stay where they are, about
   30 KB of dead weight in a 300 KB bank across the three. That is the price of a diff that a
   human can read.
3. **The reflection bank is not regenerated and does not need to be**: it is
   Granite's serialised descriptor layout, and neither patch changes a
   binding or a push-constant range. That is why `rdo-frame-tag.patch`
   carries its tag in a buffer rather than a push constant. A future patch that changes a binding is not this script's
   business — regenerate with upstream's own `slangmosh.sh`, which wants
   Granite's shader-compiler submodules and therefore a much larger checkout.

### MoltenVK is still not here

It is a Homebrew formula (`molten-vk`, **Apache-2.0**) and nothing in this
repository links it: ADR 0028 section 3 kept the Metal port as the macOS
primary, so the Mac Vulkan backend C-09 proved possible was never built.
Apache-2.0 is permissive and fine beside this repo's MIT (ADR 0003) — it is a
dependency, not a derivative — but `NOTICE` must name it before anything ships
that links it, and it correctly does not yet.

## Moving to a new revision

`scripts/vendor-pyrowave.sh --rev <sha>` fetches, patches and replaces both
trees. It is not a chore — read this first:

1. **A patch that no longer applies is the news, not the obstacle.** If
   upstream took the 10-bit change, delete our patch and say so here. If
   upstream restructured around it, that is the fork-or-re-port decision ADR
   0015's amendment named, and it wants an architect, not a fixup.
2. **Re-run `scripts/vendor-spirv.py` for `block_packing`,
   `analyze_rate_control` and `resolve_rate_control`.** A fresh Vulkan tree
   has upstream's SPIR-V in it, which carries neither the sign-bank fix nor
   the frame tag. Skip this and `lunalux-codec-probe determinism` fails on
   Linux, which is the good outcome; the bad one is not noticing.
3. **Re-run `scripts/build.sh` on both platforms.** The golden test compares
   the decoded picture for a fixed input against `tests/golden-metal.txt` or
   `tests/golden-vulkan.txt` — one per backend, because a known answer is a
   known answer for one build's bitstream. If it fails, the codec's output
   moved: say so in the commit message, look at whether the quality floor
   still holds, and only then regenerate the file. `scripts/linux-build.sh`
   is how a Mac runs the Linux half.
4. **Re-run `scripts/license-check.sh`.** A re-vendor is when a new tree with
   a new licence arrives.
5. **Update the revisions in three places**: this file, `NOTICE`, and the
   defaults in `scripts/vendor-pyrowave.sh`.
6. **Re-measure.** `scripts/acceptance.sh` enforces C-01's numbers. A new
   revision that misses them is a finding for SESSION-NOTES, not a ceiling to
   raise.

## Build coupling

The two trees are coupled to our build differently, and the difference is
about size rather than taste.

**The Metal tree is compiled here.** This repo does **not**
`add_subdirectory` upstream's `metal/CMakeLists.txt`, because that builds a
second `.dylib` and a codec plugin is one file a host dlopens out of a
directory. The top-level `CMakeLists.txt` instead compiles upstream's four
source files into a static archive, mirroring upstream's compile settings in
a block marked as such. Two deliberate differences: `PYROWAVE_EXPORT_SYMBOLS`
is not defined, so nothing of PyroWave's is exported from our dylib, and
`PYROWAVE_BITSTREAM_QUIET` is. Those twelve lines are the only build coupling
a re-vendor has to check there.

**The Vulkan tree is added as a subdirectory**, because it is not four files:
it is PyroWave plus `granite-vulkan`, sixty-odd sources across eleven
directories behind a page of `GRANITE_*` options, and re-authoring that here
would be the trap the paragraph above avoids in the small and walks into in
the large. So `CMakeLists.txt` sets the same cache variables upstream's own
library-only branch sets — copied from it, with a comment saying so — and
then adds `Granite` and `pyrowave` with `EXCLUDE_FROM_ALL`. Two settings are
ours rather than upstream's: `GRANITE_HIDDEN` (so nothing of Granite's
reaches our exported surface) and `GRANITE_POSITION_INDEPENDENT` (a static
archive linked into a shared library has to be PIC).

One translation unit is still compiled by hand on that side:
`pyrowave_c.cpp`, the C API itself, which upstream only ever builds into its
own shared library. Same reasoning as the Metal tree — we want the object
code, not a second file to ship — and same care about
`PYROWAVE_EXPORT_SYMBOLS`, which is again not defined.

**The one-symbol assertion holds on both**, and needs more help on Linux:
hidden visibility is enough on Darwin, and on Linux `src/exports.map` is a
version script that makes the claim once for the whole link, because a shared
object otherwise carries the linker's own names and whatever vague-linkage
C++ symbols two static archives contributed. `-Wl,--no-undefined` is there
too, so a missing translation unit fails the build rather than the host's
`dlopen`. `scripts/build.sh` asserts the result on both platforms.
