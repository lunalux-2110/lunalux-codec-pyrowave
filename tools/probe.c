/* lunalux-codec-probe — the minimal host.
 *
 * It reaches the plugin the only way a real host does: dlopen the shared
 * library,
 * dlsym `lunalux_codec_describe_v1` — **once, and it is the only symbol
 * looked up** (ruling 2) — validate what comes back, and reach every other
 * entry point through the function pointers in the struct it returns.
 * Nothing here links the plugin, so an entry point the vtable does not
 * carry is a failure here rather than a surprise in the engine.
 *
 * Subcommands:
 *   describe    print and validate the describe struct
 *   landmines   the ABI discipline: null, double destroy, short buffer by name
 *   roundtrip   encode -> decode, error floor and timing, both frame paths
 *   loss        drop every Nth packet; the contracted fill, never a crash
 *   golden      a known answer for this build's bitstream
 *   determinism the same frame encoded three times is the same wire bytes
 *   chroma422   a 4:2:2 frame through a 4:4:4 codec, at the quality floor
 *   bounds      the largest quantized coefficient, off the wire (C-14)
 *   churn       create and destroy instances with nothing else open (C-16)
 *
 * Every run is bounded: no subcommand encodes more frames than it was asked
 * for, and the defaults are tens of frames, not thousands (45 s cap).
 *
 * **It builds on both platforms** (C-10). Everything above is portable C;
 * the two things that were not are the clock and the zero-copy path. There
 * are now two of the latter: an `IOSurfaceRef` on Darwin (ruling 5) and a
 * dma-buf on Linux (ruling 10 / ADR 0029), and `--path gpu` means whichever
 * one this build has.
 *
 * On Linux that costs the probe a Vulkan device of its own, in
 * `tools/dmabuf_producer.c`, because somebody has to *produce* a GPU-resident
 * frame before the plugin can be asked to consume one. The engine's real GPU
 * producers arrive in their own brief (ADR 0029's consequences); this is the
 * smallest honest stand-in, and it is deliberately a host -- it owns the
 * buffers and the descriptors, and the plugin borrows them.
 */

#if defined(__APPLE__)
#define PROBE_HAVE_SURFACES 1
#define PROBE_HAVE_IOSURFACE 1
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>
#else
#define PROBE_HAVE_SURFACES 1
#define PROBE_HAVE_DMABUF 1
#include <time.h>
#endif

#ifndef PROBE_HAVE_DMABUF
#define PROBE_HAVE_DMABUF 0
#endif
#ifndef PROBE_HAVE_IOSURFACE
#define PROBE_HAVE_IOSURFACE 0
#endif

/* Which GPU-resident frame kind this build speaks. Ruling 5 on Darwin,
 * ruling 10 on Linux; never both. */
#if PROBE_HAVE_IOSURFACE
#define LLP_PROBE_SURFACE_KIND LUNALUX_CODEC_FRAME_IOSURFACE
#define LLP_PROBE_SURFACE_NAME "IOSurface"
#elif PROBE_HAVE_DMABUF
#define LLP_PROBE_SURFACE_KIND LUNALUX_CODEC_FRAME_DMABUF
#define LLP_PROBE_SURFACE_NAME "dma-buf"
#endif

#include <dlfcn.h>
#include <signal.h>
#include <math.h>
#include <unistd.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lunalux_codec.h"

#if PROBE_HAVE_DMABUF
#include "dmabuf_producer.h"
#endif

/* ------------------------------------------------------------ the symbols */

/* The loaded plugin: the library, and the one struct it handed back.
 *
 * `v` is a copy rather than a pointer into the library's data, matching what
 * the engine's host does — the ABI promises static lifetime, and copying
 * means nothing here holds a pointer into a library it might close. */
typedef struct api
{
	void *handle;
	lunalux_codec_v1 v;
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

#define NEED(field)                                                             \
	do {                                                                        \
		if (!out->v.field)                                                      \
		{                                                                       \
			fprintf(stderr, "the plugin's vtable leaves %s null\n", #field);    \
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

	lunalux_codec_describe_v1_fn describe =
		(lunalux_codec_describe_v1_fn)dlsym(out->handle, LUNALUX_CODEC_DESCRIBE_SYMBOL);
	if (!describe)
	{
		fprintf(stderr, "plugin does not export %s\n", LUNALUX_CODEC_DESCRIBE_SYMBOL);
		return false;
	}

	const lunalux_codec_v1 *v = describe();
	if (!v)
	{
		fprintf(stderr, "%s returned null\n", LUNALUX_CODEC_DESCRIBE_SYMBOL);
		return false;
	}

	/* Version before any other field is read for meaning, exactly as the
	 * engine's host does: a struct from a version we do not speak has no
	 * fields whose meaning we may assume. */
	if (v->abi_version != LUNALUX_CODEC_ABI_VERSION)
	{
		fprintf(stderr, "plugin speaks ABI version %u, this probe speaks %u\n",
		        v->abi_version, (unsigned)LUNALUX_CODEC_ABI_VERSION);
		return false;
	}

	out->v = *v;

	NEED(encoder_create);
	NEED(encoder_destroy);
	NEED(encode_begin);
	NEED(encode_take);
	NEED(decoder_create);
	NEED(decoder_destroy);
	NEED(decode_packet);
	NEED(decode_finish);
	NEED(encoder_last_error);
	NEED(decoder_last_error);
	NEED(create_error);
	return true;
}

/* -------------------------------------------------------------- the clock */

/* A monotonic nanosecond count. `mach_absolute_time` is in timebase ticks
 * that have to be scaled; `CLOCK_MONOTONIC` is already nanoseconds. Both are
 * read through `now_ns` so nothing below has to know which. */
#if PROBE_HAVE_IOSURFACE

static double g_ns_per_tick;

static void timebase_init(void)
{
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	g_ns_per_tick = (double)tb.numer / (double)tb.denom;
}

static uint64_t now_ns(void)
{
	return (uint64_t)((double)mach_absolute_time() * g_ns_per_tick);
}

#else

static void timebase_init(void) { }

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#endif

static double ms_since(uint64_t start)
{
	return (double)(now_ns() - start) / 1e6;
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

/* A picture in a named chroma structure.
 *
 * 4:2:2 joined the ABI at ruling 1, and it is the structure this engine's
 * wire actually carries: chroma at half the horizontal rate, every line
 * kept. The sampling below is against the luma raster in all three cases,
 * so the same picture comes out and a comparison across structures is a
 * comparison of the codec rather than of two different images. */
static bool picture_make_chroma(picture *pic, int width, int height, uint32_t chroma, int depth)
{
	const bool is444 = chroma == LUNALUX_CODEC_CHROMA_444;
	const bool is420 = chroma == LUNALUX_CODEC_CHROMA_420;

	memset(pic, 0, sizeof(*pic));
	pic->width = width;
	pic->height = height;
	pic->chroma_width = is444 ? width : width / 2;
	pic->chroma_height = is420 ? height / 2 : height;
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
			/* Sampled against the luma raster so every structure shows the
			 * same picture rather than three different ones. */
			const int ly = is420 ? y * 2 : y;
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

static bool picture_make(picture *pic, int width, int height, bool is444, int depth)
{
	return picture_make_chroma(pic, width, height,
	                           is444 ? LUNALUX_CODEC_CHROMA_444 : LUNALUX_CODEC_CHROMA_420,
	                           depth);
}

/* ----------------------------------------------------------- IOSurface --
 *
 * Darwin's currency for a GPU-resident plane (ruling 5). Linux's is a
 * dma-buf and lives in `tools/dmabuf_producer.c`; the two are never both
 * compiled. */
#if PROBE_HAVE_IOSURFACE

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

#endif /* PROBE_HAVE_IOSURFACE */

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
		int32_t len = a->v.encode_take(enc, (uint32_t)i, out->data + out->offset[i],
		                             PROBE_PACKET_CAP);
		if (len < 0)
		{
			fail("encode_take(%d) returned %d: %s", i, len, a->v.encoder_last_error(enc));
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

static bool validate_describe(const lunalux_codec_v1 *d)
{
	bool ok = true;

	if (!d) { fail("describe returned NULL"); return false; }

	printf("  abi_version     %u\n", d->abi_version);
	printf("  codec_id        %s\n", d->codec_id ? d->codec_id : "(null)");
	printf("  media_subtype   %s\n", d->media_subtype ? d->media_subtype : "(null)");
	printf("  display_name    %s\n", d->display_name ? d->display_name : "(null)");
	printf("  plugin_version  %s\n", d->plugin_version ? d->plugin_version : "(null)");
	printf("  capabilities    0x%x%s%s%s%s\n", d->capabilities,
	       (d->capabilities & LUNALUX_CODEC_CAP_ENCODE) ? " encode" : "",
	       (d->capabilities & LUNALUX_CODEC_CAP_DECODE) ? " decode" : "",
	       (d->capabilities & LUNALUX_CODEC_CAP_SURFACE) ? " iosurface" : "",
	       (d->capabilities & LUNALUX_CODEC_CAP_HOST_PLANES) ? " host-planes" : "");
	printf("  chroma_mask     0x%x%s%s%s\n", d->chroma_mask,
	       (d->chroma_mask & LUNALUX_CODEC_CHROMA_420) ? " 420" : "",
	       (d->chroma_mask & LUNALUX_CODEC_CHROMA_444) ? " 444" : "",
	       (d->chroma_mask & LUNALUX_CODEC_CHROMA_422) ? " 422" : "");
	printf("  depth_mask      0x%x%s%s\n", d->depth_mask,
	       (d->depth_mask & LUNALUX_CODEC_DEPTH_8) ? " 8" : "",
	       (d->depth_mask & LUNALUX_CODEC_DEPTH_10) ? " 10" : "");

	/* A host that finds an ABI version it does not speak skips the plugin and
	 * says so; this is that check, standing in for the host's. */
	if (d->abi_version != LUNALUX_CODEC_ABI_VERSION)
	{ fail("abi_version is %u, this host speaks %u", d->abi_version, LUNALUX_CODEC_ABI_VERSION); ok = false; }

	if (!d->codec_id || strcmp(d->codec_id, "pyrowave") != 0)
	{ fail("codec_id is not \"pyrowave\""); ok = false; }
	if (!d->media_subtype || strcmp(d->media_subtype, "pyrowave") != 0)
	{ fail("media_subtype is not \"pyrowave\" (ADR 0026: video/pyrowave)"); ok = false; }
	if (!d->display_name || !*d->display_name) { fail("display_name is empty"); ok = false; }
	if (!d->plugin_version || !*d->plugin_version) { fail("plugin_version is empty"); ok = false; }

	/* Encode, decode and host planes are the floor on every platform. The
	 * zero-copy path is owed where the ABI has a frame kind for one and the
	 * build can honour it -- which on Darwin is always (ruling 5: an
	 * IOSurface needs nothing of the driver) and on Linux is a property of
	 * the machine (ruling 10 / ADR 0029 §5: the Vulkan import extensions have
	 * to be there). So it is required on one and reported on the other, which
	 * is exactly the difference between the two rulings. */
	uint32_t want = LUNALUX_CODEC_CAP_ENCODE | LUNALUX_CODEC_CAP_DECODE |
	                LUNALUX_CODEC_CAP_HOST_PLANES;
#if PROBE_HAVE_IOSURFACE
	want |= LUNALUX_CODEC_CAP_SURFACE;
#endif
	if ((d->capabilities & want) != want)
	{ fail("capabilities 0x%x is missing one of encode/decode/host-planes%s", d->capabilities,
	       (want & LUNALUX_CODEC_CAP_SURFACE) ? "/iosurface" : ""); ok = false; }

#if PROBE_HAVE_DMABUF
	printf("  %-16s %s\n", "dma-buf frames",
	       (d->capabilities & LUNALUX_CODEC_CAP_SURFACE)
	           ? "advertised (kind 2)"
	           : "not advertised on this machine -- host planes only");
#endif

	if (!(d->chroma_mask & LUNALUX_CODEC_CHROMA_444)) { fail("444 not declared"); ok = false; }
	if (!(d->chroma_mask & LUNALUX_CODEC_CHROMA_420)) { fail("420 not declared"); ok = false; }
	/* Ruling 1: the frames this engine has are 4:2:2, and a plugin that does
	 * not advertise it will be refused every one of them by the host. */
	if (!(d->chroma_mask & LUNALUX_CODEC_CHROMA_422)) { fail("422 not declared"); ok = false; }
	if (!(d->depth_mask & LUNALUX_CODEC_DEPTH_10)) { fail("10-bit not declared"); ok = false; }
	if (!(d->depth_mask & LUNALUX_CODEC_DEPTH_8)) { fail("8-bit not declared"); ok = false; }

	return ok;
}

/* ---------------------------------------------------- the reconciled ABI */

/* The depth mask bit for a number of bits, and back.
 *
 * C-03's provisional header carried `bit_depth` as a literal 8 or 10; the
 * reconciled one carries a `LUNALUX_CODEC_DEPTH_*` bit, like `chroma`. This
 * probe still talks about depth in bits on its command line, so the two
 * meet here rather than at twenty call sites. */
static uint32_t depth_bit(int bits)
{
	return bits >= 10 ? LUNALUX_CODEC_DEPTH_10 : LUNALUX_CODEC_DEPTH_8;
}

static int depth_bits(uint32_t bit)
{
	return bit == LUNALUX_CODEC_DEPTH_10 ? 10 : 8;
}

/* A frame carrying the geometry this config implies.
 *
 * Since C-04 a frame says what it is — extent, chroma, depth, plane count
 * (ruling 1 for the chroma, and the rest so a plugin can check rather than
 * assume). A construction site that filled in only planes and strides would
 * now be handing over a 0x0 frame, so every site goes through here. */
static lunalux_codec_frame frame_of(const lunalux_codec_config *c, uint32_t kind,
                                    uint32_t chroma)
{
	lunalux_codec_frame f;
	memset(&f, 0, sizeof(f));
	f.kind = kind;
	f.width = c->width;
	f.height = c->height;
	f.chroma = chroma;
	f.depth = c->depth;
	f.plane_count = (kind == LUNALUX_CODEC_FRAME_HOST_PLANES) ? 3 : 0;
	return f;
}

/* A real frame for `roundtrip --image` (C-12): planar 4:4:4, 16 bits a
 * sample little-endian, Y then Cb then Cr, each width*height samples -- the
 * ABI's own 10-bit crossing (full-range 16-bit). The synthetic picture is a
 * smooth gradient, and the encode's cost depends on the content: a wall of
 * bars and burnt-in words is mostly flat with hard edges. */
static bool picture_load(picture *pic, const char *path)
{
	if (pic->bytes_per_sample != 2 || pic->chroma_width != pic->width ||
	    pic->chroma_height != pic->height)
	{
		fail("--image takes a 4:4:4 10-bit frame; use --chroma 444 --depth 10");
		return false;
	}

	FILE *f = fopen(path, "rb");
	if (!f)
	{
		fail("cannot open %s", path);
		return false;
	}

	bool ok = true;
	const size_t row = (size_t)pic->width * 2;
	for (int i = 0; i < 3 && ok; i++)
		for (int y = 0; y < pic->height && ok; y++)
			ok = fread(pic->plane[i] + (size_t)y * pic->stride[i], 1, row, f) == row;
	fclose(f);

	if (!ok)
		fail("%s is shorter than a %dx%d 4:4:4 16-bit frame", path, pic->width, pic->height);
	return ok;
}

/* ------------------------------------------------------------- landmines */

static lunalux_codec_config good_config(void)
{
	lunalux_codec_config c = {
		.width = 640, .height = 360,
		.chroma = LUNALUX_CODEC_CHROMA_444,
		.depth = LUNALUX_CODEC_DEPTH_10,
		.bpp_x1000 = 4000,
		.frame_rate_num = 60, .frame_rate_den = 1,
	};
	return c;
}

static void refuse_config(const api *a, lunalux_codec_config c, const char *what)
{
	lunalux_codec_encoder enc = a->v.encoder_create(&c);
	if (enc)
	{
		fail("encoder_create accepted %s", what);
		a->v.encoder_destroy(enc);
		return;
	}
	const char *why = a->v.create_error();
	if (!why || !*why)
	{
		fail("encoder_create refused %s without saying why", what);
		return;
	}
	printf("  ok    refuses %s: %s\n", what, why);
}

/* C-14: packets a receiver on a shared network can be handed -- a stranger on
 * the same group (MV-08), a corrupted datagram -- that PyroWave's own parser
 * does not survive. Each must come back refused by name, promptly. */
static void hostile_alarm(int sig)
{
	(void)sig;
	static const char msg[] = "FAIL: decode_packet did not return within 5 s: the "
	                          "parser is spinning (C-14's 16-byte hang)\n";
	(void)!write(2, msg, sizeof(msg) - 1);
	_exit(1);
}

static void put_header(uint8_t *at, uint32_t ballot, uint32_t words, uint32_t block)
{
	const uint32_t w0 = ballot | (words << 16) | (1u << 28);   /* sequence 1 */
	const uint32_t w1 = block << 8;
	memcpy(at, &w0, 4);
	memcpy(at + 4, &w1, 4);
}

static void hostile_packets(const api *a)
{
	lunalux_codec_config c = good_config();
	lunalux_codec_decoder dec = a->v.decoder_create(&c);
	if (!dec) { fail("decoder_create: %s", a->v.create_error()); return; }

	/* Well formed: one block that codes nothing, two words. */
	uint8_t one[8];
	put_header(one, 0, 2, 0);
	check(a->v.decode_packet(dec, one, sizeof(one)) == LUNALUX_CODEC_OK,
	      "a block of header alone decodes");

	/* Two headers, one block index, the second with no payload words: PyroWave
	 * returns early for the duplicate and advances by 0 bytes, forever. */
	uint8_t hang[16];
	put_header(hang, 0, 2, 1);
	put_header(hang + 8, 0, 0, 1);
	signal(SIGALRM, hostile_alarm);
	alarm(5);
	const int32_t r = a->v.decode_packet(dec, hang, sizeof(hang));
	alarm(0);
	signal(SIGALRM, SIG_DFL);
	check(r == LUNALUX_CODEC_ERR_CORRUPT_PACKET,
	      "a repeated block with 0 payload words is refused, not spun on");
	printf("        %s\n", a->v.decoder_last_error(dec));

	/* Sixteen 8x8 blocks whose code words claim 18 planes in every subblock
	 * (2 304 bytes) inside 14 words: the dequant shader would read ~2.4 KB on. */
	uint8_t over[56];
	memset(over, 0, sizeof(over));
	put_header(over, 0xffffu, 14, 2);
	memset(over + 8, 0xff, 32);        /* code words: 3 planes in every subblock */
	memset(over + 40, 0x0f, 16);       /* QScale: 15 quality planes */
	check(a->v.decode_packet(dec, over, sizeof(over)) == LUNALUX_CODEC_ERR_CORRUPT_PACKET,
	      "a block coding more bit planes than its payload words hold is refused");
	printf("        %s\n", a->v.decoder_last_error(dec));

	a->v.decoder_destroy(dec);
}

static int cmd_landmines(const api *a)
{
	printf("landmines\n");

	/* --- creates that must be refused, each by name --------------------- */
	check(a->v.encoder_create(NULL) == NULL, "encoder_create(NULL) returns NULL");
	check(a->v.decoder_create(NULL) == NULL, "decoder_create(NULL) returns NULL");
	check(a->v.create_error() && *a->v.create_error(), "create_error says why");

	lunalux_codec_config c;
	c = good_config(); c.width = 0;            refuse_config(a, c, "width 0");
	c = good_config(); c.height = 100000;      refuse_config(a, c, "height past the 14-bit limit");
	c = good_config(); c.depth = 9;            refuse_config(a, c, "a depth that is no bit");
	c = good_config(); c.chroma = 7;           refuse_config(a, c, "an unknown chroma value");
	/* C-14: past 65 536 32x32 blocks the rate control's 16-bit block index
	 * wraps; 6464x3456 4:4:4 is 65 910 of them. 6400x3456 (65 055) is fine. */
	c = good_config(); c.width = 6464; c.height = 3456;
	                                           refuse_config(a, c, "more blocks than the rate control addresses");
	c = good_config(); c.width = 6400; c.height = 3456;
	{
		lunalux_codec_encoder big = a->v.encoder_create(&c);
		check(big != NULL, "encoder_create accepts 6400x3456 4:4:4, 65 055 blocks");
		if (big) a->v.encoder_destroy(big);
	}
	/* Ruling 1: 4:2:2 is a chroma a FRAME may be in, and this codec says so
	 * in `chroma_mask` — but its bitstream has one chroma bit and 4:2:2 is
	 * not one of the two. Configuring it is refused, and the refusal has to
	 * say what to do instead rather than reading as a contradiction of
	 * `chroma_mask`. */
	c = good_config(); c.chroma = LUNALUX_CODEC_CHROMA_422;
	                                           refuse_config(a, c, "4:2:2 as the codec's own chroma");
	c = good_config(); c.frame_rate_den = 0;   refuse_config(a, c, "frame_rate_den 0");
	c = good_config(); c.chroma = LUNALUX_CODEC_CHROMA_420; c.width = 641;
	                                           refuse_config(a, c, "odd width at 4:2:0");

	/* --- calls on handles that are not ours ----------------------------- */
	lunalux_codec_frame dummy = { 0 };
	check(a->v.encode_begin(NULL, &dummy) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "encode_begin(NULL) is ERR_BAD_HANDLE, not a crash");
	check(a->v.encode_take(NULL, 0, (uint8_t *)&dummy, sizeof(dummy)) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "encode_take(NULL) is ERR_BAD_HANDLE");
	check(a->v.decode_packet(NULL, (const uint8_t *)"x", 1) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "decode_packet(NULL) is ERR_BAD_HANDLE");
	check(a->v.decode_finish(NULL, &dummy) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "decode_finish(NULL) is ERR_BAD_HANDLE");

	/* A pointer we never handed out. Refused by lookup, never dereferenced. */
	long stranger_storage = 0;
	lunalux_codec_encoder stranger = (lunalux_codec_encoder)&stranger_storage;
	check(a->v.encode_begin(stranger, &dummy) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "a pointer the plugin never handed out is ERR_BAD_HANDLE");
	check(strcmp(a->v.encoder_last_error(stranger), "") != 0,
	      "last_error on a stranger's handle says so instead of reading it");

	/* Destroying nothing, and destroying twice, are both no-ops. */
	a->v.encoder_destroy(NULL);
	a->v.decoder_destroy(NULL);
	a->v.encoder_destroy(stranger);
	printf("  ok    destroy(NULL) and destroy(stranger) are no-ops\n");

	/* --- a live encoder, misused --------------------------------------- */
	c = good_config();
	lunalux_codec_encoder enc = a->v.encoder_create(&c);
	if (!enc)
	{
		fail("encoder_create refused a good config: %s", a->v.create_error());
		return 1;
	}

	check(a->v.encode_take(enc, 0, (uint8_t *)&dummy, sizeof(dummy)) == LUNALUX_CODEC_ERR_SEQUENCE,
	      "encode_take before encode_begin is ERR_SEQUENCE");
	check(a->v.encode_begin(enc, NULL) == LUNALUX_CODEC_ERR_NULL_ARG,
	      "encode_begin(frame=NULL) is ERR_NULL_ARG");

	lunalux_codec_frame bad_kind = frame_of(&c, 99, LUNALUX_CODEC_CHROMA_444);
	check(a->v.encode_begin(enc, &bad_kind) == LUNALUX_CODEC_ERR_UNSUPPORTED,
	      "an unknown frame kind is ERR_UNSUPPORTED");

	/* Ruling 1's refusal, from the plugin's side of the line. The host
	 * refuses this too, and both should: a plugin is not entitled to assume
	 * its host checked. */
	lunalux_codec_frame bad_chroma =
		frame_of(&c, LUNALUX_CODEC_FRAME_HOST_PLANES, LUNALUX_CODEC_CHROMA_420);
	check(a->v.encode_begin(enc, &bad_chroma) == LUNALUX_CODEC_ERR_UNSUPPORTED,
	      "a 4:2:0 frame into a 4:4:4 codec is ERR_UNSUPPORTED");
	printf("        said: %s\n", a->v.encoder_last_error(enc));

	lunalux_codec_frame no_planes =
		frame_of(&c, LUNALUX_CODEC_FRAME_HOST_PLANES, LUNALUX_CODEC_CHROMA_444);
	check(a->v.encode_begin(enc, &no_planes) == LUNALUX_CODEC_ERR_NULL_ARG,
	      "host-planes frame with null planes is ERR_NULL_ARG");

	picture pic;
	if (!picture_make(&pic, c.width, c.height, true, depth_bits(c.depth)))
	{
		fail("out of memory building the test picture");
		a->v.encoder_destroy(enc);
		return 1;
	}

	/* A stride one byte short of a row, which is the mistake a host makes
	 * when it forgets a plane is 16-bit. It must fail, and say so by name. */
	lunalux_codec_frame short_stride =
		frame_of(&c, LUNALUX_CODEC_FRAME_HOST_PLANES, LUNALUX_CODEC_CHROMA_444);
	for (int i = 0; i < 3; i++)
	{
		short_stride.planes[i] = pic.plane[i];
		short_stride.strides[i] = pic.stride[i];
	}
	short_stride.strides[1] -= 1;
	check(a->v.encode_begin(enc, &short_stride) == LUNALUX_CODEC_ERR_SHORT_BUFFER,
	      "a short stride is ERR_SHORT_BUFFER");
	printf("        said: %s\n", a->v.encoder_last_error(enc));
	check(strstr(a->v.encoder_last_error(enc), "strides[1]") != NULL,
	      "and it names the field that was wrong");

	/* A real frame, so the take-side landmines have packets to trip on. */
	lunalux_codec_frame frame =
		frame_of(&c, LUNALUX_CODEC_FRAME_HOST_PLANES, LUNALUX_CODEC_CHROMA_444);
	for (int i = 0; i < 3; i++)
	{
		frame.planes[i] = pic.plane[i];
		frame.strides[i] = pic.stride[i];
	}

	int32_t count = a->v.encode_begin(enc, &frame);
	if (count < 0)
	{
		fail("encode_begin on a good frame returned %d: %s", count, a->v.encoder_last_error(enc));
		picture_free(&pic);
		a->v.encoder_destroy(enc);
		return 1;
	}
	printf("  ok    encode_begin reported %d packets before any were taken\n", count);

	check(a->v.encode_take(enc, (uint32_t)count, (uint8_t *)&dummy, sizeof(dummy)) == LUNALUX_CODEC_ERR_RANGE,
	      "a packet index past the count is ERR_RANGE");
	check(a->v.encode_take(enc, 0, NULL, 1024) == LUNALUX_CODEC_ERR_NULL_ARG,
	      "encode_take(buf=NULL) is ERR_NULL_ARG");

	uint8_t tiny[4];
	check(a->v.encode_take(enc, 0, tiny, sizeof(tiny)) == LUNALUX_CODEC_ERR_SHORT_BUFFER,
	      "a buffer smaller than the packet is ERR_SHORT_BUFFER");
	printf("        said: %s\n", a->v.encoder_last_error(enc));
	check(strstr(a->v.encoder_last_error(enc), "bytes, buffer has 4") != NULL,
	      "and it names both sizes");

	/* --- a live decoder, misused --------------------------------------- */
	lunalux_codec_decoder dec = a->v.decoder_create(&c);
	if (!dec)
	{
		fail("decoder_create refused a good config: %s", a->v.create_error());
		picture_free(&pic);
		a->v.encoder_destroy(enc);
		return 1;
	}

	check(a->v.decode_packet(dec, NULL, 10) == LUNALUX_CODEC_ERR_NULL_ARG,
	      "decode_packet(buf=NULL) is ERR_NULL_ARG");
	check(a->v.decode_packet(dec, (const uint8_t *)"x", 0) == LUNALUX_CODEC_ERR_CORRUPT_PACKET,
	      "a zero-length packet is ERR_CORRUPT_PACKET, not a crash");

	const uint8_t garbage[64] = { 0xde, 0xad, 0xbe, 0xef };
	int32_t garbage_result = a->v.decode_packet(dec, garbage, sizeof(garbage));
	check(garbage_result == LUNALUX_CODEC_ERR_CORRUPT_PACKET,
	      "a garbage packet is ERR_CORRUPT_PACKET");

	plane_set out;
	if (!plane_set_like(&out, &pic))
	{
		fail("out of memory for the decode output");
		picture_free(&pic);
		a->v.decoder_destroy(dec);
		a->v.encoder_destroy(enc);
		return 1;
	}

	lunalux_codec_frame out_frame =
		frame_of(&c, LUNALUX_CODEC_FRAME_HOST_PLANES, LUNALUX_CODEC_CHROMA_444);
	for (int i = 0; i < 3; i++)
	{
		out_frame.planes[i] = out.plane[i];
		out_frame.strides[i] = out.stride[i];
	}

	check(a->v.decode_finish(dec, NULL) == LUNALUX_CODEC_ERR_NULL_ARG,
	      "decode_finish(frame_out=NULL) is ERR_NULL_ARG");

	/* Nothing survived the garbage, so this is the "no packets arrived" case:
	 * it must produce the documented fill and return, not wait. */
	memset(out.plane[0], 0xAA, out.bytes[0]);
	check(a->v.decode_finish(dec, &out_frame) == LUNALUX_CODEC_OK,
	      "decode_finish with nothing pushed still produces a frame");
	bool zeroed = true;
	for (size_t i = 0; i < out.bytes[0]; i++)
		if (out.plane[0][i] != 0) { zeroed = false; break; }
	check(zeroed, "and the frame is the documented zero fill");

	/* --- the double destroy -------------------------------------------- */
	a->v.encoder_destroy(enc);
	a->v.encoder_destroy(enc);   /* the landmine: the same pointer, twice */
	a->v.decoder_destroy(dec);
	a->v.decoder_destroy(dec);
	printf("  ok    destroying the same encoder and decoder twice is a no-op\n");

	check(a->v.encode_begin(enc, &frame) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "a destroyed encoder handle is ERR_BAD_HANDLE, not a use-after-free");
	check(a->v.decode_finish(dec, &out_frame) == LUNALUX_CODEC_ERR_BAD_HANDLE,
	      "a destroyed decoder handle is ERR_BAD_HANDLE");

	plane_set_free(&out);
	picture_free(&pic);
	hostile_packets(a);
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
	const char *image;   /* roundtrip: a real frame instead of the synthetic one */
	bool encode_only;    /* roundtrip: time the encode alone (C-12) */
	bool host_textures;  /* roundtrip: hold our own Metal textures over the input surfaces */
} options;

/* One encode/decode cycle. `drop_every` > 0 withholds every Nth packet from
 * the decoder, which is how loss is injected without a network. */
static bool cycle(const api *a, lunalux_codec_encoder enc, lunalux_codec_decoder dec,
                  const lunalux_codec_frame *in, lunalux_codec_frame *out,
                  size_t boundary, int drop_every,
                  double *encode_ms, double *decode_ms, packets *pk, int *dropped)
{
	const uint64_t t0 = now_ns();
	const int32_t count = a->v.encode_begin(enc, in);
	if (count < 0)
	{
		fail("encode_begin returned %d: %s", count, a->v.encoder_last_error(enc));
		return false;
	}
	/* The packet count is the sender's to know at frame start; taking the
	 * bytes is what comes after, so only the count is inside the encode
	 * timing -- the same split C-01's harness timed. */
	*encode_ms = ms_since(t0);

	if (!packets_take(a, enc, count, boundary, pk))
		return false;

	/* --encode-only: back-to-back encodes, which is what keeps the GPU's
	 * clock where a sending wall keeps it. */
	if (!dec)
	{
		*decode_ms = 0.0;
		return true;
	}

	*dropped = 0;
	for (int i = 0; i < pk->count; i++)
	{
		if (drop_every > 0 && (i % drop_every) == 0)
		{
			(*dropped)++;
			continue;
		}
		int32_t r = a->v.decode_packet(dec, pk->data + pk->offset[i], pk->size[i]);
		if (r != LUNALUX_CODEC_OK)
		{
			fail("decode_packet(%d) returned %d: %s", i, r, a->v.decoder_last_error(dec));
			return false;
		}
	}

	const uint64_t t1 = now_ns();
	int32_t r = a->v.decode_finish(dec, out);
	*decode_ms = ms_since(t1);
	if (r != LUNALUX_CODEC_OK)
	{
		fail("decode_finish returned %d: %s", r, a->v.decoder_last_error(dec));
		return false;
	}
	return true;
}

static int run_roundtrip(const api *a, const options *o)
{
	printf("roundtrip %dx%d %s %d-bit, %s path, %d frames%s%s%s\n",
	       o->width, o->height, o->is444 ? "444" : "420", o->depth,
	       o->use_surface ? LLP_PROBE_SURFACE_NAME : "host-planes", o->frames,
	       o->image ? ", " : "", o->image ? o->image : "",
	       o->encode_only ? ", encode only" : "");

	picture pic;
	if (!picture_make(&pic, o->width, o->height, o->is444, o->depth))
	{ fail("out of memory building the picture"); return 1; }
	if (o->image && !picture_load(&pic, o->image))
	{ picture_free(&pic); return 1; }

	lunalux_codec_config config = {
		.width = o->width, .height = o->height,
		.chroma = o->is444 ? LUNALUX_CODEC_CHROMA_444 : LUNALUX_CODEC_CHROMA_420,
		.depth = depth_bit(o->depth),
		.bpp_x1000 = o->bpp_x1000,
		.frame_rate_num = 60, .frame_rate_den = 1,
	};

	lunalux_codec_encoder enc = a->v.encoder_create(&config);
	if (!enc) { fail("encoder_create: %s", a->v.create_error()); picture_free(&pic); return 1; }

	lunalux_codec_decoder dec = a->v.decoder_create(&config);
	if (!dec)
	{
		fail("decoder_create: %s", a->v.create_error());
		a->v.encoder_destroy(enc);
		picture_free(&pic);
		return 1;
	}

#if PROBE_HAVE_SURFACES
	/* Only the surface path needs the per-plane geometry spelled out: the
	 * host-planes path takes its strides straight off the picture. */
	const int w[3] = { pic.width, pic.chroma_width, pic.chroma_width };
	const int h[3] = { pic.height, pic.chroma_height, pic.chroma_height };
#endif
#if PROBE_HAVE_IOSURFACE
	IOSurfaceRef in_surface[3] = { NULL, NULL, NULL };
	IOSurfaceRef out_surface[3] = { NULL, NULL, NULL };
	/* --host-textures: what the wall does -- its compositor keeps a texture
	 * over every pool surface for its whole life (C-12). */
	id<MTLDevice> host_device = nil;
	id<MTLTexture> host_texture[3] = { nil, nil, nil };
#endif
#if PROBE_HAVE_DMABUF
	dmabuf_producer *producer = NULL;
	dmabuf_frame *in_dmabuf = NULL;
	dmabuf_frame *out_dmabuf = NULL;
	lunalux_codec_dmabuf_plane in_desc[3];
	lunalux_codec_dmabuf_plane out_desc[3];
	char dmabuf_why[512] = { 0 };
#endif
	/* The frame says what it is (ruling 1 for the chroma; the extent and
	 * depth so the plugin can check rather than assume). Both directions
	 * carry the codec's own chroma here — the 4:2:2 crossing has its own
	 * subcommand. */
	lunalux_codec_frame in_frame =
		frame_of(&config, LUNALUX_CODEC_FRAME_HOST_PLANES, config.chroma);
	lunalux_codec_frame out_frame =
		frame_of(&config, LUNALUX_CODEC_FRAME_HOST_PLANES, config.chroma);
	plane_set out_planes = { .plane = { NULL }, .stride = { 0 }, .bytes = { 0 } };

	if (o->use_surface)
	{
#if PROBE_HAVE_SURFACES
		if (!(a->v.capabilities & LUNALUX_CODEC_CAP_SURFACE))
		{
			/* On Linux this is the honest outcome on a driver without the
			 * import extensions: `describe` said so (ADR 0029 §5) and the
			 * host believes it rather than trying anyway. */
			fail("--path gpu asks for a GPU-resident frame and this plugin does not "
			     "advertise CAP_SURFACE on this machine. Use --path planes.");
			goto cleanup;
		}

		in_frame.kind = LLP_PROBE_SURFACE_KIND;
		in_frame.plane_count = 0;
		out_frame.kind = LLP_PROBE_SURFACE_KIND;
		out_frame.plane_count = 0;
#endif
#if PROBE_HAVE_IOSURFACE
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
		if (o->host_textures)
		{
			host_device = MTLCreateSystemDefaultDevice();
			for (int i = 0; i < 3; i++)
			{
				MTLTextureDescriptor *desc = [MTLTextureDescriptor
					texture2DDescriptorWithPixelFormat:pic.bytes_per_sample == 2 ?
					                                   MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm
					                             width:(NSUInteger)w[i]
					                            height:(NSUInteger)h[i]
					                         mipmapped:NO];
				desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
				desc.storageMode = MTLStorageModeShared;
				host_texture[i] = [host_device newTextureWithDescriptor:desc
				                                              iosurface:in_surface[i]
				                                                  plane:0];
				if (!host_texture[i])
				{ fail("could not wrap an input surface as a host texture"); goto cleanup; }
			}
		}
#elif PROBE_HAVE_DMABUF
		producer = dmabuf_producer_create(dmabuf_why, sizeof(dmabuf_why));
		if (!producer)
		{ fail("no dma-buf producer: %s", dmabuf_why); goto cleanup; }

		in_dmabuf = dmabuf_frame_create(producer, w, h, pic.bytes_per_sample,
		                                dmabuf_why, sizeof(dmabuf_why));
		out_dmabuf = dmabuf_frame_create(producer, w, h, pic.bytes_per_sample,
		                                 dmabuf_why, sizeof(dmabuf_why));
		if (!in_dmabuf || !out_dmabuf)
		{ fail("could not allocate a GPU-resident frame: %s", dmabuf_why); goto cleanup; }

		/* Once, here, and never again: what is being timed below is a frame
		 * that is already on the device when the encoder is handed it. */
		if (!dmabuf_frame_upload(in_dmabuf, pic.plane, pic.stride,
		                         dmabuf_why, sizeof(dmabuf_why)))
		{ fail("could not fill the GPU-resident frame: %s", dmabuf_why); goto cleanup; }

		dmabuf_frame_planes(in_dmabuf, in_desc);
		dmabuf_frame_planes(out_dmabuf, out_desc);
		for (int i = 0; i < 3; i++)
		{
			in_frame.surfaces[i] = &in_desc[i];
			out_frame.surfaces[i] = &out_desc[i];
		}

		printf("  dma-buf         modifier 0x%016llx, pitch %llu/%llu/%llu bytes\n",
		       (unsigned long long)dmabuf_frame_modifier(in_dmabuf),
		       (unsigned long long)in_desc[0].pitch,
		       (unsigned long long)in_desc[1].pitch,
		       (unsigned long long)in_desc[2].pitch);
#else
		fail("--path gpu asks for a GPU-resident frame, and this platform's ABI has no "
		     "frame kind for one. Use --path planes.");
		goto cleanup;
#endif
	}
	else
	{
		in_frame.kind = LUNALUX_CODEC_FRAME_HOST_PLANES;
		in_frame.plane_count = 3;
		out_frame.kind = LUNALUX_CODEC_FRAME_HOST_PLANES;
		out_frame.plane_count = 3;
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
		if (!cycle(a, enc, o->encode_only ? NULL : dec, &in_frame, &out_frame, boundary, 0,
		           &enc_ms[f], &dec_ms[f], &pk, &dropped))
			goto measure_done;
	}

measure_done:
#if PROBE_HAVE_IOSURFACE
	if (o->use_surface)
		for (int i = 0; i < 3; i++)
			if (out_surface[i])
				surface_read(out_surface[i], out_planes.plane[i], out_planes.stride[i], h[i]);
#elif PROBE_HAVE_DMABUF
	/* The decoded frame came back in the host's own GPU buffer, so checking
	 * the picture means fetching it -- outside the timing, like the upload. */
	if (o->use_surface && out_dmabuf &&
	    !dmabuf_frame_readback(out_dmabuf, out_planes.plane, out_planes.stride,
	                           dmabuf_why, sizeof(dmabuf_why)))
		fail("could not read the decoded GPU-resident frame back: %s", dmabuf_why);
#endif

	quality q;
	if (!o->encode_only)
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
	/* The last frame's wire bytes: two builds that hash the same here
	 * produced the same bitstream for this picture (C-12). */
	printf("  wire hash       %016llx\n",
	       (unsigned long long)fnv1a(1469598103934665603ULL, pk.data, pk.total));
	printf("  encode          %.3f ms/frame (median of %d)\n", e_med, n);
	if (!o->encode_only)
	{
		printf("  decode          %.3f ms/frame\n", d_med);
		printf("  worst error     %u codes of %d\n", q.worst_error, pic.max_code);
		printf("  psnr            Y %.2f  Cb %.2f  Cr %.2f dB\n", q.psnr[0], q.psnr[1], q.psnr[2]);

		check(q.worst_error <= o->max_error, "worst error is within the quality floor");
		if (q.worst_error > o->max_error)
			fail("worst error %u exceeds the floor of %u codes", q.worst_error, o->max_error);
	}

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
#if PROBE_HAVE_IOSURFACE
	for (int i = 0; i < 3; i++)
	{
		if (in_surface[i]) CFRelease(in_surface[i]);
		if (out_surface[i]) CFRelease(out_surface[i]);
	}
#elif PROBE_HAVE_DMABUF
	dmabuf_frame_destroy(in_dmabuf);
	dmabuf_frame_destroy(out_dmabuf);
	dmabuf_producer_destroy(producer);
#endif
	a->v.decoder_destroy(dec);
	a->v.encoder_destroy(enc);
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
		.depth = depth_bit(o->depth),
		.bpp_x1000 = o->bpp_x1000,
		.frame_rate_num = 60, .frame_rate_den = 1,
	};

	lunalux_codec_encoder enc = a->v.encoder_create(&config);
	lunalux_codec_decoder dec = a->v.decoder_create(&config);
	if (!enc || !dec)
	{
		fail("create: %s", a->v.create_error());
		a->v.encoder_destroy(enc); a->v.decoder_destroy(dec); picture_free(&pic);
		return 1;
	}

	plane_set out;
	if (!plane_set_like(&out, &pic))
	{
		fail("out of memory");
		a->v.encoder_destroy(enc); a->v.decoder_destroy(dec); picture_free(&pic);
		return 1;
	}

	lunalux_codec_frame in_frame =
		frame_of(&config, LUNALUX_CODEC_FRAME_HOST_PLANES, config.chroma);
	lunalux_codec_frame out_frame =
		frame_of(&config, LUNALUX_CODEC_FRAME_HOST_PLANES, config.chroma);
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
	a->v.decoder_destroy(dec);
	a->v.encoder_destroy(enc);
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
 * planes*, and it is per backend: `tests/golden-metal.txt` and
 * `tests/golden-vulkan.txt`. Two files because this is a known answer for one
 * build's bitstream and ADR 0028 ships two implementations of the same codec
 * -- they agree on the picture to within C-01's quality floor, which the
 * round trips check, and they do not agree byte for byte.
 *
 * It is deliberately not a hash of the wire bytes, even though those ARE
 * stable now: `determinism` is the subcommand that asserts that property, and
 * it asserts it against itself rather than against a number in a file, so
 * that a re-vendor that legitimately moves the bitstream fails in one place
 * with one explanation instead of two. */
/* ------------------------------------------------------- the 4:2:2 path */

/* **Ruling 1's crossing, end to end.**
 *
 * The engine's wire is 4:2:2 and this codec's bitstream is not: it has one
 * chroma bit, 4:4:4 or 4:2:0. The ruling settles that `frame.chroma` means
 * what the bytes are, that this plugin advertises 4:2:2 in the set of
 * chroma a *frame* may be in, and that it converts internally. C-03 wrote
 * and unit-tested the conversion (`src/chroma422.c`) and could not reach it
 * -- the DRAFT ABI had no way to name a 4:2:2 frame. This is the path that
 * was waiting for the enumerator.
 *
 * What is checked is the property that makes the whole arrangement honest:
 * ST 2110-20's 4:2:2 is left-sited, so upsampling by copying the even
 * columns and interpolating the odd ones, then taking the even columns
 * back, returns **every original sample unchanged**. C-01 measured infinite
 * PSNR and zero error on the conversion alone. So a 4:2:2 round trip
 * through a 4:4:4 codec must be no worse than a 4:4:4 round trip through
 * the same codec: the conversion contributes nothing, and any error is the
 * codec's own.
 */
static int run_chroma422(const api *a, const options *o)
{
	printf("chroma 4:2:2 through a 4:4:4 codec\n");

	picture pic;
	if (!picture_make_chroma(&pic, o->width, o->height, LUNALUX_CODEC_CHROMA_422, o->depth))
	{ fail("out of memory"); return 1; }

	/* Configured 4:4:4 -- what the bitstream carries -- and fed 4:2:2.
	 * That pairing is the ruling in one struct. */
	lunalux_codec_config config = {
		.width = (uint32_t)o->width, .height = (uint32_t)o->height,
		.chroma = LUNALUX_CODEC_CHROMA_444,
		.depth = depth_bit(o->depth),
		.bpp_x1000 = o->bpp_x1000,
		.frame_rate_num = 60, .frame_rate_den = 1,
		.packet_boundary = 1200,
	};

	lunalux_codec_encoder enc = a->v.encoder_create(&config);
	lunalux_codec_decoder dec = a->v.decoder_create(&config);
	if (!enc || !dec)
	{
		fail("create: %s", a->v.create_error());
		a->v.encoder_destroy(enc); a->v.decoder_destroy(dec); picture_free(&pic);
		return 1;
	}

	plane_set out;
	if (!plane_set_like(&out, &pic))
	{
		fail("out of memory");
		a->v.encoder_destroy(enc); a->v.decoder_destroy(dec); picture_free(&pic);
		return 1;
	}

	lunalux_codec_frame in_frame =
		frame_of(&config, LUNALUX_CODEC_FRAME_HOST_PLANES, LUNALUX_CODEC_CHROMA_422);
	lunalux_codec_frame out_frame =
		frame_of(&config, LUNALUX_CODEC_FRAME_HOST_PLANES, LUNALUX_CODEC_CHROMA_422);
	for (int i = 0; i < 3; i++)
	{
		in_frame.planes[i] = pic.plane[i];
		in_frame.strides[i] = pic.stride[i];
		out_frame.planes[i] = out.plane[i];
		out_frame.strides[i] = out.stride[i];
	}

	int rc = 0;
	int32_t count = a->v.encode_begin(enc, &in_frame);
	if (count < 0)
	{
		fail("encode_begin on a 4:2:2 frame returned %d: %s",
		     count, a->v.encoder_last_error(enc));
		rc = 1; goto done;
	}
	printf("  ok    a 4:2:2 frame encodes: %d packets\n", count);

	packets pk = { 0 };
	if (!packets_take(a, enc, count, 1200, &pk)) { rc = 1; goto done; }

	for (int i = 0; i < pk.count; i++)
	{
		int32_t r = a->v.decode_packet(dec, pk.data + pk.offset[i], pk.size[i]);
		if (r != LUNALUX_CODEC_OK)
		{
			fail("decode_packet(%d): %s", i, a->v.decoder_last_error(dec));
			packets_free(&pk); rc = 1; goto done;
		}
	}
	packets_free(&pk);

	int32_t r = a->v.decode_finish(dec, &out_frame);
	if (r != LUNALUX_CODEC_OK)
	{
		fail("decode_finish into a 4:2:2 frame returned %d: %s",
		     r, a->v.decoder_last_error(dec));
		rc = 1; goto done;
	}
	printf("  ok    it decodes back into a 4:2:2 frame\n");

	quality q;
	measure(&pic, &out, &q);
	printf("  worst error     %u codes of %d\n", q.worst_error, pic.max_code);
	printf("  psnr            Y %.2f  Cb %.2f  Cr %.2f dB\n",
	       q.psnr[0], q.psnr[1], q.psnr[2]);

	check(!q.all_zero, "the decoded picture is not the all-zero fill");

	/* C-01's floor, the same one the 4:4:4 roundtrip is held to: the
	 * conversion is exact, so a 4:2:2 round trip may not be worse. */
	const uint32_t floor = (uint32_t)(o->depth > 8 ? 4 : 2);
	if (q.worst_error > floor)
		fail("worst error %u exceeds the %u-code floor -- the conversion is supposed to "
		     "contribute nothing, so this is the codec's error or a conversion bug",
		     q.worst_error, floor);
	else
		printf("  ok    within C-01's quality floor (%u codes)\n", floor);

done:
	plane_set_free(&out);
	a->v.encoder_destroy(enc);
	a->v.decoder_destroy(dec);
	picture_free(&pic);
	return rc;
}

/* ------------------------------------------------- the acquire fence ----
 *
 * ADR 0029's consequences asked C-11 to rule whether synchronous submission
 * is enough for a GPU-resident frame or whether the frame kind needs an
 * explicit acquire fence. This is the evidence behind the answer.
 *
 * Vulkan does not wait on a dma-buf's implicit fence: a producer that hands
 * over a buffer its queue is still writing hands over whatever is in memory
 * at the moment the encoder samples it, with no error and no diagnostic --
 * the wrong-pixels-silently outcome ruling 1 exists to prevent. So the
 * descriptor carries `acquire_fence_fd`, and this is where the plugin is
 * shown to honour it: the producer leaves one picture in the buffer, submits
 * a second upload of a *different* picture without waiting for it, exports a
 * `sync_file`, and hands the frame over with the fence. The encode has to
 * produce the second picture's bitstream.
 *
 * **What this does and does not assert.** It asserts the wait happens and the
 * right pixels are encoded. It does not assert that omitting the fence
 * *breaks* -- that is a race, and a test that depends on losing one passes
 * for the wrong reason on a fast day.
 */
#if PROBE_HAVE_DMABUF

/* The same picture with every sample inverted: something an encoder cannot
 * confuse with the real one, at the same geometry. */
static bool picture_invert(picture *dst, const picture *src)
{
	if (!picture_make(dst, src->width, src->height,
	                  src->chroma_width == src->width, src->max_code > 255 ? 10 : 8))
		return false;

	const int w[3] = { src->width, src->chroma_width, src->chroma_width };
	const int h[3] = { src->height, src->chroma_height, src->chroma_height };
	for (int p = 0; p < 3; p++)
		for (int y = 0; y < h[p]; y++)
		{
			const uint8_t *in = src->plane[p] + (size_t)y * src->stride[p];
			uint8_t *out = dst->plane[p] + (size_t)y * dst->stride[p];
			for (int x = 0; x < w[p]; x++)
				store(out, x,
				      (uint32_t)src->max_code - load_code(in, x, src->bytes_per_sample),
				      dst->bytes_per_sample);
		}
	return true;
}

/* Encode one frame, on a **fresh encoder**, and hash every packet byte.
 *
 * Fresh because PyroWave's bitstream carries a frame sequence counter, so the
 * same picture encoded twice on one instance is legitimately not the same
 * bytes -- `run_determinism` builds a new encoder per run for exactly this
 * reason. Comparing wire hashes across encodes without doing the same
 * compares frame numbers and calls it a corrupt picture, which is the wrong
 * answer arrived at convincingly. */
static bool encode_hash(const api *a, const lunalux_codec_config *config,
                        const lunalux_codec_frame *frame, uint64_t *hash, int *packets_out)
{
	lunalux_codec_encoder enc = a->v.encoder_create(config);
	if (!enc)
	{
		fail("encoder_create: %s", a->v.create_error());
		return false;
	}

	bool ok = false;
	packets pk = { 0 };
	const int32_t count = a->v.encode_begin(enc, frame);
	if (count < 0)
		fail("encode_begin returned %d: %s", count, a->v.encoder_last_error(enc));
	else if (packets_take(a, enc, count, 1200, &pk))
	{
		*hash = fnv1a(1469598103934665603ULL, pk.data, pk.total);
		*packets_out = pk.count;
		ok = true;
	}

	packets_free(&pk);
	a->v.encoder_destroy(enc);
	return ok;
}

static int run_dmabuf_fence(const api *a, const options *o)
{
	printf("dma-buf acquire fence %dx%d %d-bit 444\n", o->width, o->height, o->depth);

	if (!(a->v.capabilities & LUNALUX_CODEC_CAP_SURFACE))
	{
		fail("this plugin does not advertise CAP_SURFACE on this machine, so there is "
		     "no dma-buf frame to hand it");
		return 1;
	}

	picture truth, decoy;
	if (!picture_make(&truth, o->width, o->height, true, o->depth))
	{ fail("out of memory"); return 1; }
	if (!picture_invert(&decoy, &truth))
	{ fail("out of memory"); picture_free(&truth); return 1; }

	lunalux_codec_config config = {
		.width = (uint32_t)o->width, .height = (uint32_t)o->height,
		.chroma = LUNALUX_CODEC_CHROMA_444,
		.depth = depth_bit(o->depth),
		.bpp_x1000 = o->bpp_x1000,
		.frame_rate_num = 60, .frame_rate_den = 1,
		.packet_boundary = 1200,
	};

	int rc = 1;
	char why[512] = { 0 };
	dmabuf_producer *producer = NULL;
	dmabuf_frame *gpu = NULL;
	int fence_fd = -1;
	uint64_t want = 0, decoy_hash = 0, got = 0;
	int want_packets = 0, decoy_packets = 0, got_packets = 0;
	lunalux_codec_dmabuf_plane desc[3];
	lunalux_codec_frame frame = frame_of(&config, LUNALUX_CODEC_FRAME_DMABUF,
	                                     LUNALUX_CODEC_CHROMA_444);

	const int w[3] = { truth.width, truth.chroma_width, truth.chroma_width };
	const int h[3] = { truth.height, truth.chroma_height, truth.chroma_height };

	producer = dmabuf_producer_create(why, sizeof(why));
	if (!producer) { fail("no dma-buf producer: %s", why); goto done; }

	gpu = dmabuf_frame_create(producer, w, h, truth.bytes_per_sample, why, sizeof(why));
	if (!gpu) { fail("no GPU-resident frame: %s", why); goto done; }

	dmabuf_frame_planes(gpu, desc);
	for (int i = 0; i < 3; i++)
		frame.surfaces[i] = &desc[i];

	/* The answer this run has to reproduce, taken the settled way. */
	if (!dmabuf_frame_upload(gpu, truth.plane, truth.stride, why, sizeof(why)))
	{ fail("upload: %s", why); goto done; }
	if (!encode_hash(a, &config, &frame, &want, &want_packets)) goto done;
	printf("  ok    the true picture encodes to %d packets, wire %016llx\n",
	       want_packets, (unsigned long long)want);

	/* Now leave the wrong picture in the buffer, so a missed wait has
	 * something obviously wrong to encode. */
	if (!dmabuf_frame_upload(gpu, decoy.plane, decoy.stride, why, sizeof(why)))
	{ fail("upload: %s", why); goto done; }
	if (!encode_hash(a, &config, &frame, &decoy_hash, &decoy_packets)) goto done;
	if (decoy_hash == want)
	{
		fail("the decoy picture encodes to the same bytes as the true one, so this "
		     "test could not tell them apart");
		goto done;
	}
	printf("  ok    the decoy picture encodes differently (%d packets, wire %016llx)\n",
	       decoy_packets, (unsigned long long)decoy_hash);

	/* And hand over a frame the producer has *not* finished writing. */
	if (!dmabuf_frame_upload_async(gpu, truth.plane, truth.stride, &fence_fd,
	                               why, sizeof(why)))
	{ fail("async upload: %s", why); goto done; }

	if (fence_fd < 0)
	{
		printf("  --    this device cannot export a sync_file; the fence field is "
		       "untested here\n");
		rc = 0;
		goto done;
	}

	for (int i = 0; i < 3; i++)
		desc[i].acquire_fence_fd = fence_fd;

	if (!encode_hash(a, &config, &frame, &got, &got_packets)) goto done;

	check(got == want, "an unfinished frame with an acquire fence encodes the picture "
	                   "the producer wrote, not the one that was there before");
	if (got != want)
		fail("wire %016llx, expected %016llx%s", (unsigned long long)got,
		     (unsigned long long)want,
		     got == decoy_hash ? " -- which is the decoy: the fence was not waited on" : "");

	/* The host owns the descriptor and closes it. The plugin duplicated what
	 * it needed and closed nothing, which is exactly ADR 0029 section 4; had
	 * it closed ours, this would be EBADF. */
	check(close(fence_fd) == 0, "the host's own fence descriptor is still open "
	                            "afterwards (the plugin borrowed it)");
	fence_fd = -1;
	rc = g_failures ? 1 : 0;

done:
	if (fence_fd >= 0)
		close(fence_fd);
	if (producer)
		dmabuf_producer_wait_idle(producer);
	dmabuf_frame_destroy(gpu);
	dmabuf_producer_destroy(producer);
	picture_free(&decoy);
	picture_free(&truth);
	return rc;
}

#endif /* PROBE_HAVE_DMABUF */

/* ----------------------------------------------------- wire determinism */

/* Encode the same frame twice and compare the packet bytes.
 *
 * **This is the assertion C-03 could not make.** It measured packet count
 * and byte total repeating exactly, and the decoded picture repeating
 * exactly, while a hash of the concatenated packet payloads differed every
 * single run -- so the variation was in bytes the decoder never reads.
 * Those bytes were the unused tail of each coded block's final sign word,
 * and they came from `shared_sign_bank`, a threadgroup array in
 * `block_packing.comp` that was never initialised and is updated with
 * atomics that preserve bits outside their write mask. Leftover GPU
 * memory, on the wire, in a datagram.
 *
 * `vendor/patches/zero-sign-bank-padding.patch` zeroes it at the top of the
 * kernel. Two things follow, and this subcommand is where both are checked:
 * the bitstream is byte-for-byte reproducible, and no byte leaving this
 * plugin is memory the frame did not write.
 *
 * Two encoders rather than one encoding twice, and both orders exercised:
 * one instance repeating itself could repeat a stale buffer and look
 * deterministic, which is the failure this test would otherwise miss.
 */
/* Every sample a pseudo-random code: a frame whose rate control fills far more
 * of the encoder's RD table than a smooth picture does (C-12). */
static bool picture_noise(picture *dst, const picture *like)
{
	if (!picture_make(dst, like->width, like->height,
	                  like->chroma_width == like->width, like->max_code > 255 ? 10 : 8))
		return false;

	uint32_t state = 0x12345678u;
	const int w[3] = { like->width, like->chroma_width, like->chroma_width };
	const int h[3] = { like->height, like->chroma_height, like->chroma_height };
	for (int p = 0; p < 3; p++)
		for (int y = 0; y < h[p]; y++)
			for (int x = 0; x < w[p]; x++)
			{
				state = state * 1664525u + 1013904223u;
				store(dst->plane[p] + (size_t)y * dst->stride[p], x,
				      (state >> 8) % (uint32_t)(like->max_code + 1), dst->bytes_per_sample);
			}
	return true;
}

/* The wire hash of the second frame an encoder produces, `second` after
 * `first`. The second frame on purpose: the bitstream carries a sequence
 * count, so only two second frames compare. */
static bool second_frame_hash(const api *a, const lunalux_codec_config *config,
                              const picture *first, const picture *second, uint64_t *hash)
{
	lunalux_codec_encoder enc = a->v.encoder_create(config);
	if (!enc) { fail("encoder_create: %s", a->v.create_error()); return false; }

	bool ok = true;
	const picture *order[2] = { first, second };
	for (int f = 0; f < 2 && ok; f++)
	{
		lunalux_codec_frame frame =
			frame_of(config, LUNALUX_CODEC_FRAME_HOST_PLANES, config->chroma);
		for (int i = 0; i < 3; i++)
		{
			frame.planes[i] = order[f]->plane[i];
			frame.strides[i] = order[f]->stride[i];
		}

		int32_t n = a->v.encode_begin(enc, &frame);
		if (n < 0)
		{
			fail("encode_begin returned %d: %s", n, a->v.encoder_last_error(enc));
			ok = false;
			break;
		}

		packets pk = { 0 };
		ok = packets_take(a, enc, n, 1200, &pk);
		if (ok && f == 1)
		{
			uint64_t h = 0xcbf29ce484222325ull;
			for (int i = 0; i < pk.count; i++)
				h = fnv1a(h, pk.data + pk.offset[i], pk.size[i]);
			*hash = h;
		}
		packets_free(&pk);
	}

	a->v.encoder_destroy(enc);
	return ok;
}

static int run_determinism(const api *a, const options *o)
{
	printf("determinism\n");

	picture pic;
	if (!picture_make(&pic, o->width, o->height, o->is444, o->depth))
	{ fail("out of memory"); return 1; }

	lunalux_codec_config config = {
		.width = (uint32_t)o->width, .height = (uint32_t)o->height,
		.chroma = o->is444 ? LUNALUX_CODEC_CHROMA_444 : LUNALUX_CODEC_CHROMA_420,
		.depth = depth_bit(o->depth),
		.bpp_x1000 = o->bpp_x1000,
		.frame_rate_num = 60, .frame_rate_den = 1,
		.packet_boundary = 1200,
	};

	lunalux_codec_frame frame =
		frame_of(&config, LUNALUX_CODEC_FRAME_HOST_PLANES, config.chroma);
	for (int i = 0; i < 3; i++)
	{
		frame.planes[i] = pic.plane[i];
		frame.strides[i] = pic.stride[i];
	}

	uint64_t hash[3] = { 0, 0, 0 };
	size_t total[3] = { 0, 0, 0 };
	int count[3] = { 0, 0, 0 };
	bool all_zero_tail_seen = false;
	int rc = 0;

	for (int run = 0; run < 3; run++)
	{
		/* A fresh instance each time: same input, same configuration, no
		 * shared state at all between the three. */
		lunalux_codec_encoder enc = a->v.encoder_create(&config);
		if (!enc) { fail("encoder_create: %s", a->v.create_error()); rc = 1; goto done; }

		int32_t n = a->v.encode_begin(enc, &frame);
		if (n < 0)
		{
			fail("encode_begin returned %d: %s", n, a->v.encoder_last_error(enc));
			a->v.encoder_destroy(enc); rc = 1; goto done;
		}

		packets pk = { 0 };
		if (!packets_take(a, enc, n, 1200, &pk))
		{ a->v.encoder_destroy(enc); rc = 1; goto done; }

		uint64_t h = 0xcbf29ce484222325ull;
		for (int i = 0; i < pk.count; i++)
			h = fnv1a(h, pk.data + pk.offset[i], pk.size[i]);
		hash[run] = h;
		total[run] = pk.total;
		count[run] = pk.count;
		if (pk.total > 0)
			all_zero_tail_seen = true;

		packets_free(&pk);
		a->v.encoder_destroy(enc);
	}

	printf("  run 1   %d packets  %zu bytes  wire %016llx\n",
	       count[0], total[0], (unsigned long long)hash[0]);
	printf("  run 2   %d packets  %zu bytes  wire %016llx\n",
	       count[1], total[1], (unsigned long long)hash[1]);
	printf("  run 3   %d packets  %zu bytes  wire %016llx\n",
	       count[2], total[2], (unsigned long long)hash[2]);

	check(all_zero_tail_seen, "the encode produced bytes at all");
	check(count[0] == count[1] && count[1] == count[2], "the packet count repeats");
	check(total[0] == total[1] && total[1] == total[2], "the byte total repeats");
	check(hash[0] == hash[1] && hash[1] == hash[2],
	      "THE WIRE BYTES REPEAT -- no uninitialised memory reaches a packet");

	/* And across frames (C-12). An encoder keeps scratch between frames, and
	 * the Metal port stopped clearing its whole rate-control table every frame
	 * (`rdo-frame-tag.patch`): a slot another frame wrote must read as empty.
	 * A noise frame first fills far more of that table than this picture
	 * does, so any of its leftovers that leaked would change the bytes. */
	{
		picture noise;
		if (!picture_noise(&noise, &pic)) { fail("out of memory"); rc = 1; goto done; }

		uint64_t after_self = 0, after_noise = 0;
		if (!second_frame_hash(a, &config, &pic, &pic, &after_self) ||
		    !second_frame_hash(a, &config, &noise, &pic, &after_noise))
			rc = 1;
		picture_free(&noise);
		if (rc)
			goto done;

		printf("  frame 2 after itself    wire %016llx\n", (unsigned long long)after_self);
		printf("  frame 2 after noise     wire %016llx\n", (unsigned long long)after_noise);
		check(after_self == after_noise,
		      "the frame before leaves nothing behind -- the same bytes after any frame");
	}

done:
	picture_free(&pic);
	return rc;
}

static int run_golden(const api *a, const options *o)
{
	printf("golden\n");

	picture pic;
	if (!picture_make(&pic, 640, 360, true, 10))
	{ fail("out of memory"); return 1; }

	lunalux_codec_config config = {
		.width = 640, .height = 360,
		.chroma = LUNALUX_CODEC_CHROMA_444,
		.depth = LUNALUX_CODEC_DEPTH_10,
		.bpp_x1000 = 4000,
		.frame_rate_num = 60, .frame_rate_den = 1,
	};

	lunalux_codec_encoder enc = a->v.encoder_create(&config);
	if (!enc) { fail("encoder_create: %s", a->v.create_error()); picture_free(&pic); return 1; }

	lunalux_codec_frame frame =
		frame_of(&config, LUNALUX_CODEC_FRAME_HOST_PLANES, config.chroma);
	for (int i = 0; i < 3; i++)
	{
		frame.planes[i] = pic.plane[i];
		frame.strides[i] = pic.stride[i];
	}

	const int32_t count = a->v.encode_begin(enc, &frame);
	if (count < 0)
	{
		fail("encode_begin returned %d: %s", count, a->v.encoder_last_error(enc));
		a->v.encoder_destroy(enc); picture_free(&pic);
		return 1;
	}

	packets pk = { 0 };
	if (!packets_take(a, enc, count, 1200, &pk))
	{ a->v.encoder_destroy(enc); picture_free(&pic); return 1; }

	uint64_t wire_hash = 0xcbf29ce484222325ull;
	for (int i = 0; i < pk.count; i++)
		wire_hash = fnv1a(wire_hash, pk.data + pk.offset[i], pk.size[i]);

	/* Decode the same packets and hash the picture. The decoded planes are
	 * the answer that is checked; `wire_hash` is printed but never compared,
	 * because it is not stable -- see the comment above this function. */
	lunalux_codec_decoder dec = a->v.decoder_create(&config);
	plane_set out;
	uint64_t hash = 0;
	if (!dec || !plane_set_like(&out, &pic))
	{
		fail("could not build the decode side: %s", a->v.create_error());
		packets_free(&pk);
		a->v.encoder_destroy(enc);
		picture_free(&pic);
		return 1;
	}

	lunalux_codec_frame out_frame =
		frame_of(&config, LUNALUX_CODEC_FRAME_HOST_PLANES, config.chroma);
	for (int i = 0; i < 3; i++)
	{
		out_frame.planes[i] = out.plane[i];
		out_frame.strides[i] = out.stride[i];
	}

	for (int i = 0; i < pk.count; i++)
	{
		int32_t r = a->v.decode_packet(dec, pk.data + pk.offset[i], pk.size[i]);
		if (r != LUNALUX_CODEC_OK)
			fail("decode_packet(%d): %s", i, a->v.decoder_last_error(dec));
	}
	if (a->v.decode_finish(dec, &out_frame) != LUNALUX_CODEC_OK)
		fail("decode_finish: %s", a->v.decoder_last_error(dec));

	hash = 0xcbf29ce484222325ull;
	for (int i = 0; i < 3; i++)
		hash = fnv1a(hash, out.plane[i], out.bytes[i]);

	quality q;
	measure(&pic, &out, &q);

	plane_set_free(&out);
	a->v.decoder_destroy(dec);

	printf("  packets %d  bytes %zu  picture %016llx  worst error %u  (wire %016llx, not compared)\n",
	       pk.count, pk.total, (unsigned long long)hash, q.worst_error,
	       (unsigned long long)wire_hash);

	if (o->write_golden)
	{
		FILE *f = fopen(o->golden, "w");
		if (!f) { fail("cannot write %s", o->golden); }
		else
		{
			fprintf(f, "# lunalux-codec-pyrowave known answer -- %s\n", a->v.display_name);
			fprintf(f, "# 640x360 4:4:4 10-bit, 4.000 bpp ceiling, 1200-byte packet request,\n");
			fprintf(f, "# the probe's built-in picture, PYROWAVE_PRECISION at its default.\n");
			fprintf(f, "# `hash` is FNV-1a over the three decoded planes. One file per\n");
			fprintf(f, "# backend (ADR 0028): the two agree on the picture to within the\n");
			fprintf(f, "# quality floor and not on the byte.\n");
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
	a->v.encoder_destroy(enc);
	picture_free(&pic);
	return g_failures ? 1 : 0;
}

/* ---------------------------------------------------------------- bounds
 *
 * C-14: how large a quantized coefficient this codec can produce from
 * in-range input, measured off the wire.
 *
 * The quantizer (`wavelet_quant`, both backends) records a block's
 * statistics in `errors[0..msb + 1]`, a 15-entry array, where `msb` is the
 * top bit of the block's largest quantized coefficient. So `msb` must stay at
 * or below 13. Every coefficient is a linear function of the input, so its
 * largest possible magnitude is half the L1 norm of its equivalent filter
 * (the input is DC-shifted to [-0.5, 0.5]) times the band's quant
 * resolution. The worst band is luma HH at the deepest level: 3.03 x 4096 =
 * 12 418, 2^13.6. This builds the frame that reaches it -- full-scale +/-,
 * laid out as the sign of that band's filter -- plus a zone plate,
 * full-scale steps and noise, and reads each 8x8 block's bit-plane count
 * back out of the bitstream. The quantizer's `msb` does not depend on the
 * rate; the rate only decides whether the wire shows it untrimmed, which is
 * why the bpp goes up to 64. */

#define BOUNDS_LEVELS 5

/* One level of the CDF 9/7 analysis exactly as `dwt.comp` lifts it: even
 * samples become low-pass (x 1/K), odd ones high-pass (x K), with
 * whole-sample symmetric extension at the ends. */
static void bounds_analyse(const double *in, int n, double *lo, double *hi, double *tmp)
{
	static const double lift[4] = { -1.586134342059924, -0.052980118572961,
	                                 0.882911075530934, 0.443506852043971 };
	const double k = 1.230174104914001;
	memcpy(tmp, in, sizeof(double) * (size_t)n);
	for (int step = 0; step < 4; step++)
	{
		const int start = (step & 1) ? 0 : 1;
		for (int i = start; i < n; i += 2)
		{
			const int l = i - 1 < 0 ? 1 - i : i - 1;
			const int r = i + 1 >= n ? 2 * (n - 1) - (i + 1) : i + 1;
			tmp[i] += lift[step] * (tmp[l] + tmp[r]);
		}
	}
	for (int i = 0; i < n / 2; i++)
	{
		lo[i] = tmp[2 * i] / k;
		hi[i] = tmp[2 * i + 1] * k;
	}
}

/* The equivalent filter of one coefficient near the middle of a 1-D signal
 * of `n` samples: its weight on every input sample. */
static bool bounds_taps(int level, bool high, int n, double *taps)
{
	double *a = malloc(sizeof(double) * (size_t)n * 4);
	if (!a) return false;
	double *cur = a, *lo = a + n, *hi = a + 2 * n, *tmp = a + 3 * n;
	for (int p = 0; p < n; p++)
	{
		memset(cur, 0, sizeof(double) * (size_t)n);
		cur[p] = 1.0;
		int len = n;
		for (int l = 0; l < level; l++)
		{
			bounds_analyse(cur, len, lo, hi, tmp);
			len /= 2;
			memcpy(cur, lo, sizeof(double) * (size_t)len);
		}
		bounds_analyse(cur, len, lo, hi, tmp);
		taps[p] = (high ? hi : lo)[len / 4];
	}
	free(a);
	return true;
}

/* `quant_resolution` per band, `get_quant_resolution` at precision 1 (the
 * default of both backends, and the build's). */
static double bounds_qres(int level, int component, int band)
{
	int bits = 8 + (band == 0 ? 2 : band < 3 ? 1 : 0) + level - (component ? 1 : 0);
	const double r = (double)(1 << bits);
	return r < 4096.0 ? r : 4096.0;
}

/* What the wire says, per (level, component, band): the largest number of
 * bit planes any 4x2 subblock carries. Untrimmed by the rate control, that is
 * the quantizer's `msb + 1`. */
typedef struct bounds_seen
{
	int planes[BOUNDS_LEVELS][3][4];
	size_t bytes;
	bool parsed;
} bounds_seen;

typedef struct bounds_band
{
	int first, count, level, component, band;
} bounds_band;

static int bounds_layout(const options *o, bounds_band *out)
{
	int w = (o->width + 31) & ~31, h = (o->height + 31) & ~31;
	if (w < 128) w = 128;
	if (h < 128) h = 128;
	int index = 0, n = 0;
	for (int level = BOUNDS_LEVELS - 1; level >= 0; level--)
		for (int c = 0; c < 3; c++)
		{
			if (level == 0 && c != 0 && !o->is444)
				continue;
			for (int band = level == BOUNDS_LEVELS - 1 ? 0 : 1; band < 4; band++)
			{
				const int bx = ((w >> (level + 1)) + 31) / 32;
				const int by = ((h >> (level + 1)) + 31) / 32;
				out[n++] = (bounds_band){ index, bx * by, level, c, band };
				index += bx * by;
			}
		}
	return n;
}

static bool bounds_parse(const packets *pk, const bounds_band *bands, int nbands,
                         bounds_seen *seen)
{
	memset(seen, 0, sizeof(*seen));
	for (int p = 0; p < pk->count; p++)
	{
		const uint8_t *d = pk->data + pk->offset[p];
		const size_t size = pk->size[p];
		size_t off = 0;
		while (off + 8 <= size)
		{
			uint32_t w0, w1;
			memcpy(&w0, d + off, 4);
			memcpy(&w1, d + off + 4, 4);
			if (w0 >> 31)            /* an extended (start of frame) header */
			{
				off += 8;
				continue;
			}
			const uint32_t ballot = w0 & 0xffffu;
			const uint32_t words = (w0 >> 16) & 0xfffu;
			const int block = (int)(w1 >> 8);
			const int count = __builtin_popcount(ballot);
			if (words == 0 || off + (size_t)words * 4 > size ||
			    8 + 3 * (size_t)count > (size_t)words * 4)
				return false;
			const bounds_band *b = NULL;
			for (int i = 0; i < nbands && !b; i++)
				if (block >= bands[i].first && block < bands[i].first + bands[i].count)
					b = &bands[i];
			if (!b)
				return false;
			for (int i = 0; i < count; i++)
			{
				uint16_t code;
				memcpy(&code, d + off + 8 + 2 * (size_t)i, 2);
				const uint8_t q = d[off + 8 + 2 * (size_t)count + (size_t)i];
				for (int sub = 0; sub < 8; sub++)
				{
					const int planes = ((code >> (2 * sub)) & 3) + (q & 0xf);
					int *slot = &seen->planes[b->level][b->component][b->band];
					if (planes > *slot)
						*slot = planes;
				}
			}
			off += (size_t)words * 4;
		}
		seen->bytes += size;
	}
	seen->parsed = true;
	return true;
}

/* The five pictures. `sign` is the worst-case pattern's period, built once. */
enum { BOUNDS_WORST, BOUNDS_ZONE, BOUNDS_STEP1, BOUNDS_STEP32, BOUNDS_NOISE, BOUNDS_FRAMES };
static const char *const bounds_names[BOUNDS_FRAMES] = {
	"worst (L4 HH sign)", "zone plate", "steps 1 px", "steps 32 px", "noise",
};

static bool bounds_picture(picture *pic, int which, const options *o, const int8_t *sign,
                           int period, int phase)
{
	if (which == BOUNDS_NOISE)
	{
		picture like;
		if (!picture_make(&like, o->width, o->height, o->is444, o->depth)) return false;
		const bool ok = picture_noise(pic, &like);
		picture_free(&like);
		return ok;
	}
	if (!picture_make(pic, o->width, o->height, o->is444, o->depth))
		return false;
	const int m = pic->max_code;
	const int w[3] = { pic->width, pic->chroma_width, pic->chroma_width };
	const int h[3] = { pic->height, pic->chroma_height, pic->chroma_height };
	for (int p = 0; p < 3; p++)
		for (int y = 0; y < h[p]; y++)
		{
			uint8_t *row = pic->plane[p] + (size_t)y * pic->stride[p];
			for (int x = 0; x < w[p]; x++)
			{
				uint32_t v;
				switch (which)
				{
				case BOUNDS_WORST:
					v = sign[(x + phase) % period] * sign[(y + phase) % period] > 0 ? (uint32_t)m : 0u;
					break;
				case BOUNDS_ZONE:
				{
					const double r2 = (double)x * x + (double)y * y;
					v = (uint32_t)lround(0.5 * m * (1.0 + cos(M_PI * r2 / (double)w[p])));
					break;
				}
				case BOUNDS_STEP1:
					v = ((x + y) & 1) ? (uint32_t)m : 0u;
					break;
				default:
					v = (((x / 16) + (y / 16)) & 1) ? (uint32_t)m : 0u;
					break;
				}
				store(row, x, v, pic->bytes_per_sample);
			}
		}
	return true;
}

static int bounds_measure(const api *a, const options *o);

static int run_bounds(const api *a, const options *o)
{
	printf("bounds\n");

	/* A decoder held for the whole run keeps the plugin's shared device
	 * alive, as any real host's open instances do. Without one, every
	 * encoder below is the device's only instance and the device is torn
	 * down and built again each time -- and on Vulkan the 18th rebuild in a
	 * process fails (C-14's finding; `encoder_create: generic error`). */
	const lunalux_codec_config held_config = {
		.width = (uint32_t)o->width, .height = (uint32_t)o->height,
		.chroma = o->is444 ? LUNALUX_CODEC_CHROMA_444 : LUNALUX_CODEC_CHROMA_420,
		.depth = depth_bit(o->depth), .bpp_x1000 = 4000,
		.frame_rate_num = 60, .frame_rate_den = 1, .packet_boundary = 1200,
	};
	lunalux_codec_decoder held = a->v.decoder_create(&held_config);
	if (!held) { fail("decoder_create: %s", a->v.create_error()); return 1; }
	const int rc = bounds_measure(a, o);
	a->v.decoder_destroy(held);
	return rc;
}

static int bounds_measure(const api *a, const options *o)
{

	/* The deepest level's high-pass filter, from a 1024-sample signal: its
	 * middle coefficient sits at sample 512. */
	enum { N = 1024, PERIOD = 256 };
	double *taps = malloc(sizeof(double) * N);
	int8_t sign[PERIOD];
	if (!taps || !bounds_taps(BOUNDS_LEVELS - 1, true, N, taps))
	{ free(taps); fail("out of memory"); return 1; }

	int first = -1, last = -1;
	double l1 = 0.0;
	for (int i = 0; i < N; i++)
		if (fabs(taps[i]) > 1e-12)
		{
			if (first < 0) first = i;
			last = i;
			l1 += fabs(taps[i]);
		}
	check(last - first + 1 <= PERIOD, "the level-4 filter fits one 256-sample period");
	for (int i = 0; i < PERIOD; i++)
		sign[i] = taps[first + i < N ? first + i : N - 1] < 0.0 ? -1 : 1;
	free(taps);
	/* The coefficient whose window starts at `first` in the signal has one at
	 * the same phase every 256 pixels in the frame. */
	const int phase = PERIOD - (first % PERIOD);

	const double coef = 0.5 * l1 * l1;
	const double worst = coef * bounds_qres(BOUNDS_LEVELS - 1, 0, 3);
	const int predicted_msb = (int)floor(log2(worst));
	printf("  luma HH, level 4: filter L1 %.4f per axis, |coefficient| <= %.4f, "
	       "x 4096 = %.1f (2^%.3f): msb %d, so errors[%d] at most\n",
	       l1, coef, worst, log2(worst), predicted_msb, predicted_msb + 1);
	check(predicted_msb + 1 <= 14, "the analytic bound keeps errors[msb + 1] inside 15 entries");

	bounds_band bands[64];
	const int nbands = bounds_layout(o, bands);
	static const uint32_t rates[] = { 1000, 4000, 16000, 64000 };
	const int nrates = (int)(sizeof(rates) / sizeof(rates[0]));
	int overall = 0;

	printf("  %-20s %7s %9s  %s\n", "picture", "bpp", "coded", "most bit planes: overall (where)");
	for (int f = 0; f < BOUNDS_FRAMES; f++)
	{
		picture pic;
		if (!bounds_picture(&pic, f, o, sign, PERIOD, phase))
		{ fail("out of memory"); return 1; }
		for (int r = 0; r < nrates; r++)
		{
			lunalux_codec_config config = {
				.width = (uint32_t)o->width, .height = (uint32_t)o->height,
				.chroma = o->is444 ? LUNALUX_CODEC_CHROMA_444 : LUNALUX_CODEC_CHROMA_420,
				.depth = depth_bit(o->depth),
				.bpp_x1000 = rates[r],
				.frame_rate_num = 60, .frame_rate_den = 1,
				.packet_boundary = 1200,
			};
			lunalux_codec_frame frame =
				frame_of(&config, LUNALUX_CODEC_FRAME_HOST_PLANES, config.chroma);
			for (int i = 0; i < 3; i++)
			{
				frame.planes[i] = pic.plane[i];
				frame.strides[i] = pic.stride[i];
			}

			lunalux_codec_encoder enc = a->v.encoder_create(&config);
			if (!enc) { fail("encoder_create: %s", a->v.create_error()); continue; }
			packets pk = { 0 };
			bounds_seen seen;
			const int32_t n = a->v.encode_begin(enc, &frame);
			if (n < 0)
				fail("%s at %u bpp: encode_begin returned %d: %s", bounds_names[f],
				     rates[r] / 1000, n, a->v.encoder_last_error(enc));
			else if (packets_take(a, enc, n, 1200, &pk) &&
			         !bounds_parse(&pk, bands, nbands, &seen))
				fail("%s at %u bpp: a packet did not parse", bounds_names[f], rates[r] / 1000);
			a->v.encoder_destroy(enc);
			if (n < 0 || !seen.parsed) { packets_free(&pk); continue; }

			int most = 0, wl = 0, wc = 0, wb = 0;
			for (int l = 0; l < BOUNDS_LEVELS; l++)
				for (int c = 0; c < 3; c++)
					for (int b = 0; b < 4; b++)
						if (seen.planes[l][c][b] > most)
						{ most = seen.planes[l][c][b]; wl = l; wc = c; wb = b; }
			if (most > overall) overall = most;
			static const char *const band_name[4] = { "LL", "HL", "LH", "HH" };
			printf("  %-20s %7u %8.3f   %2d (L%d %s %s); luma L4 HH %d\n", bounds_names[f],
			       rates[r] / 1000, 8.0 * (double)seen.bytes / ((double)o->width * o->height),
			       most, wl, wc == 0 ? "Y" : wc == 1 ? "Cb" : "Cr", band_name[wb],
			       seen.planes[BOUNDS_LEVELS - 1][0][3]);
			check(most <= predicted_msb + 1, "no block carries more planes than the bound");
			if (f == BOUNDS_WORST && r == nrates - 1)
				check(seen.planes[BOUNDS_LEVELS - 1][0][3] == predicted_msb + 1,
				      "the worst-case frame reaches the bound in luma L4 HH, untrimmed");
			packets_free(&pk);
		}
		picture_free(&pic);
	}
	printf("  most bit planes anywhere: %d, so msb %d and errors[%d] at most\n",
	       overall, overall - 1, overall);
	return g_failures ? 1 : 0;
}

/* ----------------------------------------------------------------- churn
 *
 * C-16: `--frames` cycles of an encoder and then a decoder, each created and
 * destroyed with nothing else open, so each is its device's only instance.
 * On Vulkan that used to destroy the device -- and its VkInstance -- every
 * time, and on the-brain the 18th `encoder_create` failed: NVIDIA's driver
 * cannot be loaded a 19th time into one process (glibc's static TLS runs
 * out), and the loader falls back to llvmpipe without a word. The first and
 * last cycles encode a frame, so the device is shown to work, not only to be
 * made. */
static int run_churn(const api *a, const options *o)
{
	printf("churn\n");
	const lunalux_codec_config c = {
		.width = (uint32_t)o->width, .height = (uint32_t)o->height,
		.chroma = o->is444 ? LUNALUX_CODEC_CHROMA_444 : LUNALUX_CODEC_CHROMA_420,
		.depth = depth_bit(o->depth), .bpp_x1000 = 4000,
		.frame_rate_num = 60, .frame_rate_den = 1, .packet_boundary = 1200,
	};
	picture pic;
	if (!picture_make(&pic, o->width, o->height, o->is444, o->depth))
	{ fail("out of memory"); return 1; }

	const uint64_t t0 = now_ns();
	int cycle = 1;
	for (; cycle <= o->frames; cycle++)
	{
		lunalux_codec_encoder enc = a->v.encoder_create(&c);
		if (!enc)
		{
			fail("cycle %d: encoder_create: %s", cycle, a->v.create_error());
			break;
		}
		if (cycle == 1 || cycle == o->frames)
		{
			lunalux_codec_frame frame =
				frame_of(&c, LUNALUX_CODEC_FRAME_HOST_PLANES, c.chroma);
			for (int i = 0; i < 3; i++)
			{
				frame.planes[i] = pic.plane[i];
				frame.strides[i] = pic.stride[i];
			}
			const int32_t n = a->v.encode_begin(enc, &frame);
			if (n <= 0)
				fail("cycle %d: encode_begin returned %d: %s", cycle, n,
				     a->v.encoder_last_error(enc));
		}
		a->v.encoder_destroy(enc);

		lunalux_codec_decoder dec = a->v.decoder_create(&c);
		if (!dec)
		{
			fail("cycle %d: decoder_create: %s", cycle, a->v.create_error());
			break;
		}
		a->v.decoder_destroy(dec);
	}
	printf("  %d of %d cycles, %.0f ms each\n", cycle - 1, o->frames,
	       ms_since(t0) / (cycle > 1 ? cycle - 1 : 1));
	check(cycle > o->frames, "every cycle made a working encoder and a decoder");
	picture_free(&pic);
	return g_failures ? 1 : 0;
}

/* ------------------------------------------------------------------ main */

static void usage(void)
{
	fprintf(stderr,
		"usage: lunalux-codec-probe --plugin <path to the plugin> <command> [options]\n"
		"\n"
		"commands:\n"
		"  describe     print and validate describe_v1\n"
		"  landmines    null, double destroy, short buffer by name\n"
		"  roundtrip    encode -> decode, error floor and timing\n"
		"  loss         drop every Nth packet\n"
		"  golden       compare this build's bitstream to a known answer\n"
		"  dmabuf-fence Linux: an unfinished GPU frame plus its acquire fence\n"
		"  bounds       the largest quantized coefficient any picture reaches\n"
		"  churn        --frames cycles of an encoder and a decoder, each alone\n"
		"\n"
		"options:\n"
		"  --width N --height N --depth 8|10 --chroma 444|420\n"
		"  --frames N          how many frames to time (default 30)\n"
		"  --path gpu|planes   the platform's GPU-resident frame kind, or host\n"
		"                      planes. gpu is an IOSurface on macOS and a\n"
		"                      dma-buf on Linux; dmabuf and iosurface name\n"
		"                      them explicitly. (default: the GPU-resident kind)\n"
		"  --bpp N             rate ceiling in bits per pixel x1000 (default 6000)\n"
		"  --max-error N       quality floor in codes (default 4 at 10-bit, 2 at 8)\n"
		"  --max-encode-ms X   fail if median encode exceeds this\n"
		"  --golden PATH       the known-answer file\n"
		"  --image FILE        roundtrip: a real 4:4:4 16-bit planar frame (Y, Cb, Cr)\n"
		"  --encode-only       roundtrip: encode back to back, no decode or quality check\n"
		"  --host-textures     roundtrip (macOS): hold a Metal texture over each input\n"
		"                      surface, as the wall's compositor does\n"
		"  LUNALUX_CODEC_TIMING=1 in the environment: the encode's GPU time per stage\n"
		"  --write-golden      write it instead of checking it\n");
}

int main(int argc, char **argv)
{
	options o = {
		.plugin = NULL,
		.width = 1920, .height = 1080, .depth = 10, .frames = 30,
		.is444 = true,
		/* The zero-copy path where the platform has one, host planes where
		 * it does not -- the default is whatever that machine's plugin can
		 * actually be handed. */
		.use_surface = PROBE_HAVE_SURFACES ? true : false,
		.bpp_x1000 = 6000,
		.max_error = 0,
		.max_encode_ms = 0,
		.drop_every = 0,
		.golden = NULL,
		.write_golden = false,
	};
	const char *command = NULL;

	/* Line-buffered even into a pipe or a file, so a run that dies inside the
	 * plugin still shows the line it was on (C-14's 8K crash did not). */
	setvbuf(stdout, NULL, _IOLBF, 0);

	for (int i = 1; i < argc; i++)
	{
		const char *arg = argv[i];
		if (!strcmp(arg, "--plugin") && i + 1 < argc) o.plugin = argv[++i];
		else if (!strcmp(arg, "--width") && i + 1 < argc) o.width = atoi(argv[++i]);
		else if (!strcmp(arg, "--height") && i + 1 < argc) o.height = atoi(argv[++i]);
		else if (!strcmp(arg, "--depth") && i + 1 < argc) o.depth = atoi(argv[++i]);
		else if (!strcmp(arg, "--chroma") && i + 1 < argc) o.is444 = !strcmp(argv[++i], "444");
		else if (!strcmp(arg, "--frames") && i + 1 < argc) o.frames = atoi(argv[++i]);
		else if (!strcmp(arg, "--path") && i + 1 < argc)
		{
			const char *path = argv[++i];
			o.use_surface = !strcmp(path, "gpu") || !strcmp(path, "dmabuf") ||
			                !strcmp(path, "iosurface");
		}
		else if (!strcmp(arg, "--bpp") && i + 1 < argc) o.bpp_x1000 = (uint32_t)atoi(argv[++i]);
		else if (!strcmp(arg, "--max-error") && i + 1 < argc) o.max_error = (uint32_t)atoi(argv[++i]);
		else if (!strcmp(arg, "--max-encode-ms") && i + 1 < argc) o.max_encode_ms = atof(argv[++i]);
		else if (!strcmp(arg, "--golden") && i + 1 < argc) o.golden = argv[++i];
		else if (!strcmp(arg, "--image") && i + 1 < argc) o.image = argv[++i];
		else if (!strcmp(arg, "--encode-only")) o.encode_only = true;
		else if (!strcmp(arg, "--host-textures")) o.host_textures = true;
		else if (!strcmp(arg, "--write-golden")) o.write_golden = true;
		else if (arg[0] == '-') { usage(); return 2; }
		else if (!command) command = arg;
		else { usage(); return 2; }
	}

	if (!o.plugin || !command) { usage(); return 2; }
	if (!strcmp(command, "golden") && !o.golden)
	{
		fprintf(stderr, "golden needs --golden PATH: the known answer is per backend "
		                "(tests/golden-metal.txt, tests/golden-vulkan.txt)\n");
		return 2;
	}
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
		rc = validate_describe(&a.v) ? 0 : 1;
	}
	else if (!strcmp(command, "landmines"))
	{
		if (!validate_describe(&a.v)) return 1;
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
	else if (!strcmp(command, "determinism")) rc = run_determinism(&a, &o);
	else if (!strcmp(command, "chroma422")) rc = run_chroma422(&a, &o);
	else if (!strcmp(command, "bounds")) rc = run_bounds(&a, &o);
	else if (!strcmp(command, "churn")) rc = run_churn(&a, &o);
#if PROBE_HAVE_DMABUF
	else if (!strcmp(command, "dmabuf-fence")) rc = run_dmabuf_fence(&a, &o);
#endif
	else { usage(); return 2; }

	if (g_failures)
	{
		fprintf(stderr, "\n%d check(s) failed\n", g_failures);
		return 1;
	}
	printf("ok\n");
	return rc;
}
