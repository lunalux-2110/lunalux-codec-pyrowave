/* The Linux GPU-resident frame kind: importing a host dma-buf plane.
 *
 * Ruling 10 / ADR 0029. The host owns a buffer the GPU already holds, hands
 * over one descriptor per plane (`lunalux_codec_dmabuf_plane`, Ruling 10), and this
 * is where those descriptors become `VkImage`s PyroWave can encode from
 * without a byte crossing PCIe.
 *
 * Nothing here is exported and nothing here is in the shared half: an
 * `IOSurfaceRef` and a dma-buf are two platforms' answers to the same
 * question and the plugin compiles exactly one of them.
 */

#ifndef LUNALUX_PYROWAVE_VULKAN_DMABUF_H
#define LUNALUX_PYROWAVE_VULKAN_DMABUF_H

#include "internal.h"
#include "lunalux_codec.h"

/* Can this machine honour a dma-buf frame?
 *
 * `describe` asks once, before any device exists, because ADR 0029 §5 says
 * the capability mask may only claim kind 2 where the import extensions are
 * actually present -- a Linux build on a driver without them must say so at
 * load time rather than refuse the first frame. The answer is cached for the
 * life of the process. */
bool llp_dmabuf_runtime_supported(void);

/* Per-instance import cache. Created lazily by whichever instance first sees
 * a dma-buf frame; freed with it. */
typedef struct llp_dmabuf_cache llp_dmabuf_cache;

void llp_dmabuf_cache_destroy(llp_dmabuf_cache *cache);

/* Everything one encode or decode call needs to reference the frame. */
typedef struct llp_dmabuf_binding
{
	pyrowave_gpu_buffers buffers;

	/* Two reference arrays rather than one, because the two ends of the call
	 * say different things about the same images: a decode target is acquired
	 * from QUEUE_FAMILY_IGNORED (its old contents are about to be overwritten,
	 * so PyroWave may transition it from UNDEFINED instead of preserving it)
	 * and released to QUEUE_FAMILY_EXTERNAL (the host gets the pixels back). */
	pyrowave_gpu_external_reference acquire_refs[3];
	pyrowave_gpu_external_reference release_refs[3];
	pyrowave_gpu_sync_operation acquire;
	pyrowave_gpu_sync_operation release;

	/* Imported images this call owns outright, because the cache did not
	 * take them. NULL where the cache holds the image instead. */
	pyrowave_image owned[3];

	/* The producer's acquire fence, imported for this call only.
	 *
	 * **It must outlive the submission, not the call.** PyroWave's GPU entry
	 * points submit and return; the work is still pending. Destroying the
	 * semaphore there destroys a `VkSemaphore` a queued batch is waiting on,
	 * and what comes back is neither the old frame nor the new one -- which
	 * is exactly what the `dmabuf-fence` test caught. So `llp_dmabuf_unbind`
	 * hands it back instead of freeing it, and the caller keeps it until it
	 * knows the frame has landed. */
	pyrowave_sync_object fence;

	/* The timeline the decode path signals and then waits on, and the value
	 * this call signals, so that `decode_finish` has really finished when it
	 * returns. Borrowed from the decoder, which keeps one for its life
	 * (LX-09: creating an exportable semaphore per frame cost 0.5-1.6 ms).
	 * Unused on the encode side, where `compute_num_packets` already waits. */
	pyrowave_sync_object done;
	uint64_t done_value;
} llp_dmabuf_binding;

/* Validate a kind-2 frame and import its planes.
 *
 * `geometry` is the codec's own plane geometry -- a surface frame never
 * crosses chroma structures, for the reason `submit_frame` gives. `for_write`
 * picks the usage the images are imported with and the ownership transfer the
 * barriers describe: an encode source is read and handed back, a decode target
 * is discarded and filled.
 *
 * On failure nothing is left imported and `why` says what was wrong. */
int32_t llp_dmabuf_bind(llp_device *device, llp_dmabuf_cache **cache,
                        const lunalux_codec_frame *frame, const llp_geometry *geometry,
                        bool for_write, llp_dmabuf_binding *out, char *why, size_t why_size);

/* Release what the call owned, except the acquire fence: that is returned in
 * `*keep_fence` (NULL if there was none) for the caller to destroy once the
 * submission it was waited on has completed. The cache keeps what it kept. */
void llp_dmabuf_unbind(llp_dmabuf_binding *binding, pyrowave_sync_object *keep_fence);

/* Signal-and-wait: give the binding a timeline the backend can hand to
 * PyroWave as its release point, and block until it fires.
 *
 * The ABI says `decode_finish` produces the frame, so it has to be on the
 * device's memory by the time the call returns -- and unlike the encode path,
 * nothing downstream of a GPU decode waits for anything. `*timeline` is the
 * caller's, created here on first use and reused after, with `*value`
 * advanced once per call. Returns false with `why` set if the timeline could
 * not be made; the caller must then not decode (LX-09). */
bool llp_dmabuf_arm_completion(llp_device *device, llp_dmabuf_binding *binding,
                               pyrowave_sync_object *timeline, uint64_t *value,
                               char *why, size_t why_size);
bool llp_dmabuf_await_completion(llp_dmabuf_binding *binding, char *why, size_t why_size);

#endif
