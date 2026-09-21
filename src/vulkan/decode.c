/* The Vulkan half of `decode_finish`.
 *
 * `src/decoder.c` has already decided that the call is legal, that the frame
 * is the shape this decoder produces, and that at least one packet arrived.
 * What is left is putting pixels in the host's planes.
 *
 * **There is no surface path here and that is not an omission.** Ruling 5
 * numbered `LUNALUX_CODEC_FRAME_IOSURFACE` 1 and left the next platform the
 * next number; Linux has not taken one, so `describe` does not claim
 * CAP_SURFACE (see `src/describe.c`) and `to_surface` can only ever be
 * false. A frame arriving here in host planes is the only frame there is.
 *
 * So the decode goes through `pyrowave_decoder_decode_cpu_buffer_synchronous`,
 * which is upstream's own image-allocate, decode, copy-back. Two things
 * follow and both are worth knowing:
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

#include "internal.h"
#include "vulkan_device.h"

void llp_backend_decoder_teardown(lunalux_codec_decoder dec)
{
	/* Nothing to tear down: upstream's CPU-buffer entry point owns the plane
	 * images and frees them with the decoder. The hook exists because the
	 * Metal backend has a texture cache that does not. */
	(void)dec;
}

int32_t llp_backend_decode(lunalux_codec_decoder dec, const lunalux_codec_frame *frame_out,
                           bool to_surface)
{
	(void)to_surface; /* always false: no surface kind exists on this platform */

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

	pyrowave_clear_last_log_message();
	pyrowave_result r = pyrowave_decoder_decode_cpu_buffer_synchronous(dec->pw, &cpu);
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
