/* The one claim ADR 0026 section 4 rests on: ST 2110-20's left-sited 4:2:2
 * up- and down-converts to 4:4:4 *exactly*, so carrying a 4:2:2 wire format
 * through a 4:4:4 codec costs bits and not one code of fidelity.
 *
 * C-01 measured this end to end (infinite PSNR, zero error, six contents,
 * codec switched off). This test proves the property of the code that will do
 * it inside the plugin, on the awkward inputs a measurement run does not
 * produce: the extremes, the last column, odd heights, both depths.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"

static int failures;

static void check(int ok, const char *what)
{
	if (ok)
		printf("  ok    %s\n", what);
	else
	{
		printf("  FAIL  %s\n", what);
		failures++;
	}
}

/* Round-trip a chroma plane of `chroma_width` x `height` and report whether
 * every sample came back unchanged. */
static int exact_roundtrip(int chroma_width, int height, int bytes_per_sample,
                           unsigned (*value)(int x, int y))
{
	const size_t src_stride = (size_t)chroma_width * (size_t)bytes_per_sample;
	const size_t wide_stride = (size_t)chroma_width * 2u * (size_t)bytes_per_sample;

	unsigned char *src = calloc(1, src_stride * (size_t)height);
	unsigned char *wide = calloc(1, wide_stride * (size_t)height);
	unsigned char *back = calloc(1, src_stride * (size_t)height);
	if (!src || !wide || !back)
	{
		free(src); free(wide); free(back);
		return 0;
	}

	for (int y = 0; y < height; y++)
	{
		for (int x = 0; x < chroma_width; x++)
		{
			const unsigned v = value(x, y);
			if (bytes_per_sample == 2)
				((uint16_t *)(src + (size_t)y * src_stride))[x] = (uint16_t)v;
			else
				src[(size_t)y * src_stride + (size_t)x] = (unsigned char)v;
		}
	}

	llp_chroma_upsample_h2(wide, wide_stride, src, src_stride, chroma_width, height,
	                       bytes_per_sample);
	llp_chroma_downsample_h2(back, src_stride, wide, wide_stride, chroma_width, height,
	                         bytes_per_sample);

	const int same = memcmp(src, back, src_stride * (size_t)height) == 0;

	free(src); free(wide); free(back);
	return same;
}

static unsigned ramp(int x, int y) { return (unsigned)((x * 7 + y * 13) & 0x3ff); }
static unsigned extremes(int x, int y) { return ((x + y) & 1) ? 0x3ffu : 0u; }
static unsigned flat(int x, int y) { (void)x; (void)y; return 512u; }
static unsigned byte_ramp(int x, int y) { return (unsigned)((x * 3 + y * 5) & 0xff); }

int main(void)
{
	printf("chroma 4:2:2 <-> 4:4:4\n");

	check(exact_roundtrip(960, 540, 2, ramp), "10-bit ramp survives 960x540 exactly");
	check(exact_roundtrip(960, 540, 2, extremes),
	      "10-bit alternating 0/1023 survives exactly (the worst case for the interpolator)");
	check(exact_roundtrip(960, 540, 2, flat), "10-bit flat field survives exactly");
	check(exact_roundtrip(640, 361, 2, ramp), "an odd height is not a special case");
	check(exact_roundtrip(1, 8, 2, ramp), "a one-sample-wide plane survives (no right neighbour)");
	check(exact_roundtrip(960, 540, 1, byte_ramp), "8-bit survives exactly too");

	/* The interpolation itself: even columns are copies, odd columns are the
	 * average of their neighbours, and the last odd column replicates because
	 * there is nothing to its right. Getting this wrong still round-trips --
	 * only the even columns are read back -- so it is checked directly. */
	{
		const uint16_t src[4] = { 100, 200, 300, 400 };
		uint16_t wide[8] = { 0 };
		llp_chroma_upsample_h2(wide, sizeof(wide), src, sizeof(src), 4, 1, 2);

		check(wide[0] == 100 && wide[2] == 200 && wide[4] == 300 && wide[6] == 400,
		      "even columns are the original samples, untouched");
		check(wide[1] == 150 && wide[3] == 250 && wide[5] == 350,
		      "odd columns are the average of their neighbours");
		check(wide[7] == 400, "the last odd column replicates rather than reading past the row");
	}

	if (failures)
	{
		printf("%d check(s) failed\n", failures);
		return 1;
	}
	printf("ok\n");
	return 0;
}
