/* lunalux-codec-probe — the minimal host.
 *
 * It reaches the plugin the only way a real host does: dlopen the `.dylib`,
 * dlsym `lunalux_codec_describe_v1`, validate what comes back, and find every
 * other entry point by name. Nothing here links the plugin, so a symbol that
 * is not exported is a failure here rather than a surprise in the engine.
 *
 * Subcommands:
 *   describe    print and validate the describe struct
 *   landmines   the ABI discipline: null, double destroy, short buffer by name
 *   roundtrip   encode -> decode, error floor and timing, both frame paths
 *   loss        drop every Nth packet; the contracted fill, never a crash
 *   golden      a known answer for this build's bitstream
 *
 * Every run is bounded: no subcommand encodes more frames than it was asked
 * for, and the defaults are tens of frames, not thousands (45 s cap).
 */

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>

#include <dlfcn.h>
#include <math.h>
#include <mach/mach_time.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lunalux_codec.h"

/* ------------------------------------------------------------ the symbols */

typedef struct api
{
	void *handle;
	const lunalux_codec_describe *(*describe)(void);
	const char *(*create_error)(void);
	lunalux_codec_encoder (*encoder_create)(const lunalux_codec_config *);
	void (*encoder_destroy)(lunalux_codec_encoder);
	lunalux_codec_decoder (*decoder_create)(const lunalux_codec_config *);
	void (*decoder_destroy)(lunalux_codec_decoder);
	int32_t (*encode_begin)(lunalux_codec_encoder, const lunalux_codec_frame *);
	int32_t (*encode_take)(lunalux_codec_encoder, uint32_t, void *, size_t);
	lunalux_codec_result (*decode_packet)(lunalux_codec_decoder, const void *, size_t);
	lunalux_codec_result (*decode_finish)(lunalux_codec_decoder, const lunalux_codec_frame *);
	const char *(*encoder_last_error)(lunalux_codec_encoder);
	const char *(*decoder_last_error)(lunalux_codec_decoder);
} api;

static int g_failures;

static void fail(const char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	fprintf(stderr, "FAIL: ");
	vfprintf(stderr, fmt, args);
	fprintf(stderr, "\n");
	va_end(args);
	g_failures++;
}

static void check(bool ok, const char *what)
{
	if (ok)
		printf("  ok    %s\n", what);
	else
		fail("%s", what);
}

#define LOAD(field, name)                                                       \
	do {                                                                        \
		*(void **)(&out->field) = dlsym(out->handle, name);                     \
		if (!out->field)                                                        \
		{                                                                       \
			fprintf(stderr, "plugin does not export %s\n", name);               \
			return false;                                                       \
		}                                                                       \
	} while (0)

static bool api_open(api *out, const char *path)
{
	memset(out, 0, sizeof(*out));
	out->handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!out->handle)
	{
		fprintf(stderr, "dlopen %s: %s\n", path, dlerror());
		return false;
	}

	LOAD(describe, "lunalux_codec_describe_v1");
	LOAD(create_error, "lunalux_codec_create_error");
	LOAD(encoder_create, "lunalux_codec_encoder_create");
	LOAD(encoder_destroy, "lunalux_codec_encoder_destroy");
	LOAD(decoder_create, "lunalux_codec_decoder_create");
	LOAD(decoder_destroy, "lunalux_codec_decoder_destroy");
	LOAD(encode_begin, "lunalux_codec_encode_begin");
	LOAD(encode_take, "lunalux_codec_encode_take");
	LOAD(decode_packet, "lunalux_codec_decode_packet");
	LOAD(decode_finish, "lunalux_codec_decode_finish");
	LOAD(encoder_last_error, "lunalux_codec_encoder_last_error");
	LOAD(decoder_last_error, "lunalux_codec_decoder_last_error");
	return true;
}

/* -------------------------------------------------------------- the clock */

static double g_ns_per_tick;

static void timebase_init(void)
{
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	g_ns_per_tick = (double)tb.numer / (double)tb.denom;
}

static double ms_since(uint64_t start)
{
	return (double)(mach_absolute_time() - start) * g_ns_per_tick / 1e6;
}

static int cmp_double(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return (x > y) - (x < y);
}

static double median(double *v, int n)
{
	if (n <= 0)
		return 0;
	qsort(v, (size_t)n, sizeof(double), cmp_double);
	return (n & 1) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

/* ------------------------------------------------------------ the picture */

/* A deterministic test picture, built to make codec damage visible the way
 * G-01..G-03's patterns do: a horizontal luma ramp (banding and contouring),
 * hard-edged colour bars (ringing on chroma edges), and a one-sample grid
 * (halo and blur). No randomness anywhere -- the golden test depends on this
 * being byte-identical from run to run and machine to machine.
 *
 * Samples are produced as codes in the frame's own depth and then written in
 * the ABI's layout: 8-bit as bytes, 10-bit as full-range 16-bit. */
static uint32_t sample_y(int x, int y, int width, int height, int max_code)
{
	const int band = height / 4;

	if (y < band)                                /* luma ramp */
		return (uint32_t)((int64_t)x * max_code / (width > 1 ? width - 1 : 1));

	if (y < 2 * band)                            /* eight flat bars */
	{
		const int bars[8] = { 100, 88, 75, 62, 50, 37, 25, 12 };
		return (uint32_t)(bars[(x * 8) / width] * max_code / 100);
	}

	if (y < 3 * band)                            /* one-sample grid */
		return ((x % 32) == 0 || (y % 32) == 0) ? (uint32_t)max_code : 0u;

	/* a smooth two-dimensional gradient, the hardest thing for a wavelet to
	 * quantize without visible contours */
	return (uint32_t)(((int64_t)x + y) * max_code / (width + height - 2));
}

static uint32_t sample_c(int x, int y, int width, int height, int max_code, int which)
{
	const int band = height / 4;
	const int mid = (max_code + 1) / 2;

	if (y < band)
		return (uint32_t)mid;                    /* neutral under the ramp */

	if (y < 2 * band)                            /* saturated chroma edges */
	{
		const int step = (x * 8) / width;
		const int up = (which == 0) ? (step & 1) : ((step >> 1) & 1);
		return up ? (uint32_t)max_code : 0u;
	}

	if (y < 3 * band)
		return (uint32_t)mid;

	return (uint32_t)(mid + ((which == 0 ? x : y) % (mid ? mid : 1)) / 2);
}

typedef struct picture
{
	int width, height;
	int chroma_width, chroma_height;
	int bytes_per_sample;
	int max_code;
	uint8_t *plane[3];
	size_t stride[3];
	size_t plane_bytes[3];
} picture;

static void picture_free(picture *pic)
{
	for (int i = 0; i < 3; i++)
	{
		free(pic->plane[i]);
		pic->plane[i] = NULL;
	}
}

static void store(uint8_t *row, int x, uint32_t code, int bytes_per_sample)
{
	if (bytes_per_sample == 2)
	{
		/* Full-range 16-bit, as the ABI documents: bit replication maps
		 * 1023 to 65535 exactly and `>> 6` inverts it exactly. */
		uint16_t c = (uint16_t)code;
		((uint16_t *)row)[x] = (uint16_t)((c << 6) | (c >> 4));
	}
	else
	{
		row[x] = (uint8_t)code;
	}
}

static uint32_t load_code(const uint8_t *row, int x, int bytes_per_sample)
{
	if (bytes_per_sample == 2)
		return (uint32_t)(((const uint16_t *)row)[x] >> 6);
	return row[x];
}

static bool picture_make(picture *pic, int width, int height, bool is444, int depth)
{
	memset(pic, 0, sizeof(*pic));
	pic->width = width;
	pic->height = height;
	pic->chroma_width = is444 ? width : width / 2;
	pic->chroma_height = is444 ? height : height / 2;
	pic->bytes_per_sample = depth > 8 ? 2 : 1;
	pic->max_code = (1 << depth) - 1;

	const int w[3] = { width, pic->chroma_width, pic->chroma_width };
	const int h[3] = { height, pic->chroma_height, pic->chroma_height };

	for (int i = 0; i < 3; i++)
	{
		pic->stride[i] = (size_t)w[i] * (size_t)pic->bytes_per_sample;
		pic->plane_bytes[i] = pic->stride[i] * (size_t)h[i];
		pic->plane[i] = malloc(pic->plane_bytes[i]);
		if (!pic->plane[i])
		{
			picture_free(pic);
			return false;
		}
	}

	for (int y = 0; y < height; y++)
	{
		uint8_t *row = pic->plane[0] + (size_t)y * pic->stride[0];
		for (int x = 0; x < width; x++)
			store(row, x, sample_y(x, y, width, height, pic->max_code), pic->bytes_per_sample);
	}

	for (int c = 1; c < 3; c++)
	{
		for (int y = 0; y < pic->chroma_height; y++)
		{
			uint8_t *row = pic->plane[c] + (size_t)y * pic->stride[c];
			/* Sampled against the luma raster so 4:2:0 and 4:4:4 show the
			 * same picture rather than two different ones. */
			const int ly = is444 ? y : y * 2;
			for (int x = 0; x < pic->chroma_width; x++)
			{
				const int lx = is444 ? x : x * 2;
				store(row, x, sample_c(lx, ly, width, height, pic->max_code, c - 1),
				      pic->bytes_per_sample);
			}
		}
	}

	return true;
}

/* ----------------------------------------------------------- IOSurface -- */

static IOSurfaceRef make_plane_surface(int width, int height, int bytes_per_sample)
{
	/* The same single-plane layout C-01's harness used: PyroWave's 10-bit
	 * patch picks R16Unorm off a 2-byte element size. */
	const uint32_t fourcc = bytes_per_sample == 2 ? 'L016' : 'L008';
	const size_t stride = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow,
	                                             (size_t)width * (size_t)bytes_per_sample);
	NSDictionary *props = @{
		(id)kIOSurfaceWidth: @(width),
		(id)kIOSurfaceHeight: @(height),
		(id)kIOSurfaceBytesPerElement: @(bytes_per_sample),
		(id)kIOSurfaceBytesPerRow: @(stride),
		(id)kIOSurfaceAllocSize: @(stride * (size_t)height),
		(id)kIOSurfacePixelFormat: @(fourcc),
	};
	return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static void surface_write(IOSurfaceRef s, const uint8_t *src, size_t src_stride, int height)
{
	IOSurfaceLock(s, 0, NULL);
	uint8_t *dst = IOSurfaceGetBaseAddress(s);
	const size_t dst_stride = IOSurfaceGetBytesPerRow(s);
	for (int y = 0; y < height; y++)
		memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * src_stride, src_stride);
	IOSurfaceUnlock(s, 0, NULL);
}

static void surface_read(IOSurfaceRef s, uint8_t *dst, size_t dst_stride, int height)
{
	IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
	const uint8_t *src = IOSurfaceGetBaseAddress(s);
	const size_t src_stride = IOSurfaceGetBytesPerRow(s);
	for (int y = 0; y < height; y++)
		memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * src_stride, dst_stride);
	IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
}

/* ---------------------------------------------------------------- helpers */

typedef struct plane_set
{
	uint8_t *plane[3];
	size_t stride[3];
	size_t bytes[3];
} plane_set;

static bool plane_set_like(plane_set *set, const picture *pic)
{
	memset(set, 0, sizeof(*set));
	for (int i = 0; i < 3; i++)
	{
		set->stride[i] = pic->stride[i];
		set->bytes[i] = pic->plane_bytes[i];
		set->plane[i] = calloc(1, set->bytes[i]);
		if (!set->plane[i])
			return false;
	}
	return true;
}

static void plane_set_free(plane_set *set)
{
	for (int i = 0; i < 3; i++)
		free(set->plane[i]);
}

typedef struct quality
{
	uint32_t worst_error;     /* in the picture's own code space */
	double psnr[3];
	bool all_zero;
} quality;

static void measure(const picture *pic, const plane_set *got, quality *out)
{
	const int w[3] = { pic->width, pic->chroma_width, pic->chroma_width };
	const int h[3] = { pic->height, pic->chroma_height, pic->chroma_height };

	out->worst_error = 0;
	out->all_zero = true;

	for (int p = 0; p < 3; p++)
	{
		double sq = 0;
		for (int y = 0; y < h[p]; y++)
		{
			const uint8_t *a = pic->plane[p] + (size_t)y * pic->stride[p];
			const uint8_t *b = got->plane[p] + (size_t)y * got->stride[p];
			for (int x = 0; x < w[p]; x++)
			{
				const int32_t va = (int32_t)load_code(a, x, pic->bytes_per_sample);
				const int32_t vb = (int32_t)load_code(b, x, pic->bytes_per_sample);
				const int32_t d = va - vb;
				if (vb != 0)
					out->all_zero = false;
				const uint32_t mag = (uint32_t)(d < 0 ? -d : d);
				if (mag > out->worst_error)
					out->worst_error = mag;
				sq += (double)d * (double)d;
			}
		}
		const double n = (double)w[p] * (double)h[p];
		const double mse = sq / n;
		out->psnr[p] = mse > 0
			? 10.0 * log10((double)pic->max_code * pic->max_code / mse)
			: INFINITY;
	}
}

static uint64_t fnv1a(uint64_t hash, const void *data, size_t len)
{
	const uint8_t *p = data;
	for (size_t i = 0; i < len; i++)
	{
		hash ^= p[i];
		hash *= 0x100000001b3ull;
	}
	return hash;
}

/* One frame's packets, taken out of the encoder into host buffers. */
typedef struct packets
{
	uint8_t *data;
	size_t *size;
	size_t *offset;
	int count;
	size_t total;
	size_t largest;
	int oversized;
} packets;

#define PROBE_PACKET_CAP (256u * 1024u)

static void packets_free(packets *p)
{
	free(p->data);
	free(p->size);
	free(p->offset);
	memset(p, 0, sizeof(*p));
}

static bool packets_take(const api *a, lunalux_codec_encoder enc, int count,
                         size_t boundary, packets *out)
{
	memset(out, 0, sizeof(*out));
	out->count = count;
	out->data = malloc(PROBE_PACKET_CAP * (size_t)count);
	out->size = calloc((size_t)count, sizeof(size_t));
	out->offset = calloc((size_t)count, sizeof(size_t));
	if (!out->data || !out->size || !out->offset)
	{
		packets_free(out);
		return false;
	}

	for (int i = 0; i < count; i++)
	{
		out->offset[i] = PROBE_PACKET_CAP * (size_t)i;
		int32_t len = a->encode_take(enc, (uint32_t)i, out->data + out->offset[i],
		                             PROBE_PACKET_CAP);
		if (len < 0)
		{
			fail("encode_take(%d) returned %d: %s", i, len, a->encoder_last_error(enc));
			packets_free(out);
			return false;
		}
		out->size[i] = (size_t)len;
		out->total += (size_t)len;
		if ((size_t)len > out->largest)
			out->largest = (size_t)len;
		if ((size_t)len > boundary)
			out->oversized++;
	}
	return true;
}

/* -------------------------------------------------------------- describe */

static bool validate_describe(const lunalux_codec_describe *d)
{
	bool ok = true;

	if (!d) { fail("describe returned NULL"); return false; }

	printf("  abi_version     %u\n", d->abi_version);
	printf("  codec_id        %s\n", d->codec_id ? d->codec_id : "(null)");
	printf("  media_subtype   %s\n", d->media_subtype ? d->media_subtype : "(null)");
	printf("  human_name      %s\n", d->human_name ? d->human_name : "(null)");
	printf("  plugin_version  %s\n", d->plugin_version ? d->plugin_version : "(null)");
	printf("  capabilities    0x%x%s%s%s%s\n", d->capabilities,
	       (d->capabilities & LUNALUX_CODEC_CAP_ENCODE) ? " encode" : "",
	       (d->capabilities & LUNALUX_CODEC_CAP_DECODE) ? " decode" : "",
	       (d->capabilities & LUNALUX_CODEC_CAP_SURFACE) ? " iosurface" : "",
	       (d->capabilities & LUNALUX_CODEC_CAP_HOST_PLANES) ? " host-planes" : "");
	printf("  chroma_mask     0x%x%s%s\n", d->chroma_mask,
	       (d->chroma_mask & LUNALUX_CODEC_CHROMA_BIT_420) ? " 420" : "",
	       (d->chroma_mask & LUNALUX_CODEC_CHROMA_BIT_444) ? " 444" : "");
	printf("  depth_mask      0x%x%s%s\n", d->depth_mask,
	       (d->depth_mask & LUNALUX_CODEC_DEPTH_BIT_8) ? " 8" : "",
	       (d->depth_mask & LUNALUX_CODEC_DEPTH_BIT_10) ? " 10" : "");

	/* A host that finds an ABI version it does not speak skips the plugin and
	 * says so; this is that check, standing in for the host's. */
	if (d->abi_version != LUNALUX_CODEC_ABI_VERSION)
	{ fail("abi_version is %u, this host speaks %u", d->abi_version, LUNALUX_CODEC_ABI_VERSION); ok = false; }

	if (!d->codec_id || strcmp(d->codec_id, "pyrowave") != 0)
	{ fail("codec_id is not \"pyrowave\""); ok = false; }
	if (!d->media_subtype || strcmp(d->media_subtype, "pyrowave") != 0)
	{ fail("media_subtype is not \"pyrowave\" (ADR 0026: video/pyrowave)"); ok = false; }
	if (!d->human_name || !*d->human_name) { fail("human_name is empty"); ok = false; }
	if (!d->plugin_version || !*d->plugin_version) { fail("plugin_version is empty"); ok = false; }

	const uint32_t want = LUNALUX_CODEC_CAP_ENCODE | LUNALUX_CODEC_CAP_DECODE |
	                      LUNALUX_CODEC_CAP_SURFACE | LUNALUX_CODEC_CAP_HOST_PLANES;
	if ((d->capabilities & want) != want)
	{ fail("capabilities 0x%x is missing one of encode/decode/iosurface/host-planes", d->capabilities); ok = false; }

	if (!(d->chroma_mask & LUNALUX_CODEC_CHROMA_BIT_444)) { fail("444 not declared"); ok = false; }
	if (!(d->chroma_mask & LUNALUX_CODEC_CHROMA_BIT_420)) { fail("420 not declared"); ok = false; }
	if (!(d->depth_mask & LUNALUX_CODEC_DEPTH_BIT_10)) { fail("10-bit not declared"); ok = false; }
	if (!(d->depth_mask & LUNALUX_CODEC_DEPTH_BIT_8)) { fail("8-bit not declared"); ok = false; }

	return ok;
}

/* ------------------------------------------------------------- landmines */

static lunalux_codec_config good_config(void)
{
	lunalux_codec_config c = {
		.width = 640, .height = 360,
		.chroma = LUNALUX_CODEC_CHROMA_444,
		.bit_depth = 10,
		.bits_per_pixel_x1000 = 4000,
		.frame_rate_num = 60, .frame_rate_den = 1,
	};
	return c;
}

static void refuse_config(const api *a, lunalux_codec_config c, const char *what)
{
	lunalux_codec_encoder enc = a->encoder_create(&c);
	if (enc)
	{
		fail("encoder_create accepted %s", what);
		a->encoder_destroy(enc);
		return;
	}
	const char *why = a->create_error();
	if (!why || !*why)
	{
		fail("encoder_create refused %s without saying why", what);
		return;
	}
	printf("  ok    refuses %s: %s\n", what, why);
}

static int cmd_landmines(const api *a)
{
	printf("landmines\n");

	/* --- creates that must be refused, each by name --------------------- */
	check(a->encoder_create(NULL) == NULL, "encoder_create(NULL) returns NULL");
	check(a->decoder_create(NULL) == NULL, "decoder_create(NULL) returns NULL");
	check(a->create_error() && *a->create_error(), "create_error says why");

	lunalux_codec_config c;
	c = good_config(); c.width = 0;            refuse_config(a, c, "width 0");
	c = good_config(); c.height = 100000;      refuse_config(a, c, "height past the 14-bit limit");
	c = good_config(); c.bit_depth = 9;        refuse_config(a, c, "bit_depth 9");
	c = good_config(); c.chroma = (lunalux_codec_chroma)7;
	                                           refuse_config(a, c, "an unknown chroma value");
	c = good_config(); c.bits_per_pixel_x1000 = 0;
	                                           refuse_config(a, c, "0 bits per pixel");
	c = good_config(); c.frame_rate_den = 0;   refuse_config(a, c, "frame_rate_den 0");
	c = good_config(); c.chroma = LUNALUX_CODEC_CHROMA_420; c.width = 641;
	                                           refuse_config(a, c, "odd width at 4:2:0");

	/* --- calls on handles that are not ours ----------------------------- */
	lunalux_codec_frame dummy = { 0 };
	check(a->encode_begin(NULL, &dummy) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "encode_begin(NULL) is ERR_BAD_HANDLE, not a crash");
	check(a->encode_take(NULL, 0, &dummy, sizeof(dummy)) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "encode_take(NULL) is ERR_BAD_HANDLE");
	check(a->decode_packet(NULL, "x", 1) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "decode_packet(NULL) is ERR_BAD_HANDLE");
	check(a->decode_finish(NULL, &dummy) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "decode_finish(NULL) is ERR_BAD_HANDLE");

	/* A pointer we never handed out. Refused by lookup, never dereferenced. */
	long stranger_storage = 0;
	lunalux_codec_encoder stranger = (lunalux_codec_encoder)&stranger_storage;
	check(a->encode_begin(stranger, &dummy) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "a pointer the plugin never handed out is ERR_BAD_HANDLE");
	check(strcmp(a->encoder_last_error(stranger), "") != 0,
	      "last_error on a stranger's handle says so instead of reading it");

	/* Destroying nothing, and destroying twice, are both no-ops. */
	a->encoder_destroy(NULL);
	a->decoder_destroy(NULL);
	a->encoder_destroy(stranger);
	printf("  ok    destroy(NULL) and destroy(stranger) are no-ops\n");

	/* --- a live encoder, misused --------------------------------------- */
	c = good_config();
	lunalux_codec_encoder enc = a->encoder_create(&c);
	if (!enc)
	{
		fail("encoder_create refused a good config: %s", a->create_error());
		return 1;
	}

	check(a->encode_take(enc, 0, &dummy, sizeof(dummy)) == LUNALUX_CODEC_ERR_SEQUENCE,
	      "encode_take before encode_begin is ERR_SEQUENCE");
	check(a->encode_begin(enc, NULL) == LUNALUX_CODEC_ERR_NULL_ARG,
	      "encode_begin(frame=NULL) is ERR_NULL_ARG");

	lunalux_codec_frame bad_kind = { .surface_kind = (lunalux_codec_surface_kind)99 };
	check(a->encode_begin(enc, &bad_kind) == LUNALUX_CODEC_ERR_UNSUPPORTED,
	      "an unknown surface_kind is ERR_UNSUPPORTED");

	lunalux_codec_frame no_planes = { .surface_kind = LUNALUX_CODEC_SURFACE_NONE };
	check(a->encode_begin(enc, &no_planes) == LUNALUX_CODEC_ERR_NULL_ARG,
	      "host-planes frame with null planes is ERR_NULL_ARG");

	picture pic;
	if (!picture_make(&pic, c.width, c.height, true, c.bit_depth))
	{
		fail("out of memory building the test picture");
		a->encoder_destroy(enc);
		return 1;
	}

	/* A stride one byte short of a row, which is the mistake a host makes
	 * when it forgets a plane is 16-bit. It must fail, and say so by name. */
	lunalux_codec_frame short_stride = { .surface_kind = LUNALUX_CODEC_SURFACE_NONE };
	for (int i = 0; i < 3; i++)
	{
		short_stride.planes[i] = pic.plane[i];
		short_stride.strides[i] = pic.stride[i];
	}
	short_stride.strides[1] -= 1;
	check(a->encode_begin(enc, &short_stride) == LUNALUX_CODEC_ERR_SHORT_BUFFER,
	      "a short stride is ERR_SHORT_BUFFER");
	printf("        said: %s\n", a->encoder_last_error(enc));
	check(strstr(a->encoder_last_error(enc), "strides[1]") != NULL,
	      "and it names the field that was wrong");

	/* A real frame, so the take-side landmines have packets to trip on. */
	lunalux_codec_frame frame = { .surface_kind = LUNALUX_CODEC_SURFACE_NONE };
	for (int i = 0; i < 3; i++)
	{
		frame.planes[i] = pic.plane[i];
		frame.strides[i] = pic.stride[i];
	}

	int32_t count = a->encode_begin(enc, &frame);
	if (count < 0)
	{
		fail("encode_begin on a good frame returned %d: %s", count, a->encoder_last_error(enc));
		picture_free(&pic);
		a->encoder_destroy(enc);
		return 1;
	}
	printf("  ok    encode_begin reported %d packets before any were taken\n", count);

	check(a->encode_take(enc, (uint32_t)count, &dummy, sizeof(dummy)) == LUNALUX_CODEC_ERR_RANGE,
	      "a packet index past the count is ERR_RANGE");
	check(a->encode_take(enc, 0, NULL, 1024) == LUNALUX_CODEC_ERR_NULL_ARG,
	      "encode_take(buf=NULL) is ERR_NULL_ARG");

	uint8_t tiny[4];
	check(a->encode_take(enc, 0, tiny, sizeof(tiny)) == LUNALUX_CODEC_ERR_SHORT_BUFFER,
	      "a buffer smaller than the packet is ERR_SHORT_BUFFER");
	printf("        said: %s\n", a->encoder_last_error(enc));
	check(strstr(a->encoder_last_error(enc), "bytes, buffer has 4") != NULL,
	      "and it names both sizes");

	/* --- a live decoder, misused --------------------------------------- */
	lunalux_codec_decoder dec = a->decoder_create(&c);
	if (!dec)
	{
		fail("decoder_create refused a good config: %s", a->create_error());
		picture_free(&pic);
		a->encoder_destroy(enc);
		return 1;
	}

	check(a->decode_packet(dec, NULL, 10) == LUNALUX_CODEC_ERR_NULL_ARG,
	      "decode_packet(buf=NULL) is ERR_NULL_ARG");
	check(a->decode_packet(dec, "x", 0) == LUNALUX_CODEC_ERR_CORRUPT_PACKET,
	      "a zero-length packet is ERR_CORRUPT_PACKET, not a crash");

	const uint8_t garbage[64] = { 0xde, 0xad, 0xbe, 0xef };
	lunalux_codec_result garbage_result = a->decode_packet(dec, garbage, sizeof(garbage));
	check(garbage_result == LUNALUX_CODEC_ERR_CORRUPT_PACKET,
	      "a garbage packet is ERR_CORRUPT_PACKET");

	plane_set out;
	if (!plane_set_like(&out, &pic))
	{
		fail("out of memory for the decode output");
		picture_free(&pic);
		a->decoder_destroy(dec);
		a->encoder_destroy(enc);
		return 1;
	}

	lunalux_codec_frame out_frame = { .surface_kind = LUNALUX_CODEC_SURFACE_NONE };
	for (int i = 0; i < 3; i++)
	{
		out_frame.planes[i] = out.plane[i];
		out_frame.strides[i] = out.stride[i];
	}

	check(a->decode_finish(dec, NULL) == LUNALUX_CODEC_ERR_NULL_ARG,
	      "decode_finish(frame_out=NULL) is ERR_NULL_ARG");

	/* Nothing survived the garbage, so this is the "no packets arrived" case:
	 * it must produce the documented fill and return, not wait. */
	memset(out.plane[0], 0xAA, out.bytes[0]);
	check(a->decode_finish(dec, &out_frame) == LUNALUX_CODEC_OK,
	      "decode_finish with nothing pushed still produces a frame");
	bool zeroed = true;
	for (size_t i = 0; i < out.bytes[0]; i++)
		if (out.plane[0][i] != 0) { zeroed = false; break; }
	check(zeroed, "and the frame is the documented zero fill");

	/* --- the double destroy -------------------------------------------- */
	a->encoder_destroy(enc);
	a->encoder_destroy(enc);   /* the landmine: the same pointer, twice */
	a->decoder_destroy(dec);
	a->decoder_destroy(dec);
	printf("  ok    destroying the same encoder and decoder twice is a no-op\n");

	check(a->encode_begin(enc, &frame) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "a destroyed encoder handle is ERR_BAD_HANDLE, not a use-after-free");
	check(a->decode_finish(dec, &out_frame) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "a destroyed decoder handle is ERR_BAD_HANDLE");

	plane_set_free(&out);
	picture_free(&pic);
	return 0;
}

/* ------------------------------------------------------------- roundtrip */

typedef struct options
{
	const char *plugin;
	int width, height, depth, frames;
	bool is444;
	bool use_surface;
	uint32_t bpp_x1000;
	uint32_t max_error;
	double max_encode_ms;
	int drop_every;
	const char *golden;
	bool write_golden;
} options;

/* One encode/decode cycle. `drop_every` > 0 withholds every Nth packet from
 * the decoder, which is how loss is injected without a network. */
static bool cycle(const api *a, lunalux_codec_encoder enc, lunalux_codec_decoder dec,
                  const lunalux_codec_frame *in, const lunalux_codec_frame *out,
                  size_t boundary, int drop_every,
                  double *encode_ms, double *decode_ms, packets *pk, int *dropped)
{
	const uint64_t t0 = mach_absolute_time();
	const int32_t count = a->encode_begin(enc, in);
	if (count < 0)
	{
		fail("encode_begin returned %d: %s", count, a->encoder_last_error(enc));
		return false;
	}
	/* The packet count is the sender's to know at frame start; taking the
	 * bytes is what comes after, so only the count is inside the encode
	 * timing -- the same split C-01's harness timed. */
	*encode_ms = ms_since(t0);

	if (!packets_take(a, enc, count, boundary, pk))
		return false;

	*dropped = 0;
	for (int i = 0; i < pk->count; i++)
	{
		if (drop_every > 0 && (i % drop_every) == 0)
		{
			(*dropped)++;
			continue;
		}
		lunalux_codec_result r = a->decode_packet(dec, pk->data + pk->offset[i], pk->size[i]);
		if (r != LUNALUX_CODEC_OK)
		{
			fail("decode_packet(%d) returned %d: %s", i, r, a->decoder_last_error(dec));
			return false;
		}
	}

	const uint64_t t1 = mach_absolute_time();
	lunalux_codec_result r = a->decode_finish(dec, out);
	*decode_ms = ms_since(t1);
	if (r != LUNALUX_CODEC_OK)
	{
		fail("decode_finish returned %d: %s", r, a->decoder_last_error(dec));
		return false;
	}
	return true;
}

static int run_roundtrip(const api *a, const options *o)
{
	printf("roundtrip %dx%d %s %d-bit, %s path, %d frames\n",
	       o->width, o->height, o->is444 ? "444" : "420", o->depth,
	       o->use_surface ? "IOSurface" : "host-planes", o->frames);

	picture pic;
	if (!picture_make(&pic, o->width, o->height, o->is444, o->depth))
	{ fail("out of memory building the picture"); return 1; }

	lunalux_codec_config config = {
		.width = o->width, .height = o->height,
		.chroma = o->is444 ? LUNALUX_CODEC_CHROMA_444 : LUNALUX_CODEC_CHROMA_420,
		.bit_depth = o->depth,
		.bits_per_pixel_x1000 = o->bpp_x1000,
		.frame_rate_num = 60, .frame_rate_den = 1,
	};

	lunalux_codec_encoder enc = a->encoder_create(&config);
	if (!enc) { fail("encoder_create: %s", a->create_error()); picture_free(&pic); return 1; }

	lunalux_codec_decoder dec = a->decoder_create(&config);
	if (!dec)
	{
		fail("decoder_create: %s", a->create_error());
		a->encoder_destroy(enc);
		picture_free(&pic);
		return 1;
	}

	const int w[3] = { pic.width, pic.chroma_width, pic.chroma_width };
	const int h[3] = { pic.height, pic.chroma_height, pic.chroma_height };

	IOSurfaceRef in_surface[3] = { NULL, NULL, NULL };
	IOSurfaceRef out_surface[3] = { NULL, NULL, NULL };
	lunalux_codec_frame in_frame = { 0 };
	lunalux_codec_frame out_frame = { 0 };
	plane_set out_planes = { .plane = { NULL }, .stride = { 0 }, .bytes = { 0 } };

	if (o->use_surface)
	{
		in_frame.surface_kind = LUNALUX_CODEC_SURFACE_IOSURFACE;
		out_frame.surface_kind = LUNALUX_CODEC_SURFACE_IOSURFACE;
		for (int i = 0; i < 3; i++)
		{
			in_surface[i] = make_plane_surface(w[i], h[i], pic.bytes_per_sample);
			out_surface[i] = make_plane_surface(w[i], h[i], pic.bytes_per_sample);
			if (!in_surface[i] || !out_surface[i])
			{ fail("IOSurfaceCreate failed"); goto cleanup; }
			surface_write(in_surface[i], pic.plane[i], pic.stride[i], h[i]);
			in_frame.surfaces[i] = in_surface[i];
			out_frame.surfaces[i] = out_surface[i];
		}
	}
	else
	{
		in_frame.surface_kind = LUNALUX_CODEC_SURFACE_NONE;
		out_frame.surface_kind = LUNALUX_CODEC_SURFACE_NONE;
		for (int i = 0; i < 3; i++)
		{
			in_frame.planes[i] = pic.plane[i];
			in_frame.strides[i] = pic.stride[i];
		}
	}

	if (!plane_set_like(&out_planes, &pic)) { fail("out of memory"); goto cleanup; }
	if (!o->use_surface)
	{
		for (int i = 0; i < 3; i++)
		{
			out_frame.planes[i] = out_planes.plane[i];
			out_frame.strides[i] = out_planes.stride[i];
		}
	}

	double *enc_ms = calloc((size_t)o->frames, sizeof(double));
	double *dec_ms = calloc((size_t)o->frames, sizeof(double));
	packets pk = { 0 };
	int dropped = 0;

	const size_t boundary = 1200; /* only for the oversized-packet report */

	for (int f = 0; f < o->frames; f++)
	{
		packets_free(&pk);
		if (!cycle(a, enc, dec, &in_frame, &out_frame, boundary, 0,
		           &enc_ms[f], &dec_ms[f], &pk, &dropped))
			goto measure_done;
	}

measure_done:
	if (o->use_surface)
		for (int i = 0; i < 3; i++)
			if (out_surface[i])
				surface_read(out_surface[i], out_planes.plane[i], out_planes.stride[i], h[i]);

	quality q;
	measure(&pic, &out_planes, &q);

	/* Discard the first 10% as warm-up, as C-01 did, so the numbers are
	 * comparable to its table rather than to its first frame. */
	const int skip = o->frames / 10;
	const int n = o->frames - skip;
	const double e_med = median(enc_ms + skip, n);
	const double d_med = median(dec_ms + skip, n);
	const double bpp = 8.0 * (double)pk.total / ((double)o->width * o->height);

	printf("  packets         %d (largest %zu bytes, %d over the 1200-byte request)\n",
	       pk.count, pk.largest, pk.oversized);
	printf("  bitstream       %zu bytes, %.3f bpp\n", pk.total, bpp);
	printf("  encode          %.3f ms/frame (median of %d)\n", e_med, n);
	printf("  decode          %.3f ms/frame\n", d_med);
	printf("  worst error     %u codes of %d\n", q.worst_error, pic.max_code);
	printf("  psnr            Y %.2f  Cb %.2f  Cr %.2f dB\n", q.psnr[0], q.psnr[1], q.psnr[2]);

	check(q.worst_error <= o->max_error, "worst error is within the quality floor");
	if (q.worst_error > o->max_error)
		fail("worst error %u exceeds the floor of %u codes", q.worst_error, o->max_error);

	if (o->max_encode_ms > 0)
	{
		check(e_med <= o->max_encode_ms, "encode time is within the ceiling");
		if (e_med > o->max_encode_ms)
			fail("encode %.3f ms exceeds the %.3f ms ceiling", e_med, o->max_encode_ms);
	}

	free(enc_ms);
	free(dec_ms);
	packets_free(&pk);

cleanup:
	plane_set_free(&out_planes);
	for (int i = 0; i < 3; i++)
	{
		if (in_surface[i]) CFRelease(in_surface[i]);
		if (out_surface[i]) CFRelease(out_surface[i]);
	}
	a->decoder_destroy(dec);
	a->encoder_destroy(enc);
	picture_free(&pic);
	return g_failures ? 1 : 0;
}

/* ------------------------------------------------------------------ loss */

/* Loss tolerance is a contract, not a mode: the host never promises delivery
 * or order, so every one of these must produce a frame and return. What is
 * checked is that nothing crashes, nothing stalls, and the output degrades
 * towards the documented fill rather than towards a torn picture. */
static int run_loss(const api *a, const options *o)
{
	printf("loss %dx%d %s %d-bit\n", o->width, o->height, o->is444 ? "444" : "420", o->depth);

	picture pic;
	if (!picture_make(&pic, o->width, o->height, o->is444, o->depth))
	{ fail("out of memory"); return 1; }

	lunalux_codec_config config = {
		.width = o->width, .height = o->height,
		.chroma = o->is444 ? LUNALUX_CODEC_CHROMA_444 : LUNALUX_CODEC_CHROMA_420,
		.bit_depth = o->depth,
		.bits_per_pixel_x1000 = o->bpp_x1000,
		.frame_rate_num = 60, .frame_rate_den = 1,
	};

	lunalux_codec_encoder enc = a->encoder_create(&config);
	lunalux_codec_decoder dec = a->decoder_create(&config);
	if (!enc || !dec)
	{
		fail("create: %s", a->create_error());
		a->encoder_destroy(enc); a->decoder_destroy(dec); picture_free(&pic);
		return 1;
	}

	plane_set out;
	if (!plane_set_like(&out, &pic))
	{
		fail("out of memory");
		a->encoder_destroy(enc); a->decoder_destroy(dec); picture_free(&pic);
		return 1;
	}

	lunalux_codec_frame in_frame = { .surface_kind = LUNALUX_CODEC_SURFACE_NONE };
	lunalux_codec_frame out_frame = { .surface_kind = LUNALUX_CODEC_SURFACE_NONE };
	for (int i = 0; i < 3; i++)
	{
		in_frame.planes[i] = pic.plane[i];
		in_frame.strides[i] = pic.stride[i];
		out_frame.planes[i] = out.plane[i];
		out_frame.strides[i] = out.stride[i];
	}

	/* 1 means every packet is withheld, which is the "nothing arrived" case. */
	const int drops[] = { 0, 10, 5, 3, 2, 1 };

	for (size_t d = 0; d < sizeof(drops) / sizeof(drops[0]); d++)
	{
		packets pk = { 0 };
		double e = 0, dd = 0;
		int dropped = 0;

		/* Poison the output so a decode that writes nothing is visible as
		 * poison rather than passing as a black frame. */
		for (int i = 0; i < 3; i++)
			memset(out.plane[i], 0xAA, out.bytes[i]);

		if (!cycle(a, enc, dec, &in_frame, &out_frame, 1200, drops[d], &e, &dd, &pk, &dropped))
		{
			packets_free(&pk);
			break;
		}

		quality q;
		measure(&pic, &out, &q);

		const double lost = pk.count ? 100.0 * dropped / pk.count : 0.0;
		printf("  drop 1-in-%-3d %4d of %4d packets (%5.1f%%)  worst error %5u  Y %6.2f dB  %s\n",
		       drops[d], dropped, pk.count, lost, q.worst_error, q.psnr[0],
		       q.all_zero ? "all-zero fill" : "picture");

		if (drops[d] == 1)
			check(q.all_zero, "losing every packet gives the documented zero fill");
		else if (drops[d] == 0)
			check(!q.all_zero && q.worst_error <= o->max_error,
			      "losing nothing gives the clean picture");
		else
			check(!q.all_zero, "partial loss still produces a picture, never a stall");

		packets_free(&pk);
	}

	/* The decoder must still be usable after all of that: loss is normal
	 * input, so it may not leave the instance poisoned. */
	{
		packets pk = { 0 };
		double e = 0, dd = 0;
		int dropped = 0;
		if (cycle(a, enc, dec, &in_frame, &out_frame, 1200, 0, &e, &dd, &pk, &dropped))
		{
			quality q;
			measure(&pic, &out, &q);
			check(q.worst_error <= o->max_error,
			      "a clean frame after six lossy ones decodes cleanly again");
		}
		packets_free(&pk);
	}

	plane_set_free(&out);
	a->decoder_destroy(dec);
	a->encoder_destroy(enc);
	picture_free(&pic);
	return g_failures ? 1 : 0;
}

/* ---------------------------------------------------------------- golden */

/* A known answer for this build.
 *
 * C-01's committed evidence is CSVs and PNG crops, not decoded planes, so
 * there are no upstream bytes to compare against -- see this repo's
 * SESSION-NOTES entry. What this catches instead is the thing that would
 * actually go wrong: a re-vendor, a patch edit or a PYROWAVE_PRECISION change
 * silently altering what comes out.
 *
 * The answer is the packet count, the byte total and a hash of the *decoded
 * planes*. It is deliberately not a hash of the wire bytes: those are NOT
 * byte-stable across runs of the same build on the same machine with the same
 * input. Packet count and byte total repeat exactly, and the decoded picture
 * repeats exactly, so the variation is in bytes the decoder does not read --
 * block-alignment padding that is never initialised. Anyone building golden
 * vectors against this codec has to know that; it is in the SESSION-NOTES. */
static int run_golden(const api *a, const options *o)
{
	printf("golden\n");

	picture pic;
	if (!picture_make(&pic, 640, 360, true, 10))
	{ fail("out of memory"); return 1; }

	lunalux_codec_config config = {
		.width = 640, .height = 360,
		.chroma = LUNALUX_CODEC_CHROMA_444,
		.bit_depth = 10,
		.bits_per_pixel_x1000 = 4000,
		.frame_rate_num = 60, .frame_rate_den = 1,
	};

	lunalux_codec_encoder enc = a->encoder_create(&config);
	if (!enc) { fail("encoder_create: %s", a->create_error()); picture_free(&pic); return 1; }

	lunalux_codec_frame frame = { .surface_kind = LUNALUX_CODEC_SURFACE_NONE };
	for (int i = 0; i < 3; i++)
	{
		frame.planes[i] = pic.plane[i];
		frame.strides[i] = pic.stride[i];
	}

	const int32_t count = a->encode_begin(enc, &frame);
	if (count < 0)
	{
		fail("encode_begin returned %d: %s", count, a->encoder_last_error(enc));
		a->encoder_destroy(enc); picture_free(&pic);
		return 1;
	}

	packets pk = { 0 };
	if (!packets_take(a, enc, count, 1200, &pk))
	{ a->encoder_destroy(enc); picture_free(&pic); return 1; }

	uint64_t wire_hash = 0xcbf29ce484222325ull;
	for (int i = 0; i < pk.count; i++)
		wire_hash = fnv1a(wire_hash, pk.data + pk.offset[i], pk.size[i]);

	/* Decode the same packets and hash the picture. The decoded planes are
	 * the answer that is checked; `wire_hash` is printed but never compared,
	 * because it is not stable -- see the comment above this function. */
	lunalux_codec_decoder dec = a->decoder_create(&config);
	plane_set out;
	uint64_t hash = 0;
	if (!dec || !plane_set_like(&out, &pic))
	{
		fail("could not build the decode side: %s", a->create_error());
		packets_free(&pk);
		a->encoder_destroy(enc);
		picture_free(&pic);
		return 1;
	}

	lunalux_codec_frame out_frame = { .surface_kind = LUNALUX_CODEC_SURFACE_NONE };
	for (int i = 0; i < 3; i++)
	{
		out_frame.planes[i] = out.plane[i];
		out_frame.strides[i] = out.stride[i];
	}

	for (int i = 0; i < pk.count; i++)
	{
		lunalux_codec_result r = a->decode_packet(dec, pk.data + pk.offset[i], pk.size[i]);
		if (r != LUNALUX_CODEC_OK)
			fail("decode_packet(%d): %s", i, a->decoder_last_error(dec));
	}
	if (a->decode_finish(dec, &out_frame) != LUNALUX_CODEC_OK)
		fail("decode_finish: %s", a->decoder_last_error(dec));

	hash = 0xcbf29ce484222325ull;
	for (int i = 0; i < 3; i++)
		hash = fnv1a(hash, out.plane[i], out.bytes[i]);

	quality q;
	measure(&pic, &out, &q);

	plane_set_free(&out);
	a->decoder_destroy(dec);

	printf("  packets %d  bytes %zu  picture %016llx  worst error %u  (wire %016llx, not compared)\n",
	       pk.count, pk.total, (unsigned long long)hash, q.worst_error,
	       (unsigned long long)wire_hash);

	if (o->write_golden)
	{
		FILE *f = fopen(o->golden, "w");
		if (!f) { fail("cannot write %s", o->golden); }
		else
		{
			fprintf(f, "# lunalux-codec-pyrowave known answer\n");
			fprintf(f, "# 640x360 4:4:4 10-bit, 4.000 bpp ceiling, 1200-byte packet request,\n");
			fprintf(f, "# the probe's built-in picture, PYROWAVE_PRECISION at its default.\n");
			fprintf(f, "# `hash` is FNV-1a over the three decoded planes, not over the wire\n");
			fprintf(f, "# bytes: the packetized bitstream is not byte-stable run to run.\n");
			fprintf(f, "packets %d\nbytes %zu\nhash %016llx\n",
			        pk.count, pk.total, (unsigned long long)hash);
			fclose(f);
			printf("  wrote %s\n", o->golden);
		}
	}
	else
	{
		FILE *f = fopen(o->golden, "r");
		if (!f)
		{
			fail("cannot read the golden file %s (regenerate with --write-golden)", o->golden);
		}
		else
		{
			int want_packets = -1;
			size_t want_bytes = 0;
			unsigned long long want_hash = 0;
			char line[256];
			while (fgets(line, sizeof(line), f))
			{
				if (line[0] == '#') continue;
				sscanf(line, "packets %d", &want_packets);
				sscanf(line, "bytes %zu", &want_bytes);
				sscanf(line, "hash %llx", &want_hash);
			}
			fclose(f);

			check(pk.count == want_packets, "packet count matches the known answer");
			if (pk.count != want_packets)
				fail("packets %d, expected %d", pk.count, want_packets);
			check(pk.total == want_bytes, "byte total matches the known answer");
			if (pk.total != want_bytes)
				fail("bytes %zu, expected %zu", pk.total, want_bytes);
			check(hash == want_hash, "decoded picture matches the known answer");
			if (hash != want_hash)
				fail("hash %016llx, expected %016llx",
				     (unsigned long long)hash, want_hash);
		}
	}

	packets_free(&pk);
	a->encoder_destroy(enc);
	picture_free(&pic);
	return g_failures ? 1 : 0;
}

/* ------------------------------------------------------------------ main */

static void usage(void)
{
	fprintf(stderr,
		"usage: lunalux-codec-probe --plugin <path.dylib> <command> [options]\n"
		"\n"
		"commands:\n"
		"  describe     print and validate describe_v1\n"
		"  landmines    null, double destroy, short buffer by name\n"
		"  roundtrip    encode -> decode, error floor and timing\n"
		"  loss         drop every Nth packet\n"
		"  golden       compare this build's bitstream to a known answer\n"
		"\n"
		"options:\n"
		"  --width N --height N --depth 8|10 --chroma 444|420\n"
		"  --frames N          how many frames to time (default 30)\n"
		"  --path gpu|planes   IOSurface or host planes (default gpu)\n"
		"  --bpp N             rate ceiling in bits per pixel x1000 (default 6000)\n"
		"  --max-error N       quality floor in codes (default 4 at 10-bit, 2 at 8)\n"
		"  --max-encode-ms X   fail if median encode exceeds this\n"
		"  --golden PATH       the known-answer file\n"
		"  --write-golden      write it instead of checking it\n");
}

int main(int argc, char **argv)
{
	options o = {
		.plugin = NULL,
		.width = 1920, .height = 1080, .depth = 10, .frames = 30,
		.is444 = true, .use_surface = true,
		.bpp_x1000 = 6000,
		.max_error = 0,
		.max_encode_ms = 0,
		.drop_every = 0,
		.golden = "tests/golden.txt",
		.write_golden = false,
	};
	const char *command = NULL;

	for (int i = 1; i < argc; i++)
	{
		const char *arg = argv[i];
		if (!strcmp(arg, "--plugin") && i + 1 < argc) o.plugin = argv[++i];
		else if (!strcmp(arg, "--width") && i + 1 < argc) o.width = atoi(argv[++i]);
		else if (!strcmp(arg, "--height") && i + 1 < argc) o.height = atoi(argv[++i]);
		else if (!strcmp(arg, "--depth") && i + 1 < argc) o.depth = atoi(argv[++i]);
		else if (!strcmp(arg, "--chroma") && i + 1 < argc) o.is444 = !strcmp(argv[++i], "444");
		else if (!strcmp(arg, "--frames") && i + 1 < argc) o.frames = atoi(argv[++i]);
		else if (!strcmp(arg, "--path") && i + 1 < argc) o.use_surface = !strcmp(argv[++i], "gpu");
		else if (!strcmp(arg, "--bpp") && i + 1 < argc) o.bpp_x1000 = (uint32_t)atoi(argv[++i]);
		else if (!strcmp(arg, "--max-error") && i + 1 < argc) o.max_error = (uint32_t)atoi(argv[++i]);
		else if (!strcmp(arg, "--max-encode-ms") && i + 1 < argc) o.max_encode_ms = atof(argv[++i]);
		else if (!strcmp(arg, "--golden") && i + 1 < argc) o.golden = argv[++i];
		else if (!strcmp(arg, "--write-golden")) o.write_golden = true;
		else if (arg[0] == '-') { usage(); return 2; }
		else if (!command) command = arg;
		else { usage(); return 2; }
	}

	if (!o.plugin || !command) { usage(); return 2; }
	if (o.frames < 1) o.frames = 1;

	/* C-01 measured worst error at 3-4 codes out of 1023 at the codec's own
	 * rate ceiling, which is the FP16 wavelet storage floor rather than a
	 * visible artefact. That is the floor these runs hold to. */
	if (o.max_error == 0)
		o.max_error = o.depth > 8 ? 4 : 2;

	timebase_init();

	api a;
	if (!api_open(&a, o.plugin))
		return 1;

	int rc = 0;
	if (!strcmp(command, "describe"))
	{
		printf("describe\n");
		rc = validate_describe(a.describe()) ? 0 : 1;
	}
	else if (!strcmp(command, "landmines"))
	{
		if (!validate_describe(a.describe())) return 1;
		rc = cmd_landmines(&a);
	}
	else if (!strcmp(command, "roundtrip")) rc = run_roundtrip(&a, &o);
	else if (!strcmp(command, "loss"))
	{
		/* Loss runs small on purpose: what is being proved is behaviour
		 * under loss, and it is proved on the first frame. */
		options lo = o;
		lo.width = 1280; lo.height = 720; lo.frames = 1;
		rc = run_loss(&a, &lo);
	}
	else if (!strcmp(command, "golden")) rc = run_golden(&a, &o);
	else { usage(); return 2; }

	if (g_failures)
	{
		fprintf(stderr, "\n%d check(s) failed\n", g_failures);
		return 1;
	}
	printf("ok\n");
	return rc;
}
