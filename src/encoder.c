/* The encoder instance: the ABI's two-call encode onto PyroWave.
 *
 * `encode_begin` does all the work — stage the input, encode, ask how many
 * packets the frame became, and packetize into one buffer this instance owns.
 * `encode_take` is then a bounds check and a memcpy. That split is deliberate
 * and it is the pacer's, not the codec's: ST 2110-21 shaping needs N at frame
 * start (ADR 0026 section 2), and `pyrowave_encoder_compute_num_packets`
 * answers before packetization, so the sender can build its grid and only
 * then start pulling bytes.
 *
 * Both backends share this file whole. The only thing the encode side does
 * that is not portable is the zero-copy path, and since ruling 10 there are
 * two of them: an `IOSurfaceRef` on Darwin (ruling 5) and a dma-buf on Linux
 * (ADR 0029). What is shared is everything a host can get wrong about either
 * -- the extent, the depth, and the refusal to cross chroma structures in a
 * surface, which is the same refusal for the same reason on both platforms.
 * What differs is the handful of lines that hand the planes over, and those
 * are compiled one platform at a time: the Darwin one below, the Linux one
 * in `src/vulkan/encode.c` behind `llp_backend_encode_dmabuf`.
 *
 * The instance struct lives in `src/internal.h` for that reason -- the
 * backend half has to see it. It moved there in C-11 and nothing about it
 * changed but the address.
 */

#include <stdlib.h>
#include <string.h>

#include "internal.h"

lunalux_codec_encoder llp_encoder_create(const lunalux_codec_config *config)
{
	char *create_error = llp_create_error_slot();
	create_error[0] = '\0';

	if (llp_validate_config(config, create_error, LLP_ERR_SIZE) != LUNALUX_CODEC_OK ||
	    llp_validate_encoder_extent(config, create_error, LLP_ERR_SIZE) != LUNALUX_CODEC_OK)
		return NULL;

	lunalux_codec_encoder enc = calloc(1, sizeof(*enc));
	if (!enc)
	{
		llp_set_error(create_error, "out of memory allocating the encoder");
		return NULL;
	}

	enc->config = *config;
	llp_geometry_of(config, config->chroma, &enc->geometry);
	enc->packet_boundary = llp_packet_boundary(config);
	enc->target_bytes = llp_target_bytes(config);

	enc->device = llp_device_acquire(create_error, LLP_ERR_SIZE);
	if (!enc->device)
	{
		free(enc);
		return NULL;
	}

	pyrowave_encoder_create_info info = {
		.device = llp_device_pw(enc->device),
		.width = config->width,
		.height = config->height,
		.chroma = llp_pw_chroma(config->chroma),
	};

	llp_device_use_begin();
	pyrowave_result r = pyrowave_encoder_create(&info, &enc->pw);
	llp_device_use_end();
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
		llp_device_use_begin();
		pyrowave_encoder_destroy(enc->pw);
		llp_device_use_end();
		llp_device_release(enc->device);
		free(enc);
		return NULL;
	}

	llp_timing_init(enc);

	if (!llp_handle_register(enc, LLP_KIND_ENCODER))
	{
		llp_set_error(create_error, "out of memory registering the encoder handle");
		free(enc->bitstream);
		llp_device_use_begin();
		pyrowave_encoder_destroy(enc->pw);
		llp_device_use_end();
		llp_device_release(enc->device);
		free(enc);
		return NULL;
	}

	return enc;
}

void llp_encoder_destroy(lunalux_codec_encoder encoder)
{
	/* NULL, a stranger's pointer, and a second destroy of one we already
	 * forgot all land here and do nothing. */
	if (!llp_handle_unregister(encoder, LLP_KIND_ENCODER))
		return;

	/* PyroWave first, and the order is load-bearing: upstream idles the GPU
	 * in `pyrowave_encoder_destroy`, and the backend half may be holding
	 * objects -- an imported image, an acquire semaphore -- that a pending
	 * submission still references. Idle, then free. */
	llp_device_use_begin();
	llp_timing_finish(encoder);
	pyrowave_encoder_destroy(encoder->pw);
	llp_backend_encoder_teardown(encoder);
	llp_device_use_end();

	llp_device_release(encoder->device);
	for (int i = 0; i < 3; i++)
		free(encoder->convert[i]);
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

/* Ensure `enc->convert[i]` holds at least `bytes`. */
static bool ensure_convert(lunalux_codec_encoder enc, int i, size_t bytes)
{
	if (enc->convert_bytes[i] >= bytes)
		return true;
	void *grown = realloc(enc->convert[i], bytes);
	if (!grown)
	{
		llp_set_error(enc->error, "out of memory for a %zu byte chroma conversion plane", bytes);
		return false;
	}
	enc->convert[i] = grown;
	enc->convert_bytes[i] = bytes;
	return true;
}

/* Check the geometry the host declared against what this frame claims.
 *
 * The frame carries its own extent since C-04, so a host that hands over a
 * frame of the wrong size is told which number disagrees rather than having
 * its pixels read at the configured stride. */
static int32_t check_extent(lunalux_codec_encoder enc, const lunalux_codec_frame *frame)
{
	if (frame->width != enc->config.width || frame->height != enc->config.height)
	{
		llp_set_error(enc->error, "frame is %ux%u, this encoder was configured %ux%u",
		              frame->width, frame->height, enc->config.width, enc->config.height);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}
	if (frame->depth != enc->config.depth)
	{
		llp_set_error(enc->error, "frame.depth %u is not the %u this encoder was configured "
		                          "with; a sample is a different width",
		              frame->depth, enc->config.depth);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}
	return LUNALUX_CODEC_OK;
}

/* Hand the frame to PyroWave in whichever shape the host brought it.
 *
 * **Ruling 1 lands here.** `frame->chroma` is what the bytes are, and it is
 * not necessarily `config.chroma`, which is what the bitstream carries. The
 * one crossing this plugin implements is 4:2:2 frames into a 4:4:4 codec,
 * and `src/chroma422.c` -- written and tested in C-03, unreachable until
 * the ABI could name 4:2:2 -- is what performs it.
 */
static int32_t submit_frame(lunalux_codec_encoder enc, const lunalux_codec_frame *frame)
{
	const pyrowave_rate_control rc = { .maximum_bitstream_size = enc->target_bytes };
	pyrowave_result r;
	char why[LLP_ERR_SIZE];

	int32_t bad = check_extent(enc, frame);
	if (bad != LUNALUX_CODEC_OK)
		return bad;

	if (!llp_chroma_compatible(enc->config.chroma, frame->chroma, why, sizeof(why)))
	{
		llp_set_error(enc->error, "%s", why);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	const bool converts = frame->chroma != enc->config.chroma;

#if LLP_HAVE_SURFACES
	if (frame->kind == LLP_SURFACE_FRAME_KIND)
	{
		/* The conversion is a pass over host memory, and a surface frame
		 * exists precisely so that no such pass happens (ADR 0025). Doing it
		 * here would mean mapping the surface, converting, and uploading --
		 * the staging copy C-01 priced at 1.5 ms/frame, reintroduced by the
		 * path built to avoid it. Refused by name instead: a host that wants
		 * zero-copy hands over surfaces in the chroma the codec is
		 * configured for. */
		if (converts)
		{
			llp_set_error(enc->error, "a %s frame in a platform surface cannot feed a codec "
			                          "configured %s: converting would need a staging copy, "
			                          "which is the cost the surface path exists to avoid. "
			                          "Hand over %s surfaces, or host planes",
			              llp_chroma_name(frame->chroma), llp_chroma_name(enc->config.chroma),
			              llp_chroma_name(enc->config.chroma));
			return LUNALUX_CODEC_ERR_UNSUPPORTED;
		}

#if LLP_HAVE_DMABUF
		/* Ruling 10's currency: one dma-buf descriptor per plane, imported
		 * into a `VkImage` PyroWave encodes straight out of. This is the
		 * 55 ms/frame of host staging C-11 measured the host-planes path
		 * paying at 4K (`research/c11-dmabuf.md` §1). */
		return llp_backend_encode_dmabuf(enc, frame);
#else
		/* Zero staging: PyroWave wraps the surfaces as textures itself, and
		 * the 10-bit patch picks R16Unorm off a 2-byte element size. This is
		 * the 1.5 ms/frame C-01 measured the host-planes path paying. */
		pyrowave_gpu_input input = {
			{ frame->surfaces[0], frame->surfaces[1], frame->surfaces[2] }
		};

		for (int i = 0; i < 3; i++)
		{
			if (!input.planes[i])
			{
				/* Ruling 5 made surfaces per-plane, and PyroWave's GPU entry
				 * point takes three. A host with one surface holding a packed
				 * frame has one to offer, and hears exactly that. */
				llp_set_error(enc->error, "frame.surfaces[%d] is null; this codec's GPU path "
				                          "takes one surface per plane (Y, Cb, Cr)", i);
				return LUNALUX_CODEC_ERR_NULL_ARG;
			}
		}

		r = pyrowave_encoder_encode_gpu_synchronous(enc->pw, &input, &rc);
		return llp_from_pyrowave(enc->error, "encode (IOSurface)", r);
#endif
	}
#endif

	if (frame->kind != LUNALUX_CODEC_FRAME_HOST_PLANES)
	{
		llp_set_error(enc->error, "frame.kind %u is not one this plugin declared", frame->kind);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	/* The frame's own plane geometry, which is what its strides describe. */
	llp_geometry frame_geometry;
	llp_geometry_of(&enc->config, frame->chroma, &frame_geometry);

	if (frame->plane_count != 3)
	{
		llp_set_error(enc->error, "frame declares %u planes; this codec is planar and needs "
		                          "3 (Y, Cb, Cr). A packed frame has to be unpacked before "
		                          "it reaches a codec",
		              frame->plane_count);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	pyrowave_cpu_buffer cpu = {
		.width = (int)enc->config.width,
		.height = (int)enc->config.height,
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

		const size_t minimum =
			(size_t)frame_geometry.width[i] * (size_t)frame_geometry.bytes_per_sample;
		if (frame->strides[i] < minimum)
		{
			llp_set_error(enc->error, "frame.strides[%d] is %zu, needs at least %zu "
			                          "for %d samples of %d bytes",
			              i, frame->strides[i], minimum,
			              frame_geometry.width[i], frame_geometry.bytes_per_sample);
			return LUNALUX_CODEC_ERR_SHORT_BUFFER;
		}

		/* Luma is never resampled, and chroma only when the structures
		 * differ -- which, by `llp_chroma_compatible`, means 4:2:2 in and
		 * 4:4:4 wanted. */
		if (!converts || i == 0)
		{
			cpu.data[i] = frame->planes[i];
			cpu.row_stride_in_bytes[i] = frame->strides[i];
			cpu.plane_size_in_bytes[i] = frame->strides[i] * (size_t)frame_geometry.height[i];
			continue;
		}

		const size_t stride =
			(size_t)enc->geometry.width[i] * (size_t)enc->geometry.bytes_per_sample;
		const size_t bytes = stride * (size_t)enc->geometry.height[i];
		if (!ensure_convert(enc, i, bytes))
			return LUNALUX_CODEC_ERR_NO_MEMORY;

		llp_chroma_upsample_h2(enc->convert[i], stride, frame->planes[i], frame->strides[i],
		                       frame_geometry.width[i], frame_geometry.height[i],
		                       frame_geometry.bytes_per_sample);

		cpu.data[i] = enc->convert[i];
		cpu.row_stride_in_bytes[i] = stride;
		cpu.plane_size_in_bytes[i] = bytes;
	}

	r = pyrowave_encoder_encode_cpu_synchronous(enc->pw, &cpu, &rc);
	return llp_from_pyrowave(enc->error, "encode (host planes)", r);
}

/* `llp_encode_begin` past its argument checks: everything that submits to,
 * waits on or reads back from the shared device, under its lock
 * (`llp_device_use_begin`). */
static int32_t begin_on_device(lunalux_codec_encoder encoder, const lunalux_codec_frame *frame)
{
	lunalux_codec_result staged = submit_frame(encoder, frame);
	if (staged != LUNALUX_CODEC_OK)
		return staged;

	/* The GPU wait, without the device lock (C-13). The frame is submitted;
	 * holding the lock while it runs would queue every other instance's
	 * submission -- on a box that re-sends and receives, every decode --
	 * behind this encode's GPU time. `llp_encode_begin` holds the lock exactly
	 * once (it is recursive, and nothing above it takes it), so this lets the
	 * device go, as the dma-buf decode does for its own wait. */
	llp_device_use_end();
	const int32_t waited = llp_backend_encode_wait(encoder);
	llp_device_use_begin();
	if (waited != LUNALUX_CODEC_OK)
		return waited;

	size_t count = 0;
	pyrowave_result r = pyrowave_encoder_compute_num_packets(encoder->pw,
	                                                        encoder->packet_boundary, &count);
	if (r != PYROWAVE_SUCCESS)
		return llp_from_pyrowave(encoder->error, "compute_num_packets", r);

	/* The packet count waited for the GPU, so the frame's times are in. */
	llp_timing_note_frame(encoder);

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

int32_t llp_encode_begin(lunalux_codec_encoder encoder, const lunalux_codec_frame *frame)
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

	llp_device_use_begin();
	const int32_t begun = begin_on_device(encoder, frame);
	llp_device_use_end();
	return begun;
}

int32_t llp_encode_take(lunalux_codec_encoder encoder, uint32_t index,
                        uint8_t *buf, size_t cap)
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

const char *llp_encoder_last_error(lunalux_codec_encoder encoder)
{
	if (!llp_handle_valid(encoder, LLP_KIND_ENCODER))
		return "not a live encoder handle";
	return encoder->error;
}
