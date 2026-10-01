/* Config validation and the geometry it implies. Every field the host can get
 * wrong is refused by name here, once, before any GPU object exists. */

#include <stdlib.h>
#include <string.h>

#include "internal.h"

/* PyroWave encodes the picture extent in 14 bits. */
#define LLP_MAX_EXTENT 16384

const char *llp_chroma_name(uint32_t chroma)
{
	switch (chroma)
	{
	case LUNALUX_CODEC_CHROMA_444: return "4:4:4";
	case LUNALUX_CODEC_CHROMA_422: return "4:2:2";
	case LUNALUX_CODEC_CHROMA_420: return "4:2:0";
	default:                       return "an unknown chroma";
	}
}

static int llp_depth_bits(uint32_t depth)
{
	switch (depth)
	{
	case LUNALUX_CODEC_DEPTH_8:  return 8;
	case LUNALUX_CODEC_DEPTH_10: return 10;
	default:                     return 0;
	}
}

int32_t llp_validate_config(const lunalux_codec_config *config, char *why, size_t why_size)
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
		llp_set_error(why, "config.width/height %ux%u outside 1..%d",
		              config->width, config->height, LLP_MAX_EXTENT);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	/* Ruling 1: `config.chroma` is **what the codec is configured to
	 * produce**, and what this codec produces is what its bitstream can
	 * carry — one bit, 4:4:4 or 4:2:0 (`bitstream.md`). 4:2:2 is a thing
	 * this plugin *accepts frames in* and converts, which is a different
	 * field; a host that configures 4:2:2 is told so in those terms rather
	 * than left to guess why a value it saw in `chroma_mask` was refused. */
	if (config->chroma == LUNALUX_CODEC_CHROMA_422)
	{
		llp_set_error(why, "config.chroma is 4:2:2, and this codec's bitstream has no 4:2:2 "
		                   "(one bit: 4:4:4 or 4:2:0). Configure 4:4:4 and hand it 4:2:2 "
		                   "frames -- the conversion is exact and this plugin does it");
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (config->chroma != LUNALUX_CODEC_CHROMA_420 &&
	    config->chroma != LUNALUX_CODEC_CHROMA_444)
	{
		llp_set_error(why, "config.chroma %u is not 4:4:4 (%u) or 4:2:0 (%u)",
		              config->chroma, (unsigned)LUNALUX_CODEC_CHROMA_444,
		              (unsigned)LUNALUX_CODEC_CHROMA_420);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (config->chroma == LUNALUX_CODEC_CHROMA_420 &&
	    ((config->width & 1) || (config->height & 1)))
	{
		llp_set_error(why, "config 4:2:0 needs even width and height, got %ux%u",
		              config->width, config->height);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (llp_depth_bits(config->depth) == 0)
	{
		llp_set_error(why, "config.depth %u is not 8-bit (%u) or 10-bit (%u)",
		              config->depth, (unsigned)LUNALUX_CODEC_DEPTH_8,
		              (unsigned)LUNALUX_CODEC_DEPTH_10);
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (config->frame_rate_den == 0)
	{
		llp_set_error(why, "config.frame_rate_den is 0");
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	return LUNALUX_CODEC_OK;
}

/* How many 32x32 coefficient blocks a frame of this config codes: the
 * bitstream's own block-index ordering (`bitstream.md`), over the aligned
 * extent (a multiple of 32, at least 128 each way). */
static uint64_t llp_block_count_32x32(const lunalux_codec_config *config)
{
	uint64_t w = ((uint64_t)config->width + 31) & ~(uint64_t)31;
	uint64_t h = ((uint64_t)config->height + 31) & ~(uint64_t)31;
	if (w < 128) w = 128;
	if (h < 128) h = 128;

	uint64_t blocks = 0;
	for (int level = 4; level >= 0; level--)
		for (int component = 0; component < 3; component++)
		{
			if (level == 0 && component != 0 && config->chroma == LUNALUX_CODEC_CHROMA_420)
				continue;
			const uint64_t bx = ((w >> (level + 1)) + 31) / 32;
			const uint64_t by = ((h >> (level + 1)) + 31) / 32;
			blocks += (level == 4 ? 4 : 3) * bx * by;
		}
	return blocks;
}

/* C-14: both encoders' rate control packs a 32x32 block's index into the low
 * 16 bits of each rate-distortion operation (`analyze_rate_control`,
 * `block_index | (saving << 16)`; `resolve_rate_control` reads it back with
 * `bitfieldExtract(.., 0, 16)`). Past 65 536 blocks the index wraps, and a
 * trim meant for a fine level-0 block lands on a coarse one at the front of
 * the frame. Measured on an M2: 6464x3456 4:4:4 (65 910 blocks) codes 1.073
 * bpp against a 1 bpp ceiling and loses picture where it matters most; 8K
 * 4:4:4 (98 085) faults the GPU encode, and the next frame segfaults the
 * host inside PyroWave's `packetize`. Upstream's to fix (research/c14-upstream-report.md);
 * until then such an encoder is refused here, by name, rather than built. */
#define LLP_MAX_ENCODE_BLOCKS 65536u

int32_t llp_validate_encoder_extent(const lunalux_codec_config *config, char *why,
                                    size_t why_size)
{
	(void)why_size;
	const uint64_t blocks = llp_block_count_32x32(config);
	if (blocks > LLP_MAX_ENCODE_BLOCKS)
	{
		llp_set_error(why, "a %ux%u %s encode is %llu 32x32 blocks, and PyroWave's rate "
		                   "control can address %u (a 16-bit block index): past that it "
		                   "trims the wrong blocks and overruns its bitstream. 4:2:0 at this "
		                   "size is %llu",
		              config->width, config->height, llp_chroma_name(config->chroma),
		              (unsigned long long)blocks, LLP_MAX_ENCODE_BLOCKS,
		              (unsigned long long)llp_block_count_32x32(&(lunalux_codec_config){
		                  .width = config->width, .height = config->height,
		                  .chroma = LUNALUX_CODEC_CHROMA_420 }));
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}
	return LUNALUX_CODEC_OK;
}

bool llp_chroma_compatible(uint32_t config_chroma, uint32_t frame_chroma,
                           char *why, size_t why_size)
{
	(void)why_size;

	if (config_chroma == frame_chroma)
		return true;

	/* The one crossing that exists, and the reason ruling 1 reads the way it
	 * does: ST 2110-20's left-sited 4:2:2 up- and down-converts to 4:4:4
	 * exactly (C-01: infinite PSNR, zero error), so a 4:2:2 frame is honest
	 * carriage for a 4:4:4 codec. Nothing else is: 4:2:0 throws vertical
	 * chroma away for good, and converting into it would lose picture the
	 * host never agreed to lose. */
	if (config_chroma == LUNALUX_CODEC_CHROMA_444 &&
	    frame_chroma == LUNALUX_CODEC_CHROMA_422)
		return true;

	llp_set_error(why, "a %s frame cannot feed a codec configured %s; this plugin converts "
	                   "4:2:2 frames into a 4:4:4 codec and nothing else",
	              llp_chroma_name(frame_chroma), llp_chroma_name(config_chroma));
	return false;
}

void llp_geometry_of(const lunalux_codec_config *config, uint32_t chroma, llp_geometry *out)
{
	out->width[0] = (int)config->width;
	out->height[0] = (int)config->height;

	switch (chroma)
	{
	case LUNALUX_CODEC_CHROMA_420:
		out->width[1] = out->width[2] = (int)config->width / 2;
		out->height[1] = out->height[2] = (int)config->height / 2;
		break;
	case LUNALUX_CODEC_CHROMA_422:
		/* Half the horizontal chroma rate, every line kept. */
		out->width[1] = out->width[2] = (int)config->width / 2;
		out->height[1] = out->height[2] = (int)config->height;
		break;
	default: /* 4:4:4 */
		out->width[1] = out->width[2] = (int)config->width;
		out->height[1] = out->height[2] = (int)config->height;
		break;
	}

	out->bytes_per_sample = llp_depth_bits(config->depth) > 8 ? 2 : 1;
}

pyrowave_chroma_subsampling llp_pw_chroma(uint32_t chroma)
{
	return chroma == LUNALUX_CODEC_CHROMA_420 ? PYROWAVE_CHROMA_SUBSAMPLING_420
	                                          : PYROWAVE_CHROMA_SUBSAMPLING_444;
}

size_t llp_target_bytes(const lunalux_codec_config *config)
{
	/* bpp is against the luma raster, x1000, and PyroWave's rate control
	 * wants bytes. 64-bit throughout: 16384x16384 at 20 bpp overflows 32.
	 *
	 * Zero asks for the codec's own default, which the ABI says explicitly.
	 * C-01's working figure for camera content is 4 bpp. */
	uint32_t bpp_x1000 = config->bpp_x1000 ? config->bpp_x1000 : 4000u;
	uint64_t pixels = (uint64_t)config->width * (uint64_t)config->height;
	uint64_t bits = pixels * (uint64_t)bpp_x1000 / 1000u;
	size_t bytes = (size_t)(bits / 8u);
	return bytes ? bytes : 1;
}

size_t llp_packet_boundary(const lunalux_codec_config *config)
{
	/* Ruling 4: the host passes the session's payload boundary, which is the
	 * same number its packetizer uses. C-01 measured 1200 against 8000 as
	 * the difference between 51 oversized packets per frame and none, and
	 * that is a property of the path's MTU, not of this codec -- which is
	 * why it took a config field rather than the environment variable C-03
	 * had to use while the ABI had nowhere to carry it.
	 *
	 * The floor is a sanity check on the host, not a preference: PyroWave's
	 * own sequence header is 8 bytes and a boundary below that could not
	 * hold one. Zero means "your default", and C-01's 1200 is it. */
	if (config->packet_boundary == 0)
		return 1200;
	if (config->packet_boundary < 64)
		return 64;
	if (config->packet_boundary > (1u << 20))
		return 1u << 20;
	return (size_t)config->packet_boundary;
}
