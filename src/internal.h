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
#include "backend.h"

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

/* --- the shared PyroWave device (the backend's own device.c/.m) --------
 *
 * Creating it compiles the pipelines, so it is expensive and shared. It is
 * reference counted by live instances and torn down with the last one.
 *
 * Opaque here: what a device *is* differs between the backends (the Metal
 * one carries an `id<MTLDevice>` and a command queue beside PyroWave's
 * handle; the Vulkan one is PyroWave's handle and nothing else), and the
 * platform-independent half needs exactly one thing out of it -- the handle
 * to hand to `pyrowave_encoder_create`. */

typedef struct llp_device llp_device;

/* NULL on failure, with `why` (256 bytes) filled in. */
llp_device *llp_device_acquire(char *why, size_t why_size);
void llp_device_release(llp_device *device);
pyrowave_device llp_device_pw(const llp_device *device);

/* **One thread at a time on the shared device** (LX-10).
 *
 * Every instance in the process shares one device, and on Vulkan that is
 * upstream's default device: a Granite device built with one thread index,
 * so every thread that records a command buffer, creates or frees an image,
 * or submits, does it through the same command pool and the same deferred-
 * deletion lists. Upstream says its entry points "are not thread safe.
 * Application must ensure synchronization" -- and the ABI promises the host
 * that two instances may be driven from two threads at once (the host's own
 * lock covers create and destroy only). The-brain crashed the heap on the
 * first frames of a wall receiving four 4K PyroWave streams (glibc "double
 * free or corruption", SIGSEGV), and on two once the engine gave each
 * decoder a thread of its own.
 *
 * So everything that touches the device holds this, and the one thing that
 * waits long without touching it -- a decode's CPU wait on its own release
 * timeline -- does not, so many decoders' GPU work still overlaps. Recursive,
 * so an entry point that takes it may call another that does. On Metal it
 * does nothing: a Metal device and its queues are thread safe. */
void llp_device_use_begin(void);
void llp_device_use_end(void);

/* --- errors (src/errors.c, and each backend's own) --------------------- */

#define LLP_ERR_SIZE 256

void llp_set_error(char *slot, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* The one slot behind the vtable's `create_error`. A failed create has no
 * instance to hang an error off, so both creates write here (ruling 6). */
char *llp_create_error_slot(void);
/* Maps a pyrowave_result onto ours and records the backend's own words.
 * Backend-local: the two implementations' result enumerations agree on 0 and
 * -1..-4 and diverge after that, and the words come from each one's own
 * spelling of them. */
int32_t llp_from_pyrowave(char *slot, const char *what, pyrowave_result r);

/* What a failed `pyrowave_decoder_push_packet` means.
 *
 * Its own call, because the answer is not `llp_from_pyrowave`'s. A packet
 * that did not parse is `LUNALUX_CODEC_ERR_CORRUPT_PACKET` -- a counter for
 * the host and normal input on a lossy path -- and the two backends do not
 * spell that the same way underneath: the Metal port returns a dedicated
 * `PYROWAVE_ERROR_CORRUPT_BITSTREAM`, and the Vulkan C API returns a bare
 * `PYROWAVE_ERROR_INVALID_ARGUMENT` that would otherwise map to
 * ERR_UNSUPPORTED and make loss look like misconfiguration. */
int32_t llp_push_packet_result(char *slot, pyrowave_result r);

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
/* The encoder's extra limit: what its rate control can address (C-14). */
int32_t llp_validate_encoder_extent(const lunalux_codec_config *config, char *why,
                                    size_t why_size);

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

/* --- the decoder instance, and the backend's half of it ----------------
 *
 * The struct is here rather than in `src/decoder.c` because the decode
 * itself is the one thing in this plugin that is genuinely two different
 * programs: Metal writes into `MTLTexture`s (the host's IOSurfaces when it
 * brought some, staging textures otherwise) and reads them back, and Vulkan
 * goes through PyroWave's own CPU-buffer entry point. Everything around it
 * -- what is valid, what a missing packet means, what a 4:2:2 `frame_out`
 * costs -- is shared, and shared means one copy.
 *
 * `backend` is whatever state that half needs, allocated lazily by the
 * backend and released through `llp_backend_decoder_teardown`. The
 * platform-independent half never looks inside it. */

typedef struct llp_dec_backend llp_dec_backend;

struct lunalux_codec_decoder_opaque
{
	lunalux_codec_config config;
	/* The geometry PyroWave is configured for -- `config.chroma`'s. */
	llp_geometry geometry;
	llp_device *device;
	pyrowave_decoder pw;

	/* Planar scratch for a frame_out whose chroma is not the codec's -- a
	 * 4:4:4 decode being written into a 4:2:2 frame (ruling 1). */
	void *convert[3];
	size_t convert_bytes[3];

	llp_dec_backend *backend;

	size_t packets_pushed;
	char error[LLP_ERR_SIZE];
};

/* Ensure `dec->convert[i]` holds at least `bytes`. Shared because both
 * backends land the codec's own geometry in it before downsampling. */
bool llp_dec_ensure_convert(lunalux_codec_decoder dec, int i, size_t bytes);

/* The documented fill for a frame nothing arrived for: zeros, everywhere.
 * Reached both before a decode is attempted and after one failed, which is
 * why a backend can call it too. */
void llp_dec_write_zero_frame(lunalux_codec_decoder dec, const lunalux_codec_frame *frame);

/* Run one decode into `frame_out`, which has already been validated.
 * `to_surface` is only ever true where `LLP_HAVE_SURFACES` is 1. */
int32_t llp_backend_decode(lunalux_codec_decoder dec, const lunalux_codec_frame *frame_out,
                           bool to_surface);

/* Release whatever `dec->backend` holds. Must tolerate never having been
 * used: a decoder that was created and destroyed without decoding anything
 * has no backend state at all. */
void llp_backend_decoder_teardown(lunalux_codec_decoder dec);

#if LLP_HAVE_SURFACES
/* The documented zero fill, into platform surfaces rather than host planes.
 *
 * It takes the decoder because the two platforms reach it differently: Metal
 * writes zeros into the IOSurfaces directly, and the Vulkan backend has no
 * command buffer of its own to clear an imported image with, so it decodes an
 * empty frame -- which is the same answer, since PyroWave treats every
 * coefficient it did not receive as zero. */
void llp_backend_zero_surfaces(lunalux_codec_decoder dec, const lunalux_codec_frame *frame);
#endif

/* --- the encoder instance ----------------------------------------------
 *
 * Here rather than in `src/encoder.c` for the same reason the decoder's
 * struct is: since ruling 10 gave Linux a GPU-resident frame kind of its own,
 * submitting one is genuinely two different programs, and the backend half
 * has to be able to see the instance. Everything around it -- validation, the
 * 4:2:2 crossing, the packet buffer, the two-call split -- is shared.
 *
 * `backend` is whatever that half needs (the Vulkan side keeps its dma-buf
 * import cache there); the platform-independent half never looks inside it. */

typedef struct llp_enc_backend llp_enc_backend;

/* --- encode timing (src/timing.c) --------------------------------------
 *
 * `LUNALUX_CODEC_TIMING=1` in the host's environment: the encode's GPU time
 * per stage, averaged and written to stderr once a second (`=total`: the
 * command buffer alone, with the encode left as one pass). Off unless asked
 * for -- a plugin may not narrate someone else's stderr uninvited -- and a
 * measuring mode rather than a product figure: the ABI has no field for it
 * (`codec-plugin.md` is STABLE), so the host's own log carries the lines. */

typedef struct llp_encode_times
{
	double wavelet_ms, quant_ms, analyze_ms, resolve_ms, pack_ms;
	double command_buffer_ms;
	bool stages_valid;
} llp_encode_times;

typedef struct llp_enc_timing
{
	bool on;
	uint64_t window_start_ns;
	unsigned frames;        /* frames with a command buffer time */
	unsigned staged;        /* of those, frames with stage times */
	double stage_sum[5];
	double command_buffer_sum;
	double command_buffer_worst;
} llp_enc_timing;

struct lunalux_codec_encoder_opaque
{
	lunalux_codec_config config;
	/* The geometry PyroWave is configured for -- `config.chroma`'s. */
	llp_geometry geometry;
	llp_device *device;
	pyrowave_encoder pw;

	/* Planar scratch for a frame whose chroma is not the codec's, and the
	 * chroma it was allocated for. Only a 4:2:2 frame into a 4:4:4 codec
	 * needs it (ruling 1), and only on the host-planes path, so a session
	 * that never converts never allocates this. */
	void *convert[3];
	size_t convert_bytes[3];

	size_t packet_boundary;
	size_t target_bytes;

	/* One frame's packets live here between begin and take. */
	void *bitstream;
	size_t bitstream_capacity;
	pyrowave_packet *packets;
	size_t packets_capacity;
	size_t packet_count;
	bool have_frame;

	llp_enc_backend *backend;
	llp_enc_timing timing;

	char error[LLP_ERR_SIZE];
};

/* Release whatever `enc->backend` holds. Must tolerate never having been
 * used: an encoder that only ever saw host planes has no backend state. */
void llp_backend_encoder_teardown(lunalux_codec_encoder enc);

/* Wait for the frame `encode_begin` just submitted to finish on the GPU, and
 * nothing more. `src/encoder.c` calls it with the device lock released
 * (`llp_device_use_end`), so that other instances' submissions do not queue
 * behind this encode's GPU time (LX-10's finding 2, C-13). Must touch only
 * this encoder's own state. */
int32_t llp_backend_encode_wait(lunalux_codec_encoder enc);

/* Turn the backend's per-stage timing on; false if it cannot time stages
 * (the command buffer total may still be reported). */
bool llp_backend_encode_timing_enable(lunalux_codec_encoder enc);
/* The last landed frame's times; false if there are none at all. */
bool llp_backend_encode_times(lunalux_codec_encoder enc, llp_encode_times *out);

/* src/timing.c: read the switch at create, note each landed frame. */
void llp_timing_init(lunalux_codec_encoder enc);
void llp_timing_note_frame(lunalux_codec_encoder enc);
void llp_timing_finish(lunalux_codec_encoder enc);

#if LLP_HAVE_DMABUF
/* Encode one dma-buf frame (ruling 10). `src/encoder.c` has already checked
 * the extent, the depth and that no chroma crossing is being asked for; what
 * is left is importing the planes and handing them to PyroWave's GPU entry
 * point. */
int32_t llp_backend_encode_dmabuf(lunalux_codec_encoder enc, const lunalux_codec_frame *frame);
#endif

/* --- the instances (src/encoder.c, src/decoder.c) ----------------------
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
