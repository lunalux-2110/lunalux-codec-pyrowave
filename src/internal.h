/* Shared internals of the PyroWave plugin. Nothing here is exported. */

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

/* The one slot behind `lunalux_codec_create_error()`. A failed create has no
 * instance to hang an error off, so both creates write here. */
char *llp_create_error_slot(void);
/* Maps a pyrowave_result onto ours and records the backend's own words. */
lunalux_codec_result llp_from_pyrowave(char *slot, const char *what, pyrowave_result r);

/* --- config validation (src/config.c) ---------------------------------- */

/* Plane geometry implied by a validated config. */
typedef struct llp_geometry
{
	int width[3];
	int height[3];
	int bytes_per_sample;
} llp_geometry;

lunalux_codec_result llp_validate_config(const lunalux_codec_config *config,
                                         char *why, size_t why_size);
void llp_geometry_of(const lunalux_codec_config *config, llp_geometry *out);
pyrowave_chroma_subsampling llp_pw_chroma(lunalux_codec_chroma chroma);

/* The rate-control ceiling in bytes for one frame of this config. */
size_t llp_target_bytes(const lunalux_codec_config *config);

/* How big a packet this plugin asks PyroWave for. See src/config.c — this is
 * a default with an environment override, because the ABI has nowhere to
 * carry it yet. */
size_t llp_packet_boundary(void);

/* --- chroma (src/chroma422.c) ------------------------------------------
 * Present, tested, and not yet reachable across the ABI: see the ABI-GAP note
 * on lunalux_codec_chroma. */

void llp_chroma_upsample_h2(void *dst, size_t dst_stride, const void *src, size_t src_stride,
                            int chroma_width_422, int height, int bytes_per_sample);
void llp_chroma_downsample_h2(void *dst, size_t dst_stride, const void *src, size_t src_stride,
                              int chroma_width_422, int height, int bytes_per_sample);

#ifdef __cplusplus
}
#endif

#endif
