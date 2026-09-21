/* What a device is on Linux: PyroWave's handle, and nothing else.
 *
 * The Metal backend's `llp_device` also carries an `id<MTLDevice>` and a
 * command queue because its decode path allocates textures and submits its
 * own command buffer. The Vulkan backend's decode goes through PyroWave's
 * own CPU-buffer entry point, so there is nothing else to keep.
 */

#ifndef LUNALUX_PYROWAVE_VULKAN_DEVICE_H
#define LUNALUX_PYROWAVE_VULKAN_DEVICE_H

#include "internal.h"

struct llp_device
{
	pyrowave_device pw;
};

#endif
