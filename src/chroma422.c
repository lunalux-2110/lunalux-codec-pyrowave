/* The exactly-invertible 4:2:2 <-> 4:4:4 conversion.
 *
 * ST 2110-20's 4:2:2 is left-sited: chroma sample n sits on luma column 2n.
 * Upsampling by copying the even columns and interpolating the odd ones, then
 * taking the even columns back, therefore returns every original sample
 * unchanged — C-01 measured infinite PSNR and zero error on all six of its
 * contents with the codec switched off. That exactness is what makes 4:4:4
 * the honest carriage for a 4:2:2 wire format (ADR 0026 section 4), and it is
 * why 4:2:0 is not: 4:2:0 throws vertical chroma away for good.
 *
 * NOT REACHABLE ACROSS THE ABI TODAY. The DRAFT's chroma enum has no 4:2:2
 * value, so the host cannot hand this plugin a 4:2:2 frame to convert. The
 * code and its tests are here because C-03's brief puts the conversion inside
 * the plugin and because the moment the contract names 4:2:2 this is what it
 * will call; adding the enumerator is the architect's to do, not a session's
 * to invent. See the ABI-GAP note on lunalux_codec_chroma.
 */

#include <string.h>

#include "internal.h"

/* One row, 8- and 16-bit. The interpolation is the average of the two
 * neighbouring chroma samples, rounded half up; the last odd column has no
 * right neighbour and replicates. Rounding does not affect invertibility --
 * only the even columns are ever read back -- but rounding half up is what
 * C-01's harness did, so the pixels match its numbers. */
#define LLP_UPSAMPLE_ROW(type)                                                        \
	do {                                                                              \
		const type *s = (const type *)src_row;                                        \
		type *d = (type *)dst_row;                                                    \
		for (int x = 0; x < chroma_width_422; x++)                                    \
		{                                                                             \
			const type a = s[x];                                                      \
			const type b = (x + 1 < chroma_width_422) ? s[x + 1] : a;                 \
			d[2 * x] = a;                                                             \
			d[2 * x + 1] = (type)(((unsigned)a + (unsigned)b + 1u) >> 1);              \
		}                                                                             \
	} while (0)

void llp_chroma_upsample_h2(void *dst, size_t dst_stride, const void *src, size_t src_stride,
                            int chroma_width_422, int height, int bytes_per_sample)
{
	for (int y = 0; y < height; y++)
	{
		const unsigned char *src_row = (const unsigned char *)src + (size_t)y * src_stride;
		unsigned char *dst_row = (unsigned char *)dst + (size_t)y * dst_stride;

		if (bytes_per_sample == 2)
			LLP_UPSAMPLE_ROW(uint16_t);
		else
			LLP_UPSAMPLE_ROW(uint8_t);
	}
}

#define LLP_DOWNSAMPLE_ROW(type)                                                      \
	do {                                                                              \
		const type *s = (const type *)src_row;                                        \
		type *d = (type *)dst_row;                                                    \
		for (int x = 0; x < chroma_width_422; x++)                                    \
			d[x] = s[2 * x];                                                          \
	} while (0)

void llp_chroma_downsample_h2(void *dst, size_t dst_stride, const void *src, size_t src_stride,
                              int chroma_width_422, int height, int bytes_per_sample)
{
	for (int y = 0; y < height; y++)
	{
		const unsigned char *src_row = (const unsigned char *)src + (size_t)y * src_stride;
		unsigned char *dst_row = (unsigned char *)dst + (size_t)y * dst_stride;

		if (bytes_per_sample == 2)
			LLP_DOWNSAMPLE_ROW(uint16_t);
		else
			LLP_DOWNSAMPLE_ROW(uint8_t);
	}
}
