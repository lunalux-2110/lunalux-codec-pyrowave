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

/* The encoder's backend half: the dma-buf import state, and whether
 * `LUNALUX_CODEC_TIMING` asked for stages. Allocated by whichever needs it
 * first. */
struct llp_enc_backend
{
	llp_dmabuf_cache *cache;

	/* `LUNALUX_CODEC_TIMING=1` rather than `=total` (C-13). */
	bool stage_timing;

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

static bool ensure_backend(lunalux_codec_encoder enc)
{
	if (!enc->backend)
		enc->backend = calloc(1, sizeof(*enc->backend));
	return enc->backend != NULL;
}

int32_t llp_backend_encode_dmabuf(lunalux_codec_encoder enc, const lunalux_codec_frame *frame)
{
	if (!ensure_backend(enc))
	{
		llp_set_error(enc->error, "out of memory for the dma-buf import state");
		return LUNALUX_CODEC_ERR_NO_MEMORY;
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

/* The encode's GPU time per stage (C-13).
 *
 * C-12 recorded that this backend "cannot split stages", which is true of the
 * Metal port -- Apple GPUs sample time only at pass boundaries, so it splits
 * its one pass into five to time them -- and not of Vulkan, which writes a
 * timestamp between any two commands. Upstream's encoder already writes one
 * around each stage (DWT, Quant, Analyze, Resolve, Packing), in the product's
 * own command buffer, whether anyone reads them or not, and
 * `vendor/patches/vulkan/gpu-intervals.patch` adds one around the whole
 * command buffer ("Encode") and a call that reads them as numbers. So this
 * backend times stages with nothing split and nothing added to the encode.
 *
 * Two things about what comes back. Granite folds a timestamp into its tally
 * when it recycles the frame context it was written in, a few frames later,
 * so each read is the mean over whatever frames landed since the last one --
 * the per-second line is right, and a single frame's figure is not. And the
 * tally is the shared device's: reading resets it for every encoder and
 * decoder in the process, which only matters if two encoders are timed at
 * once or `LUNALUX_PYROWAVE_GPU_STATS` is also on. */
bool llp_backend_encode_timing_enable(lunalux_codec_encoder enc)
{
	if (!ensure_backend(enc))
		return false;
	enc->backend->stage_timing = true;
	return true;
}

enum { STAGE_DWT, STAGE_QUANT, STAGE_ANALYZE, STAGE_RESOLVE, STAGE_PACK, STAGE_ENCODE, STAGE_COUNT };

typedef struct interval_read
{
	double ms[STAGE_COUNT];
	unsigned seen;
} interval_read;

static void on_interval(void *userdata, const char *name, double ms_per_dispatch)
{
	static const char *const names[STAGE_COUNT] = {
		"DWT", "Quant", "Analyze", "Resolve", "Packing", "Encode",
	};
	interval_read *read = userdata;
	for (int i = 0; i < STAGE_COUNT; i++)
		if (strcmp(name, names[i]) == 0)
		{
			read->ms[i] = ms_per_dispatch;
			read->seen |= 1u << i;
		}
}

bool llp_backend_encode_times(lunalux_codec_encoder enc, llp_encode_times *out)
{
	interval_read read = { { 0 }, 0 };
	pyrowave_device_read_intervals(llp_device_pw(enc->device), on_interval, &read, true);
	if (!(read.seen & (1u << STAGE_ENCODE)))
		return false;

	out->command_buffer_ms = read.ms[STAGE_ENCODE];
	out->wavelet_ms = read.ms[STAGE_DWT];
	out->quant_ms = read.ms[STAGE_QUANT];
	out->analyze_ms = read.ms[STAGE_ANALYZE];
	out->resolve_ms = read.ms[STAGE_RESOLVE];
	out->pack_ms = read.ms[STAGE_PACK];
	out->stages_valid = enc->backend && enc->backend->stage_timing &&
	                    (read.seen & 0x1fu) == 0x1fu;
	return true;
}
