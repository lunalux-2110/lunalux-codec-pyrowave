/* How the Metal port's result codes land on this ABI's.
 *
 * Backend-local since C-10: the two PyroWave C APIs agree on SUCCESS and on
 * -1..-4 and then diverge -- the Metal port has
 * `PYROWAVE_ERROR_CORRUPT_BITSTREAM` and `UNSUPPORTED_DEVICE`, the Vulkan one
 * has `NO_VULKAN` and the external-handle codes -- so the mapping cannot be
 * one switch over one enumeration. This file is the Darwin half and is
 * exactly what `src/errors.c` carried before the split.
 */

#include "internal.h"

int32_t llp_from_pyrowave(char *slot, const char *what, pyrowave_result r)
{
	if (r == PYROWAVE_SUCCESS)
		return LUNALUX_CODEC_OK;

	llp_set_error(slot, "%s: %s (%d)", what, pyrowave_result_to_string(r), (int)r);

	switch (r)
	{
	case PYROWAVE_ERROR_INVALID_ARGUMENT:
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	case PYROWAVE_ERROR_OUT_OF_HOST_MEMORY:
	case PYROWAVE_ERROR_OUT_OF_DEVICE_MEMORY:
		return LUNALUX_CODEC_ERR_NO_MEMORY;
	case PYROWAVE_ERROR_CORRUPT_BITSTREAM:
		return LUNALUX_CODEC_ERR_CORRUPT_PACKET;
	default:
		return LUNALUX_CODEC_ERR_BACKEND;
	}
}

int32_t llp_push_packet_result(char *slot, pyrowave_result r)
{
	/* The Metal port has a code for it, so this is the general mapping and
	 * nothing more. */
	return llp_from_pyrowave(slot, "push_packet", r);
}
