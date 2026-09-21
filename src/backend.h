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
 * platform takes the next number". Linux has not taken one yet, so a Linux
 * build has no surface frame kind to accept and does not claim CAP_SURFACE.
 * A host reads that out of `describe` and hands over host planes; it does
 * not have to know why. Adding a Linux surface kind later is additive and is
 * the ABI's business, not this file's. */

#if defined(__APPLE__)

#include "pyrowave_metal.h"

#define LLP_HAVE_SURFACES 1
#define LLP_BACKEND_DISPLAY_NAME "PyroWave (Metal)"

#else

/* pyrowave.h speaks Vulkan handles and says so itself: it refuses to compile
 * unless the Vulkan headers came first. */
#include <vulkan/vulkan.h>
#include "pyrowave.h"

#define LLP_HAVE_SURFACES 0
#define LLP_BACKEND_DISPLAY_NAME "PyroWave (Vulkan)"

#endif

#endif
