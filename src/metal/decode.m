/* The Metal half of `decode_finish`: where the pixels are actually written.
 *
 * Moved here unchanged at C-10, when the Vulkan backend made the rest of the
 * decoder shared. `src/decoder.c` has already decided that the call is
 * legal, that the frame is the shape this decoder produces, and that at
 * least one packet arrived; what is left is the part that is Metal and is
 * not portable -- the output textures, the surface wrap cache, the readback.
 */

#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

#include <stdlib.h>
#include <string.h>

#include "internal.h"
#include "metal_device.h"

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

/* Everything the Metal decode owns between calls. Allocated on the first
 * decode, not at create: a decoder that is created and destroyed without
 * decoding anything -- which is what a host probing the plugin does --
 * allocates no GPU memory at all. */
struct llp_dec_backend
{
	/* Retained id<MTLTexture>, created lazily: only the host-planes path
	 * needs them, and a decoder that only ever writes into the host's own
	 * IOSurfaces never allocates them at all. */
	void *staging[3];

	llp_wrapped cache[LLP_SURFACE_CACHE];
	int cache_next;
};

static MTLPixelFormat plane_format(const llp_geometry *geometry)
{
	/* R16Unorm normalizes over the full 16-bit range, which is exactly the
	 * sample layout this ABI documents for 10-bit. Nothing is scaled here. */
	return geometry->bytes_per_sample == 2 ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm;
}

static llp_dec_backend *ensure_backend(lunalux_codec_decoder dec)
{
	if (!dec->backend)
	{
		dec->backend = calloc(1, sizeof(*dec->backend));
		if (!dec->backend)
			llp_set_error(dec->error, "out of memory allocating the decoder's Metal state");
	}
	return dec->backend;
}

void llp_backend_decoder_teardown(lunalux_codec_decoder dec)
{
	llp_dec_backend *b = dec->backend;
	if (!b)
		return;

	for (int i = 0; i < 3; i++)
		if (b->staging[i])
			CFBridgingRelease(b->staging[i]);

	for (int e = 0; e < LLP_SURFACE_CACHE; e++)
		for (int i = 0; i < 3; i++)
			if (b->cache[e].texture[i])
				CFBridgingRelease(b->cache[e].texture[i]);

	free(b);
	dec->backend = NULL;
}

void llp_backend_encoder_teardown(lunalux_codec_encoder enc)
{
	/* Nothing to tear down on this platform. The encode side's backend half
	 * exists for the Linux dma-buf import cache (ruling 10); an IOSurface is
	 * wrapped by PyroWave itself and leaves nothing behind. */
	(void)enc;
}

void llp_backend_zero_surfaces(lunalux_codec_decoder dec, const lunalux_codec_frame *frame)
{
	/* `dec` is the Vulkan backend's to use: it has no command buffer of its
	 * own and reaches the zero fill through an empty decode. Metal writes the
	 * bytes. */
	(void)dec;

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
}

/* Lazily create the shared-storage textures the host-planes path reads back
 * from. Returns false with `error` set. */
static bool ensure_staging(lunalux_codec_decoder dec)
{
	llp_dec_backend *b = ensure_backend(dec);
	if (!b)
		return false;
	if (b->staging[0])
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
		b->staging[i] = (void *)CFBridgingRetain(tex);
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
	llp_dec_backend *b = ensure_backend(dec);
	if (!b)
		return false;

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
		llp_wrapped *entry = &b->cache[e];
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

	llp_wrapped *entry = &b->cache[b->cache_next];
	b->cache_next = (b->cache_next + 1) % LLP_SURFACE_CACHE;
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
			planes[i] = (__bridge id<MTLTexture>)dec->backend->staging[i];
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
		llp_dec_write_zero_frame(dec, frame_out);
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
			if (!llp_dec_ensure_convert(dec, i, bytes))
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

int32_t llp_backend_decode(lunalux_codec_decoder dec, const lunalux_codec_frame *frame_out,
                           bool to_surface)
{
	int32_t result;
	@autoreleasepool {
		result = run_decode(dec, frame_out, to_surface);
	}
	return result;
}

/* Nothing to do here: the device lock is a no-op on Metal, so there is nothing
 * to wait outside of, and `compute_num_packets` waits as it always has. */
int32_t llp_backend_encode_wait(lunalux_codec_encoder enc)
{
	(void)enc;
	return LUNALUX_CODEC_OK;
}

/* C-12: the Metal port times each encode stage as its own pass. */
bool llp_backend_encode_timing_enable(lunalux_codec_encoder enc)
{
	return pyrowave_encoder_set_stage_timing(enc->pw, true);
}

bool llp_backend_encode_times(lunalux_codec_encoder enc, llp_encode_times *out)
{
	pyrowave_encoder_stage_times t;
	if (pyrowave_encoder_get_stage_times(enc->pw, &t) != PYROWAVE_SUCCESS)
		return false;

	out->wavelet_ms = t.wavelet_ms;
	out->quant_ms = t.quant_ms;
	out->analyze_ms = t.analyze_ms;
	out->resolve_ms = t.resolve_ms;
	out->pack_ms = t.pack_ms;
	out->command_buffer_ms = t.command_buffer_ms;
	out->stages_valid = t.stages_valid != 0;
	return true;
}
