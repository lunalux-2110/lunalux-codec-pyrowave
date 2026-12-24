# C-16 — why the 18th device failed, and why the device now stays

*Machine names: see `docs/bench.md` in lunalux-engine.*

the-brain: RTX A6000, NVIDIA driver **595.91.07**, Ubuntu 26.04, glibc's
default tunables, Vulkan loader from the distribution.

## The symptom (C-14)

Create and destroy an encoder with nothing else open, in a loop. On Vulkan,
each instance was its device's only one, so the plugin tore the PyroWave
device down each time and built a new one. The 18th `encoder_create` in the
process failed with "generic error" and no log line. Holding one instance
open, 40 cycles passed.

## What it is not

`research/c14-churn.c`, extended to print the process's state after every
cycle:

| cycle | open fds | threads | memory maps | RSS |
|---|---|---|---|---|
| 1 | 12 | 2 | 240 | 133 MB |
| 16 | 12 | 2 | 240 | 147 MB |
| 17 | 12 | 2 | 240 | 147 MB |
| 18 | create failed | | | |

No descriptor, thread or mapping is leaked, and memory settles. So it is not
Vulkan objects piling up.

## What it is

A print in a scratch copy of `Encoder::init` showed the 18th device to be a
different device. On cycles 1-17 it reported subgroup operations `0x7ff`
and a fixed 32-wide subgroup. The 18th reported `0x6ff` and no subgroup size
it could fix, so the encoder refused it. Its instance and device were both
created at Vulkan 1.4, as before.

A plain Vulkan program, with no PyroWave and no Granite, does the same
(`vkCreateInstance` at 1.3, enumerate, query, optionally `vkCreateDevice`,
destroy, repeat):

| cycle | device 0 | device 1 |
|---|---|---|
| 1-18 | NVIDIA RTX A6000 | llvmpipe (LLVM 21.1.8, 256 bits) |
| 19 on | llvmpipe | — |

The same happens without `vkCreateDevice`: instances alone are enough. The
loader says why, on cycle 19 (`VK_LOADER_DEBUG=error,warn,driver`):

```
ERROR: /usr/lib/x86_64-linux-gnu/libnvidia-tls.so.595.91.07: cannot allocate memory in static TLS block
ERROR | DRIVER: loader_icd_scan: Failed loading library associated with ICD JSON libGLX_nvidia.so.0. Ignoring this JSON
```

The loader loads a driver when an instance is created and unloads it when
the last instance is destroyed. NVIDIA's TLS library takes **static** TLS
each time it is loaded, and glibc does not give static TLS back on unload. So
each cycle spends some of glibc's fixed static TLS reserve. On the 19th load
there is not enough left, the driver does not load, and the loader skips it
silently. llvmpipe is what remains. PyroWave picks the first device it can
open, and its encoder refuses llvmpipe's 8-wide subgroups.

Our plugin builds one device per instance cycle, so its 18th device is the
plain program's 18th instance. (In `churn`, a cycle is an encoder and a
decoder: two devices. So `main` fails at cycle 10.)

**The reserve is the limit:** glibc's tunable for it moves the cliff and
does nothing else.

| `GLIBC_TUNABLES` | first cycle with llvmpipe only |
|---|---|
| default | 19 |
| `glibc.rtld.optional_static_tls=4096` | 47 |
| `glibc.rtld.optional_static_tls=65536` | none in 80 |

## The fix

The cause is the NVIDIA driver meeting glibc, and it is neither ours nor
upstream's to fix. So the plugin keeps its PyroWave device for the life of
the process (`src/vulkan/device.c`). Kept, the device's `VkInstance` keeps
the driver loaded, and nothing is loaded twice.

| `lunalux-codec-probe churn --frames 100` (640x360) | result | per cycle |
|---|---|---|
| `main` (installed) | fails at cycle 10 | 875 ms (two device bring-ups and pipeline compiles) |
| this branch | 100 of 100 | 5 ms (the first instance in a process pays ~450 ms once) |

**Not destroyed at exit.** The driver was loaded after the plugin, so its
destructors run before ours. A `vkDestroyDevice` into a finalised driver
would be a crash on the way out, and the kernel driver reclaims what an
exiting process held anyway.

**Metal is unchanged.** A Metal device loads no driver library per device,
and `churn` passes 100 cycles at 2 ms each on an M2 with the device rebuilt
every time.

## Who else this can reach

Any code in a process on this driver that creates and destroys the
**last** Vulkan instance repeatedly will fall to llvmpipe after about 18
cycles. That includes the engine's own wgpu renderer:
`lunalux-view/src/app.rs` makes a `wgpu::Instance` per window. A viewer
whose windows all close and reopen 18+ times, with no compressed tile open
to hold a kept PyroWave device, would render on the CPU from then on. This
is not measured; the mechanism is.
