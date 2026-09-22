/* The one symbol a host looks for, the vtable it returns, and the only
 * memory this plugin owns that outlives an instance (rule 2: static
 * lifetime, plugin-owned).
 *
 * **Ruling 2**: one exported symbol. C-03 exported twelve ABI-named
 * functions plus this one, because the DRAFT listed `describe`'s data
 * fields and then said only that "everything else hangs off instances".
 * The architect ratified C-02's shape: `lunalux_codec_v1` carries function
 * pointers, `dlsym` is called exactly once, and a v2 can be a second
 * symbol returning a different struct precisely because v1's struct is
 * self-contained. This file is the whole of that shim -- every target is
 * an `llp_`-prefixed hidden symbol, and `scripts/build.sh` asserts that
 * `lunalux_codec_describe_v1` is the only name this dylib exports.
 */

#include "internal.h"

#if LLP_HAVE_DMABUF
#include <pthread.h>

#include "dmabuf.h"
#endif

#ifndef LUNALUX_PYROWAVE_VERSION
#define LUNALUX_PYROWAVE_VERSION "0.0.0-dev"
#endif

/* Not `const` where the capability mask has a runtime answer -- see the
 * bottom of this file. Still static-lifetime memory the plugin owns, which is
 * what rule 2 asks for; it is written once, before any host has seen it. */
#if LLP_HAVE_DMABUF
static lunalux_codec_v1 g_describe = {
#else
static const lunalux_codec_v1 g_describe = {
#endif
	.abi_version = LUNALUX_CODEC_ABI_VERSION,

	/* **CAP_SURFACE is a fact about the platform, not about the codec.**
	 * Ruling 5 numbered `LUNALUX_CODEC_FRAME_IOSURFACE` 1 and said the next
	 * platform takes the next number; ruling 10 is Linux taking it, as
	 * `LUNALUX_CODEC_FRAME_DMABUF = 2`. Saying which frame kinds a build can
	 * be handed, here, rather than failing on the first frame, is the whole
	 * point of the field -- ADR 0025's zero-copy path exists where the
	 * platform has one, and a plugin that claimed it everywhere would be
	 * lying to the host about what a frame costs.
	 *
	 * On Darwin the answer is settled at compile time: a build that links
	 * IOSurface can always take one. On Linux it is not, and ADR 0029 §5 says
	 * so explicitly -- the bit is added below only if this machine's driver
	 * can actually import a dma-buf. */
	.capabilities = LUNALUX_CODEC_CAP_ENCODE | LUNALUX_CODEC_CAP_DECODE |
	                LUNALUX_CODEC_CAP_HOST_PLANES
#if LLP_HAVE_SURFACES && !LLP_HAVE_DMABUF
	                | LUNALUX_CODEC_CAP_SURFACE
#endif
	                ,

	/* **Ruling 1**: `chroma_mask` is the set a *frame* handed to this codec
	 * may be in -- not the set its bitstream carries. Those differ here,
	 * and that difference is the whole reason the ruling exists:
	 *
	 *   - 4:4:4 and 4:2:0 are what the bitstream has (one bit; see
	 *     `vendor/pyrowave/bitstream/bitstream.md`). A codec can be
	 *     *configured* as either.
	 *   - **4:2:2 is accepted and converted internally.** ST 2110's wire
	 *     format is 4:2:2, the conversion to 4:4:4 is exactly invertible
	 *     (C-01: infinite PSNR both ways), and declaring it is what lets a
	 *     host hand over wire-native frames instead of paying for a
	 *     conversion nobody owns. `src/chroma422.c` is the conversion, live
	 *     since C-04.
	 *
	 * That 4:2:0 must not be *used* for LunaLux media is ADR 0026 section
	 * 4's ruling, and it is the host's to enforce: a plugin's job is to say
	 * what it can do, not to second-guess what it is asked for. */
	.chroma_mask = LUNALUX_CODEC_CHROMA_420 | LUNALUX_CODEC_CHROMA_444 |
	               LUNALUX_CODEC_CHROMA_422,

	/* 10-bit is the whole point of the vendored patch. */
	.depth_mask = LUNALUX_CODEC_DEPTH_8 | LUNALUX_CODEC_DEPTH_10,

	.codec_id = "pyrowave",
	/* ADR 0026 section 3: `video/pyrowave`, a private mapping, said plainly.
	 * LunaLux-to-LunaLux only — no third party implements it. */
	.media_subtype = "pyrowave",
	/* Which implementation this build carries, in the field a human reads.
	 * `src/backend.h` picks it; ADR 0028 is why there are two. */
	.display_name = LLP_BACKEND_DISPLAY_NAME,
	.plugin_version = LUNALUX_PYROWAVE_VERSION,

	.encoder_create = llp_encoder_create,
	.encoder_destroy = llp_encoder_destroy,
	.encode_begin = llp_encode_begin,
	.encode_take = llp_encode_take,

	.decoder_create = llp_decoder_create,
	.decoder_destroy = llp_decoder_destroy,
	.decode_packet = llp_decode_packet,
	.decode_finish = llp_decode_finish,

	/* Ruling 6: two typed instance calls, and one for a create that never
	 * produced an instance to hang an error off. */
	.encoder_last_error = llp_encoder_last_error,
	.decoder_last_error = llp_decoder_last_error,
	.create_error = llp_create_error,
};

#if LLP_HAVE_DMABUF
/* **The one field this plugin cannot answer at compile time.**
 *
 * ADR 0029 §5: a Linux build advertises kind 2 only where the Vulkan import
 * extensions are present at runtime, so that a host on a driver without them
 * is told at load rather than refused its first frame. The probe brings up a
 * Vulkan instance of its own and tears it down -- it deliberately does not
 * create a PyroWave device, which costs 0.6 s of pipeline compilation and
 * would be charged to every plugin in a host's codec directory.
 *
 * Once per process, before the pointer is handed out, so what a host reads is
 * never mid-flight. */
static pthread_once_t g_describe_once = PTHREAD_ONCE_INIT;

static void settle_capabilities(void)
{
	if (llp_dmabuf_runtime_supported())
		g_describe.capabilities |= LUNALUX_CODEC_CAP_SURFACE;
}
#endif

__attribute__((visibility("default")))
const lunalux_codec_v1 *lunalux_codec_describe_v1(void)
{
#if LLP_HAVE_DMABUF
	pthread_once(&g_describe_once, settle_capabilities);
#endif
	return &g_describe;
}
