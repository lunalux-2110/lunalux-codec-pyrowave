/* The line between this plugin and the PyroWave implementation under it.
 *
 * There are two implementations and they are chosen at build time, never at
 * run time: Metal on Darwin, Vulkan on Linux. Which one a build carries is
 * settled in `CMakeLists.txt` by which directory under `src/` it compiles,
 * and this header is the whole of what the platform-independent half is
 * allowed to know about either.
 *
 * **The ABI does not move across this line.** `interfaces/codec-plugin.md`
 * is STABLE and `include/lunalux_codec.h` is untouched by C-10; a host sees
 * the same one exported symbol returning the same struct whichever backend
 * it loaded. What differs is what the struct's `capabilities` and
 * `display_name` say, which is data the ABI was always going to carry
 * differently on different machines.
 *
 * Why a line here and not two whole plugins: everything a codec plugin does
 * that is *not* touching the GPU -- validating a config by name, the 4:2:2
 * crossing, the packet buffer, the handle registry, the error discipline of
 * ruling 3 and ruling 6 -- is the same work on both platforms, and it is the
 * part whose behaviour the probe's `landmines` subcommand pins down to the
 * wording. Two copies of it would drift, and the drift would be in exactly
 * the error paths nobody exercises by hand.
 */

#ifndef LUNALUX_PYROWAVE_BACKEND_H
#define LUNALUX_PYROWAVE_BACKEND_H

/* --- which backend this build is ---------------------------------------
 *
 * `LLP_HAVE_SURFACES` is the one that changes what a host may do, so it is
 * spelled as a fact about the platform rather than about the codec: ruling 5
 * gave `LUNALUX_CODEC_FRAME_IOSURFACE` the number 1 and said "the next
 * platform takes the next number", and **ruling 10 is Linux taking it** --
 * `LUNALUX_CODEC_FRAME_DMABUF = 2`, per ADR 0029. Both platforms now have a
 * GPU-resident frame kind, so both may claim CAP_SURFACE; what differs is
 * which currency a plane is in.
 *
 * Three macros rather than one, because the shared half needs to ask three
 * different questions and conflating them is how a Darwin branch ends up
 * compiled on Linux:
 *
 *   LLP_HAVE_SURFACES     is there a GPU-resident frame kind at all?
 *   LLP_SURFACE_FRAME_KIND which `frame.kind` value is it?
 *   LLP_HAVE_IOSURFACE /
 *   LLP_HAVE_DMABUF        which one, where the code genuinely differs.
 *
 * Whether a Linux build may actually honour kind 2 is a further question and
 * is not settled here: the import extensions have to be present on the
 * machine, which only a runtime probe can answer (ADR 0029 §5). See
 * `llp_dmabuf_runtime_supported` and `src/describe.c`. */

#if defined(__APPLE__)

#include "pyrowave_metal.h"

#define LLP_HAVE_SURFACES 1
#define LLP_HAVE_IOSURFACE 1
#define LLP_HAVE_DMABUF 0
#define LLP_SURFACE_FRAME_KIND LUNALUX_CODEC_FRAME_IOSURFACE
#define LLP_BACKEND_DISPLAY_NAME "PyroWave (Metal)"

#else

/* pyrowave.h speaks Vulkan handles and says so itself: it refuses to compile
 * unless the Vulkan headers came first. */
#include <vulkan/vulkan.h>
#include "pyrowave.h"
#include "lunalux_codec_dmabuf.h"

#define LLP_HAVE_SURFACES 1
#define LLP_HAVE_IOSURFACE 0
#define LLP_HAVE_DMABUF 1
#define LLP_SURFACE_FRAME_KIND LUNALUX_CODEC_FRAME_DMABUF
#define LLP_BACKEND_DISPLAY_NAME "PyroWave (Vulkan)"

#endif

#endif
