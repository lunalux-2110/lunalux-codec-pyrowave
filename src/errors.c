/* Per-instance error strings. Each instance owns one LLP_ERR_SIZE slot, which
 * is what makes `last_error`'s "valid until the next call on that instance"
 * true without any allocation. */

#include <stdio.h>
#include <string.h>

#include "internal.h"

static char g_create_error[LLP_ERR_SIZE];

char *llp_create_error_slot(void)
{
	return g_create_error;
}

/* Ruling 6's third diagnostic call, reached through the vtable rather than
 * exported (ruling 2). */
const char *llp_create_error(void)
{
	return g_create_error;
}

void llp_set_error(char *slot, const char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	vsnprintf(slot, LLP_ERR_SIZE, fmt, args);
	va_end(args);
}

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
