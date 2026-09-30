/* The Vulkan half of `decode_finish`.
 *
 * `src/decoder.c` has already decided that the call is legal, that the frame
 * is the shape this decoder produces, and that at least one packet arrived.
 * What is left is putting pixels in the host's planes.
 *
 * **There are two paths here since ruling 10.** A dma-buf `frame_out` is
 * decoded straight into the host's own GPU buffer -- the write direction of
 * ADR 0029, and the one that matters on a receive path at 4K -- and a
 * host-planes `frame_out` goes through upstream's copy-back as before.
 *
 * The surface path differs from the encode side's in one way worth naming:
 * the images are imported for **storage**, not sampling, because the decoder
 * writes them, and they are acquired from `VK_QUEUE_FAMILY_IGNORED` because
 * their previous contents are about to be overwritten in full. Both of those
 * decisions live in `src/vulkan/dmabuf.c` behind `for_write`.
 *
 * The host-planes decode goes through
 * `pyrowave_decoder_decode_cpu_buffer_synchronous`, which is upstream's own
 * image-allocate, decode, copy-back. Two things follow and both are worth
 * knowing:
 *
 *   - **The 16-bit layouts are ours.** Upstream's CPU buffer helper knew
 *     only 8-bit planes while the bitstream itself is depth-agnostic, so
 *     `vendor/patches/vulkan/p16-cpu-buffers.patch` adds `YUV420P16` and
 *     `YUV444P16` -- the same two enumerators, with the same values and the
 *     same full-range 16-bit meaning, that C-01's patch added to the Metal
 *     port. ADR 0026 section 4 carries 10-bit end to end; without that patch
 *     this backend could not.
 *
 *   - **Its wall clock is not codec cost.** Every frame crosses PCIe twice
 *     on a discrete GPU, which C-09 measured at 11.979 ms wall against
 *     0.273 ms of GPU work for a 4K encode. The per-stage GPU intervals are
 *     the honest numbers and they come out of
 *     `LUNALUX_PYROWAVE_GPU_STATS` (see `src/vulkan/device.c`), not out of
 *     a stopwatch around this function.
 */

#include <stdlib.h>
#include <string.h>

#include "dmabuf.h"
#include "vulkan_device.h"

/* The decoder's backend half: the import cache, and nothing else. Upstream's
 * CPU-buffer entry point owns the plane images of the host-planes path and
 * frees them with the decoder. */
struct llp_dec_backend
{
	llp_dmabuf_cache *cache;

	/* The release timeline every dma-buf decode signals and waits on, and
	 * the last value signalled. One for the decoder's life (LX-09). */
	pyrowave_sync_object done;
	uint64_t done_value;
};

void llp_backend_decoder_teardown(lunalux_codec_decoder dec)
{
	if (!dec->backend)
		return;

	llp_dmabuf_cache_destroy(dec->backend->cache);
	/* Idle by now: every decode waited for its own value to land. */
	if (dec->backend->done)
		pyrowave_sync_object_destroy(dec->backend->done);
	free(dec->backend);
	dec->backend = NULL;
}

/* Decode into the host's own dma-buf planes.
 *
 * Holds the device lock (`llp_device_use_begin`) for everything that touches
 * the shared device -- the import, the submission, the unbind -- and lets go
 * of it for the wait in between, which is on this decoder's own timeline. That
 * wait is where a 4K decode spends its milliseconds; held, it would queue
 * every other decoder in the process behind this one's GPU work (LX-10). */
static int32_t decode_to_dmabuf_locked(lunalux_codec_decoder dec,
                                       const lunalux_codec_frame *frame_out);

static int32_t decode_to_dmabuf(lunalux_codec_decoder dec, const lunalux_codec_frame *frame_out)
{
	llp_device_use_begin();
	const int32_t result = decode_to_dmabuf_locked(dec, frame_out);
	llp_device_use_end();
	return result;
}

static int32_t decode_to_dmabuf_locked(lunalux_codec_decoder dec,
                                       const lunalux_codec_frame *frame_out)
{
	if (!dec->backend)
	{
		dec->backend = calloc(1, sizeof(*dec->backend));
		if (!dec->backend)
		{
			llp_set_error(dec->error, "out of memory for the dma-buf import state");
			return LUNALUX_CODEC_ERR_NO_MEMORY;
		}
	}

	llp_dmabuf_binding binding;
	const int32_t bound = llp_dmabuf_bind(dec->device, &dec->backend->cache, frame_out,
	                                      &dec->geometry, true, &binding,
	                                      dec->error, LLP_ERR_SIZE);
	if (bound != LUNALUX_CODEC_OK)
		return bound;

	/* **The decode has to have happened when this returns.** The ABI says
	 * `decode_finish` produces the frame, and unlike the encode path -- where
	 * `compute_num_packets` waits before a single byte is taken -- nothing
	 * downstream of a GPU decode waits for anything. A host that read its own
	 * buffer straight after would be racing the decoder for the pixels it
	 * asked for. So the decode gets a release timeline and this blocks on it.
	 *
	 * **And a decode that cannot wait does not happen** (LX-09). This used to
	 * remember a failed arm in a static and carry on without the wait, which
	 * is what every decode on the-brain did (`llp_dmabuf_arm_completion` says
	 * why the arm failed): the host was handed its buffer
	 * with the previous frame still in it, no error, no diagnostic -- the
	 * Ruling 1 outcome. Refusing by name is the honest alternative. */
	if (!llp_dmabuf_arm_completion(dec->device, &binding, &dec->backend->done,
	                               &dec->backend->done_value, dec->error, LLP_ERR_SIZE))
	{
		pyrowave_sync_object unused = NULL;
		llp_dmabuf_unbind(&binding, &unused);
		if (unused)
			pyrowave_sync_object_destroy(unused);
		return LUNALUX_CODEC_ERR_BACKEND;
	}

	pyrowave_clear_last_log_message();
	const pyrowave_result r = pyrowave_decoder_decode_gpu_buffer(
		dec->pw, &binding.acquire, &binding.release, &binding.buffers);

	int32_t result = llp_from_pyrowave(dec->error, "decode (dma-buf)", r);

	/* The caller holds the lock exactly once (it is recursive, and nothing
	 * above `decode_to_dmabuf` takes it), so this lets the device go. */
	llp_device_use_end();
	const bool landed =
		result != LUNALUX_CODEC_OK || llp_dmabuf_await_completion(&binding, dec->error, LLP_ERR_SIZE);
	llp_device_use_begin();
	if (!landed)
		result = LUNALUX_CODEC_ERR_BACKEND;

	pyrowave_sync_object fence = NULL;
	llp_dmabuf_unbind(&binding, &fence);
	/* Safe immediately: the wait above means nothing is still pending on it. */
	if (fence)
		pyrowave_sync_object_destroy(fence);

	return result;
}

/* The documented zero fill, for a frame no packet arrived for.
 *
 * Metal writes zeros into the surfaces by hand. This backend cannot: it owns
 * no command buffer and an imported image is device memory it may not map. So
 * it decodes the empty decoder instead -- PyroWave treats every coefficient
 * it did not receive as zero, so a decode with nothing pushed produces
 * exactly the zero picture the ABI asks for, deterministically, and through
 * the same code path as every other decode. */
void llp_backend_zero_surfaces(lunalux_codec_decoder dec, const lunalux_codec_frame *frame)
{
	char saved[LLP_ERR_SIZE];
	memcpy(saved, dec->error, sizeof(saved));
	(void)decode_to_dmabuf(dec, frame);
	memcpy(dec->error, saved, sizeof(saved));
}

int32_t llp_backend_decode(lunalux_codec_decoder dec, const lunalux_codec_frame *frame_out,
                           bool to_surface)
{
	if (to_surface)
		return decode_to_dmabuf(dec, frame_out);

	llp_geometry frame_geometry;
	llp_geometry_of(&dec->config, frame_out->chroma, &frame_geometry);

	/* Ruling 1's write direction: the host may want 4:2:2 out of a 4:4:4
	 * codec, which is the exact inverse of the encode side's crossing. The
	 * decode has to land at the codec's own geometry first, so chroma goes
	 * into scratch and is taken down to every other column afterwards. Luma
	 * is never resampled and goes straight into the host's plane. */
	const bool converts = frame_out->chroma != dec->config.chroma;

	pyrowave_cpu_buffer cpu = {
		.width = (int)dec->config.width,
		.height = (int)dec->config.height,
	};

	const bool wide = dec->geometry.bytes_per_sample == 2;
	const bool is444 = dec->config.chroma == LUNALUX_CODEC_CHROMA_444;

	if (wide)
		cpu.format = is444 ? PYROWAVE_CPU_BUFFER_FORMAT_YUV444P16
		                   : PYROWAVE_CPU_BUFFER_FORMAT_YUV420P16;
	else
		cpu.format = is444 ? PYROWAVE_CPU_BUFFER_FORMAT_YUV444P
		                   : PYROWAVE_CPU_BUFFER_FORMAT_YUV420P;

	for (int i = 0; i < 3; i++)
	{
		if (!converts || i == 0)
		{
			/* The ABI describes a host plane as `height` rows of `strides[i]`
			 * bytes, which is exactly what upstream's copy-back writes. */
			cpu.data[i] = frame_out->planes[i];
			cpu.row_stride_in_bytes[i] = frame_out->strides[i];
			cpu.plane_size_in_bytes[i] =
				frame_out->strides[i] * (size_t)frame_geometry.height[i];
			continue;
		}

		const size_t stride =
			(size_t)dec->geometry.width[i] * (size_t)dec->geometry.bytes_per_sample;
		const size_t bytes = stride * (size_t)dec->geometry.height[i];
		if (!llp_dec_ensure_convert(dec, i, bytes))
			return LUNALUX_CODEC_ERR_NO_MEMORY;

		cpu.data[i] = dec->convert[i];
		cpu.row_stride_in_bytes[i] = stride;
		cpu.plane_size_in_bytes[i] = bytes;
	}

	/* Upstream's synchronous copy-back waits inside, so this one holds the
	 * device lock throughout; it is not the receive path at 4K. */
	pyrowave_clear_last_log_message();
	llp_device_use_begin();
	pyrowave_result r = pyrowave_decoder_decode_cpu_buffer_synchronous(dec->pw, &cpu);
	llp_device_use_end();
	if (r != PYROWAVE_SUCCESS)
	{
		/* The host's frame may have been partly written, or not written at
		 * all; either way it gets the documented fill rather than a torn
		 * picture (the ABI: regions no packet covered are deterministic). */
		llp_dec_write_zero_frame(dec, frame_out);
		return llp_from_pyrowave(dec->error, "decode", r);
	}

	if (converts)
	{
		for (int i = 1; i < 3; i++)
		{
			const size_t stride =
				(size_t)dec->geometry.width[i] * (size_t)dec->geometry.bytes_per_sample;
			llp_chroma_downsample_h2(frame_out->planes[i], frame_out->strides[i],
			                         dec->convert[i], stride,
			                         frame_geometry.width[i], frame_geometry.height[i],
			                         frame_geometry.bytes_per_sample);
		}
	}

	return LUNALUX_CODEC_OK;
}
