/* The decoder instance: push packets, then produce a frame from whatever
 * arrived.
 *
 * Loss tolerance is the contract, not a mode. The host never promises
 * delivery or order, so `decode_finish` always produces a frame: PyroWave
 * treats a missing coded block's wavelet coefficients as zero, which reads as
 * extra blur in that block rather than a tear, and a frame nothing arrived for
 * is written as zeros here. Nothing in this file can wait for a packet.
 *
 * Everything here is the same on both platforms. The decode itself is not,
 * and lives behind `llp_backend_decode` (`src/metal/decode.m`,
 * `src/vulkan/decode.c`) -- see `src/backend.h` for where that line is and
 * why it is there.
 */

#include <stdlib.h>
#include <string.h>

#include "internal.h"

lunalux_codec_decoder llp_decoder_create(const lunalux_codec_config *config)
{
	char *why = llp_create_error_slot();
	why[0] = '\0';

	if (llp_validate_config(config, why, LLP_ERR_SIZE) != LUNALUX_CODEC_OK)
		return NULL;

	lunalux_codec_decoder dec = calloc(1, sizeof(*dec));
	if (!dec)
	{
		llp_set_error(why, "out of memory allocating the decoder");
		return NULL;
	}

	dec->config = *config;
	llp_geometry_of(config, config->chroma, &dec->geometry);

	dec->device = llp_device_acquire(why, LLP_ERR_SIZE);
	if (!dec->device)
	{
		free(dec);
		return NULL;
	}

	pyrowave_decoder_create_info info = {
		.device = llp_device_pw(dec->device),
		.width = config->width,
		.height = config->height,
		.chroma = llp_pw_chroma(config->chroma),
	};

	llp_device_use_begin();
	pyrowave_result r = pyrowave_decoder_create(&info, &dec->pw);
	llp_device_use_end();
	if (r != PYROWAVE_SUCCESS)
	{
		llp_from_pyrowave(why, "pyrowave_decoder_create", r);
		llp_device_release(dec->device);
		free(dec);
		return NULL;
	}

	if (!llp_handle_register(dec, LLP_KIND_DECODER))
	{
		llp_set_error(why, "out of memory registering the decoder handle");
		llp_device_use_begin();
		pyrowave_decoder_destroy(dec->pw);
		llp_device_use_end();
		llp_device_release(dec->device);
		free(dec);
		return NULL;
	}

	return dec;
}

void llp_decoder_destroy(lunalux_codec_decoder decoder)
{
	if (!llp_handle_unregister(decoder, LLP_KIND_DECODER))
		return;

	llp_device_use_begin();
	llp_backend_decoder_teardown(decoder);
	pyrowave_decoder_destroy(decoder->pw);
	llp_device_use_end();

	for (int i = 0; i < 3; i++)
		free(decoder->convert[i]);

	llp_device_release(decoder->device);
	free(decoder);
}

/* C-14: walk a packet's 32x32 blocks the way PyroWave's parser will, and refuse
 * the packet if one of them would hang that parser or send the GPU's dequant
 * reading past the block. Neither tree checks either (`pyrowave_decoder.cpp`
 * and the Metal `pyrowave_bitstream.cpp`, line for line the same):
 *
 *   - A block whose `payload_words` is below its own 8-byte header. PyroWave
 *     rejects it -- unless its `block_index` was already seen this frame, when
 *     it returns early, advances by `payload_words` x 4 = 0 bytes and spins
 *     forever. Sixteen bytes (two headers, one block index, the second with
 *     `payload_words` 0) hang the caller's thread.
 *   - A block whose code words claim more bit planes than its `payload_words`
 *     hold. `wavelet_dequant` sizes every read from the code words and never
 *     looks at `payload_words`, so it reads on into the next block, and past
 *     the frame's GPU buffer when the block is last (up to ~2.4 KB).
 *
 * The plane check reads only the code words, 3 bytes an 8x8 block. What it
 * leaves is the sign bits, whose count is the number of nonzero coefficients
 * and costs a pass over every plane byte to know: at most 128 bytes, plus the
 * one word and one byte the shader reads ahead. Upstream's to close; see
 * research/c14-upstream-report.md. Extended headers are PyroWave's to check. */
static bool llp_packet_well_formed(const uint8_t *buf, size_t len, char *why)
{
	size_t off = 0;
	while (len - off >= 8)
	{
		uint32_t w0;
		memcpy(&w0, buf + off, sizeof(w0));
		if (w0 >> 31)
		{
			off += 8;
			continue;
		}

		const uint32_t words = (w0 >> 16) & 0xfffu;
		const size_t bytes = (size_t)words * 4;
		if (words < 2)
		{
			llp_set_error(why, "a block at byte %zu declares %u payload words, fewer than its "
			                   "own 8-byte header", off, words);
			return false;
		}
		if (bytes > len - off)
		{
			llp_set_error(why, "a block at byte %zu declares %zu bytes, %zu are left", off,
			              bytes, len - off);
			return false;
		}

		const uint32_t ballot = w0 & 0xffffu;
		const size_t n = (size_t)__builtin_popcount(ballot);
		size_t need = 8 + 3 * n;
		for (size_t i = 0; i < n && need <= bytes; i++)
		{
			const uint8_t *cw = buf + off + 8 + 2 * i;
			const uint32_t code = (uint32_t)cw[0] | ((uint32_t)cw[1] << 8);
			const uint32_t q = buf[off + 8 + 2 * n + i] & 0xfu;
			for (int sub = 0; sub < 8; sub++)
				need += ((code >> (2 * sub)) & 3u) + q;
		}
		if (need > bytes)
		{
			llp_set_error(why, "a block at byte %zu codes at least %zu bytes of header and bit planes in "
			                   "%zu bytes", off, need, bytes);
			return false;
		}
		off += bytes;
	}
	return true;
}

int32_t llp_decode_packet(lunalux_codec_decoder decoder, const uint8_t *buf, size_t len)
{
	if (!llp_handle_valid(decoder, LLP_KIND_DECODER))
		return LUNALUX_CODEC_ERR_BAD_HANDLE;

	decoder->error[0] = '\0';

	if (!buf)
	{
		llp_set_error(decoder->error, "buf is null");
		return LUNALUX_CODEC_ERR_NULL_ARG;
	}

	if (len == 0)
	{
		llp_set_error(decoder->error, "packet length is 0");
		return LUNALUX_CODEC_ERR_CORRUPT_PACKET;
	}

	if (!llp_packet_well_formed(buf, len, decoder->error))
		return LUNALUX_CODEC_ERR_CORRUPT_PACKET;

	pyrowave_result r = pyrowave_decoder_push_packet(decoder->pw, buf, len);
	if (r != PYROWAVE_SUCCESS)
	{
		/* Not fatal, by contract: this packet is gone and the frame carries
		 * on without it, exactly as if it had been lost on the wire. */
		return llp_push_packet_result(decoder->error, r);
	}

	decoder->packets_pushed++;
	return LUNALUX_CODEC_OK;
}

bool llp_dec_ensure_convert(lunalux_codec_decoder dec, int i, size_t bytes)
{
	if (dec->convert_bytes[i] >= bytes)
		return true;
	void *grown = realloc(dec->convert[i], bytes);
	if (!grown)
	{
		llp_set_error(dec->error, "out of memory for a %zu byte chroma conversion plane", bytes);
		return false;
	}
	dec->convert[i] = grown;
	dec->convert_bytes[i] = bytes;
	return true;
}

/* The documented fill for a frame nothing arrived for: zeros, everywhere.
 * It is what PyroWave's own missing-coefficient handling converges to, so a
 * frame that lost every packet and a frame that lost all but the header look
 * the same rather than looking like two different bugs. */
void llp_dec_write_zero_frame(lunalux_codec_decoder dec, const lunalux_codec_frame *frame)
{
	llp_geometry frame_geometry;
	llp_geometry_of(&dec->config, frame->chroma, &frame_geometry);

#if LLP_HAVE_SURFACES
	if (frame->kind == LLP_SURFACE_FRAME_KIND)
	{
		llp_backend_zero_surfaces(dec, frame);
		return;
	}
#endif

	for (int i = 0; i < 3; i++)
	{
		if (!frame->planes[i])
			continue;
		unsigned char *plane = frame->planes[i];
		const size_t row =
			(size_t)frame_geometry.width[i] * (size_t)frame_geometry.bytes_per_sample;
		for (int y = 0; y < frame_geometry.height[i]; y++)
			memset(plane + (size_t)y * frame->strides[i], 0, row);
	}
}

int32_t llp_decode_finish(lunalux_codec_decoder decoder, lunalux_codec_frame *frame_out)
{
	if (!llp_handle_valid(decoder, LLP_KIND_DECODER))
		return LUNALUX_CODEC_ERR_BAD_HANDLE;

	decoder->error[0] = '\0';

	if (!frame_out)
	{
		llp_set_error(decoder->error, "frame_out is null");
		return LUNALUX_CODEC_ERR_NULL_ARG;
	}

	/* Ruling 5 on Darwin, ruling 10 on Linux: one of the two, never both, and
	 * `src/backend.h` is where the build says which. */
	const bool to_surface = LLP_HAVE_SURFACES &&
	                        frame_out->kind == LLP_SURFACE_FRAME_KIND;

	if (!to_surface && frame_out->kind != LUNALUX_CODEC_FRAME_HOST_PLANES)
	{
		llp_set_error(decoder->error, "frame_out.kind %u is not one this plugin declared",
		              frame_out->kind);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (frame_out->width != decoder->config.width || frame_out->height != decoder->config.height)
	{
		llp_set_error(decoder->error, "frame_out is %ux%u, this decoder produces %ux%u",
		              frame_out->width, frame_out->height,
		              decoder->config.width, decoder->config.height);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}
	if (frame_out->depth != decoder->config.depth)
	{
		llp_set_error(decoder->error, "frame_out.depth %u is not the %u this decoder produces",
		              frame_out->depth, decoder->config.depth);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	/* Ruling 1 in the write direction: the host is asking for bytes in a
	 * particular structure, and this codec produces what it was configured
	 * to produce. 4:2:2 out of a 4:4:4 codec is the one crossing, and it is
	 * the exact inverse of the encode side's. */
	char why[LLP_ERR_SIZE];
	if (!llp_chroma_compatible(decoder->config.chroma, frame_out->chroma, why, sizeof(why)))
	{
		llp_set_error(decoder->error, "%s", why);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (to_surface && frame_out->chroma != decoder->config.chroma)
	{
		llp_set_error(decoder->error, "a %s frame_out in a platform surface cannot take a "
		                              "%s decode: converting would need a staging copy, which "
		                              "is the cost the surface path exists to avoid",
		              llp_chroma_name(frame_out->chroma),
		              llp_chroma_name(decoder->config.chroma));
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (!to_surface)
	{
		llp_geometry frame_geometry;
		llp_geometry_of(&decoder->config, frame_out->chroma, &frame_geometry);

		if (frame_out->plane_count != 3)
		{
			llp_set_error(decoder->error, "frame_out declares %u planes; this codec is planar "
			                              "and writes 3 (Y, Cb, Cr)",
			              frame_out->plane_count);
			return LUNALUX_CODEC_ERR_UNSUPPORTED;
		}

		for (int i = 0; i < 3; i++)
		{
			if (!frame_out->planes[i])
			{
				llp_set_error(decoder->error, "frame_out.planes[%d] is null", i);
				return LUNALUX_CODEC_ERR_NULL_ARG;
			}
			const size_t minimum = (size_t)frame_geometry.width[i] *
			                       (size_t)frame_geometry.bytes_per_sample;
			if (frame_out->strides[i] < minimum)
			{
				llp_set_error(decoder->error, "frame_out.strides[%d] is %zu, needs at least %zu",
				              i, frame_out->strides[i], minimum);
				return LUNALUX_CODEC_ERR_SHORT_BUFFER;
			}
		}
	}

	if (decoder->packets_pushed == 0)
	{
		llp_dec_write_zero_frame(decoder, frame_out);
		llp_device_use_begin();
		pyrowave_decoder_clear(decoder->pw);
		llp_device_use_end();
		llp_set_error(decoder->error, "no packets arrived for this frame; wrote the zero fill");
		return LUNALUX_CODEC_OK;
	}

	/* The backend takes the device lock itself: the dma-buf path lets go of
	 * it while it waits for the GPU (`llp_device_use_begin`). */
	int32_t result = llp_backend_decode(decoder, frame_out, to_surface);

	decoder->packets_pushed = 0;
	llp_device_use_begin();
	pyrowave_decoder_clear(decoder->pw);
	llp_device_use_end();
	return result;
}

const char *llp_decoder_last_error(lunalux_codec_decoder decoder)
{
	if (!llp_handle_valid(decoder, LLP_KIND_DECODER))
		return "not a live decoder handle";
	return decoder->error;
}
