/* Config validation and the geometry it implies. Every field the host can get
 * wrong is refused by name here, once, before any GPU object exists. */

#include <stdlib.h>
#include <string.h>

#include "internal.h"

/* PyroWave encodes the picture extent in 14 bits. */
#define LLP_MAX_EXTENT 16384

lunalux_codec_result llp_validate_config(const lunalux_codec_config *config,
                                         char *why, size_t why_size)
{
	(void)why_size; /* every writer below goes through llp_set_error */

	if (!config)
	{
		llp_set_error(why, "config is null");
		return LUNALUX_CODEC_ERR_NULL_ARG;
	}

	if (config->width < 1 || config->width > LLP_MAX_EXTENT ||
	    config->height < 1 || config->height > LLP_MAX_EXTENT)
	{
		llp_set_error(why, "config.width/height %dx%d outside 1..%d",
		              config->width, config->height, LLP_MAX_EXTENT);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (config->chroma != LUNALUX_CODEC_CHROMA_420 &&
	    config->chroma != LUNALUX_CODEC_CHROMA_444)
	{
		llp_set_error(why, "config.chroma %d is not 420 (%d) or 444 (%d)",
		              (int)config->chroma, (int)LUNALUX_CODEC_CHROMA_420,
		              (int)LUNALUX_CODEC_CHROMA_444);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (config->chroma == LUNALUX_CODEC_CHROMA_420 &&
	    ((config->width & 1) || (config->height & 1)))
	{
		llp_set_error(why, "config 420 needs even width and height, got %dx%d",
		              config->width, config->height);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (config->bit_depth != 8 && config->bit_depth != 10)
	{
		llp_set_error(why, "config.bit_depth %d is not 8 or 10", config->bit_depth);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (config->bits_per_pixel_x1000 == 0)
	{
		llp_set_error(why, "config.bits_per_pixel_x1000 is 0");
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (config->frame_rate_den == 0)
	{
		llp_set_error(why, "config.frame_rate_den is 0");
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	return LUNALUX_CODEC_OK;
}

void llp_geometry_of(const lunalux_codec_config *config, llp_geometry *out)
{
	const bool is420 = config->chroma == LUNALUX_CODEC_CHROMA_420;

	out->width[0] = config->width;
	out->height[0] = config->height;
	out->width[1] = out->width[2] = is420 ? config->width / 2 : config->width;
	out->height[1] = out->height[2] = is420 ? config->height / 2 : config->height;
	out->bytes_per_sample = config->bit_depth > 8 ? 2 : 1;
}

pyrowave_chroma_subsampling llp_pw_chroma(lunalux_codec_chroma chroma)
{
	return chroma == LUNALUX_CODEC_CHROMA_420 ? PYROWAVE_CHROMA_SUBSAMPLING_420
	                                          : PYROWAVE_CHROMA_SUBSAMPLING_444;
}

size_t llp_target_bytes(const lunalux_codec_config *config)
{
	/* bpp is against the luma raster, x1000, and PyroWave's rate control
	 * wants bytes. 64-bit throughout: 16384x16384 at 20 bpp overflows 32. */
	uint64_t pixels = (uint64_t)config->width * (uint64_t)config->height;
	uint64_t bits = pixels * (uint64_t)config->bits_per_pixel_x1000 / 1000u;
	size_t bytes = (size_t)(bits / 8u);
	return bytes ? bytes : 1;
}

size_t llp_packet_boundary(void)
{
	/* ABI-GAP: the DRAFT's config has no packet-size field, and it needs one.
	 * The boundary is not a codec property — it follows the path's MTU, and
	 * TR-06's jumbo lever moves it from 1200 to 8000, which C-01 measured as
	 * the difference between 51 oversized packets per frame and none. Until
	 * the config can carry it, the default is C-01's 1200 and this override
	 * exists so the acceptance harness can exercise the jumbo case.
	 *
	 * Read once per call, which happens once per frame, not per packet. */
	const char *env = getenv("LUNALUX_PYROWAVE_PACKET_BOUNDARY");
	if (env && *env)
	{
		long v = strtol(env, NULL, 10);
		if (v >= 64 && v <= (1 << 20))
			return (size_t)v;
	}
	return 1200;
}
