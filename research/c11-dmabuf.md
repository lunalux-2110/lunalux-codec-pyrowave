# C-11 — the Linux GPU-resident frame kind, measured

*Machine names: see `docs/bench.md` in lunalux-engine.*

What a 4K frame costs on Linux once the codec can be handed a buffer the GPU
already holds, and where the 60 ms C-10 could not account for actually went.

Machine: the-brain, RTX A6000 (49140 MiB, driver 595.84), Ubuntu, Vulkan
1.4.341 — the same machine, codec revision and Granite revision C-10
measured, so every figure below is directly comparable to
`c10-linux-vulkan.md`. Content is the probe's built-in picture at the probe's
default 6 bpp ceiling, which the rate control does not reach: the bitstreams
land at 2.2–2.7 bpp.

> **LX-09 correction (2026-09-26): the dma-buf *decode* figures below are
> too low.** The release timeline §6 describes was never created:
> `pyrowave_sync_object_create` refuses a handle-less create unless
> `import_flags` carries `VK_SEMAPHORE_IMPORT_TEMPORARY_BIT`, the decode
> path remembered the failure in a static, and every decode returned before
> the GPU had written the host's buffer. So "decode (dma-buf)" measured the
> submission, not the decode — and a host reading its buffer straight after
> got the previous frame (the engine's first real consumer showed frame N-1
> in frame N). With the wait in place, this repo's own acceptance measures
> dma-buf decode at **0.44 ms at 1080p and 1.1 ms at 2160p** back to back;
> a 60 fps stream, where the GPU idles between frames and drops its clocks,
> costs 2.2 ms (1080p) and 5.5 ms (2160p) at default clocks, 1.7 and 2.3 ms
> with the clocks locked. The encode figures are unaffected (encode waits in
> `compute_num_packets`). LX-09's SESSION-NOTES carry the detail.

## 1. Where the 60 ms went, and it is not what C-10 guessed

C-10 §3 left a labelled hypothesis: that most of a 4K encode's 60.9 ms was
allocation churn, because upstream's CPU encode path calls `create_image` for
three fresh images every frame while its decode path caches them. The brief
asked for that to be checked before anything was optimised. **It is wrong**,
and checking cost one afternoon and saved a pointless optimisation.

The three phases of `pyrowave_encoder_encode_cpu_synchronous` were timed
directly, with a second run that passed no initial data so the device
allocation could be priced on its own. 2160p 4:4:4 10-bit, 12 frames, median:

| phase | ms | share |
|---|---|---|
| three device image allocations | **0.43** | 0.7 % |
| host→device staging of the 49.8 MB frame | **55.0** | 90.1 % |
| recording and submitting the encode | 2.70 | 4.4 % |
| fence wait, packetize, bitstream readback | ~2.9 | 4.8 % |
| **wall through `encode_begin`** | **61.05** | |
| *of which GPU work* | *0.449* | *0.7 %* |

Caching the plane images — the fix the hypothesis implied — would have
recovered **0.43 ms of 61**. The frame transfer is the wall, and there is no
version of "optimise the host-planes path" that gets a 4K frame across PCIe
for free. The only fix is not to do it, which is what the rest of this
document is about.

### The transfer is also not simply bandwidth-limited

C-10 noticed that 1080p 4:4:4 10-bit and 2160p 4:2:0 8-bit move the same
12.44 MB per frame and cost 3.34 ms against 14.47 ms, and could not say why.
The phase split says why:

| | bytes/frame | largest plane | staging | effective rate | wall |
|---|---|---|---|---|---|
| 1080p 4:4:4 10-bit | 12.44 MB | 4.15 MB | 1.42 ms | 8.8 GB/s | 3.32 ms |
| 2160p 4:2:0 8-bit | 12.44 MB | 8.29 MB | 10.13 ms | 1.2 GB/s | 14.46 ms |
| 2160p 4:4:4 10-bit | 49.77 MB | 16.59 MB | 55.0 ms | 0.9 GB/s | 61.05 ms |

**The staging rate collapses with plane size, somewhere between a 4 MB plane
and an 8 MB one** — 8.8 GB/s below, under 1 GB/s above. The structural fact
behind it is visible in Granite: for a single-level single-layer image,
`Device::create_image_from_staging_buffer` allocates a **fresh host-visible
scratch buffer per plane per frame** and fills it
(`create_buffer(scratch_info, host.data)`), then copies it on an async
transfer queue. A 16.6 MB allocation that is first-touched every frame does
not behave like a memcpy into a warm buffer.

The exact mechanism was not chased further. Upstream's header says the CPU
path is "mostly for bringup testing", which is a fair thing for it to be, and
this path is being routed around rather than repaired.

## 2. What a dma-buf frame costs instead

Same machine, same content, 20 frames, median of the settled frames. `planes`
is the host-planes path C-10 measured; `dmabuf` is ruling 10's frame kind.

| | encode (planes) | encode (dma-buf) | decode (planes) | decode (dma-buf) | GPU encode |
|---|---|---|---|---|---|
| 1080p 4:2:0 8-bit | 1.101 ms | **0.596** | 0.857 ms | **0.143** | 0.135 ms |
| 1080p 4:4:4 10-bit | 3.331 | **0.647** | 2.717 | **0.148** | 0.184 |
| 2160p 4:2:0 8-bit | 14.427 | **3.842** | 6.511 | **0.320** | 0.324 |
| 2160p 4:4:4 10-bit | **61.233** | **4.143** | 25.960 | **0.338** | 0.447 |

**The headline, against C-10's 60.916 ms:** a 2160p 4:4:4 10-bit encode
through the plugin ABI is **4.143 ms**, around **0.447 ms** of GPU work. The
wall was 136× the GPU cost; it is now 9×, and what remains is not a frame
copy (§3). Decode is **0.338 ms** against 25.960.

**The bitstream is byte-identical through both paths.** Every row above
produced the same packet count and the same byte total whichever way the
frame arrived — 2 339 228 bytes and 2472 packets at 4K, 688 556 and 729 at
1080p — with the same worst error (4 codes of 1023) and the same PSNR
(Y 68.99, Cb 80.45, Cr 81.63 dB). That is the acceptance criterion the brief
worded as *the frame kind is a transport, not a codec change*, and it is
demonstrated rather than argued.

The measurement runs against a **tiled** buffer, not a linear one: the driver
chose DRM format modifier `0x0300000000606014`, one of NVIDIA's block-linear
modifiers, with a 7680-byte pitch at 4K. A linear buffer would have been an
easier and less representative test.

### As a share of the device, at 60 fps

C-10 §2 gave the GPU-time share; this is the honest wall-clock share, which
is what a sender actually occupies:

| 2160p 4:4:4 10-bit | host planes | dma-buf |
|---|---|---|
| encode | 367 % of a frame interval | **24.9 %** |
| decode | 156 % | **2.0 %** |
| round trip | 523 % | **26.9 %** |

C-10's honest closing sentence was "this backend is a 1080p part on Linux."
It is not any more.

## 3. The 3.7 ms that is left, and what it is

4.143 ms of wall around 0.447 ms of GPU is still 9× overhead, and it is worth
naming so nobody re-discovers it. It is **not** the frame: the instrumented
run in §1 that skipped the upload entirely measured 4.144 ms for the same
configuration, which is the same number arrived at from the other direction.

What is in it is upstream's bitstream path: `encode_gpu_synchronous` creates
four buffers per frame for the meta and bitstream in host and device memory
(sized from the rate ceiling — about 6 MB each at 4K/6 bpp), submits, and
then `compute_num_packets` waits on the fence and `packetize` copies the
coded bytes back out. That is a different piece of work from the frame
transfer, it scales with the *bitstream* rather than the picture, and it was
out of C-11's scope. It is the next thing to look at if 4K at high frame
rates or several concurrent streams is wanted.

## 4. Two things a first attempt gets wrong

**A Vulkan import eats the file descriptor.** `VkImportMemoryFdInfoKHR`
transfers ownership of the fd to the implementation, which closes it with the
memory, and Granite passes the caller's descriptor straight through without
duplicating it. ADR 0029 §4 says the host owns the fd and the plugin closes
nothing, so the plugin duplicates before every import. This is not a detail
that can be left to the host: there is no way to write a correct host against
an ABI whose plugin might or might not have consumed the descriptor.

**This driver has no 16-bit DRM format modifiers at all.** An RTX A6000 on
driver 595.84 reports seven modifiers for `R8_UNORM`, seven for `R8G8_UNORM`,
seven for `R8G8B8A8_UNORM` — and **none** for `R16_UNORM`, `R16G16_UNORM`,
`R16G16B16A16_UNORM` or `R10X6_UNORM_PACK16`. NVIDIA exposes modifiers only
where a DRM fourcc exists and there is none for R16. A 10-bit plane is 16-bit
samples (ruling 3), so importing one as `R16_UNORM` is impossible there.

It is imported as `R8G8_UNORM` instead — the same two bytes per texel, so the
same rows, the same pitch and the same tiling — created `MUTABLE_FORMAT` with
a format list, and read through an `R16_UNORM` view. Both formats are in
Vulkan's 16-bit compatibility class, so the view is exact rather than a
reinterpretation. The same rule is applied on the producer side, and the two
sides never have to agree about it, which is the point:

> **This is the concrete payoff of ADR 0029 §1 choosing a dma-buf over a
> Vulkan handle.** An ABI that carried a `VkImage` would have had the host
> creating an image in a format this driver will not share, and the ABI would
> have had to grow a format negotiation to fix it. Carrying a pitch and a
> modifier instead leaves the choice of format with whichever side has the
> device, and neither side names the other's types.

For the record, because it is the kind of thing that looks like a bug later:
`llvmpipe`, the software Vulkan device also present on this machine, offers
`DRM_FORMAT_MOD_LINEAR` for every one of those formats. The gap is NVIDIA's,
not Linux's.

## 5. Importing is not free, so imports are cached

Each import is a `vkCreateImage` plus a `vkAllocateMemory` that maps the
buffer into the device's page tables. `LUNALUX_PYROWAVE_DMABUF_NOCACHE=1`
turns the cache off, which is how it was priced (20 frames, median):

| | cached | uncached | cost of three imports |
|---|---|---|---|
| 1080p 4:4:4 10-bit encode | 0.713 ms | 1.574 ms | 0.86 ms |
| 1080p 4:4:4 10-bit decode | 0.147 | 1.328 | 1.18 |
| 2160p 4:4:4 10-bit encode | 4.244 | 5.076 | 0.83 |
| 2160p 4:4:4 10-bit decode | 0.340 | 2.567 | 2.23 |

**The cost does not scale with the frame**, which confirms it is object
creation rather than any kind of copy: importing three 4K planes costs the
same as importing three 1080p planes. Uncached, a 4K decode would spend 87 %
of its time re-importing a buffer it imported last frame.

The cache is keyed on the dma-buf's **inode**, from `fstat` on the
descriptor. Every `dma_buf` has a distinct anonymous inode, two descriptors
for one buffer share it, and — because the cache holds a *duplicate* of the
descriptor — the buffer cannot be freed and its inode cannot be recycled
while the entry lives. An fd number would have been the wrong key for exactly
that reason: a host is free to close one and have the next `open` reuse the
number.

## 6. The sync question, ruled

ADR 0029's consequences asked C-11 to decide whether synchronous submission
suffices or an explicit fence field is required. **A fence field is
required**, and it is in the proposed struct as `acquire_fence_fd`.

The measurement itself does not need it: the test producer submits its upload
and waits, so the frame is complete before the descriptor is handed over, and
`-1` — "already complete" — is the path every number above ran on.

But a real GPU producer does not stall its queue before passing a frame on,
and **Vulkan does not wait on a dma-buf's implicit fence**. A producer that
hands over a buffer its queue is still writing gets whatever is in memory at
the moment the encoder samples it: no error, no diagnostic, wrong pixels
silently — the outcome ruling 1 exists to prevent. There is no way for the
plugin to detect it and nothing for it to refuse.

So the descriptor carries a borrowed `sync_file` descriptor, imported as a
binary semaphore and waited on before the first shader reads the frame. The
A6000 supports `SYNC_FD` binary semaphore import and export;
`lunalux-codec-probe dmabuf-fence` submits an upload without waiting for it,
exports the fence, hands the frame over, and asserts the encode produced the
picture the producer wrote rather than the one that was in the buffer before.
That test asserts the wait happens. It deliberately does **not** assert that
omitting the fence breaks, because that is a race and a test that depends on
losing one passes for the wrong reason on a fast day.

**A lifetime rule came out of building it, and it is not obvious:** a
semaphore a submitted batch is waiting on may not be destroyed while that
batch is pending, and `pyrowave_encoder_encode_gpu_synchronous` returns
*before* its work lands — "synchronous" there means subsequent calls block,
not that this one did. Destroying the imported fence when the call returns
produces a frame that is neither the old picture nor the new one. The encode
path frees it one frame late, when `compute_num_packets` has provably waited.

**And a bug the same reasoning found on the decode side:** nothing downstream
of `pyrowave_decoder_decode_gpu_buffer` waits for anything, so a host that
read its own buffer straight after `decode_finish` returned would have been
racing the decoder for the pixels it asked for. The ABI says `decode_finish`
produces the frame, so the decode path now takes a release timeline semaphore
and blocks on it. The 0.338 ms figure in §2 includes that wait.

## 7. What this does not say

- **Nothing here is measured under load.** One process, one stream, an idle
  GPU. The shares in §2 are arithmetic on those figures, not a measured
  multi-stream envelope, and `machines-have-roles-not-defects` says an
  envelope has to be measured before it is claimed.
- **The engine cannot use this yet.** C-11 proves the codec *consumes* a
  dma-buf; the host-side exporter is the engine's and is out of scope by name
  (ADR 0029's consequences). The producer here is the probe's own and exists
  to make the round trip real without the engine.
- **`describe`'s answer is a best effort on a multi-GPU machine.** The
  capability probe brings up a Vulkan instance of its own — it cannot use
  PyroWave's, which costs 0.6 s of pipeline compilation that a host scanning
  a codec directory should not pay — and reports whether *a* suitable device
  exists, which on a box with two Vulkan devices need not be the one PyroWave
  later picks. The per-call refusal is the backstop that cannot be wrong: a
  frame the real device cannot import is refused by name.
- **The Mac is untouched.** The Metal path is byte-for-byte what C-10 left,
  `describe` on Darwin is settled at compile time exactly as before, and the
  engine's `codec-acceptance --codec pyrowave` was run on a Mac to prove it.
- **Only single-memory-plane modifiers are accepted.** A modifier that splits
  one picture plane across several memory planes — compressed ones, typically
  — is refused by name, because the descriptor carries one fd, offset and
  pitch per picture plane. Nothing this project produces needs one, and
  widening it later is additive.

## Reproducing it

    # from a Mac, with the-brain reachable over ssh
    bash scripts/linux-build.sh

    # on the-brain: section 2's table, both paths
    cd ~/lunalux-codec/<worktree>
    LUNALUX_PYROWAVE_GPU_STATS=1 ./build/lunalux-codec-probe \
        --plugin build/lunalux-codec-pyrowave.so \
        roundtrip --width 3840 --height 2160 --depth 10 --chroma 444 \
                  --frames 20 --path dmabuf
    ./build/lunalux-codec-probe --plugin build/lunalux-codec-pyrowave.so \
        roundtrip --width 3840 --height 2160 --depth 10 --chroma 444 \
                  --frames 20 --path planes

    # section 5's import cost
    LUNALUX_PYROWAVE_DMABUF_NOCACHE=1 ./build/lunalux-codec-probe ... --path dmabuf

    # section 6's fence
    ./build/lunalux-codec-probe --plugin build/lunalux-codec-pyrowave.so \
        dmabuf-fence --width 1920 --height 1080 --depth 10

Section 1's phase split is the one thing here that does not reproduce from a
clean checkout: it was taken with throwaway timing instrumentation inside
`vendor/pyrowave/vulkan/pyrowave_c.cpp`, applied on the-brain and reverted.
Patching the vendored tree permanently to keep a measurement that has already
made its point would have been a cost on every future re-vendor, and the
point it made was "stop measuring this path".
