/* LunaLux 2110 — the codec plugin ABI, version 1.
 *
 * PROVISIONAL COPY. The canonical header for this ABI is
 * `lunalux-engine/crates/lunalux-codec-host/include/lunalux_codec.h`, which
 * C-02 writes from `lunalux-meta/interfaces/codec-plugin.md`. C-02 and C-03
 * ran in parallel, so when this file was written the canonical header did not
 * exist yet: every declaration below is transcribed from the DRAFT interface
 * doc's prose, and where the prose does not reach, the gap is marked
 * `ABI-GAP` with the choice this plugin made. Reconciling the two copies is
 * owed before the interface is promoted to STABLE.
 *
 * Licensed MIT (see ../LICENSE).
 */

#ifndef LUNALUX_CODEC_H
#define LUNALUX_CODEC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#else
#include <stdbool.h>
#endif

/* The one version this header describes. A host that reads a different value
 * out of `describe` skips the plugin and says so; it never guesses. */
#define LUNALUX_CODEC_ABI_VERSION 1u

/* ---------------------------------------------------------------- results */

/* Zero is success and every error is negative, as in `lunalux.h`.
 *
 * ABI-GAP: the DRAFT gives `encode_begin` and `encode_take` return values
 * ("-> packet_count", "-> len") but no result convention. This header makes
 * those two return a non-negative count/length or a negative code from this
 * enum, and every other call return a code from it directly. */
typedef enum lunalux_codec_result
{
	LUNALUX_CODEC_OK = 0,

	/* A required pointer argument was null. */
	LUNALUX_CODEC_ERR_NULL_ARG = -1,
	/* An instance handle was not one this plugin handed out, or was already
	 * destroyed. Refused, never dereferenced (rule 3). */
	LUNALUX_CODEC_ERR_BAD_HANDLE = -2,
	/* A field of the config or the frame is out of range, or names something
	 * this plugin did not declare in `describe`. */
	LUNALUX_CODEC_ERR_UNSUPPORTED = -3,
	/* A host-provided buffer was too small. `last_error` names it. */
	LUNALUX_CODEC_ERR_SHORT_BUFFER = -4,
	/* A packet index was outside the range `encode_begin` reported. */
	LUNALUX_CODEC_ERR_RANGE = -5,
	/* `encode_take` before `encode_begin`, or `decode_finish` with nothing
	 * pushed since the last one. */
	LUNALUX_CODEC_ERR_SEQUENCE = -6,
	/* A pushed packet did not parse. NOT fatal: the frame still decodes,
	 * with whatever the packet carried missing (loss tolerance by
	 * contract). The host may count these. */
	LUNALUX_CODEC_ERR_CORRUPT_PACKET = -7,
	/* Out of memory, or a GPU allocation failed. */
	LUNALUX_CODEC_ERR_NO_MEMORY = -8,
	/* The codec backend refused, and `last_error` carries its words. */
	LUNALUX_CODEC_ERR_BACKEND = -9,

	LUNALUX_CODEC_RESULT_INT_MAX = 0x7fffffff
} lunalux_codec_result;

/* ------------------------------------------------------------ enumerations */

/* Chroma sampling.
 *
 * ABI-GAP (the sharp one — see this repo's SESSION-NOTES entry on the C-03
 * brief). The DRAFT names 444 and 420 and nothing else, so those are the only
 * two values here. The ST 2110-20 wire raster is 4:2:2, and C-03's brief puts
 * the exactly-invertible 4:2:2<->4:4:4 conversion inside the plugin — which
 * this ABI as drafted gives the host no way to ask for, because it cannot
 * name a 4:2:2 frame. The conversion is implemented and tested here
 * (`src/chroma422.h`) and is one enumerator away from being reachable; the
 * enumerator is the architect's to add, not this session's to invent. */
typedef enum lunalux_codec_chroma
{
	LUNALUX_CODEC_CHROMA_420 = 0,
	LUNALUX_CODEC_CHROMA_444 = 1,
	LUNALUX_CODEC_CHROMA_INT_MAX = 0x7fffffff
} lunalux_codec_chroma;

/* Capability flags, as reported by `describe`. */
enum
{
	LUNALUX_CODEC_CAP_ENCODE           = 1u << 0,
	LUNALUX_CODEC_CAP_DECODE           = 1u << 1,
	/* Accepts (and produces) frames as a platform surface — IOSurfaceRef on
	 * Darwin — with no staging copy. */
	LUNALUX_CODEC_CAP_SURFACE          = 1u << 2,
	/* Accepts (and produces) frames as host planes: pointers and strides. */
	LUNALUX_CODEC_CAP_HOST_PLANES      = 1u << 3
};

/* Supported-chroma and supported-depth flags, as reported by `describe`. */
enum
{
	LUNALUX_CODEC_CHROMA_BIT_420 = 1u << 0,
	LUNALUX_CODEC_CHROMA_BIT_444 = 1u << 1
};

enum
{
	LUNALUX_CODEC_DEPTH_BIT_8  = 1u << 0,
	LUNALUX_CODEC_DEPTH_BIT_10 = 1u << 1
};

/* The kind tag on a platform surface frame.
 *
 * ABI-GAP: the DRAFT leaves "the exact platform-surface enum spelling" open.
 * `NONE` is deliberately zero so a zeroed frame struct means host planes. */
typedef enum lunalux_codec_surface_kind
{
	LUNALUX_CODEC_SURFACE_NONE      = 0,
	LUNALUX_CODEC_SURFACE_IOSURFACE = 1,
	LUNALUX_CODEC_SURFACE_INT_MAX   = 0x7fffffff
} lunalux_codec_surface_kind;

/* ---------------------------------------------------------------- describe */

/* Static for the life of the loaded library: the plugin owns this memory and
 * every string in it (rule 2). */
typedef struct lunalux_codec_describe
{
	/* Must be LUNALUX_CODEC_ABI_VERSION. First field so a host reading a
	 * plugin it does not speak reads nothing else. */
	uint32_t abi_version;

	/* "pyrowave" — how the host names this codec to itself and on disk. */
	const char *codec_id;
	/* The SDP media subtype: "pyrowave", as in `video/pyrowave` (ADR 0026). */
	const char *media_subtype;
	/* For humans: "PyroWave (Metal)". */
	const char *human_name;
	/* This plugin's own version, not the ABI's. */
	const char *plugin_version;

	/* LUNALUX_CODEC_CAP_*. */
	uint32_t capabilities;
	/* LUNALUX_CODEC_CHROMA_BIT_*. */
	uint32_t chroma_mask;
	/* LUNALUX_CODEC_DEPTH_BIT_*. */
	uint32_t depth_mask;
} lunalux_codec_describe;

/* The one exported symbol a host looks for. Never returns NULL. */
const lunalux_codec_describe *lunalux_codec_describe_v1(void);

/* A host may declare the symbol itself; this typedef saves it the trouble. */
typedef const lunalux_codec_describe *(*lunalux_codec_describe_v1_fn)(void);

/* ------------------------------------------------------------------ config */

typedef struct lunalux_codec_config
{
	int32_t width;                 /* luma extent, > 0 */
	int32_t height;
	lunalux_codec_chroma chroma;
	int32_t bit_depth;             /* 8 or 10 */

	/* Target bits per pixel against the luma raster, x1000. 400 means
	 * 0.4 bpp (C-01's transparent rate for a luma ramp); 6000 means 6 bpp
	 * (its rate for camera content). Rate control is a ceiling, not a
	 * target: the encoder routinely spends less. */
	uint32_t bits_per_pixel_x1000;

	/* Frame rate, for anything the codec paces by. PyroWave is intra-only
	 * and does not use it; it is recorded and reported back in errors. */
	uint32_t frame_rate_num;
	uint32_t frame_rate_den;
} lunalux_codec_config;

/* ------------------------------------------------------------------- frame */

/* A frame is either host planes or a platform surface, and `surface_kind`
 * says which: NONE means read `planes`/`strides`.
 *
 * Sample layout, both directions:
 *   - 8-bit:  one uint8 per sample.
 *   - 10-bit: one uint16 per sample, little endian, **normalized over the
 *     full 16-bit range** — code * 65535 / 1023, which bit replication
 *     (`c << 6 | c >> 4`) computes exactly and `>> 6` inverts exactly.
 *     A right-justified 10-bit code would be read at 1/64 amplitude.
 *
 * ABI-GAP: the DRAFT says "bit depth" and does not say how a 10-bit sample
 * sits in memory. Full-range normalization is the choice here because it is
 * the only one that costs nothing on either side: it is what an R16Unorm
 * texture and an IOSurface of 2-byte elements already mean, so no pass over
 * the pixels is needed at the boundary in either direction. C-01's harness
 * (`spikes/c01/bench/pwbench.m`) does exactly this, which is why it is the
 * precedent rather than an invention. It needs a line in the contract.
 *
 * Planes are Y, Cb, Cr. For 4:2:0 the chroma planes are half width and half
 * height; for 4:4:4 they match the luma plane. */
typedef struct lunalux_codec_frame
{
	lunalux_codec_surface_kind surface_kind;

	/* surface_kind != NONE: one opaque handle per plane — IOSurfaceRef for
	 * IOSURFACE. The host owns them; the plugin does not retain them past
	 * the call. `surfaces[1]` and `surfaces[2]` NULL means `surfaces[0]` is
	 * a biplanar NV12 surface, which is 4:2:0 only.
	 *
	 * ABI-GAP: the DRAFT says "kind tag + opaque handle", singular, and
	 * lists "the exact platform-surface enum spelling" as open. One handle
	 * is not enough for a planar codec on Metal: PyroWave's own GPU entry
	 * point takes three IOSurfaceRefs (`pyrowave_gpu_input.planes[3]`), and
	 * a single three-plane IOSurface cannot be fed to it without a second
	 * patch to the vendored port — which is exactly the divergence ADR
	 * 0015's amendment wants kept small. Per-plane handles also read the
	 * same way as the host-planes variant right below. */
	void *surfaces[3];

	/* surface_kind == NONE: three planes and their row strides in bytes.
	 * Read-only to the plugin on encode, written by it on decode. */
	void *planes[3];
	size_t strides[3];
} lunalux_codec_frame;

/* --------------------------------------------------------------- instances */

typedef struct lunalux_codec_encoder_opaque *lunalux_codec_encoder;
typedef struct lunalux_codec_decoder_opaque *lunalux_codec_decoder;

/* NULL on failure; `lunalux_codec_create_error()` says why. */
lunalux_codec_encoder lunalux_codec_encoder_create(const lunalux_codec_config *config);
/* A no-op on NULL and on a handle this plugin did not hand out, so a double
 * destroy is a no-op rather than a crash (rule 3). */
void lunalux_codec_encoder_destroy(lunalux_codec_encoder encoder);

lunalux_codec_decoder lunalux_codec_decoder_create(const lunalux_codec_config *config);
void lunalux_codec_decoder_destroy(lunalux_codec_decoder decoder);

/* Why a create failed. There is no instance to hang it off yet.
 *
 * ABI-GAP: the DRAFT gives `last_error(instance)` and no way to report a
 * failed create. This returns a string valid until the next create call on
 * any thread. */
const char *lunalux_codec_create_error(void);

/* ------------------------------------------------------------------ encode */

/* Encode one frame and report how many packets it became, before any are
 * taken — the -21 pacer needs N at frame start (ADR 0026 section 2).
 *
 * Returns the packet count (>= 0) or a negative lunalux_codec_result.
 * Encoding again discards the previous frame's packets. */
int32_t lunalux_codec_encode_begin(lunalux_codec_encoder encoder,
                                   const lunalux_codec_frame *frame);

/* Copy packet `index` (0 .. count-1 from the matching `encode_begin`) into
 * `buf`, which has `cap` bytes. Returns the number of bytes written (>= 0)
 * or a negative lunalux_codec_result; LUNALUX_CODEC_ERR_SHORT_BUFFER if
 * `cap` is smaller than the packet, which `last_error` then names along with
 * the size it needed.
 *
 * Packets may be taken in any order and more than once. A packet may exceed
 * any size the host expected — a coded 32x32 block is the smallest unit a
 * packet can carry, and C-01 measured 1592 bytes against a 1200-byte request.
 * Splitting an oversized packet across datagrams is the payload format's
 * problem, not this plugin's (ADR 0026). */
int32_t lunalux_codec_encode_take(lunalux_codec_encoder encoder, uint32_t index,
                                  void *buf, size_t cap);

/* ------------------------------------------------------------------ decode */

/* Push one packet. Any number of times, in any order, with any subset
 * missing: the host never promises delivery or order.
 *
 * LUNALUX_CODEC_ERR_CORRUPT_PACKET means this packet was discarded and the
 * frame carries on without it. It is a counter for the host, not a failure. */
lunalux_codec_result lunalux_codec_decode_packet(lunalux_codec_decoder decoder,
                                                 const void *buf, size_t len);

/* Produce the frame from whatever arrived and start a new one.
 *
 * Missing regions are filled deterministically: a missing coded block decodes
 * with its wavelet coefficients treated as zero, which reads as extra blur in
 * that block, never as a torn frame. A frame for which nothing at all arrived
 * is written as all-zero samples in every plane. Either way this call
 * produces a frame and returns; it never stalls waiting for a packet. */
lunalux_codec_result lunalux_codec_decode_finish(lunalux_codec_decoder decoder,
                                                 const lunalux_codec_frame *frame_out);

/* -------------------------------------------------------------- last_error */

/* The last error on this instance, valid until the next call on it. Never
 * NULL: "" when nothing has gone wrong.
 *
 * ABI-GAP: the DRAFT writes one `last_error(instance)`. C has no common
 * instance type to spell that with, so it is one call per instance kind. */
const char *lunalux_codec_encoder_last_error(lunalux_codec_encoder encoder);
const char *lunalux_codec_decoder_last_error(lunalux_codec_decoder decoder);

#ifdef __cplusplus
}
#endif

#endif /* LUNALUX_CODEC_H */
