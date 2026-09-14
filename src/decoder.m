/* The decoder instance: push packets, then produce a frame from whatever
 * arrived.
 *
 * Loss tolerance is the contract, not a mode. The host never promises
 * delivery or order, so `decode_finish` always produces a frame: PyroWave
 * treats a missing coded block's wavelet coefficients as zero, which reads as
 * extra blur in that block rather than a tear, and a frame nothing arrived for
 * is written as zeros here. Nothing in this file can wait for a packet.
 */

#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

#include <stdlib.h>
#include <string.h>

#include "internal.h"

struct lunalux_codec_decoder_opaque
{
	lunalux_codec_config config;
	llp_geometry geometry;
	llp_device *device;
	pyrowave_decoder pw;

	/* Retained id<MTLTexture>, created lazily: only the host-planes path
	 * needs them, and a decoder that only ever writes into the host's own
	 * IOSurfaces never allocates them at all. */
	void *staging[3];

	size_t packets_pushed;
	char error[LLP_ERR_SIZE];
};

static MTLPixelFormat plane_format(const llp_geometry *geometry)
{
	/* R16Unorm normalizes over the full 16-bit range, which is exactly the
	 * sample layout this ABI documents for 10-bit. Nothing is scaled here. */
	return geometry->bytes_per_sample == 2 ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm;
}

__attribute__((visibility("default")))
lunalux_codec_decoder lunalux_codec_decoder_create(const lunalux_codec_config *config)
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
	llp_geometry_of(config, &dec->geometry);

	dec->device = llp_device_acquire(why, LLP_ERR_SIZE);
	if (!dec->device)
	{
		free(dec);
		return NULL;
	}

	pyrowave_decoder_create_info info = {
		.device = dec->device->pw,
		.width = config->width,
		.height = config->height,
		.chroma = llp_pw_chroma(config->chroma),
	};

	pyrowave_result r = pyrowave_decoder_create(&info, &dec->pw);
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
		pyrowave_decoder_destroy(dec->pw);
		llp_device_release(dec->device);
		free(dec);
		return NULL;
	}

	return dec;
}

__attribute__((visibility("default")))
void lunalux_codec_decoder_destroy(lunalux_codec_decoder decoder)
{
	if (!llp_handle_unregister(decoder, LLP_KIND_DECODER))
		return;

	for (int i = 0; i < 3; i++)
		if (decoder->staging[i])
			CFBridgingRelease(decoder->staging[i]);

	pyrowave_decoder_destroy(decoder->pw);
	llp_device_release(decoder->device);
	free(decoder);
}

__attribute__((visibility("default")))
lunalux_codec_result lunalux_codec_decode_packet(lunalux_codec_decoder decoder,
                                                 const void *buf, size_t len)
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

	pyrowave_result r = pyrowave_decoder_push_packet(decoder->pw, buf, len);
	if (r != PYROWAVE_SUCCESS)
	{
		/* Not fatal, by contract: this packet is gone and the frame carries
		 * on without it, exactly as if it had been lost on the wire. */
		return llp_from_pyrowave(decoder->error, "push_packet", r);
	}

	decoder->packets_pushed++;
	return LUNALUX_CODEC_OK;
}

/* Lazily create the shared-storage textures the host-planes path reads back
 * from. Returns false with `error` set. */
static bool ensure_staging(lunalux_codec_decoder dec)
{
	if (dec->staging[0])
		return true;

	id<MTLDevice> mtl = (__bridge id<MTLDevice>)dec->device->mtl;

	for (int i = 0; i < 3; i++)
	{
		MTLTextureDescriptor *d = [MTLTextureDescriptor new];
		d.textureType = MTLTextureType2D;
		d.pixelFormat = plane_format(&dec->geometry);
		d.width = (NSUInteger)dec->geometry.width[i];
		d.height = (NSUInteger)dec->geometry.height[i];
		d.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
		d.storageMode = MTLStorageModeShared;

		id<MTLTexture> tex = [mtl newTextureWithDescriptor:d];
		if (!tex)
		{
			llp_set_error(dec->error, "could not allocate a %dx%d decode plane",
			              dec->geometry.width[i], dec->geometry.height[i]);
			return false;
		}
		dec->staging[i] = (void *)CFBridgingRetain(tex);
	}

	return true;
}

/* Wrap the host's IOSurfaces as writable textures for one decode. */
static bool wrap_output_surfaces(lunalux_codec_decoder dec, const lunalux_codec_frame *frame,
                                 id<MTLTexture> __strong out[3])
{
	id<MTLDevice> mtl = (__bridge id<MTLDevice>)dec->device->mtl;

	for (int i = 0; i < 3; i++)
	{
		IOSurfaceRef surface = (IOSurfaceRef)frame->surfaces[i];
		if (!surface)
		{
			llp_set_error(dec->error, "frame.surfaces[%d] is null; the decode output "
			                          "needs one surface per plane", i);
			return false;
		}

		const int want_w = dec->geometry.width[i];
		const int want_h = dec->geometry.height[i];
		const int got_w = (int)IOSurfaceGetWidth(surface);
		const int got_h = (int)IOSurfaceGetHeight(surface);
		if (got_w != want_w || got_h != want_h)
		{
			llp_set_error(dec->error, "frame.surfaces[%d] is %dx%d, this decoder writes %dx%d",
			              i, got_w, got_h, want_w, want_h);
			return false;
		}

		const int got_bytes = (int)IOSurfaceGetBytesPerElement(surface);
		if (got_bytes != dec->geometry.bytes_per_sample)
		{
			llp_set_error(dec->error, "frame.surfaces[%d] has %d byte elements, "
			                          "this decoder writes %d-bit samples in %d",
			              i, got_bytes, dec->config.bit_depth, dec->geometry.bytes_per_sample);
			return false;
		}

		MTLTextureDescriptor *d = [MTLTextureDescriptor new];
		d.textureType = MTLTextureType2D;
		d.pixelFormat = plane_format(&dec->geometry);
		d.width = (NSUInteger)want_w;
		d.height = (NSUInteger)want_h;
		d.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
		d.storageMode = MTLStorageModeShared;

		out[i] = [mtl newTextureWithDescriptor:d iosurface:surface plane:0];
		if (!out[i])
		{
			llp_set_error(dec->error, "could not wrap frame.surfaces[%d] as a texture", i);
			return false;
		}
	}

	return true;
}

/* The documented fill for a frame nothing arrived for: zeros, everywhere.
 * It is what PyroWave's own missing-coefficient handling converges to, so a
 * frame that lost every packet and a frame that lost all but the header look
 * the same rather than looking like two different bugs. */
static void write_zero_frame(lunalux_codec_decoder dec, const lunalux_codec_frame *frame)
{
	if (frame->surface_kind == LUNALUX_CODEC_SURFACE_IOSURFACE)
	{
		for (int i = 0; i < 3; i++)
		{
			IOSurfaceRef surface = (IOSurfaceRef)frame->surfaces[i];
			if (!surface)
				continue;
			IOSurfaceLock(surface, 0, NULL);
			memset(IOSurfaceGetBaseAddress(surface), 0,
			       IOSurfaceGetBytesPerRow(surface) * IOSurfaceGetHeight(surface));
			IOSurfaceUnlock(surface, 0, NULL);
		}
		return;
	}

	for (int i = 0; i < 3; i++)
	{
		if (!frame->planes[i])
			continue;
		unsigned char *plane = frame->planes[i];
		const size_t row = (size_t)dec->geometry.width[i] * (size_t)dec->geometry.bytes_per_sample;
		for (int y = 0; y < dec->geometry.height[i]; y++)
			memset(plane + (size_t)y * frame->strides[i], 0, row);
	}
}


/* The GPU half of `decode_finish`, in its own function so the failure paths
 * are early returns rather than jumps past a live Metal object. */
static lunalux_codec_result run_decode(lunalux_codec_decoder dec,
                                       const lunalux_codec_frame *frame_out,
                                       bool to_surface)
{
	id<MTLTexture> planes[3] = { nil, nil, nil };

	if (to_surface)
	{
		if (!wrap_output_surfaces(dec, frame_out, planes))
			return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}
	else
	{
		if (!ensure_staging(dec))
			return LUNALUX_CODEC_ERR_NO_MEMORY;
		for (int i = 0; i < 3; i++)
			planes[i] = (__bridge id<MTLTexture>)dec->staging[i];
	}

	pyrowave_gpu_buffers buffers = {
		{ (__bridge void *)planes[0], (__bridge void *)planes[1], (__bridge void *)planes[2] }
	};

	id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)dec->device->queue;
	id<MTLCommandBuffer> cb = [queue commandBuffer];

	pyrowave_result r = pyrowave_decoder_decode_gpu_buffer(dec->pw, (__bridge void *)cb, &buffers);
	if (r != PYROWAVE_SUCCESS)
	{
		/* Nothing was committed, so the host's frame is untouched; give it the
		 * documented fill rather than whatever it had lying there. */
		write_zero_frame(dec, frame_out);
		return llp_from_pyrowave(dec->error, "decode", r);
	}

	[cb commit];
	/* The host owns every thread -- no callback crosses this boundary -- so
	 * this blocks until the GPU is done rather than handing back a completion
	 * handler the host would have to service. */
	[cb waitUntilCompleted];

	if (!to_surface)
	{
		for (int i = 0; i < 3; i++)
		{
			[planes[i] getBytes:frame_out->planes[i]
			        bytesPerRow:frame_out->strides[i]
			         fromRegion:MTLRegionMake2D(0, 0,
			                                    (NSUInteger)dec->geometry.width[i],
			                                    (NSUInteger)dec->geometry.height[i])
			        mipmapLevel:0];
		}
	}

	return LUNALUX_CODEC_OK;
}

__attribute__((visibility("default")))
lunalux_codec_result lunalux_codec_decode_finish(lunalux_codec_decoder decoder,
                                                 const lunalux_codec_frame *frame_out)
{
	if (!llp_handle_valid(decoder, LLP_KIND_DECODER))
		return LUNALUX_CODEC_ERR_BAD_HANDLE;

	decoder->error[0] = '\0';

	if (!frame_out)
	{
		llp_set_error(decoder->error, "frame_out is null");
		return LUNALUX_CODEC_ERR_NULL_ARG;
	}

	const bool to_surface = frame_out->surface_kind == LUNALUX_CODEC_SURFACE_IOSURFACE;

	if (!to_surface && frame_out->surface_kind != LUNALUX_CODEC_SURFACE_NONE)
	{
		llp_set_error(decoder->error, "frame_out.surface_kind %d is not one this plugin declared",
		              (int)frame_out->surface_kind);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (!to_surface)
	{
		for (int i = 0; i < 3; i++)
		{
			if (!frame_out->planes[i])
			{
				llp_set_error(decoder->error, "frame_out.planes[%d] is null", i);
				return LUNALUX_CODEC_ERR_NULL_ARG;
			}
			const size_t minimum = (size_t)decoder->geometry.width[i] *
			                       (size_t)decoder->geometry.bytes_per_sample;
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
		write_zero_frame(decoder, frame_out);
		pyrowave_decoder_clear(decoder->pw);
		llp_set_error(decoder->error, "no packets arrived for this frame; wrote the zero fill");
		return LUNALUX_CODEC_OK;
	}

	lunalux_codec_result result;
	@autoreleasepool {
		result = run_decode(decoder, frame_out, to_surface);
	}

	decoder->packets_pushed = 0;
	pyrowave_decoder_clear(decoder->pw);
	return result;
}

__attribute__((visibility("default")))
const char *lunalux_codec_decoder_last_error(lunalux_codec_decoder decoder)
{
	if (!llp_handle_valid(decoder, LLP_KIND_DECODER))
		return "not a live decoder handle";
	return decoder->error;
}
