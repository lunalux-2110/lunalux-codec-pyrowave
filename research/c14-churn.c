/* C-14's reproducer: the Vulkan plugin cannot rebuild its shared device more
 * than 17 times in one process.
 *
 * Each pass creates one encoder and destroys it. With no other instance open,
 * that is the device's only one, so `llp_device_release` tears the PyroWave
 * device down and the next create builds a new one. On the-brain (RTX A6000,
 * driver 595.84) the 18th `encoder_create` fails, "pyrowave_encoder_create:
 * generic error (-1)", with or without an encode in between, on the C-14
 * branch and on the installed `main`. With a decoder held open the whole
 * time (HOLD=1), the device lives and 40 passes succeed. Diagnosed and fixed
 * by C-16 (the NVIDIA driver cannot be loaded a 19th time into one process;
 * the device now lives as long as the process): research/c16-device-churn.md.
 *
 *   cc -O1 -I include -o churn research/c14-churn.c -ldl
 *   ./churn build/lunalux-codec-pyrowave.so 1        # fails at 18
 *   HOLD=1 ./churn build/lunalux-codec-pyrowave.so 1 # 40 pass
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lunalux_codec.h"
int main(int argc, char **argv) {
	int encode = argc > 2 && atoi(argv[2]);
	void *h = dlopen(argv[1], RTLD_NOW);
	const lunalux_codec_v1 *(*d)(void) = (const lunalux_codec_v1 *(*)(void))dlsym(h, "lunalux_codec_describe_v1");
	const lunalux_codec_v1 *v = d();
	lunalux_codec_config c = { .width = 1920, .height = 1080, .chroma = LUNALUX_CODEC_CHROMA_444,
		.depth = LUNALUX_CODEC_DEPTH_10, .bpp_x1000 = 4000, .frame_rate_num = 60, .frame_rate_den = 1, .packet_boundary = 1200 };
	if (getenv("HOLD")) { lunalux_codec_decoder hold = v->decoder_create(&c); printf("holding a decoder: %s\n", hold ? "yes" : "no"); }
	size_t n = 1920 * 1080;
	uint16_t *p = calloc(n * 3, 2);
	for (int i = 0; i < 40; i++) {
		lunalux_codec_encoder e = v->encoder_create(&c);
		if (!e) { printf("encoder %d: create failed: %s\n", i + 1, v->create_error()); return 1; }
		if (encode) {
			lunalux_codec_frame f; memset(&f, 0, sizeof f);
			f.kind = LUNALUX_CODEC_FRAME_HOST_PLANES; f.width = 1920; f.height = 1080; f.chroma = c.chroma; f.depth = c.depth; f.plane_count = 3;
			for (int k = 0; k < 3; k++) { f.planes[k] = (uint8_t *)(p + k * n); f.strides[k] = 3840; }
			int32_t r = v->encode_begin(e, &f);
			if (r < 0) { printf("encoder %d: encode_begin %d: %s\n", i + 1, r, v->encoder_last_error(e)); return 1; }
		}
		v->encoder_destroy(e);
	}
	printf("40 encoders created and destroyed (encode=%d)\n", encode);
	return 0;
}
