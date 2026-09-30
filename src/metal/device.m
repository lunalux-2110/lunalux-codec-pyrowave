/* The shared PyroWave device.
 *
 * `pyrowave_device_create` compiles the decode pipelines, so upstream says to
 * create one and share it. It is reference counted by live encoder and
 * decoder instances and torn down with the last one, which keeps a host that
 * loads the plugin, probes it and unloads it from leaving pipelines behind.
 */

#import <Metal/Metal.h>

#include <pthread.h>
#include <stdlib.h>

#include "internal.h"
#include "metal_device.h"

typedef struct box
{
	llp_device pub;
	id<MTLDevice> mtl;
	id<MTLCommandQueue> queue;
	size_t refs;
} box;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* See `src/internal.h`: a Metal device and its queues are thread safe, so
 * there is nothing to serialise here. */
void llp_device_use_begin(void)
{
}

void llp_device_use_end(void)
{
}
static box *g_box;

/* PyroWave's message callback prints to stderr by default; a plugin that
 * writes to the host's stderr is a plugin that is hard to live with, so the
 * messages are swallowed here. What matters to the host comes back through
 * `last_error`, which carries the result code's own words. */
static void quiet_message(void *userdata, const char *msg)
{
	(void)userdata;
	(void)msg;
}

llp_device *llp_device_acquire(char *why, size_t why_size)
{
	(void)why_size;

	pthread_mutex_lock(&g_lock);

	if (g_box)
	{
		g_box->refs++;
		llp_device *out = &g_box->pub;
		pthread_mutex_unlock(&g_lock);
		return out;
	}

	box *fresh = calloc(1, sizeof(*fresh));
	if (!fresh)
	{
		llp_set_error(why, "out of memory creating the PyroWave device");
		pthread_mutex_unlock(&g_lock);
		return NULL;
	}

	fresh->mtl = MTLCreateSystemDefaultDevice();
	if (!fresh->mtl)
	{
		llp_set_error(why, "no Metal device on this machine");
		free(fresh);
		pthread_mutex_unlock(&g_lock);
		return NULL;
	}

	if (!pyrowave_device_is_supported((__bridge void *)fresh->mtl))
	{
		/* Apple7 family and up. Intel and AMD Macs are out, and PyroWave
		 * says so rather than failing later inside a shader. */
		llp_set_error(why, "Metal device \"%s\" is not supported by PyroWave "
		                   "(needs Apple7 GPU family or newer)",
		              fresh->mtl.name.UTF8String);
		fresh->mtl = nil;
		free(fresh);
		pthread_mutex_unlock(&g_lock);
		return NULL;
	}

	fresh->queue = [fresh->mtl newCommandQueue];
	if (!fresh->queue)
	{
		llp_set_error(why, "could not create a Metal command queue");
		fresh->mtl = nil;
		free(fresh);
		pthread_mutex_unlock(&g_lock);
		return NULL;
	}

	pyrowave_device_create_info info = {
		.mtl_device = (__bridge void *)fresh->mtl,
		.message_callback = quiet_message,
		.message_userdata = NULL,
	};

	pyrowave_result r = pyrowave_device_create(&info, &fresh->pub.pw);
	if (r != PYROWAVE_SUCCESS)
	{
		llp_from_pyrowave(why, "pyrowave_device_create", r);
		fresh->queue = nil;
		fresh->mtl = nil;
		free(fresh);
		pthread_mutex_unlock(&g_lock);
		return NULL;
	}

	fresh->pub.mtl = (__bridge void *)fresh->mtl;
	fresh->pub.queue = (__bridge void *)fresh->queue;
	fresh->refs = 1;
	g_box = fresh;

	llp_device *out = &g_box->pub;
	pthread_mutex_unlock(&g_lock);
	return out;
}

void llp_device_release(llp_device *device)
{
	if (!device)
		return;

	pthread_mutex_lock(&g_lock);
	if (!g_box || device != &g_box->pub || g_box->refs == 0)
	{
		pthread_mutex_unlock(&g_lock);
		return;
	}

	if (--g_box->refs == 0)
	{
		/* Upstream requires every decoder created from the device to be
		 * destroyed first, which the refcount guarantees: the count is
		 * exactly the number of live instances. */
		pyrowave_device_destroy(g_box->pub.pw);
		g_box->queue = nil;
		g_box->mtl = nil;
		free(g_box);
		g_box = NULL;
	}
	pthread_mutex_unlock(&g_lock);
}

pyrowave_device llp_device_pw(const llp_device *device)
{
	return device->pw;
}
