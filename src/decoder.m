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

/* Wrapped output surfaces, kept between frames.
 *
 * **The decode texture cache, authorized in C-03's review.** C-03 measured
 * decode at 1.39 ms against C-01's 0.98-1.07 and named the difference: it
 * wrapped the host's three output IOSurfaces as MTLTextures on every single
 * `decode_finish`, where C-01's harness allocated its textures once.
 *
 * Keyed on **surface identity** -- the IOSurfaceRef pointers themselves --
 * because that is the only thing the ABI lets a plugin key on. A host
 * recycling a frame pool hands back the same handful of surfaces frame
 * after frame, so a small cache hits essentially always; a host that hands
 * over a fresh surface every frame gets the old behaviour and no worse.
 *
 * Four entries because a frame pool of three or four buffers is what this
 * engine's receive path uses; a miss costs one wrap, which is what every
 * frame used to cost. The textures are retained, so a cached entry keeps
 * its surface's texture alive -- but NOT the surface: the ABI lends a
 * surface for the duration of a call, and `CFRetain`ing it here would be
 * holding host memory the host believes it owns. Identity is compared as a
 * pointer value and the wrapped texture is validated against the surface's
 * own geometry on every use, so a recycled address cannot silently pass for
 * a surface that no longer exists at the wrong size. */
#define LLP_SURFACE_CACHE 4

typedef struct llp_wrapped
{
	/* The IOSurfaceRefs this entry was built for. Compared, never
	 * dereferenced, and never retained. */
	const void *key[3];
	/* Retained id<MTLTexture>, one per plane. */
	void *texture[3];
	/* What the surfaces measured when this entry was built. */
	int width[3];
	int height[3];
} llp_wrapped;

struct lunalux_codec_decoder_opaque
{
	lunalux_codec_config config;
	/* The geometry PyroWave is configured for — `config.chroma`'s. */
	llp_geometry geometry;
	llp_device *device;
	pyrowave_decoder pw;

	/* Retained id<MTLTexture>, created lazily: only the host-planes path
	 * needs them, and a decoder that only ever writes into the host's own
	 * IOSurfaces never allocates them at all. */
	void *staging[3];

	/* Planar scratch for a frame_out whose chroma is not the codec's — a
	 * 4:4:4 decode being written into a 4:2:2 frame (ruling 1). */
	void *convert[3];
	size_t convert_bytes[3];

	llp_wrapped cache[LLP_SURFACE_CACHE];
	int cache_next;

	size_t packets_pushed;
	char error[LLP_ERR_SIZE];
};

static MTLPixelFormat plane_format(const llp_geometry *geometry)
{
	/* R16Unorm normalizes over the full 16-bit range, which is exactly the
	 * sample layout this ABI documents for 10-bit. Nothing is scaled here. */
	return geometry->bytes_per_sample == 2 ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm;
}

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

void llp_decoder_destroy(lunalux_codec_decoder decoder)
{
	if (!llp_handle_unregister(decoder, LLP_KIND_DECODER))
		return;

	for (int i = 0; i < 3; i++)
	{
		if (decoder->staging[i])
			CFBridgingRelease(decoder->staging[i]);
		free(decoder->convert[i]);
	}

	for (int e = 0; e < LLP_SURFACE_CACHE; e++)
		for (int i = 0; i < 3; i++)
			if (decoder->cache[e].texture[i])
				CFBridgingRelease(decoder->cache[e].texture[i]);

	pyrowave_decoder_destroy(decoder->pw);
	llp_device_release(decoder->device);
	free(decoder);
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

/* Ensure `dec->convert[i]` holds at least `bytes`. */
static bool ensure_convert(lunalux_codec_decoder dec, int i, size_t bytes)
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

/* Build one plane's texture over `surface`, checking it is the shape this
 * decoder writes. Returns nil with `error` set. */
static id<MTLTexture> wrap_plane(lunalux_codec_decoder dec, IOSurfaceRef surface, int i)
{
	id<MTLDevice> mtl = (__bridge id<MTLDevice>)dec->device->mtl;

	const int want_w = dec->geometry.width[i];
	const int want_h = dec->geometry.height[i];
	const int got_w = (int)IOSurfaceGetWidth(surface);
	const int got_h = (int)IOSurfaceGetHeight(surface);
	if (got_w != want_w || got_h != want_h)
	{
		llp_set_error(dec->error, "frame.surfaces[%d] is %dx%d, this decoder writes %dx%d",
		              i, got_w, got_h, want_w, want_h);
		return nil;
	}

	const int got_bytes = (int)IOSurfaceGetBytesPerElement(surface);
	if (got_bytes != dec->geometry.bytes_per_sample)
	{
		llp_set_error(dec->error, "frame.surfaces[%d] has %d byte elements, "
		                          "this decoder writes samples of %d",
		              i, got_bytes, dec->geometry.bytes_per_sample);
		return nil;
	}

	MTLTextureDescriptor *d = [MTLTextureDescriptor new];
	d.textureType = MTLTextureType2D;
	d.pixelFormat = plane_format(&dec->geometry);
	d.width = (NSUInteger)want_w;
	d.height = (NSUInteger)want_h;
	d.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
	d.storageMode = MTLStorageModeShared;

	id<MTLTexture> tex = [mtl newTextureWithDescriptor:d iosurface:surface plane:0];
	if (!tex)
		llp_set_error(dec->error, "could not wrap frame.surfaces[%d] as a texture", i);
	return tex;
}

/* Wrap the host's IOSurfaces as writable textures for one decode, reusing
 * the wrap when the same surfaces come back.
 *
 * The cache is the authorized optimisation from C-03's review: wrapping
 * three surfaces per frame was the whole of the ~0.3-0.4 ms/frame decode
 * sat above C-01's number. See `llp_wrapped` for why identity is the key
 * and why the surfaces themselves are not retained. */
static bool wrap_output_surfaces(lunalux_codec_decoder dec, const lunalux_codec_frame *frame,
                                 id<MTLTexture> __strong out[3])
{
	for (int i = 0; i < 3; i++)
	{
		if (!frame->surfaces[i])
		{
			llp_set_error(dec->error, "frame.surfaces[%d] is null; the decode output "
			                          "needs one surface per plane (Y, Cb, Cr)", i);
			return false;
		}
	}

	/* A hit needs every plane to match: a host that swapped one surface has
	 * a different frame, not a partially cached one. */
	for (int e = 0; e < LLP_SURFACE_CACHE; e++)
	{
		llp_wrapped *entry = &dec->cache[e];
		if (!entry->texture[0])
			continue;

		bool same = true;
		for (int i = 0; i < 3 && same; i++)
			same = entry->key[i] == frame->surfaces[i];
		if (!same)
			continue;

		/* An address can be recycled by the allocator after a surface is
		 * freed, so identity alone is not proof. Re-reading the geometry is
		 * a handful of cheap property lookups against the ~0.4 ms the wrap
		 * costs, and it turns "the same pointer" into "the same surface,
		 * still the shape we wrapped". */
		bool intact = true;
		for (int i = 0; i < 3 && intact; i++)
		{
			IOSurfaceRef surface = (IOSurfaceRef)frame->surfaces[i];
			intact = (int)IOSurfaceGetWidth(surface) == entry->width[i] &&
			         (int)IOSurfaceGetHeight(surface) == entry->height[i];
		}
		if (!intact)
		{
			for (int i = 0; i < 3; i++)
			{
				if (entry->texture[i])
					CFBridgingRelease(entry->texture[i]);
				entry->texture[i] = NULL;
			}
			break;
		}

		for (int i = 0; i < 3; i++)
			out[i] = (__bridge id<MTLTexture>)entry->texture[i];
		return true;
	}

	/* A miss: wrap, then keep it. */
	id<MTLTexture> fresh[3] = { nil, nil, nil };
	for (int i = 0; i < 3; i++)
	{
		fresh[i] = wrap_plane(dec, (IOSurfaceRef)frame->surfaces[i], i);
		if (!fresh[i])
			return false;
	}

	llp_wrapped *entry = &dec->cache[dec->cache_next];
	dec->cache_next = (dec->cache_next + 1) % LLP_SURFACE_CACHE;
	for (int i = 0; i < 3; i++)
	{
		if (entry->texture[i])
			CFBridgingRelease(entry->texture[i]);
		entry->key[i] = frame->surfaces[i];
		entry->texture[i] = (void *)CFBridgingRetain(fresh[i]);
		entry->width[i] = (int)IOSurfaceGetWidth((IOSurfaceRef)frame->surfaces[i]);
		entry->height[i] = (int)IOSurfaceGetHeight((IOSurfaceRef)frame->surfaces[i]);
		out[i] = fresh[i];
	}
	return true;
}

/* The documented fill for a frame nothing arrived for: zeros, everywhere.
 * It is what PyroWave's own missing-coefficient handling converges to, so a
 * frame that lost every packet and a frame that lost all but the header look
 * the same rather than looking like two different bugs. */
static void write_zero_frame(lunalux_codec_decoder dec, const lunalux_codec_frame *frame)
{
	llp_geometry frame_geometry;
	llp_geometry_of(&dec->config, frame->chroma, &frame_geometry);

	if (frame->kind == LUNALUX_CODEC_FRAME_IOSURFACE)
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
		const size_t row =
			(size_t)frame_geometry.width[i] * (size_t)frame_geometry.bytes_per_sample;
		for (int y = 0; y < frame_geometry.height[i]; y++)
			memset(plane + (size_t)y * frame->strides[i], 0, row);
	}
}


/* The GPU half of `decode_finish`, in its own function so the failure paths
 * are early returns rather than jumps past a live Metal object. */
static int32_t run_decode(lunalux_codec_decoder dec, const lunalux_codec_frame *frame_out,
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
		llp_geometry frame_geometry;
		llp_geometry_of(&dec->config, frame_out->chroma, &frame_geometry);
		const bool converts = frame_out->chroma != dec->config.chroma;

		for (int i = 0; i < 3; i++)
		{
			/* Luma is never resampled, and chroma only when the host wants a
			 * structure the codec does not produce -- 4:2:2 out of 4:4:4,
			 * the exact inverse of the encode side (ruling 1). The readback
			 * lands in scratch at the codec's geometry and the downsample
			 * takes the even columns, which is what makes the round trip
			 * lossless: C-01 measured zero error both ways. */
			if (!converts || i == 0)
			{
				[planes[i] getBytes:frame_out->planes[i]
				        bytesPerRow:frame_out->strides[i]
				         fromRegion:MTLRegionMake2D(0, 0,
				                                    (NSUInteger)dec->geometry.width[i],
				                                    (NSUInteger)dec->geometry.height[i])
				        mipmapLevel:0];
				continue;
			}

			const size_t stride =
				(size_t)dec->geometry.width[i] * (size_t)dec->geometry.bytes_per_sample;
			const size_t bytes = stride * (size_t)dec->geometry.height[i];
			if (!ensure_convert(dec, i, bytes))
				return LUNALUX_CODEC_ERR_NO_MEMORY;

			[planes[i] getBytes:dec->convert[i]
			        bytesPerRow:stride
			         fromRegion:MTLRegionMake2D(0, 0,
			                                    (NSUInteger)dec->geometry.width[i],
			                                    (NSUInteger)dec->geometry.height[i])
			        mipmapLevel:0];

			llp_chroma_downsample_h2(frame_out->planes[i], frame_out->strides[i],
			                         dec->convert[i], stride,
			                         frame_geometry.width[i], frame_geometry.height[i],
			                         frame_geometry.bytes_per_sample);
		}
	}

	return LUNALUX_CODEC_OK;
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

	const bool to_surface = frame_out->kind == LUNALUX_CODEC_FRAME_IOSURFACE;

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
		write_zero_frame(decoder, frame_out);
		pyrowave_decoder_clear(decoder->pw);
		llp_set_error(decoder->error, "no packets arrived for this frame; wrote the zero fill");
		return LUNALUX_CODEC_OK;
	}

	int32_t result;
	@autoreleasepool {
		result = run_decode(decoder, frame_out, to_surface);
	}

	decoder->packets_pushed = 0;
	pyrowave_decoder_clear(decoder->pw);
	return result;
}

const char *llp_decoder_last_error(lunalux_codec_decoder decoder)
{
	if (!llp_handle_valid(decoder, LLP_KIND_DECODER))
		return "not a live decoder handle";
	return decoder->error;
}
