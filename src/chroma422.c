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
 * LIVE SINCE C-04. C-03 wrote and tested this and could not reach it: the
 * DRAFT's chroma enum had no 4:2:2 value, so a host had no way to *name* a
 * 4:2:2 frame and therefore no way to ask for the conversion. Ruling 1 added
 * `LUNALUX_CODEC_CHROMA_422` and settled that `frame.chroma` means what the
 * bytes are, which is the enumerator this was waiting for. `src/encoder.c`
 * calls the upsample when a 4:2:2 frame feeds a 4:4:4 codec, and
 * each backend's decode calls the downsample on the way back out.
 *
 * The planes are planar: Y at full width, Cb and Cr at half width and full
 * height, one sample per component per position (8-bit) or one full-range
 * 16-bit unit (10-bit, ruling 3). A bit-packed wire format is not this, and
 * is not something a codec plugin unpacks — see the header's note on
 * ruling 3.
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
