/* A GPU producer for the probe, so ruling 10's frame kind can be exercised
 * end to end without the engine.
 *
 * ADR 0029's consequences put the host-side exporter out of C-11's scope --
 * the engine's real GPU producers (the multiviewer re-send, screen capture)
 * adopt the frame kind in their own brief. What is *in* scope is proving the
 * codec consumes one, and that needs something to produce one. This is the
 * smallest honest thing that does: a Vulkan device of the probe's own that
 * allocates exportable images, fills them once, and hands their descriptors
 * across the ABI.
 *
 * It is the host in this arrangement, and it behaves like one: it owns the
 * buffers, it owns the file descriptors, and it closes them. The plugin is
 * given borrowed descriptors and keeps nothing (ADR 0029 §4).
 *
 * Linux only, and built into the probe only there.
 */

#ifndef LUNALUX_PROBE_DMABUF_PRODUCER_H
#define LUNALUX_PROBE_DMABUF_PRODUCER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lunalux_codec_dmabuf.h"

typedef struct dmabuf_producer dmabuf_producer;
typedef struct dmabuf_frame dmabuf_frame;

/* NULL with `why` filled in if this machine has no Vulkan device that can
 * export a dma-buf -- which is the same condition `describe` reports, asked
 * from the other side. */
dmabuf_producer *dmabuf_producer_create(char *why, size_t why_size);
void dmabuf_producer_destroy(dmabuf_producer *producer);

/* A three-plane GPU-resident frame. `width`/`height` are per plane, so a
 * 4:2:0 frame passes half-sized chroma. */
dmabuf_frame *dmabuf_frame_create(dmabuf_producer *producer,
                                  const int width[3], const int height[3],
                                  int bytes_per_sample, char *why, size_t why_size);
void dmabuf_frame_destroy(dmabuf_frame *frame);

/* Put host bytes into the GPU buffer, once, outside anybody's timing loop:
 * what is being measured is a frame that is *already* on the device. */
bool dmabuf_frame_upload(dmabuf_frame *frame, uint8_t *const src[3],
                         const size_t src_stride[3], char *why, size_t why_size);

/* The same upload, submitted and **not** waited for, with a `sync_file`
 * descriptor that signals when it lands.
 *
 * This is what a real GPU producer looks like -- a compositor does not stall
 * its queue before handing a frame on -- and it is how ruling 10's
 * `acquire_fence_fd` is exercised. The caller owns the descriptor and closes
 * it; the plugin borrows it, exactly like the buffer's own.
 *
 * Returns -1 in `fence_fd` with a true result if this device cannot export a
 * sync_file, which is a fact about the driver and not a failure of the run. */
bool dmabuf_frame_upload_async(dmabuf_frame *frame, uint8_t *const src[3],
                               const size_t src_stride[3], int *fence_fd,
                               char *why, size_t why_size);

/* Let anything the producer has in flight finish. */
void dmabuf_producer_wait_idle(dmabuf_producer *producer);

/* And take them back out, which is how the decode direction is checked. */
bool dmabuf_frame_readback(dmabuf_frame *frame, uint8_t *const dst[3],
                           const size_t dst_stride[3], char *why, size_t why_size);

/* Fill in what crosses the ABI. The descriptors stay valid until the frame is
 * destroyed; the plugin borrows them for the length of one call. */
void dmabuf_frame_planes(const dmabuf_frame *frame, lunalux_codec_dmabuf_plane out[3]);

/* The DRM format modifier the driver chose, for the run's own report: a
 * measurement against a linear buffer and one against a tiled buffer are not
 * the same measurement, and the reader should be able to tell which happened. */
uint64_t dmabuf_frame_modifier(const dmabuf_frame *frame);

#endif
