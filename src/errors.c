/* Per-instance error strings. Each instance owns one LLP_ERR_SIZE slot, which
 * is what makes `last_error`'s "valid until the next call on that instance"
 * true without any allocation.
 *
 * Mapping a `pyrowave_result` onto one of ours used to live here too; C-10
 * moved it into each backend (`src/metal/errors.c`, `src/vulkan/errors.c`)
 * because the two PyroWave C APIs do not share an error enumeration past
 * -4. */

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
