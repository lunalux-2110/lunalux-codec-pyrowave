/* The shared PyroWave device, on Vulkan.
 *
 * Creating it compiles the pipelines, so upstream says to create one and
 * share it. It is counted by live encoder and decoder instances, as the Metal
 * one in `src/metal/device.m` is -- but **unlike Metal's it is kept when the
 * count reaches zero, for the life of the process** (C-16).
 *
 * Why: tearing it down destroys its `VkInstance`, and with the last instance
 * the Vulkan loader unloads the driver. NVIDIA's (`libnvidia-tls.so`, 595.91)
 * takes glibc's static TLS each time it is loaded, and glibc never gives
 * static TLS back. On the-brain the 19th load in a process fails with "cannot
 * allocate memory in static TLS block"; the loader skips the NVIDIA driver
 * without an error, `vkEnumeratePhysicalDevices` returns only llvmpipe, and
 * PyroWave's encoder refuses llvmpipe's subgroups -- "generic error" on the
 * 18th `encoder_create` of a process whose only instance came and went
 * (C-14). `research/c16-device-churn.md` has the measurements: a plain Vulkan
 * program does the same, and a bigger glibc reserve
 * (`GLIBC_TUNABLES=glibc.rtld.optional_static_tls=...`) only moves the cliff.
 * Kept, the instance holds the driver loaded and nothing is loaded twice. It
 * also spares a viewer that reopens its one compressed tile the device's
 * bring-up and pipeline compile.
 *
 * It is not destroyed at exit either. By then the driver's own destructors
 * may have run (it was loaded after this plugin, so its are run first), and a
 * `vkDestroyDevice` into a finalised driver is a crash on the way out; the
 * kernel driver reclaims everything a process held when it ends.
 *
 * What is *not* here is any Vulkan of our own. `pyrowave_create_default_device`
 * brings up its own instance, physical device and queues, and the plugin
 * never sees a `VkDevice`. That is deliberate: the alternative entry point,
 * `pyrowave_create_device`, exists so an application that already owns a
 * `VkDevice` can share it, and this plugin is loaded by a host that owns no
 * Vulkan at all (ADR 0015: the engine ships no codec, and it is a Rust
 * process with no graphics API in it). Taking the default device means the
 * whole Vulkan stack -- loader, instance, features, queues -- is upstream's
 * to get right, at a revision we pin, rather than a second implementation of
 * device selection living here and drifting from theirs.
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"
#include "vulkan_device.h"

typedef struct box
{
	llp_device pub;
	size_t refs;
} box;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static box *g_box;

/* See `llp_device_use_begin` in `src/internal.h`. Separate from `g_lock`,
 * which only guards the refcount. */
static pthread_mutex_t g_use;
static pthread_once_t g_use_once = PTHREAD_ONCE_INIT;

static void use_init(void)
{
	pthread_mutexattr_t attr;
	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&g_use, &attr);
	pthread_mutexattr_destroy(&attr);
}

void llp_device_use_begin(void)
{
	pthread_once(&g_use_once, use_init);
	pthread_mutex_lock(&g_use);
}

void llp_device_use_end(void)
{
	pthread_mutex_unlock(&g_use);
}

/* The GPU timestamp report, opt in.
 *
 * **Why this exists at all.** ADR 0028's numbers and C-09's findings are all
 * GPU-interval figures, and C-09 recorded why: the synchronous CPU-buffer
 * round trip this backend uses is transfer bound, so its wall clock is a
 * true statement about PCIe and a false one about the codec -- 11.979 ms
 * wall against 0.273 ms of GPU work for a 4K encode. The probe can only
 * time wall clock, because wall clock is all the ABI exposes. So the honest
 * per-stage numbers have to come from inside, and this is the door they come
 * out of.
 *
 * It is off unless `LUNALUX_PYROWAVE_GPU_STATS` is set in the environment,
 * which is the same lever upstream gives for `PYROWAVE_PRECISION`. Off, it
 * costs one `getenv` per process. On, it writes the per-stage averages to
 * stderr when the last instance goes away -- a measurement run's summary,
 * not a per-frame trickle, and never anything a host that did not ask for it
 * will see. */
static void stats_line(void *userdata, const char *msg)
{
	(void)userdata;
	fprintf(stderr, "lunalux-codec-pyrowave: %s\n", msg);
}

static bool stats_wanted(void)
{
	const char *v = getenv("LUNALUX_PYROWAVE_GPU_STATS");
	return v && *v && strcmp(v, "0") != 0;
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

	pyrowave_clear_last_log_message();

	pyrowave_result r = pyrowave_create_default_device(&fresh->pub.pw);
	if (r != PYROWAVE_SUCCESS)
	{
		/* The reason is in the captured log line, which is the whole point of
		 * `vendor/patches/vulkan/capture-log-message.patch`: without it this
		 * is "generic error (-1)" and the sentence naming the missing device
		 * feature is discarded. */
		llp_from_pyrowave(why, "pyrowave_create_default_device", r);
		free(fresh);
		pthread_mutex_unlock(&g_lock);
		return NULL;
	}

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

	/* The last instance going away keeps the device (see the top of this
	 * file): it is the next instance's, in this process, for good. */
	if (--g_box->refs == 0 && stats_wanted())
		pyrowave_device_report_performance_stats(g_box->pub.pw, stats_line, NULL, true);
	pthread_mutex_unlock(&g_lock);
}

pyrowave_device llp_device_pw(const llp_device *device)
{
	return device->pw;
}
