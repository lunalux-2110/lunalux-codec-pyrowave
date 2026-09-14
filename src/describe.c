/* The one symbol a host looks for, and the only memory this plugin owns that
 * outlives an instance (rule 2: static lifetime, plugin-owned). */

#include "internal.h"

#ifndef LUNALUX_PYROWAVE_VERSION
#define LUNALUX_PYROWAVE_VERSION "0.0.0-dev"
#endif

static const lunalux_codec_describe g_describe = {
	.abi_version = LUNALUX_CODEC_ABI_VERSION,

	.codec_id = "pyrowave",
	/* ADR 0026 section 3: `video/pyrowave`, a private mapping, said plainly.
	 * LunaLux-to-LunaLux only — no third party implements it. */
	.media_subtype = "pyrowave",
	.human_name = "PyroWave (Metal)",
	.plugin_version = LUNALUX_PYROWAVE_VERSION,

	.capabilities = LUNALUX_CODEC_CAP_ENCODE | LUNALUX_CODEC_CAP_DECODE |
	                LUNALUX_CODEC_CAP_SURFACE | LUNALUX_CODEC_CAP_HOST_PLANES,

	/* Both are declared because both are in the bitstream and both work.
	 * That 4:2:0 must not be *used* for LunaLux media is ADR 0026 section 4's
	 * ruling, and it is the host's to enforce: a plugin's job is to say what
	 * it can do, not to second-guess what it is asked for. */
	.chroma_mask = LUNALUX_CODEC_CHROMA_BIT_420 | LUNALUX_CODEC_CHROMA_BIT_444,

	/* 10-bit is the whole point of the vendored patch. */
	.depth_mask = LUNALUX_CODEC_DEPTH_BIT_8 | LUNALUX_CODEC_DEPTH_BIT_10,
};

__attribute__((visibility("default")))
const lunalux_codec_describe *lunalux_codec_describe_v1(void)
{
	return &g_describe;
}
