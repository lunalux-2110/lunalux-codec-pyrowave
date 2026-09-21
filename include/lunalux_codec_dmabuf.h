/* LunaLux 2110 — the Linux GPU-resident frame kind, PROPOSED.
 *
 * ===================================================================
 * THIS FILE IS A PROPOSAL, NOT THE CONTRACT
 * ===================================================================
 *
 * `interfaces/codec-plugin.md` **Ruling 10** (authorised by **ADR 0029**)
 * names `LUNALUX_CODEC_FRAME_DMABUF = 2` and says what a plane carries —
 * an fd, an offset, a pitch and a DRM format modifier — and then says the
 * exact struct spelling is C-11's to build and propose, and the
 * architect's to ratify. This file is that proposal, built and measured
 * rather than designed on paper.
 *
 * It is deliberately a SEPARATE header from `lunalux_codec.h`. That one is
 * a byte-for-byte copy of the engine's canonical header and
 * `scripts/build.sh` fails the build if the two ever differ; a plugin may
 * not edit the ABI from this side. When Ruling 10 is ratified, these
 * declarations move into the canonical header, the copy here is refreshed
 * from it, and this file goes away.
 *
 * Until then a host may build against it knowing that the field spelling
 * can still change. Nothing in v1 changes either way: a new frame-kind
 * value is additive (ADR 0029 §3), and every struct in `lunalux_codec.h`
 * is untouched.
 *
 * ===================================================================
 * What a dma-buf frame is
 * ===================================================================
 *
 * The same shape Ruling 5 gave Darwin: `frame.kind` says which storage,
 * and `frame.surfaces[i]` carries one opaque handle per plane. For
 * IOSURFACE that handle is an `IOSurfaceRef`. For DMABUF it is a pointer
 * to one `lunalux_codec_dmabuf_plane`, which the host owns and which need
 * only outlive the call.
 *
 *     lunalux_codec_dmabuf_plane planes[3] = { ... };
 *     frame.kind = LUNALUX_CODEC_FRAME_DMABUF;
 *     frame.plane_count = 0;
 *     frame.surfaces[0] = &planes[0];
 *     frame.surfaces[1] = &planes[1];
 *     frame.surfaces[2] = &planes[2];
 *
 * A dma-buf and not a `VkImage` handle, so that the ABI names no GPU API
 * (ADR 0029 §1). C-11 found the concrete payoff: the NVIDIA driver this
 * was built on exposes DRM format modifiers for `R8_UNORM` and
 * `R8G8_UNORM` and for NO 16-bit-per-component format at all, so a host
 * that had to name `VK_FORMAT_R16_UNORM` could not have shared a 10-bit
 * plane on that machine. Naming bytes-per-row and a modifier instead
 * leaves the importing side free to pick a two-byte-per-texel format the
 * driver will actually accept. See C-11's SESSION-NOTES.
 *
 * ===================================================================
 * The rules that come with it
 * ===================================================================
 *
 * 1. **The fd is borrowed** (ADR 0029 §4). The host owns it and closes it;
 *    the plugin never does. A plugin that needs the buffer past the call —
 *    and this one does, because a Vulkan import consumes the descriptor it
 *    is given — duplicates it first. The host may close its own fd the
 *    moment the call returns.
 *
 * 2. **`modifier` is a property of the frame, not of the plane.** Every
 *    plane of one frame must carry the same value; a plugin refuses a
 *    frame whose planes disagree, by name. It is repeated per plane only
 *    because a v1 struct may not grow a field to hold it once (§3), and
 *    repeating a value the plugin checks is safer than reinterpreting a
 *    field that belongs to another frame kind.
 *
 * 3. **`acquire_fence_fd` is likewise per frame**, and is the answer to
 *    the question ADR 0029's consequences told C-11 to rule on. -1 means
 *    "the producer's writes to this buffer have already completed" — the
 *    only thing a host with a synchronous producer has to promise. A
 *    producer that is still writing passes a sync_file descriptor, which
 *    the plugin waits on before reading. It is borrowed exactly like `fd`.
 *
 * 4. **Samples are Ruling 3's**, as in every other frame kind: 8-bit is
 *    one byte, 10-bit is one `uint16_t` normalized over the full 16-bit
 *    range. `pitch` is bytes, never samples, and the plane's extent comes
 *    from the frame's `width`/`height` and `chroma` as it does for host
 *    planes. The ABI names no pixel format, only how wide a sample is and
 *    how far apart the rows are.
 */

#ifndef LUNALUX_CODEC_DMABUF_H
#define LUNALUX_CODEC_DMABUF_H

#include <stdint.h>

#include "lunalux_codec.h"

#ifdef __cplusplus
extern "C" {
#endif

/* RULING 10 / ADR 0029 §1. Ruling 5 took 1 for Darwin and left the next
 * platform the next number; this is Linux's. */
#define LUNALUX_CODEC_FRAME_DMABUF 2u

/* One plane of a GPU-resident frame on Linux.
 *
 * 40 bytes with no implicit padding on any ABI this project targets: the
 * 64-bit members are already 8-aligned where they sit, and the trailing
 * pair of 32-bit members fills the tail exactly. That matters more here
 * than for the v1 structs, because the host reaches this one through a
 * `void *` and no compiler checks the two sides agree. `struct_size` is
 * the backstop: a plugin refuses a size it does not recognise rather than
 * reading fields that are not there. */
typedef struct lunalux_codec_dmabuf_plane {
    /* sizeof(lunalux_codec_dmabuf_plane), as the host compiled it. */
    uint32_t struct_size;

    /* The dma-buf descriptor for this plane. BORROWED: the plugin may
     * duplicate it but never closes the host's. Three planes may name the
     * same buffer at different offsets, or three separate buffers. */
    int32_t fd;

    /* Byte offset of this plane's first row within the buffer. */
    uint64_t offset;

    /* Bytes from the start of one row to the start of the next. Bytes,
     * not samples: at 10 bits a row of W samples is at least 2W bytes. */
    uint64_t pitch;

    /* The DRM format modifier the buffer was allocated with —
     * `DRM_FORMAT_MOD_LINEAR` (0) or a vendor tiling. Per frame: every
     * plane must carry the same value. */
    uint64_t modifier;

    /* A sync_file descriptor that signals when the producer's writes to
     * this frame have landed, or **-1** for "already complete". Per
     * frame: every plane must carry the same value. BORROWED, like `fd`. */
    int32_t acquire_fence_fd;

    /* Must be zero. */
    int32_t reserved;
} lunalux_codec_dmabuf_plane;

/* What a host puts in `acquire_fence_fd` when it has nothing to wait on. */
#define LUNALUX_CODEC_DMABUF_NO_FENCE (-1)

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* LUNALUX_CODEC_DMABUF_H */
