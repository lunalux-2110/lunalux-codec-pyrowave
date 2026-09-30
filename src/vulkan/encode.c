/* The Vulkan half of `encode_begin`: ruling 10's dma-buf frame.
 *
 * `src/encoder.c` has already checked that the frame is the extent and depth
 * this encoder was configured for, and that the host is not asking for a
 * chroma crossing in a surface. What is left is the part that is Linux's
 * alone: turn three dma-buf descriptors into three `VkImage`s and encode out
 * of them, with nothing crossing PCIe.
 *
 * **What this removes, measured.** A 2160p 4:4:4 10-bit frame is 49.8 MB. The
 * host-planes path below in `src/encoder.c` hands those bytes to upstream's
 * CPU entry point, which stages them into fresh device images every frame;
 * C-11 priced that at 55 ms of the 61 ms an encode took, against 0.45 ms of
 * actual GPU work and 0.43 ms of device allocation. Nothing here copies a
 * pixel: the host's buffer *is* the encoder's input image.
 *
 * The import itself, the cache in front of it and the two surprises that
 * shaped both are in `src/vulkan/dmabuf.c`.
 */

#include <stdlib.h>
#include <string.h>

#include "dmabuf.h"
#include "vulkan_device.h"

/* The encoder's backend half. One field today, and a struct anyway: the
 * decoder's is shaped the same way and the teardown hook already existed for
 * both. */
struct llp_enc_backend
{
	llp_dmabuf_cache *cache;

	/* Last frame's acquire fence, still alive.
	 *
	 * A semaphore a submitted batch is waiting on may not be destroyed while
	 * that batch is pending, and `pyrowave_encoder_encode_gpu_synchronous`
	 * returns before its work lands -- "synchronous" there means subsequent
	 * calls block, not that this one did. The call that blocks is
	 * `pyrowave_encoder_compute_num_packets`, at the end of the same
	 * `encode_begin`. So the fence is freed one frame late, when the frame it
	 * belonged to is provably finished, and at teardown after PyroWave has
	 * idled the GPU. */
	pyrowave_sync_object spent_fence;
};

/* `src/encoder.c` destroys the PyroWave encoder before calling this, and
 * upstream idles the GPU there, so anything still referenced by a pending
 * submission is finished by now. */
void llp_backend_encoder_teardown(lunalux_codec_encoder enc)
{
	if (!enc->backend)
		return;

	if (enc->backend->spent_fence)
		pyrowave_sync_object_destroy(enc->backend->spent_fence);
	llp_dmabuf_cache_destroy(enc->backend->cache);
	free(enc->backend);
	enc->backend = NULL;
}

int32_t llp_backend_encode_dmabuf(lunalux_codec_encoder enc, const lunalux_codec_frame *frame)
{
	if (!enc->backend)
	{
		enc->backend = calloc(1, sizeof(*enc->backend));
		if (!enc->backend)
		{
			llp_set_error(enc->error, "out of memory for the dma-buf import state");
			return LUNALUX_CODEC_ERR_NO_MEMORY;
		}
	}

	/* The codec's own plane geometry, not the frame's: a surface frame never
	 * crosses chroma structures, so the two are the same here by the check
	 * `src/encoder.c` has already made. */
	/* Last frame's is safe to let go now: its `compute_num_packets` waited. */
	if (enc->backend->spent_fence)
	{
		pyrowave_sync_object_destroy(enc->backend->spent_fence);
		enc->backend->spent_fence = NULL;
	}

	llp_dmabuf_binding binding;
	const int32_t bound = llp_dmabuf_bind(enc->device, &enc->backend->cache, frame,
	                                      &enc->geometry, false, &binding,
	                                      enc->error, LLP_ERR_SIZE);
	if (bound != LUNALUX_CODEC_OK)
		return bound;

	const pyrowave_rate_control rc = { .maximum_bitstream_size = enc->target_bytes };

	pyrowave_clear_last_log_message();
	const pyrowave_result r = pyrowave_encoder_encode_gpu_synchronous(
		enc->pw, &binding.acquire, &binding.release, &binding.buffers, &rc);

	llp_dmabuf_unbind(&binding, &enc->backend->spent_fence);

	return llp_from_pyrowave(enc->error, "encode (dma-buf)", r);
}

/* The encode's GPU wait alone (`vendor/patches/vulkan/encoder-wait.patch`),
 * which `src/encoder.c` makes without the device lock. It waits on this
 * encoder's own fence; `compute_num_packets` after it, under the lock again,
 * finds the fence already waited and reads the result. */
int32_t llp_backend_encode_wait(lunalux_codec_encoder enc)
{
	pyrowave_clear_last_log_message();
	return llp_from_pyrowave(enc->error, "waiting for the encode", pyrowave_encoder_wait(enc->pw));
}

/* C-12: stage timing is the Metal port's. Upstream's Vulkan device reports
 * Granite's own per-dispatch figures (`report-per-dispatch-timings.patch`),
 * which is a different measurement; nothing is wired here yet, and
 * `src/timing.c` says so once when the switch is on. */
bool llp_backend_encode_timing_enable(lunalux_codec_encoder enc)
{
	(void)enc;
	return false;
}

bool llp_backend_encode_times(lunalux_codec_encoder enc, llp_encode_times *out)
{
	(void)enc;
	(void)out;
	return false;
}
