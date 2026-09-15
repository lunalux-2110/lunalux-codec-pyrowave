/* Shared internals of the PyroWave plugin.
 *
 * NOTHING HERE IS EXPORTED. Ruling 2 (`codec-plugin.md`) makes the dylib's
 * whole exported surface one symbol — `lunalux_codec_describe_v1` — and
 * everything else reaches the host as a function pointer in the
 * `lunalux_codec_v1` struct that symbol returns. C-03 exported twelve
 * ABI-named symbols; they are all `llp_`-prefixed and hidden now, which is
 * why `scripts/build.sh` asserts **one** symbol rather than twelve.
 *
 * The `llp_` names are deliberately not the ABI's names. A file-scope
 * `static` cannot be used, because these live in different translation
 * units from the vtable that points at them; hidden visibility is what
 * makes them unexported. Renaming them as well means a mistake — a lost
 * visibility attribute, a linker script that stops working — shows up as a
 * symbol called `llp_encode_begin`, which is obviously ours and obviously
 * wrong, rather than as a plausible-looking `lunalux_codec_encode_begin`
 * that a host might actually bind to.
 */

#ifndef LUNALUX_PYROWAVE_INTERNAL_H
#define LUNALUX_PYROWAVE_INTERNAL_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lunalux_codec.h"
#include "pyrowave_metal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --- the live-handle registry (src/handles.c) --------------------------
 *
 * ADR 0015's budget line is "a plugin must not crash the engine", and rule 3
 * spells the v1 containment as per-call argument checks and a double-destroy
 * that is a no-op. A magic word inside the allocation cannot deliver that:
 * checking it after the free is a read of freed memory, which is the bug it
 * was meant to catch. So every instance this plugin hands out is recorded in
 * a small table, and every call looks its handle up before dereferencing it.
 * A handle that is not in the table is refused by name. The table holds a
 * handful of entries and the lookup is a linear scan of pointers, which is
 * tens of nanoseconds against an encode measured in milliseconds. */

typedef enum llp_kind
{
	LLP_KIND_ENCODER = 1,
	LLP_KIND_DECODER = 2
} llp_kind;

bool llp_handle_register(void *handle, llp_kind kind);
bool llp_handle_valid(const void *handle, llp_kind kind);
/* True if it was live and is now forgotten; false if it was never ours. */
bool llp_handle_unregister(void *handle, llp_kind kind);

/* --- the shared PyroWave device (src/device.m) -------------------------
 *
 * Creating it compiles the pipelines, so it is expensive and shared. It is
 * reference counted by live instances and torn down with the last one. */

typedef struct llp_device
{
	pyrowave_device pw;
	void *mtl;            /* id<MTLDevice>, unretained here; the box holds it */
	void *queue;          /* id<MTLCommandQueue> */
} llp_device;

/* NULL on failure, with `why` (256 bytes) filled in. */
llp_device *llp_device_acquire(char *why, size_t why_size);
void llp_device_release(llp_device *device);

/* --- errors (src/errors.c) --------------------------------------------- */

#define LLP_ERR_SIZE 256

void llp_set_error(char *slot, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* The one slot behind the vtable's `create_error`. A failed create has no
 * instance to hang an error off, so both creates write here (ruling 6). */
char *llp_create_error_slot(void);
/* Maps a pyrowave_result onto ours and records the backend's own words. */
int32_t llp_from_pyrowave(char *slot, const char *what, pyrowave_result r);

/* --- config validation (src/config.c) ---------------------------------- */

/* Plane geometry. Used for two different things and they are not the same:
 * the geometry of the frames the host hands over, and the geometry PyroWave
 * is configured for. When a 4:2:2 frame feeds a 4:4:4 codec those differ in
 * the chroma widths, which is exactly what the conversion bridges. */
typedef struct llp_geometry
{
	int width[3];
	int height[3];
	int bytes_per_sample;
} llp_geometry;

int32_t llp_validate_config(const lunalux_codec_config *config, char *why, size_t why_size);

/* The geometry of a frame in `chroma` at this config's extent and depth. */
void llp_geometry_of(const lunalux_codec_config *config, uint32_t chroma, llp_geometry *out);

pyrowave_chroma_subsampling llp_pw_chroma(uint32_t chroma);

/* A chroma value's name, for error messages: "4:2:2" and so on. */
const char *llp_chroma_name(uint32_t chroma);

/* Whether a frame in `frame_chroma` can feed a codec configured
 * `config_chroma`, and if not, why not — written into `why`.
 *
 * Ruling 1 in one place: the only crossing this plugin implements is
 * **4:2:2 frames into a 4:4:4 codec**, which is the conversion C-01 proved
 * exactly invertible. Everything else must match. */
bool llp_chroma_compatible(uint32_t config_chroma, uint32_t frame_chroma,
                           char *why, size_t why_size);

/* The rate-control ceiling in bytes for one frame of this config. */
size_t llp_target_bytes(const lunalux_codec_config *config);

/* The packet boundary to ask PyroWave for.
 *
 * Ruling 4 put this in the config, so it comes from the host now — it is a
 * property of the path (MTU, TR-06 jumbo), which the codec cannot know.
 * Zero means "the codec's own default", and C-01's 1200 is that default. */
size_t llp_packet_boundary(const lunalux_codec_config *config);

/* --- chroma (src/chroma422.c) ------------------------------------------
 *
 * Live since C-04: ruling 1 gave the ABI a 4:2:2 value, so a host can name
 * a 4:2:2 frame and this is what converts it. ST 2110-20's 4:2:2 is
 * left-sited, so copying the even columns and interpolating the odd ones —
 * then taking the even columns back — returns every original sample
 * unchanged. C-01 measured infinite PSNR both ways. */

void llp_chroma_upsample_h2(void *dst, size_t dst_stride, const void *src, size_t src_stride,
                            int chroma_width_422, int height, int bytes_per_sample);
void llp_chroma_downsample_h2(void *dst, size_t dst_stride, const void *src, size_t src_stride,
                              int chroma_width_422, int height, int bytes_per_sample);

/* --- the instances (src/encoder.m, src/decoder.m) ----------------------
 *
 * These are the vtable's targets. Hidden, per ruling 2; `src/describe.c`
 * is the only file that names them, and it is the only file with an
 * exported symbol in it. */

lunalux_codec_encoder llp_encoder_create(const lunalux_codec_config *config);
void llp_encoder_destroy(lunalux_codec_encoder encoder);
int32_t llp_encode_begin(lunalux_codec_encoder encoder, const lunalux_codec_frame *frame);
int32_t llp_encode_take(lunalux_codec_encoder encoder, uint32_t index, uint8_t *buf, size_t cap);
const char *llp_encoder_last_error(lunalux_codec_encoder encoder);

lunalux_codec_decoder llp_decoder_create(const lunalux_codec_config *config);
void llp_decoder_destroy(lunalux_codec_decoder decoder);
int32_t llp_decode_packet(lunalux_codec_decoder decoder, const uint8_t *buf, size_t len);
int32_t llp_decode_finish(lunalux_codec_decoder decoder, lunalux_codec_frame *frame_out);
const char *llp_decoder_last_error(lunalux_codec_decoder decoder);

const char *llp_create_error(void);

#ifdef __cplusplus
}
#endif

#endif
