/* What a device is on Darwin.
 *
 * `llp_device` is opaque to the platform-independent half (see
 * `src/internal.h`), which wants only PyroWave's handle out of it. The Metal
 * decode path wants the other two: the `MTLDevice` textures are allocated
 * from, and the queue the decode command buffer is taken off.
 */

#ifndef LUNALUX_PYROWAVE_METAL_DEVICE_H
#define LUNALUX_PYROWAVE_METAL_DEVICE_H

#include "internal.h"

struct llp_device
{
	pyrowave_device pw;
	void *mtl;            /* id<MTLDevice>, unretained here; the box holds it */
	void *queue;          /* id<MTLCommandQueue> */
};

#endif
