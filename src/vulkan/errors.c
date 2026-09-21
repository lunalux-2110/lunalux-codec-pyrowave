/* How the Vulkan C API's result codes land on this ABI's.
 *
 * The Linux half of the split described in `src/metal/errors.c`. Two things
 * differ from the Metal side and both matter:
 *
 *   - **There is no `pyrowave_result_to_string`** in `pyrowave.h`, so the
 *     words are this file's. They are the enumerator's own name rather than
 *     a paraphrase: a reader who greps for one lands in the header.
 *
 *   - **There is a log line worth having.** Almost every failure inside the
 *     implementation is diagnosed with a `LOGE` and then returned as a bare
 *     result code, which is how C-09 spent most of a day looking at
 *     `ERROR_GENERIC` while the sentence explaining it was being thrown
 *     away. `vendor/patches/vulkan/capture-log-message.patch` keeps that
 *     line instead, and this is where it reaches the host: appended to the
 *     error string the ABI already promised (ruling 6), not printed.
 */

#include <string.h>

#include "internal.h"

static const char *result_name(pyrowave_result r)
{
	switch (r)
	{
	case PYROWAVE_SUCCESS:                            return "success";
	case PYROWAVE_TIMEOUT:                            return "timeout";
	case PYROWAVE_ERROR_GENERIC:                      return "generic error";
	case PYROWAVE_ERROR_INVALID_ARGUMENT:             return "invalid argument";
	case PYROWAVE_ERROR_OUT_OF_HOST_MEMORY:           return "out of host memory";
	case PYROWAVE_ERROR_OUT_OF_DEVICE_MEMORY:         return "out of device memory";
	case PYROWAVE_ERROR_NO_VULKAN:                    return "no Vulkan";
	case PYROWAVE_ERROR_NOT_IMPLEMENTED:              return "not implemented";
	case PYROWAVE_ERROR_UNSUPPORTED_EXTERNAL_HANDLE:  return "unsupported external handle";
	case PYROWAVE_ERROR_FAILED_EXTERNAL_HANDLE:       return "failed external handle";
	default:                                          return "unknown error";
	}
}

int32_t llp_from_pyrowave(char *slot, const char *what, pyrowave_result r)
{
	if (r == PYROWAVE_SUCCESS)
		return LUNALUX_CODEC_OK;

	/* Read once and clear: a line belongs to the failure it explained, and
	 * carrying it forward would eventually attach it to an unrelated one. */
	const char *said = pyrowave_get_last_log_message();
	if (said && *said)
		llp_set_error(slot, "%s: %s (%d): %s", what, result_name(r), (int)r, said);
	else
		llp_set_error(slot, "%s: %s (%d)", what, result_name(r), (int)r);
	pyrowave_clear_last_log_message();

	switch (r)
	{
	case PYROWAVE_ERROR_INVALID_ARGUMENT:
	case PYROWAVE_ERROR_NOT_IMPLEMENTED:
	case PYROWAVE_ERROR_UNSUPPORTED_EXTERNAL_HANDLE:
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	case PYROWAVE_ERROR_OUT_OF_HOST_MEMORY:
	case PYROWAVE_ERROR_OUT_OF_DEVICE_MEMORY:
		return LUNALUX_CODEC_ERR_NO_MEMORY;
	default:
		return LUNALUX_CODEC_ERR_BACKEND;
	}
}

int32_t llp_push_packet_result(char *slot, pyrowave_result r)
{
	if (r == PYROWAVE_SUCCESS)
		return LUNALUX_CODEC_OK;

	/* **This is why `llp_push_packet_result` is its own call.** The Vulkan C
	 * API's `pyrowave_decoder_push_packet` reports every parse failure as a
	 * flat `PYROWAVE_ERROR_INVALID_ARGUMENT`, which the general mapping
	 * above would turn into `ERR_UNSUPPORTED` -- "you configured something
	 * wrong". A packet that did not parse is not a configuration mistake: on
	 * a lossy receive path it is ordinary input arriving by the thousand,
	 * and the ABI has a code that says exactly that, which the host counts
	 * rather than treats as a failure. */
	const char *said = pyrowave_get_last_log_message();
	if (said && *said)
		llp_set_error(slot, "push_packet: the packet did not parse (%s)", said);
	else
		llp_set_error(slot, "push_packet: the packet did not parse");
	pyrowave_clear_last_log_message();

	return LUNALUX_CODEC_ERR_CORRUPT_PACKET;
}
