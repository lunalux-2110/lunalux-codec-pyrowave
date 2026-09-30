/* The encode's GPU time per stage, behind `LUNALUX_CODEC_TIMING=1` (C-12).
 *
 * MV-19 priced the 4K encode's stages with a throwaway plugin build; this is
 * that measurement made repeatable. With the variable set, every frame's GPU
 * times are summed and once a second one line goes to stderr:
 *
 *   lunalux-codec-pyrowave: encode 3840x2160 60 frames, GPU ms/frame: wavelet
 *   3.60 quant 3.80 analyse 1.20 resolve 0.02 pack 1.20 = 9.82 stages,
 *   10.40 command buffer (worst 12.10)
 *
 * **stderr, and only when asked.** A plugin loaded into someone else's
 * process may not narrate their stderr, which is why this is off unless the
 * host's environment turns it on; when it is on, stderr is where the host's
 * own log already is (the wall's `wall.txt`), so the lines land beside the
 * figures they explain. The ABI has no field for a GPU time and
 * `codec-plugin.md` is STABLE, so this is not a product figure.
 *
 * The stage split is the backend's to provide. The Metal port times each
 * stage as its own pass (`encode-stage-timing.patch`), because Apple GPUs
 * sample time only at pass boundaries. Vulkan writes a timestamp between any
 * two commands, so its backend reads the ones upstream already records in
 * the one command buffer (`src/vulkan/encode.c`, C-13). A backend that
 * cannot says so once and reports the command buffer alone, or nothing.
 *
 * `LUNALUX_CODEC_TIMING=total` reports the command buffer alone and leaves
 * the encode exactly as it runs in the product -- one pass, no timestamps.
 * Splitting the stages costs a few pass transitions a frame; the difference
 * between the two modes' command buffer figures is that cost.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "internal.h"

static uint64_t monotonic_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

void llp_timing_init(lunalux_codec_encoder enc)
{
	memset(&enc->timing, 0, sizeof(enc->timing));

	const char *env = getenv("LUNALUX_CODEC_TIMING");
	if (!env)
		return;
	const bool total_only = strcmp(env, "total") == 0;
	if (!total_only && strcmp(env, "1") != 0)
		return;

	enc->timing.on = true;
	enc->timing.window_start_ns = monotonic_ns();
	if (!total_only && !llp_backend_encode_timing_enable(enc))
		fprintf(stderr, "lunalux-codec-pyrowave: encode %ux%u: this backend cannot time "
		                "stages; reporting the command buffer only\n",
		        enc->config.width, enc->config.height);
}

static void flush(lunalux_codec_encoder enc, uint64_t now)
{
	llp_enc_timing *t = &enc->timing;
	if (t->frames)
	{
		const double n = (double)t->frames;
		char stages[160] = "";
		if (t->staged)
		{
			const double s = (double)t->staged;
			const double total = t->stage_sum[0] + t->stage_sum[1] + t->stage_sum[2] +
			                     t->stage_sum[3] + t->stage_sum[4];
			snprintf(stages, sizeof(stages),
			         "wavelet %.2f quant %.2f analyse %.2f resolve %.2f pack %.2f = %.2f stages, ",
			         t->stage_sum[0] / s, t->stage_sum[1] / s, t->stage_sum[2] / s,
			         t->stage_sum[3] / s, t->stage_sum[4] / s, total / s);
		}
		fprintf(stderr, "lunalux-codec-pyrowave: encode %ux%u %u frames, GPU ms/frame: "
		                "%s%.2f command buffer (worst %.2f)\n",
		        enc->config.width, enc->config.height, t->frames, stages,
		        t->command_buffer_sum / n, t->command_buffer_worst);
	}

	t->window_start_ns = now;
	t->frames = 0;
	t->staged = 0;
	memset(t->stage_sum, 0, sizeof(t->stage_sum));
	t->command_buffer_sum = 0.0;
	t->command_buffer_worst = 0.0;
}

void llp_timing_note_frame(lunalux_codec_encoder enc)
{
	llp_enc_timing *t = &enc->timing;
	if (!t->on)
		return;

	llp_encode_times times;
	if (llp_backend_encode_times(enc, &times))
	{
		t->frames++;
		t->command_buffer_sum += times.command_buffer_ms;
		if (times.command_buffer_ms > t->command_buffer_worst)
			t->command_buffer_worst = times.command_buffer_ms;
		if (times.stages_valid)
		{
			t->staged++;
			t->stage_sum[0] += times.wavelet_ms;
			t->stage_sum[1] += times.quant_ms;
			t->stage_sum[2] += times.analyze_ms;
			t->stage_sum[3] += times.resolve_ms;
			t->stage_sum[4] += times.pack_ms;
		}
	}

	const uint64_t now = monotonic_ns();
	if (now - t->window_start_ns >= 1000000000u)
		flush(enc, now);
}

/* The last partial second, so a short run still says something. */
void llp_timing_finish(lunalux_codec_encoder enc)
{
	if (enc->timing.on)
		flush(enc, monotonic_ns());
}
