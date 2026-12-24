# C-09 — the Vulkan codec path, measured

*Machine names: see `docs/bench.md` in lunalux-engine.*

What PyroWave's **Vulkan** implementation costs on the two machines this
project has, and what that says about the macOS primary (ADR 0028 §3).

Codec revision `d2997ac` — the same one this plugin already pins for the
Metal port, so the two columns are the same codec. Granite `9d44761d`.
Content is the synthetic bars/camera family C-01 used. 4:2:0 8-bit NV12
in, planar out.

## 1. Does the Vulkan path run on macOS at all?

**Yes.** This was the brief's stop-and-report gate and the answer is a
qualified yes with two patches, both in `vendor/patches/granite/`.

MoltenVK 1.4.2 (Homebrew, Apache-2.0) presents Vulkan 1.4.357 on the
Apple M2 and satisfies **every** feature PyroWave's encoder asks for —
all seven subgroup operations including `CLUSTERED`,
`storageBuffer8BitAccess`, `shaderInt16`, `subgroupSizeControl`,
`computeFullSubgroups` — with one exception:

    requiredSubgroupSizeStages  0   (COMPUTE bit 0x20 -> NO)
    subgroup size range         min=4 max=32
    vk11.subgroupSize           32

Metal has no API to *require* a SIMD width, so MoltenVK cannot promise
one, and Granite's `supports_subgroup_size_log2` therefore refuses every
size PyroWave asks for. `pyrowave_encoder_create` returns
`ERROR_GENERIC`, and the log line saying why is swallowed by the C API's
own null logger — which is most of why this took a while to see.

The width is nevertheless *delivered*: a full-subgroup compute dispatch
on Apple silicon gets `vk11_props.subgroupSize`, which is 32.
`moltenvk-subgroup-size.patch` accepts that case. It is an assumption
MoltenVK does not guarantee, so it is held by evidence: upstream's own
`pyrowave-c-test` — eight round-trip variants, the error-handling tests,
and a 100-iteration 4K stability run — **passes on MoltenVK with the
patch and cannot start without it**.

`darwin-sleep-until.patch` is unrelated and trivial: Granite's
`sleep_until_nsecs` uses `clock_nanosleep(TIMER_ABSTIME)`, which Darwin
does not have. One function, and the only compile error in the whole
tree — Granite is otherwise clean on macOS.

## 2. GPU cost per frame, upload excluded

The honest comparison, and the one LX-01 §4 used: the GPU timestamp
interval per stage, which charges neither platform for host transfer.
Same bench binary, same content, both machines.

**1080p**

| stage | A6000 native Vulkan | M2 MoltenVK-Vulkan | ratio |
|---|---|---|---|
| DWT | 0.035 ms | 0.578 ms | 17× |
| Quant | 0.056 | 2.062 | 37× |
| Analyze | 0.017 | 0.493 | 29× |
| Resolve | 0.008 | 0.044 | 6× |
| Packing | 0.026 | 1.494 | 57× |
| **encode total** | **0.142 ms** | **4.671 ms** | **33×** |
| Dequant | 0.034 | 0.889 | 26× |
| iDWT | 0.033 | 0.795 | 24× |
| **decode total** | **0.067 ms** | **1.684 ms** | **25×** |

**2160p**

| | A6000 native | M2 MoltenVK |
|---|---|---|
| encode total | **0.273 ms** | **6.249 ms** |
| decode total | **0.201 ms** | **3.617 ms** |

**LX-01 §4 is confirmed by an independent harness.** It measured 0.158 ms
1080p encode on the A6000 through upstream's `pyrowave-bench`; this
measured 0.142 ms through the C API with a bench of its own. Same order,
same conclusion, different tooling.

## 3. The Mac decision: MoltenVK-Vulkan against the Metal port

Both on prawnstar (Apple M2), same afternoon. The Metal column is this
plugin's own `lunalux-codec-probe roundtrip`, which reports **wall clock
per frame including all CPU work**; the MoltenVK column is **GPU interval
only**. That asymmetry flatters MoltenVK — its wall clock is higher still
— which is what makes the conclusion safe.

| | encode | decode |
|---|---|---|
| **1080p** | | |
| Metal port, IOSurface (the path the engine uses, ADR 0025) | **2.601 ms** wall | **1.122 ms** wall |
| Metal port, host planes | 3.307 wall | 2.973 wall |
| MoltenVK-Vulkan | 4.671 GPU-only | 1.684 GPU-only |
| **2160p** | | |
| Metal port, IOSurface | **4.948 ms** wall | **2.073 ms** wall |
| Metal port, host planes | 10.902 wall | 10.896 wall |
| MoltenVK-Vulkan | 6.249 GPU-only | 3.617 GPU-only |

**Decision: the Metal port stays Mac-primary.** ADR 0028 §3 says to
prefer MoltenVK when it is comparable and to keep Metal when it is
meaningfully faster, as a documented measured choice. It is meaningfully
faster: ~1.8× on 1080p encode and ~1.5× on decode against a MoltenVK
figure that excludes CPU cost entirely, and ~1.3×/1.7× at 4K. In the
units that decide how many streams fit on one Mac at 60 fps, that is
~16% of the GPU per 1080p encode against ~28% — roughly six streams
versus three.

**And the orphan risk ADR 0015's amendment accepted is answered anyway.**
A maintained Vulkan path now demonstrably runs on macOS. If upstream
removes the Metal port tomorrow, this plugin has somewhere to go on every
platform it ships to, at a measured cost rather than a hoped-for one.

## 4. What this does not say

- **The Vulkan GPU-resident path is unmeasured on the Mac.** Every
  MoltenVK figure here feeds the codec from a CPU buffer. The Metal
  column's IOSurface row is its zero-copy path; the Vulkan equivalent
  (`pyrowave_encoder_encode_gpu_synchronous` over a `VkImage`) was not
  built. The GPU-interval comparison in §2 sidesteps the difference, but
  a wall-clock Vulkan number on a GPU-resident frame is still owed.
- **4:4:4 10-bit is unmeasured on the Vulkan path.** Everything above is
  4:2:0 8-bit. ADR 0026 carries 10-bit end to end and C-01 patched the
  *Metal* port for it; upstream's Vulkan path is believed to carry it
  natively (LX-01 built 4:4:4 10-bit) but this brief did not confirm it
  through the C API.
- **Nothing here went through the plugin's own ABI.** The numbers are
  from upstream's C API directly. `describe_v1` is untouched and there is
  no Vulkan backend in `src/` yet.
- The CPU-buffer wall-clock figures this bench also produced are
  transfer-bound and near-useless as codec numbers — the A6000's 4K
  encode reads 11.979 ms wall against 0.273 ms of GPU work, because a
  12 MB NV12 frame crosses PCIe every iteration. They are recorded in the
  SESSION-NOTES for completeness and should not be quoted as codec cost.

## Reproducing it

    # macOS
    brew install molten-vk vulkan-headers vulkan-loader vulkan-tools ninja
    git clone https://github.com/Themaister/pyrowave && cd pyrowave
    git checkout d2997ac172bdc00e29c58e3f2938acb7e94580bf
    ./checkout_granite.sh
    git -C Granite apply ../vendor/patches/granite/*.patch
    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build
    export VK_ICD_FILENAMES=$(brew --prefix molten-vk)/etc/vulkan/icd.d/MoltenVK_icd.json
    export DYLD_LIBRARY_PATH=$(brew --prefix)/lib
    ./build/pyrowave-c-test          # the conformance gate

`PYROWAVE_DEVEL=ON` does **not** configure on macOS — it pulls Granite's
SDL3 and FSR2 trees, which `checkout_granite.sh` does not fetch. The
default (library-only) configuration is the one that builds, and it is
also the one the plugin would link.
