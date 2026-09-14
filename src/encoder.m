/* The encoder instance: the ABI's two-call encode onto PyroWave's Metal port.
 *
 * `encode_begin` does all the work — stage the input, encode, ask how many
 * packets the frame became, and packetize into one buffer this instance owns.
 * `encode_take` is then a bounds check and a memcpy. That split is deliberate
 * and it is the pacer's, not the codec's: ST 2110-21 shaping needs N at frame
 * start (ADR 0026 section 2), and `pyrowave_encoder_compute_num_packets`
 * answers before packetization, so the sender can build its grid and only
 * then start pulling bytes.
 */

#import <Foundation/Foundation.h>

#include <stdlib.h>
#include <string.h>

#include "internal.h"

struct lunalux_codec_encoder_opaque
{
	lunalux_codec_config config;
	llp_geometry geometry;
	llp_device *device;
	pyrowave_encoder pw;

	size_t packet_boundary;
	size_t target_bytes;

	/* One frame's packets live here between begin and take. */
	void *bitstream;
	size_t bitstream_capacity;
	pyrowave_packet *packets;
	size_t packets_capacity;
	size_t packet_count;
	bool have_frame;

	char error[LLP_ERR_SIZE];
};

__attribute__((visibility("default")))
lunalux_codec_encoder lunalux_codec_encoder_create(const lunalux_codec_config *config)
{
	char *create_error = llp_create_error_slot();
	create_error[0] = '\0';

	if (llp_validate_config(config, create_error, LLP_ERR_SIZE) != LUNALUX_CODEC_OK)
		return NULL;

	lunalux_codec_encoder enc = calloc(1, sizeof(*enc));
	if (!enc)
	{
		llp_set_error(create_error, "out of memory allocating the encoder");
		return NULL;
	}

	enc->config = *config;
	llp_geometry_of(config, &enc->geometry);
	enc->packet_boundary = llp_packet_boundary();
	enc->target_bytes = llp_target_bytes(config);

	enc->device = llp_device_acquire(create_error, LLP_ERR_SIZE);
	if (!enc->device)
	{
		free(enc);
		return NULL;
	}

	pyrowave_encoder_create_info info = {
		.device = enc->device->pw,
		.width = config->width,
		.height = config->height,
		.chroma = llp_pw_chroma(config->chroma),
	};

	pyrowave_result r = pyrowave_encoder_create(&info, &enc->pw);
	if (r != PYROWAVE_SUCCESS)
	{
		llp_from_pyrowave(create_error, "pyrowave_encoder_create", r);
		llp_device_release(enc->device);
		free(enc);
		return NULL;
	}

	/* The packetized bitstream carries per-packet headers on top of the rate
	 * control ceiling, and rate control is a ceiling on the coefficients, not
	 * on the container. C-01's harness sized this at 4x the target plus a
	 * megabyte and never overran it across a full sweep; the same sizing is
	 * used here rather than a tighter guess nobody has measured. */
	enc->bitstream_capacity = enc->target_bytes * 4 + (1u << 20);
	enc->bitstream = malloc(enc->bitstream_capacity);
	if (!enc->bitstream)
	{
		llp_set_error(create_error, "out of memory allocating a %zu byte bitstream buffer",
		              enc->bitstream_capacity);
		pyrowave_encoder_destroy(enc->pw);
		llp_device_release(enc->device);
		free(enc);
		return NULL;
	}

	if (!llp_handle_register(enc, LLP_KIND_ENCODER))
	{
		llp_set_error(create_error, "out of memory registering the encoder handle");
		free(enc->bitstream);
		pyrowave_encoder_destroy(enc->pw);
		llp_device_release(enc->device);
		free(enc);
		return NULL;
	}

	return enc;
}

__attribute__((visibility("default")))
void lunalux_codec_encoder_destroy(lunalux_codec_encoder encoder)
{
	/* NULL, a stranger's pointer, and a second destroy of one we already
	 * forgot all land here and do nothing. */
	if (!llp_handle_unregister(encoder, LLP_KIND_ENCODER))
		return;

	pyrowave_encoder_destroy(encoder->pw);
	llp_device_release(encoder->device);
	free(encoder->bitstream);
	free(encoder->packets);
	free(encoder);
}

/* Grow the packet table to hold `wanted` entries. */
static bool ensure_packets(lunalux_codec_encoder enc, size_t wanted)
{
	if (enc->packets_capacity >= wanted)
		return true;

	size_t next = enc->packets_capacity ? enc->packets_capacity : 256;
	while (next < wanted)
		next *= 2;

	pyrowave_packet *grown = realloc(enc->packets, next * sizeof(*grown));
	if (!grown)
		return false;

	enc->packets = grown;
	enc->packets_capacity = next;
	return true;
}

/* Hand the frame to PyroWave in whichever shape the host brought it. */
static lunalux_codec_result submit_frame(lunalux_codec_encoder enc,
                                         const lunalux_codec_frame *frame)
{
	const pyrowave_rate_control rc = { .maximum_bitstream_size = enc->target_bytes };
	pyrowave_result r;

	if (frame->surface_kind == LUNALUX_CODEC_SURFACE_IOSURFACE)
	{
		/* Zero staging: PyroWave wraps the surfaces as textures itself, and
		 * the 10-bit patch picks R16Unorm off a 2-byte element size. This is
		 * the 1.5 ms/frame C-01 measured the host-planes path paying. */
		pyrowave_gpu_input input = {
			{ frame->surfaces[0], frame->surfaces[1], frame->surfaces[2] }
		};

		if (!input.planes[0])
		{
			llp_set_error(enc->error, "frame.surfaces[0] is null");
			return LUNALUX_CODEC_ERR_NULL_ARG;
		}

		r = pyrowave_encoder_encode_gpu_synchronous(enc->pw, &input, &rc);
		return llp_from_pyrowave(enc->error, "encode (IOSurface)", r);
	}

	if (frame->surface_kind != LUNALUX_CODEC_SURFACE_NONE)
	{
		llp_set_error(enc->error, "frame.surface_kind %d is not one this plugin declared",
		              (int)frame->surface_kind);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	pyrowave_cpu_buffer cpu = {
		.width = enc->config.width,
		.height = enc->config.height,
	};

	const bool wide = enc->geometry.bytes_per_sample == 2;
	const bool is444 = enc->config.chroma == LUNALUX_CODEC_CHROMA_444;

	if (wide)
		cpu.format = is444 ? PYROWAVE_CPU_BUFFER_FORMAT_YUV444P16
		                   : PYROWAVE_CPU_BUFFER_FORMAT_YUV420P16;
	else
		cpu.format = is444 ? PYROWAVE_CPU_BUFFER_FORMAT_YUV444P
		                   : PYROWAVE_CPU_BUFFER_FORMAT_YUV420P;

	for (int i = 0; i < 3; i++)
	{
		if (!frame->planes[i])
		{
			llp_set_error(enc->error, "frame.planes[%d] is null", i);
			return LUNALUX_CODEC_ERR_NULL_ARG;
		}

		const size_t minimum = (size_t)enc->geometry.width[i] * (size_t)enc->geometry.bytes_per_sample;
		if (frame->strides[i] < minimum)
		{
			llp_set_error(enc->error, "frame.strides[%d] is %zu, needs at least %zu "
			                          "for %d samples of %d bytes",
			              i, frame->strides[i], minimum,
			              enc->geometry.width[i], enc->geometry.bytes_per_sample);
			return LUNALUX_CODEC_ERR_SHORT_BUFFER;
		}

		cpu.data[i] = frame->planes[i];
		cpu.row_stride_in_bytes[i] = frame->strides[i];
		cpu.plane_size_in_bytes[i] = frame->strides[i] * (size_t)enc->geometry.height[i];
	}

	r = pyrowave_encoder_encode_cpu_synchronous(enc->pw, &cpu, &rc);
	return llp_from_pyrowave(enc->error, "encode (host planes)", r);
}

__attribute__((visibility("default")))
int32_t lunalux_codec_encode_begin(lunalux_codec_encoder encoder,
                                   const lunalux_codec_frame *frame)
{
	if (!llp_handle_valid(encoder, LLP_KIND_ENCODER))
		return LUNALUX_CODEC_ERR_BAD_HANDLE;

	encoder->error[0] = '\0';
	encoder->have_frame = false;
	encoder->packet_count = 0;

	if (!frame)
	{
		llp_set_error(encoder->error, "frame is null");
		return LUNALUX_CODEC_ERR_NULL_ARG;
	}

	lunalux_codec_result staged = submit_frame(encoder, frame);
	if (staged != LUNALUX_CODEC_OK)
		return staged;

	size_t count = 0;
	pyrowave_result r = pyrowave_encoder_compute_num_packets(encoder->pw,
	                                                        encoder->packet_boundary, &count);
	if (r != PYROWAVE_SUCCESS)
		return llp_from_pyrowave(encoder->error, "compute_num_packets", r);

	if (!ensure_packets(encoder, count))
	{
		llp_set_error(encoder->error, "out of memory for %zu packet descriptors", count);
		return LUNALUX_CODEC_ERR_NO_MEMORY;
	}

	size_t written = 0;
	r = pyrowave_encoder_packetize(encoder->pw, encoder->packets, encoder->packet_boundary,
	                               &written, encoder->bitstream, encoder->bitstream_capacity);
	if (r != PYROWAVE_SUCCESS)
		return llp_from_pyrowave(encoder->error, "packetize", r);

	encoder->packet_count = written;
	encoder->have_frame = true;

	/* `count` is the ceiling packetize was sized against; `written` is what it
	 * actually produced, and that is what the host must pace and take. */
	return (int32_t)written;
}

__attribute__((visibility("default")))
int32_t lunalux_codec_encode_take(lunalux_codec_encoder encoder, uint32_t index,
                                  void *buf, size_t cap)
{
	if (!llp_handle_valid(encoder, LLP_KIND_ENCODER))
		return LUNALUX_CODEC_ERR_BAD_HANDLE;

	encoder->error[0] = '\0';

	if (!encoder->have_frame)
	{
		llp_set_error(encoder->error, "encode_take with no frame: call encode_begin first");
		return LUNALUX_CODEC_ERR_SEQUENCE;
	}

	if (index >= encoder->packet_count)
	{
		llp_set_error(encoder->error, "packet index %u is past the %zu this frame has",
		              index, encoder->packet_count);
		return LUNALUX_CODEC_ERR_RANGE;
	}

	const pyrowave_packet *packet = &encoder->packets[index];

	if (!buf)
	{
		llp_set_error(encoder->error, "buf is null");
		return LUNALUX_CODEC_ERR_NULL_ARG;
	}

	if (cap < packet->size)
	{
		/* Named, with both numbers, because "wrong-size buffers fail by name"
		 * is the discipline (rule 3) and because an oversized coded block is
		 * the expected reason a host's MTU-sized buffer is too small --
		 * C-01 measured 1592 bytes against a 1200-byte request. */
		llp_set_error(encoder->error, "packet %u is %zu bytes, buffer has %zu",
		              index, packet->size, cap);
		return LUNALUX_CODEC_ERR_SHORT_BUFFER;
	}

	memcpy(buf, (const unsigned char *)encoder->bitstream + packet->offset, packet->size);
	return (int32_t)packet->size;
}

__attribute__((visibility("default")))
const char *lunalux_codec_encoder_last_error(lunalux_codec_encoder encoder)
{
	if (!llp_handle_valid(encoder, LLP_KIND_ENCODER))
		return "not a live encoder handle";
	return encoder->error;
}
