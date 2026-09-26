/* Importing a host dma-buf as a PyroWave image.
 *
 * C-10 measured a 2160p 4:4:4 10-bit encode on Linux at 60.9 ms wall around
 * 0.447 ms of GPU work, and C-11 measured where the other 60 ms goes: 55 ms
 * of it is one host->device staging copy of the frame, per frame, and only
 * 0.43 ms is the device allocation C-10 suspected. There is nothing to
 * optimise in that copy. This file is how the copy stops happening.
 *
 * ---------------------------------------------------------------------
 * Why this is more than `pyrowave_image_create(fd)`
 * ---------------------------------------------------------------------
 *
 * Three things a first reading does not expect, all measured rather than
 * assumed, all recorded here because the next reader will hit them too.
 *
 * **1. A Vulkan import eats the file descriptor.** `VkImportMemoryFdInfoKHR`
 * transfers ownership of the fd to the implementation, which closes it with
 * the memory -- and Granite passes ours straight through without duplicating
 * it. ADR 0029 §4 says the host owns the fd and the plugin closes nothing, so
 * every import here duplicates first. The host may close its own descriptor
 * the moment the call returns.
 *
 * **2. The driver this runs on has no 16-bit DRM format modifiers.** An
 * RTX A6000 on driver 595.84 reports seven modifiers for `R8_UNORM`, seven
 * for `R8G8_UNORM`, and **none at all** for `R16_UNORM`, `R16G16_UNORM` or
 * any other 16-bit-per-component format: NVIDIA exposes modifiers only where
 * a DRM fourcc exists, and there is no fourcc for R16. A 10-bit plane is
 * 16-bit samples (ruling 3), so importing one as `R16_UNORM` is simply
 * impossible there. It is imported as `R8G8_UNORM` -- the same two bytes per
 * texel, therefore the same rows, the same pitch and the same tiling -- with
 * `MUTABLE_FORMAT` and a format list, and read through an `R16_UNORM` view.
 * Both formats are in Vulkan's 16-bit compatibility class, so the view is
 * exact, not a reinterpretation.
 *
 * This is the concrete vindication of ADR 0029 §1's choice of a dma-buf over
 * a `VkImage` handle: an ABI that named a Vulkan format would have had the
 * host asking for an image this driver will not share. Naming a pitch and a
 * modifier instead leaves the choice of format where it belongs -- with the
 * side that has the device.
 *
 * **3. Importing is not free, so imports are cached.** Each one is a
 * `vkCreateImage` plus a `vkAllocateMemory` that maps the buffer into the
 * device's page tables. The cache is keyed on the dma-buf's **inode**, from
 * `fstat` on the descriptor: every dma_buf gets a distinct anonymous inode,
 * two descriptors for one buffer share it, and -- because the cache holds a
 * duplicate of the descriptor -- the buffer cannot be freed and the inode
 * cannot be reused while the entry lives. An fd number would have been the
 * wrong key for exactly that reason: the host is free to recycle one.
 */

#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "dmabuf.h"
#include "vulkan_device.h"

/* --- the handful of Vulkan entry points this file needs ----------------
 *
 * Loaded through `dlopen`, never linked: the plugin links Granite, Granite
 * reaches Vulkan through volk, and `-Wl,--no-undefined` means a direct call
 * to `vkCreateImage` here would fail the link rather than resolve at load.
 * These are all instance-level queries -- what a format supports, what a
 * device is -- which is all the import needs; every object is created by
 * PyroWave. */

typedef struct vk_api
{
	bool tried;
	bool ok;
	void *lib;
	PFN_vkGetInstanceProcAddr get_instance_proc_addr;
	PFN_vkCreateInstance create_instance;
	PFN_vkDestroyInstance destroy_instance;
	PFN_vkEnumeratePhysicalDevices enumerate_physical_devices;
	PFN_vkGetPhysicalDeviceProperties get_physical_device_properties;
	PFN_vkGetPhysicalDeviceFormatProperties2 get_format_properties2;
	PFN_vkGetPhysicalDeviceImageFormatProperties2 get_image_format_properties2;
} vk_api;

static pthread_mutex_t g_api_lock = PTHREAD_MUTEX_INITIALIZER;
static vk_api g_api;

static bool api_load_instance_level(vk_api *api, VkInstance instance)
{
#define GET(field, name)                                                                     \
	do {                                                                                     \
		api->field = (PFN_##name)api->get_instance_proc_addr(instance, #name);               \
		if (!api->field)                                                                     \
			return false;                                                                    \
	} while (0)

	/* `vkDestroyInstance` is loaded here and not beside `vkCreateInstance`,
	 * because `vkGetInstanceProcAddr(NULL, ...)` answers for exactly four
	 * entry points and destroy is not one of them. Asking for it too early
	 * gets NULL, which reads as "no Vulkan here" and is how C-11 first made
	 * this probe answer no on a machine that could do it perfectly well. */
	GET(destroy_instance, vkDestroyInstance);
	GET(enumerate_physical_devices, vkEnumeratePhysicalDevices);
	GET(get_physical_device_properties, vkGetPhysicalDeviceProperties);
	GET(get_format_properties2, vkGetPhysicalDeviceFormatProperties2);
	GET(get_image_format_properties2, vkGetPhysicalDeviceImageFormatProperties2);
#undef GET
	return true;
}

/* The loader, and the two entry points that exist before an instance does. */
static const vk_api *api_get(void)
{
	pthread_mutex_lock(&g_api_lock);
	if (!g_api.tried)
	{
		g_api.tried = true;
		g_api.lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
		if (!g_api.lib)
			g_api.lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
		if (g_api.lib)
		{
			g_api.get_instance_proc_addr =
				(PFN_vkGetInstanceProcAddr)dlsym(g_api.lib, "vkGetInstanceProcAddr");
			if (g_api.get_instance_proc_addr)
			{
				g_api.create_instance = (PFN_vkCreateInstance)
					g_api.get_instance_proc_addr(NULL, "vkCreateInstance");
				g_api.ok = g_api.create_instance != NULL;
			}
		}
	}
	const vk_api *out = g_api.ok ? &g_api : NULL;
	pthread_mutex_unlock(&g_api_lock);
	return out;
}

/* --- what a plane's bytes are, as a VkFormat --------------------------- */

/* How many modifiers this device offers for a format, and optionally their
 * properties. Zero means the format cannot be shared at all here. */
static uint32_t modifier_count(const vk_api *api, VkPhysicalDevice gpu, VkFormat format,
                               VkDrmFormatModifierPropertiesEXT *out, uint32_t out_capacity)
{
	VkDrmFormatModifierPropertiesListEXT list = {
		VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT, NULL, 0, NULL
	};
	VkFormatProperties2 props = { VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &list, { 0, 0, 0 } };

	api->get_format_properties2(gpu, format, &props);
	if (!out || list.drmFormatModifierCount == 0)
		return list.drmFormatModifierCount;

	if (list.drmFormatModifierCount > out_capacity)
		list.drmFormatModifierCount = out_capacity;
	list.pDrmFormatModifierProperties = out;
	api->get_format_properties2(gpu, format, &props);
	return list.drmFormatModifierCount;
}

/* The format a plane of `bytes_per_sample` is imported as, and the format its
 * view reads it through. They differ only where the driver has no 16-bit
 * modifiers -- see this file's header comment. */
static void plane_formats(const vk_api *api, VkPhysicalDevice gpu, int bytes_per_sample,
                          VkFormat *image_format, VkFormat *view_format)
{
	if (bytes_per_sample == 1)
	{
		*image_format = VK_FORMAT_R8_UNORM;
		*view_format = VK_FORMAT_R8_UNORM;
		return;
	}

	*view_format = VK_FORMAT_R16_UNORM;
	*image_format = modifier_count(api, gpu, VK_FORMAT_R16_UNORM, NULL, 0) > 0
	                    ? VK_FORMAT_R16_UNORM
	                    : VK_FORMAT_R8G8_UNORM;
}

/* Is `modifier` one this device can import `format` with, at this usage, in a
 * single memory plane? A frame carries one descriptor per picture plane, so a
 * modifier that splits a plane across several memory planes (a compressed
 * one, typically) is refused by name rather than half-read. */
static bool modifier_usable(const vk_api *api, VkPhysicalDevice gpu, VkFormat format,
                            uint64_t modifier, VkImageUsageFlags usage,
                            VkImageCreateFlags flags,
                            const VkImageFormatListCreateInfo *format_list,
                            uint32_t width, uint32_t height,
                            const char **complaint)
{
	VkDrmFormatModifierPropertiesEXT mods[64];
	const uint32_t count = modifier_count(api, gpu, format, mods,
	                                      (uint32_t)(sizeof(mods) / sizeof(mods[0])));

	const VkDrmFormatModifierPropertiesEXT *found = NULL;
	for (uint32_t i = 0; i < count; i++)
		if (mods[i].drmFormatModifier == modifier)
			found = &mods[i];

	if (!found)
	{
		*complaint = "this device does not support that DRM format modifier for a plane "
		             "of this sample width";
		return false;
	}

	if (found->drmFormatModifierPlaneCount != 1)
	{
		*complaint = "that DRM format modifier splits a plane across several memory "
		             "planes, and a frame carries one descriptor per picture plane";
		return false;
	}

	/* The query has to describe the image the import will actually ask for,
	 * format list and all: `MUTABLE_FORMAT` with a DRM modifier is a
	 * different question from plain `MUTABLE_FORMAT`, and answering the
	 * easier one here would move the refusal from a named message to a
	 * failed `vkCreateImage`. */
	VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier_info = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT, format_list,
		modifier, VK_SHARING_MODE_EXCLUSIVE, 0, NULL
	};
	VkPhysicalDeviceExternalImageFormatInfo external_info = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, &modifier_info,
		VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
	};
	VkPhysicalDeviceImageFormatInfo2 info = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &external_info,
		format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, usage, flags
	};
	VkExternalImageFormatProperties external_props = {
		VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES, NULL, { 0, 0, 0 }
	};
	VkImageFormatProperties2 props = {
		VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &external_props, { { 0, 0, 0 }, 0, 0, 0, 0 }
	};

	if (api->get_image_format_properties2(gpu, &info, &props) != VK_SUCCESS)
	{
		*complaint = "this device cannot make an importable image of that modifier, "
		             "format and usage";
		return false;
	}

	if (!(external_props.externalMemoryProperties.externalMemoryFeatures &
	      VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
	{
		*complaint = "this device reports that modifier as not importable";
		return false;
	}

	if (width > props.imageFormatProperties.maxExtent.width ||
	    height > props.imageFormatProperties.maxExtent.height)
	{
		*complaint = "the plane is larger than this device will make an image of";
		return false;
	}

	return true;
}

/* --- describe's question ----------------------------------------------
 *
 * Asked before any PyroWave device exists, because `describe` is the first
 * thing a host calls and creating one costs 0.6 s of pipeline compilation --
 * far too much to spend per plugin in a directory scan. So this brings up an
 * instance of its own, asks, and tears it down.
 *
 * **What it does not settle.** It reports what the machine can do, not what
 * the device PyroWave will later choose can do: on a box with two Vulkan
 * devices (this one has an A6000 and a llvmpipe) the two can differ. The mask
 * is therefore an honest best answer at load time, and the per-call refusal
 * in `llp_dmabuf_bind` remains the backstop that cannot be wrong -- a frame
 * the real device cannot import is refused by name, never mis-read. */
static bool probe_runtime_support(void)
{
	const vk_api *api = api_get();
	if (!api)
		return false;

	VkApplicationInfo app = {
		VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL,
		"lunalux-codec-pyrowave", 0, NULL, 0, VK_API_VERSION_1_1
	};
	VkInstanceCreateInfo create = {
		VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL
	};

	VkInstance instance = VK_NULL_HANDLE;
	if (api->create_instance(&create, NULL, &instance) != VK_SUCCESS)
		return false;

	bool supported = false;
	vk_api local = *api;
	const bool loaded = api_load_instance_level(&local, instance);
	if (loaded)
	{
		uint32_t count = 0;
		local.enumerate_physical_devices(instance, &count, NULL);
		if (count > 8)
			count = 8;
		VkPhysicalDevice gpus[8];
		const VkResult listed = count ? local.enumerate_physical_devices(instance, &count, gpus)
		                              : VK_INCOMPLETE;
		if (listed == VK_SUCCESS || listed == VK_INCOMPLETE)
		{
			for (uint32_t i = 0; i < count && !supported; i++)
			{
				VkPhysicalDeviceProperties props;
				local.get_physical_device_properties(gpus[i], &props);
				if (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU &&
				    props.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
					continue;

				/* Both sample widths, because a build that could import 8-bit
				 * frames and not 10-bit ones would be claiming a capability
				 * that fails on the project's own format (ADR 0026 §4). */
				for (int bytes = 1; bytes <= 2; bytes++)
				{
					VkFormat image_format, view_format;
					plane_formats(&local, gpus[i], bytes, &image_format, &view_format);

					VkDrmFormatModifierPropertiesEXT mods[64];
					const uint32_t n = modifier_count(&local, gpus[i], image_format, mods,
					                                  (uint32_t)(sizeof(mods) / sizeof(mods[0])));
					bool any = false;
					for (uint32_t m = 0; m < n && !any; m++)
					{
						const char *complaint = NULL;
						any = modifier_usable(&local, gpus[i], image_format,
						                      mods[m].drmFormatModifier,
						                      VK_IMAGE_USAGE_SAMPLED_BIT, 0, NULL,
						                      64, 64, &complaint);
					}
					supported = any;
					if (!any)
						break;
				}
			}
		}
	}

	if (loaded)
		local.destroy_instance(instance, NULL);
	return supported;
}

static pthread_once_t g_probe_once = PTHREAD_ONCE_INIT;
static bool g_probe_result;

static void probe_once(void)
{
	g_probe_result = probe_runtime_support();
}

bool llp_dmabuf_runtime_supported(void)
{
	pthread_once(&g_probe_once, probe_once);
	return g_probe_result;
}

/* --- the import cache -------------------------------------------------- */

/* Sized for a host's whole pool, not for one frame (LX-09). The engine's
 * receive pool is 6 frames of 3 planes and a display holds frames while it
 * reads them, so the host cycles through every one of its buffers; with 8
 * slots that is a miss -- a 0.4-1 ms re-import -- on nearly every frame. 48 is
 * 16 frames' worth. An entry costs a duplicated descriptor and an image
 * object, not memory: the buffer is the host's. */
#define LLP_DMABUF_CACHE_SLOTS 48

typedef struct cache_entry
{
	pyrowave_image image;
	pyrowave_image_view view;
	int fd;                 /* our duplicate, which keeps the inode ours */
	uint64_t device;        /* st_dev / st_ino of the host's descriptor */
	uint64_t inode;
	uint64_t offset;
	uint64_t pitch;
	uint64_t modifier;
	uint32_t width;
	uint32_t height;
	int bytes_per_sample;
	bool for_write;
	uint64_t stamp;
} cache_entry;

struct llp_dmabuf_cache
{
	cache_entry slot[LLP_DMABUF_CACHE_SLOTS];
	uint64_t clock;
	size_t capacity;
};

static void entry_release(cache_entry *e)
{
	if (e->image)
		pyrowave_image_destroy(e->image);
	if (e->fd >= 0)
		close(e->fd);
	memset(e, 0, sizeof(*e));
	e->fd = -1;
}

void llp_dmabuf_cache_destroy(llp_dmabuf_cache *cache)
{
	if (!cache)
		return;
	for (size_t i = 0; i < LLP_DMABUF_CACHE_SLOTS; i++)
		entry_release(&cache->slot[i]);
	free(cache);
}

static llp_dmabuf_cache *cache_create(void)
{
	llp_dmabuf_cache *cache = calloc(1, sizeof(*cache));
	if (!cache)
		return NULL;
	for (size_t i = 0; i < LLP_DMABUF_CACHE_SLOTS; i++)
		cache->slot[i].fd = -1;

	/* The lever exists so the import can be priced, which is how C-11 found
	 * out whether caching was worth having at all. Unset, it is on. */
	const char *off = getenv("LUNALUX_PYROWAVE_DMABUF_NOCACHE");
	cache->capacity = (off && *off && strcmp(off, "0") != 0) ? 0 : LLP_DMABUF_CACHE_SLOTS;
	return cache;
}

/* --- importing one plane ----------------------------------------------- */

typedef struct plane_request
{
	const lunalux_codec_dmabuf_plane *desc;
	uint32_t width;
	uint32_t height;
	int bytes_per_sample;
	bool for_write;
} plane_request;

static bool import_plane(llp_device *device, const vk_api *api, VkPhysicalDevice gpu,
                         const plane_request *req, pyrowave_image *image_out,
                         pyrowave_image_view *view_out, char *why)
{
	VkFormat image_format, view_format;
	plane_formats(api, gpu, req->bytes_per_sample, &image_format, &view_format);

	const VkImageUsageFlags usage =
		req->for_write ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;
	const bool aliased = image_format != view_format;

	VkFormat view_formats[2] = { image_format, view_format };
	VkImageFormatListCreateInfo format_list = {
		VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL,
		aliased ? 2u : 1u, view_formats
	};
	const VkImageCreateFlags flags =
		aliased ? (VkImageCreateFlags)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u;

	const char *complaint = NULL;
	if (!modifier_usable(api, gpu, image_format, req->desc->modifier, usage,
	                     flags, &format_list, req->width, req->height, &complaint))
	{
		llp_set_error(why, "dma-buf plane with modifier 0x%016llx: %s",
		              (unsigned long long)req->desc->modifier, complaint);
		return false;
	}

	const uint64_t minimum = (uint64_t)req->width * (uint64_t)req->bytes_per_sample;
	if (req->desc->pitch < minimum)
	{
		llp_set_error(why, "dma-buf plane pitch is %llu bytes, needs at least %llu for "
		                   "%u samples of %d bytes",
		              (unsigned long long)req->desc->pitch, (unsigned long long)minimum,
		              req->width, req->bytes_per_sample);
		return false;
	}

	/* The layout the host declared, in the shape an import wants it: size,
	 * arrayPitch and depthPitch must be zero on import, and the offset and
	 * row pitch are the two numbers that crossed the ABI. */
	VkSubresourceLayout layout = { req->desc->offset, 0, req->desc->pitch, 0, 0 };
	VkImageDrmFormatModifierExplicitCreateInfoEXT modifier_info = {
		VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, &format_list,
		req->desc->modifier, 1, &layout
	};

	VkImageCreateInfo create = {
		VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		&modifier_info,
		flags,
		VK_IMAGE_TYPE_2D,
		image_format,
		{ req->width, req->height, 1 },
		1, 1,
		VK_SAMPLE_COUNT_1_BIT,
		VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
		usage,
		VK_SHARING_MODE_EXCLUSIVE,
		0, NULL,
		VK_IMAGE_LAYOUT_UNDEFINED
	};

	/* **The duplicate.** A successful import takes the descriptor with it and
	 * closes it with the memory; ADR 0029 §4 gives the host the fd's lifetime.
	 * So the plugin imports a copy and the host's own descriptor is untouched,
	 * whatever happens below. */
	const int dup_fd = dup(req->desc->fd);
	if (dup_fd < 0)
	{
		llp_set_error(why, "could not duplicate the dma-buf descriptor for import");
		return false;
	}

	pyrowave_image_create_info info = {
		llp_device_pw(device),
		(pyrowave_os_handle)(uintptr_t)dup_fd,
		VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
		&create
	};

	pyrowave_clear_last_log_message();
	pyrowave_image imported = NULL;
	const pyrowave_result r = pyrowave_image_create(&info, &imported);
	if (r != PYROWAVE_SUCCESS)
	{
		/* The import either consumed the descriptor or it did not, and the
		 * Vulkan spec leaves that unknowable on failure. Closing it here would
		 * risk closing someone else's; leaking one descriptor on a path that
		 * already failed the call is the safer half of that trade, and the
		 * failure is not one a working host reaches. */
		llp_from_pyrowave(why, "pyrowave_image_create (dma-buf import)", r);
		return false;
	}

	pyrowave_image_view view;
	memset(&view, 0, sizeof(view));
	view.image = pyrowave_image_get_handle(imported);
	view.width = req->width;
	view.height = req->height;
	view.image_format = image_format;
	view.view_format = view_format;
	view.mip_level = 0;
	view.layer = 0;
	view.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
	/* The same single-component read the CPU path builds for a three-plane
	 * frame; the decode path's contract allows IDENTITY or R, and R is what
	 * both directions use here so the two never differ. */
	view.swizzle = VK_COMPONENT_SWIZZLE_R;
	/* PyroWave assumes GENERAL for every external image and performs no
	 * layout transitions of its own on the GPU paths. */
	view.layout = VK_IMAGE_LAYOUT_GENERAL;

	*image_out = imported;
	*view_out = view;
	return true;
}

/* --- binding a whole frame --------------------------------------------- */

/* Every plane descriptor, checked before anything is imported. The values
 * that belong to the frame rather than the plane -- the modifier and the
 * acquire fence -- are carried per plane because a v1 struct may not grow
 * (ADR 0029 §3), so this is where "they must all agree" is enforced. */
static int32_t check_planes(const lunalux_codec_frame *frame,
                            const lunalux_codec_dmabuf_plane *planes[3],
                            char *why)
{
	for (int i = 0; i < 3; i++)
	{
		const lunalux_codec_dmabuf_plane *p = frame->surfaces[i];
		if (!p)
		{
			llp_set_error(why, "frame.surfaces[%d] is null; a dma-buf frame carries one "
			                   "plane descriptor per plane (Y, Cb, Cr)", i);
			return LUNALUX_CODEC_ERR_NULL_ARG;
		}

		if (p->struct_size != sizeof(lunalux_codec_dmabuf_plane))
		{
			llp_set_error(why, "frame.surfaces[%d] declares struct_size %u; this plugin "
			                   "was built against %zu. The host and the plugin do not "
			                   "agree on the dma-buf plane descriptor",
			              i, p->struct_size, sizeof(lunalux_codec_dmabuf_plane));
			return LUNALUX_CODEC_ERR_UNSUPPORTED;
		}

		if (p->reserved != 0)
		{
			llp_set_error(why, "frame.surfaces[%d].reserved is %d, must be 0",
			              i, p->reserved);
			return LUNALUX_CODEC_ERR_UNSUPPORTED;
		}

		if (p->fd < 0)
		{
			llp_set_error(why, "frame.surfaces[%d].fd is %d; a dma-buf plane needs a real "
			                   "descriptor", i, p->fd);
			return LUNALUX_CODEC_ERR_NULL_ARG;
		}

		if (i > 0 && p->modifier != planes[0]->modifier)
		{
			llp_set_error(why, "frame.surfaces[%d] carries DRM modifier 0x%016llx and "
			                   "surfaces[0] carries 0x%016llx; the modifier belongs to the "
			                   "frame and every plane must repeat the same one",
			              i, (unsigned long long)p->modifier,
			              (unsigned long long)planes[0]->modifier);
			return LUNALUX_CODEC_ERR_UNSUPPORTED;
		}

		if (i > 0 && p->acquire_fence_fd != planes[0]->acquire_fence_fd)
		{
			llp_set_error(why, "frame.surfaces[%d] carries a different acquire fence from "
			                   "surfaces[0]; the fence belongs to the frame and every plane "
			                   "must repeat the same one", i);
			return LUNALUX_CODEC_ERR_UNSUPPORTED;
		}

		planes[i] = p;
	}

	return LUNALUX_CODEC_OK;
}

/* The producer's fence, if it brought one.
 *
 * ADR 0029's consequences asked C-11 to rule whether synchronous submission
 * is enough or a fence field is needed. It is needed, and this is it: a
 * `sync_file` descriptor becomes a binary semaphore PyroWave waits on before
 * the first shader reads the frame. Imported TEMPORARY and fire-and-forget,
 * which is what a binary semaphore import is for, so the object lives exactly
 * one call. -1 -- a host whose producer has already finished -- costs nothing
 * and is the path the measurement runs on. */
static bool import_fence(llp_device *device, int fence_fd, pyrowave_sync_object *out,
                         char *why)
{
	const int dup_fd = dup(fence_fd);
	if (dup_fd < 0)
	{
		llp_set_error(why, "could not duplicate the acquire fence descriptor");
		return false;
	}

	pyrowave_sync_object_create_info info = {
		llp_device_pw(device),
		(pyrowave_os_handle)(uintptr_t)dup_fd,
		VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
		VK_SEMAPHORE_TYPE_BINARY,
		VK_SEMAPHORE_IMPORT_TEMPORARY_BIT
	};

	pyrowave_clear_last_log_message();
	pyrowave_sync_object sync = NULL;
	const pyrowave_result r = pyrowave_sync_object_create(&info, &sync);
	if (r != PYROWAVE_SUCCESS)
	{
		llp_from_pyrowave(why, "pyrowave_sync_object_create (acquire fence)", r);
		return false;
	}

	*out = sync;
	return true;
}

int32_t llp_dmabuf_bind(llp_device *device, llp_dmabuf_cache **cache_slot,
                        const lunalux_codec_frame *frame, const llp_geometry *geometry,
                        bool for_write, llp_dmabuf_binding *out, char *why, size_t why_size)
{
	/* `why` is one of the ABI's LLP_ERR_SIZE slots, which is the only size
	 * `llp_set_error` writes; the parameter is here to match the shape of
	 * every other "tell me why not" call in this plugin. */
	(void)why_size;

	memset(out, 0, sizeof(*out));

	const lunalux_codec_dmabuf_plane *planes[3] = { NULL, NULL, NULL };
	const int32_t bad = check_planes(frame, planes, why);
	if (bad != LUNALUX_CODEC_OK)
		return bad;

	const vk_api *api = api_get();
	if (!api)
	{
		llp_set_error(why, "no Vulkan loader, so a dma-buf frame cannot be imported");
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	VkInstance instance = VK_NULL_HANDLE;
	VkPhysicalDevice gpu = VK_NULL_HANDLE;
	pyrowave_device_get_vk_device_handles(llp_device_pw(device), &instance, &gpu, NULL);

	vk_api local = *api;
	if (!instance || !gpu || !api_load_instance_level(&local, instance))
	{
		llp_set_error(why, "could not reach this device's Vulkan queries to import a "
		                   "dma-buf frame");
		return LUNALUX_CODEC_ERR_UNSUPPORTED;
	}

	if (!*cache_slot)
	{
		*cache_slot = cache_create();
		if (!*cache_slot)
		{
			llp_set_error(why, "out of memory for the dma-buf import cache");
			return LUNALUX_CODEC_ERR_NO_MEMORY;
		}
	}
	llp_dmabuf_cache *cache = *cache_slot;

	for (int i = 0; i < 3; i++)
	{
		const plane_request req = {
			planes[i],
			(uint32_t)geometry->width[i],
			(uint32_t)geometry->height[i],
			geometry->bytes_per_sample,
			for_write
		};

		struct stat st;
		const bool have_identity = fstat(planes[i]->fd, &st) == 0;

		cache_entry *hit = NULL;
		if (have_identity)
		{
			for (size_t s = 0; s < cache->capacity && !hit; s++)
			{
				cache_entry *e = &cache->slot[s];
				if (e->image && e->inode == (uint64_t)st.st_ino &&
				    e->device == (uint64_t)st.st_dev &&
				    e->offset == planes[i]->offset && e->pitch == planes[i]->pitch &&
				    e->modifier == planes[i]->modifier &&
				    e->width == req.width && e->height == req.height &&
				    e->bytes_per_sample == req.bytes_per_sample &&
				    e->for_write == for_write)
					hit = e;
			}
		}

		pyrowave_image bound = NULL;

		if (hit)
		{
			hit->stamp = ++cache->clock;
			out->buffers.planes[i] = hit->view;
			bound = hit->image;
		}
		else
		{
			pyrowave_image image = NULL;
			pyrowave_image_view view;
			if (!import_plane(device, &local, gpu, &req, &image, &view, why))
			{
				pyrowave_sync_object unused = NULL;
				llp_dmabuf_unbind(out, &unused);
				return LUNALUX_CODEC_ERR_BACKEND;
			}

			out->buffers.planes[i] = view;
			bound = image;

			/* Handing the image to the cache also hands it a duplicate of the
			 * descriptor, which is what makes the inode a safe key: the buffer
			 * cannot be freed, so its inode cannot be recycled under us. */
			cache_entry *victim = NULL;
			if (have_identity && cache->capacity)
			{
				victim = &cache->slot[0];
				for (size_t s = 1; s < cache->capacity; s++)
					if (!cache->slot[s].image ||
					    (victim->image && cache->slot[s].stamp < victim->stamp))
						victim = &cache->slot[s];
			}

			const int keep_fd = victim ? dup(planes[i]->fd) : -1;
			if (victim && keep_fd >= 0)
			{
				entry_release(victim);
				victim->image = image;
				victim->view = view;
				victim->fd = keep_fd;
				victim->device = (uint64_t)st.st_dev;
				victim->inode = (uint64_t)st.st_ino;
				victim->offset = planes[i]->offset;
				victim->pitch = planes[i]->pitch;
				victim->modifier = planes[i]->modifier;
				victim->width = req.width;
				victim->height = req.height;
				victim->bytes_per_sample = req.bytes_per_sample;
				victim->for_write = for_write;
				victim->stamp = ++cache->clock;
			}
			else
			{
				if (keep_fd >= 0)
					close(keep_fd);
				out->owned[i] = image;
			}
		}

		/* An encode source keeps its contents across the ownership transfer;
		 * a decode target does not, and saying so with QUEUE_FAMILY_IGNORED is
		 * what lets PyroWave transition it from UNDEFINED rather than pay to
		 * preserve pixels it is about to overwrite. It is handed back to
		 * QUEUE_FAMILY_EXTERNAL either way: the buffer is the host's. */
		out->acquire_refs[i].image = bound;
		out->acquire_refs[i].queue_family_index =
			for_write ? VK_QUEUE_FAMILY_IGNORED : VK_QUEUE_FAMILY_EXTERNAL;
		out->release_refs[i].image = bound;
		out->release_refs[i].queue_family_index = VK_QUEUE_FAMILY_EXTERNAL;
	}

	if (planes[0]->acquire_fence_fd >= 0 &&
	    !import_fence(device, planes[0]->acquire_fence_fd, &out->fence, why))
	{
		pyrowave_sync_object unused = NULL;
		llp_dmabuf_unbind(out, &unused);
		return LUNALUX_CODEC_ERR_BACKEND;
	}

	out->acquire.images = out->acquire_refs;
	out->acquire.num_images = 3;
	out->acquire.sync.semaphore =
		out->fence ? pyrowave_sync_object_get_semaphore(out->fence) : VK_NULL_HANDLE;
	out->acquire.sync.value = 0;

	/* No release semaphore: every entry point on this path is synchronous, so
	 * the host has the frame back by the time its call returns. */
	out->release.images = out->release_refs;
	out->release.num_images = 3;
	out->release.sync.semaphore = VK_NULL_HANDLE;
	out->release.sync.value = 0;

	return LUNALUX_CODEC_OK;
}

bool llp_dmabuf_arm_completion(llp_device *device, llp_dmabuf_binding *binding,
                               pyrowave_sync_object *timeline, uint64_t *value,
                               char *why, size_t why_size)
{
	(void)why_size;

	if (*timeline)
	{
		binding->done = *timeline;
		binding->done_value = ++*value;
		binding->release.sync.semaphore = pyrowave_sync_object_get_semaphore(*timeline);
		binding->release.sync.value = binding->done_value;
		return true;
	}

	/* Exportable rather than imported -- `pyrowave_sync_object_create` reads
	 * an invalid external handle as "make me one". A timeline, because a
	 * binary semaphore has no CPU wait and waiting is the whole point.
	 *
	 * **`VK_SEMAPHORE_IMPORT_TEMPORARY_BIT`, although nothing is imported**
	 * (LX-09). `pyrowave.h` says `import_flags` is "only relevant for
	 * importing", but `pyrowave_sync_object_create` refuses a create with no
	 * handle *unless* the flag is set -- the check reads inverted. With 0
	 * here every create failed with INVALID_ARGUMENT, the decode path fell
	 * back to not waiting, and `decode_finish` returned before the GPU had
	 * written the frame: a host reading its buffer straight away got the
	 * previous picture. The flag is never acted on, because no handle is
	 * imported; the `vendor/` tree is left as it is. If upstream corrects
	 * the check, this create fails loudly (below) rather than silently. */
	pyrowave_sync_object_create_info info = {
		llp_device_pw(device),
		(pyrowave_os_handle)(uintptr_t)-1,
		VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
		VK_SEMAPHORE_TYPE_TIMELINE,
		VK_SEMAPHORE_IMPORT_TEMPORARY_BIT
	};

	pyrowave_clear_last_log_message();
	pyrowave_sync_object done = NULL;
	const pyrowave_result r = pyrowave_sync_object_create(&info, &done);
	if (r != PYROWAVE_SUCCESS)
	{
		llp_from_pyrowave(why, "pyrowave_sync_object_create (completion)", r);
		return false;
	}

	*timeline = done;
	*value = 1;
	binding->done = done;
	binding->done_value = 1;
	binding->release.sync.semaphore = pyrowave_sync_object_get_semaphore(done);
	binding->release.sync.value = 1;
	return true;
}

bool llp_dmabuf_await_completion(llp_dmabuf_binding *binding, char *why, size_t why_size)
{
	(void)why_size;

	if (!binding->done)
		return true;

	pyrowave_clear_last_log_message();
	const pyrowave_result r =
		pyrowave_sync_object_cpu_wait(binding->done, binding->done_value, UINT64_MAX);
	if (r != PYROWAVE_SUCCESS)
	{
		llp_from_pyrowave(why, "waiting for the decode to land in the host's buffer", r);
		return false;
	}
	return true;
}

void llp_dmabuf_unbind(llp_dmabuf_binding *binding, pyrowave_sync_object *keep_fence)
{
	for (int i = 0; i < 3; i++)
	{
		if (binding->owned[i])
			pyrowave_image_destroy(binding->owned[i]);
		binding->owned[i] = NULL;
	}

	/* Handed back, never destroyed here: see the comment on the field. */
	*keep_fence = binding->fence;
	binding->fence = NULL;

	/* The completion timeline is the decoder's, not the call's. */
	binding->done = NULL;
}
