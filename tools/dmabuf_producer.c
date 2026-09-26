/* The probe's GPU producer: Vulkan images the host owns and exports.
 *
 * This is deliberately written as a *host*, not as a second copy of the
 * plugin. It brings up its own Vulkan device, allocates its own exportable
 * images, fills them once, and hands over descriptors. Nothing here links the
 * plugin and nothing here shares a Vulkan object with it -- the only thing
 * that crosses is a file descriptor, an offset, a pitch and a modifier, which
 * is exactly what ruling 10 says crosses.
 *
 * **Why the frame is uploaded once and then left alone.** The point of the
 * measurement is a frame that is already resident on the GPU when the encoder
 * is handed it -- a compositor's output, a screen capture. Uploading inside
 * the encode loop would measure the thing the frame kind exists to delete.
 * So `dmabuf_frame_upload` is called once, before any timing starts, and the
 * encode loop re-encodes a buffer that never moves.
 *
 * **Why it dlopens the loader.** The probe is the minimal host: it links the
 * plugin not at all and finds every entry point through `dlsym`, and a build
 * dependency on the Vulkan loader would be a new link-time requirement for
 * building a tool whose whole point is that it needs nothing. The Vulkan
 * headers it compiles against are the ones already vendored under Granite.
 */

#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <vulkan/vulkan.h>

#include "dmabuf_producer.h"

#define PLANES 3

static void say(char *why, size_t why_size, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));

static void say(char *why, size_t why_size, const char *fmt, ...)
{
	if (!why || !why_size)
		return;
	va_list args;
	va_start(args, fmt);
	vsnprintf(why, why_size, fmt, args);
	va_end(args);
}

/* --- entry points ------------------------------------------------------ */

typedef struct vk_fn
{
	PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
	PFN_vkCreateInstance CreateInstance;
	PFN_vkDestroyInstance DestroyInstance;
	PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices;
	PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
	PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
	PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties;
	PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties;
	PFN_vkGetPhysicalDeviceFormatProperties2 GetPhysicalDeviceFormatProperties2;
	PFN_vkGetPhysicalDeviceImageFormatProperties2 GetPhysicalDeviceImageFormatProperties2;
	PFN_vkCreateDevice CreateDevice;
	PFN_vkGetDeviceProcAddr GetDeviceProcAddr;

	PFN_vkDestroyDevice DestroyDevice;
	PFN_vkGetDeviceQueue GetDeviceQueue;
	PFN_vkCreateCommandPool CreateCommandPool;
	PFN_vkDestroyCommandPool DestroyCommandPool;
	PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
	PFN_vkBeginCommandBuffer BeginCommandBuffer;
	PFN_vkEndCommandBuffer EndCommandBuffer;
	PFN_vkResetCommandBuffer ResetCommandBuffer;
	PFN_vkQueueSubmit QueueSubmit;
	PFN_vkQueueWaitIdle QueueWaitIdle;
	PFN_vkDeviceWaitIdle DeviceWaitIdle;
	PFN_vkCreateImage CreateImage;
	PFN_vkDestroyImage DestroyImage;
	PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
	PFN_vkBindImageMemory BindImageMemory;
	PFN_vkAllocateMemory AllocateMemory;
	PFN_vkFreeMemory FreeMemory;
	PFN_vkMapMemory MapMemory;
	PFN_vkUnmapMemory UnmapMemory;
	PFN_vkCreateBuffer CreateBuffer;
	PFN_vkDestroyBuffer DestroyBuffer;
	PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
	PFN_vkBindBufferMemory BindBufferMemory;
	PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
	PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage;
	PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer;
	PFN_vkGetImageSubresourceLayout GetImageSubresourceLayout;
	PFN_vkGetMemoryFdKHR GetMemoryFdKHR;
	PFN_vkCreateSemaphore CreateSemaphore;
	PFN_vkDestroySemaphore DestroySemaphore;
	PFN_vkGetSemaphoreFdKHR GetSemaphoreFdKHR;
	PFN_vkGetImageDrmFormatModifierPropertiesEXT GetImageDrmFormatModifierPropertiesEXT;
} vk_fn;

struct dmabuf_producer
{
	void *loader;
	vk_fn fn;
	VkInstance instance;
	VkPhysicalDevice gpu;
	VkDevice device;
	VkQueue queue;
	uint32_t queue_family;
	VkCommandPool pool;
	VkCommandBuffer cmd;
	VkPhysicalDeviceMemoryProperties memory;
};

typedef struct plane
{
	VkImage image;
	VkDeviceMemory memory;
	int fd;
	uint64_t offset;
	uint64_t pitch;
	uint32_t width;
	uint32_t height;
} plane;

struct dmabuf_frame
{
	dmabuf_producer *producer;
	plane plane[PLANES];
	uint64_t modifier;
	int bytes_per_sample;
};

/* --- bring-up ---------------------------------------------------------- */

static bool load_loader(dmabuf_producer *p, char *why, size_t why_size)
{
	p->loader = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
	if (!p->loader)
		p->loader = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
	if (!p->loader)
	{
		say(why, why_size, "no Vulkan loader: %s", dlerror());
		return false;
	}

	p->fn.GetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(p->loader, "vkGetInstanceProcAddr");
	if (!p->fn.GetInstanceProcAddr)
	{
		say(why, why_size, "the Vulkan loader has no vkGetInstanceProcAddr");
		return false;
	}

#define GLOBAL(name)                                                                    \
	do {                                                                                \
		p->fn.name = (PFN_vk##name)p->fn.GetInstanceProcAddr(NULL, "vk" #name);         \
		if (!p->fn.name) { say(why, why_size, "missing vk" #name); return false; }      \
	} while (0)
	GLOBAL(CreateInstance);
#undef GLOBAL
	return true;
}

static bool load_instance_level(dmabuf_producer *p, char *why, size_t why_size)
{
#define INST(name)                                                                            \
	do {                                                                                      \
		p->fn.name = (PFN_vk##name)p->fn.GetInstanceProcAddr(p->instance, "vk" #name);        \
		if (!p->fn.name) { say(why, why_size, "missing vk" #name); return false; }            \
	} while (0)
	INST(DestroyInstance);
	INST(EnumeratePhysicalDevices);
	INST(GetPhysicalDeviceProperties);
	INST(GetPhysicalDeviceMemoryProperties);
	INST(GetPhysicalDeviceQueueFamilyProperties);
	INST(EnumerateDeviceExtensionProperties);
	INST(GetPhysicalDeviceFormatProperties2);
	INST(GetPhysicalDeviceImageFormatProperties2);
	INST(CreateDevice);
	INST(GetDeviceProcAddr);
#undef INST
	return true;
}

static bool load_device_level(dmabuf_producer *p, char *why, size_t why_size)
{
#define DEV(name)                                                                       \
	do {                                                                                \
		p->fn.name = (PFN_vk##name)p->fn.GetDeviceProcAddr(p->device, "vk" #name);      \
		if (!p->fn.name) { say(why, why_size, "missing vk" #name); return false; }      \
	} while (0)
	DEV(DestroyDevice);
	DEV(GetDeviceQueue);
	DEV(CreateCommandPool);
	DEV(DestroyCommandPool);
	DEV(AllocateCommandBuffers);
	DEV(BeginCommandBuffer);
	DEV(EndCommandBuffer);
	DEV(ResetCommandBuffer);
	DEV(QueueSubmit);
	DEV(QueueWaitIdle);
	DEV(DeviceWaitIdle);
	DEV(CreateImage);
	DEV(DestroyImage);
	DEV(GetImageMemoryRequirements);
	DEV(BindImageMemory);
	DEV(AllocateMemory);
	DEV(FreeMemory);
	DEV(MapMemory);
	DEV(UnmapMemory);
	DEV(CreateBuffer);
	DEV(DestroyBuffer);
	DEV(GetBufferMemoryRequirements);
	DEV(BindBufferMemory);
	DEV(CmdPipelineBarrier);
	DEV(CmdCopyBufferToImage);
	DEV(CmdCopyImageToBuffer);
	DEV(GetImageSubresourceLayout);
	DEV(GetMemoryFdKHR);
	DEV(CreateSemaphore);
	DEV(DestroySemaphore);
	DEV(GetImageDrmFormatModifierPropertiesEXT);
#undef DEV
	return true;
}

static const char *const REQUIRED[] = {
	VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
	VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
	VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
	/* For the acquire fence. Not in the required set for *importing* -- a
	 * producer that waits for its own work needs none of this -- but this
	 * one wants to hand over a frame it has not finished writing. */
	VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
};

static bool gpu_has_extensions(dmabuf_producer *p, VkPhysicalDevice gpu)
{
	uint32_t count = 0;
	if (p->fn.EnumerateDeviceExtensionProperties(gpu, NULL, &count, NULL) != VK_SUCCESS || !count)
		return false;

	VkExtensionProperties *props = calloc(count, sizeof(*props));
	if (!props)
		return false;
	p->fn.EnumerateDeviceExtensionProperties(gpu, NULL, &count, props);

	size_t found = 0;
	for (size_t r = 0; r < sizeof(REQUIRED) / sizeof(REQUIRED[0]); r++)
		for (uint32_t i = 0; i < count; i++)
			if (strcmp(props[i].extensionName, REQUIRED[r]) == 0)
			{
				found++;
				break;
			}

	free(props);
	return found == sizeof(REQUIRED) / sizeof(REQUIRED[0]);
}

/* The device the plugin's own is most likely to be: a discrete GPU if there
 * is one, which on a box that also exposes a software Vulkan device is the
 * difference between measuring an A6000 and measuring llvmpipe. */
static bool pick_gpu(dmabuf_producer *p, char *why, size_t why_size)
{
	uint32_t count = 0;
	p->fn.EnumeratePhysicalDevices(p->instance, &count, NULL);
	if (!count)
	{
		say(why, why_size, "no Vulkan physical devices");
		return false;
	}

	VkPhysicalDevice *gpus = calloc(count, sizeof(*gpus));
	if (!gpus)
		return false;
	p->fn.EnumeratePhysicalDevices(p->instance, &count, gpus);

	VkPhysicalDevice best = VK_NULL_HANDLE;
	int best_rank = -1;
	for (uint32_t i = 0; i < count; i++)
	{
		if (!gpu_has_extensions(p, gpus[i]))
			continue;
		VkPhysicalDeviceProperties props;
		p->fn.GetPhysicalDeviceProperties(gpus[i], &props);
		const int rank = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU   ? 3
		                 : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
		                                                                              : 1;
		if (rank > best_rank)
		{
			best_rank = rank;
			best = gpus[i];
		}
	}
	free(gpus);

	if (!best)
	{
		say(why, why_size, "no Vulkan device here can export a dma-buf "
		                   "(needs %s, %s and %s)",
		    REQUIRED[0], REQUIRED[1], REQUIRED[2]);
		return false;
	}

	p->gpu = best;
	p->fn.GetPhysicalDeviceMemoryProperties(best, &p->memory);
	return true;
}

dmabuf_producer *dmabuf_producer_create(char *why, size_t why_size)
{
	dmabuf_producer *p = calloc(1, sizeof(*p));
	if (!p)
		return NULL;

	if (!load_loader(p, why, why_size))
		goto fail;

	const VkApplicationInfo app = {
		VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL,
		"lunalux-codec-probe", 0, NULL, 0, VK_API_VERSION_1_1
	};
	const VkInstanceCreateInfo create = {
		VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL
	};
	if (p->fn.CreateInstance(&create, NULL, &p->instance) != VK_SUCCESS)
	{
		say(why, why_size, "vkCreateInstance failed");
		goto fail;
	}
	if (!load_instance_level(p, why, why_size) || !pick_gpu(p, why, why_size))
		goto fail;

	uint32_t families = 0;
	p->fn.GetPhysicalDeviceQueueFamilyProperties(p->gpu, &families, NULL);
	VkQueueFamilyProperties *family_props = calloc(families ? families : 1, sizeof(*family_props));
	if (!family_props)
		goto fail;
	p->fn.GetPhysicalDeviceQueueFamilyProperties(p->gpu, &families, family_props);

	bool have_family = false;
	for (uint32_t i = 0; i < families && !have_family; i++)
		if (family_props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
		{
			p->queue_family = i;
			have_family = true;
		}
	free(family_props);
	if (!have_family)
	{
		say(why, why_size, "no graphics queue family to upload a frame with");
		goto fail;
	}

	const float priority = 1.0f;
	const VkDeviceQueueCreateInfo queue_info = {
		VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, p->queue_family, 1, &priority
	};
	const VkDeviceCreateInfo device_info = {
		VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0,
		1, &queue_info, 0, NULL,
		(uint32_t)(sizeof(REQUIRED) / sizeof(REQUIRED[0])), REQUIRED, NULL
	};
	if (p->fn.CreateDevice(p->gpu, &device_info, NULL, &p->device) != VK_SUCCESS)
	{
		say(why, why_size, "vkCreateDevice failed");
		goto fail;
	}
	if (!load_device_level(p, why, why_size))
		goto fail;

	p->fn.GetDeviceQueue(p->device, p->queue_family, 0, &p->queue);

	const VkCommandPoolCreateInfo pool_info = {
		VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
		VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, p->queue_family
	};
	if (p->fn.CreateCommandPool(p->device, &pool_info, NULL, &p->pool) != VK_SUCCESS)
	{
		say(why, why_size, "vkCreateCommandPool failed");
		goto fail;
	}

	const VkCommandBufferAllocateInfo cmd_info = {
		VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL,
		p->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1
	};
	if (p->fn.AllocateCommandBuffers(p->device, &cmd_info, &p->cmd) != VK_SUCCESS)
	{
		say(why, why_size, "vkAllocateCommandBuffers failed");
		goto fail;
	}

	return p;

fail:
	dmabuf_producer_destroy(p);
	return NULL;
}

void dmabuf_producer_destroy(dmabuf_producer *p)
{
	if (!p)
		return;
	if (p->device)
	{
		if (p->fn.DeviceWaitIdle)
			p->fn.DeviceWaitIdle(p->device);
		if (p->pool && p->fn.DestroyCommandPool)
			p->fn.DestroyCommandPool(p->device, p->pool, NULL);
		if (p->fn.DestroyDevice)
			p->fn.DestroyDevice(p->device, NULL);
	}
	if (p->instance && p->fn.DestroyInstance)
		p->fn.DestroyInstance(p->instance, NULL);
	if (p->loader)
		dlclose(p->loader);
	free(p);
}

/* --- allocating an exportable frame ------------------------------------ */

/* Exactly the rule the plugin applies from the other side, and it has to be:
 * the ABI carries a pitch and a modifier, not a format, so the two sides need
 * only agree on how many bytes a sample is. A 16-bit plane goes out as
 * `R16_UNORM` where the driver has modifiers for it, and as `R8G8_UNORM` --
 * the same two bytes per texel, the same rows -- where it does not, which on
 * NVIDIA is always. See `src/vulkan/dmabuf.c`. */
static VkFormat plane_format(dmabuf_producer *p, int bytes_per_sample)
{
	if (bytes_per_sample == 1)
		return VK_FORMAT_R8_UNORM;

	VkDrmFormatModifierPropertiesListEXT list = {
		VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT, NULL, 0, NULL
	};
	VkFormatProperties2 props = { VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &list, { 0, 0, 0 } };
	p->fn.GetPhysicalDeviceFormatProperties2(p->gpu, VK_FORMAT_R16_UNORM, &props);
	return list.drmFormatModifierCount ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8G8_UNORM;
}

#define PRODUCER_USAGE                                                        \
	(VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |                \
	 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)

/* Every modifier this device will make an exportable image of, at the usage a
 * producer needs and in a single memory plane. The driver picks one from the
 * list; letting it choose is what makes this a realistic producer rather than
 * a linear-buffer special case. */
static uint32_t allowed_modifiers(dmabuf_producer *p, VkFormat format,
                                  uint64_t *out, uint32_t capacity)
{
	VkDrmFormatModifierPropertiesEXT mods[64];
	VkDrmFormatModifierPropertiesListEXT list = {
		VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT, NULL, 0, NULL
	};
	VkFormatProperties2 props = { VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &list, { 0, 0, 0 } };

	p->fn.GetPhysicalDeviceFormatProperties2(p->gpu, format, &props);
	if (!list.drmFormatModifierCount)
		return 0;
	if (list.drmFormatModifierCount > (uint32_t)(sizeof(mods) / sizeof(mods[0])))
		list.drmFormatModifierCount = (uint32_t)(sizeof(mods) / sizeof(mods[0]));
	list.pDrmFormatModifierProperties = mods;
	p->fn.GetPhysicalDeviceFormatProperties2(p->gpu, format, &props);

	uint32_t kept = 0;
	for (uint32_t i = 0; i < list.drmFormatModifierCount && kept < capacity; i++)
	{
		if (mods[i].drmFormatModifierPlaneCount != 1)
			continue;

		VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier_info = {
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT, NULL,
			mods[i].drmFormatModifier, VK_SHARING_MODE_EXCLUSIVE, 0, NULL
		};
		VkPhysicalDeviceExternalImageFormatInfo external = {
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, &modifier_info,
			VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
		};
		VkPhysicalDeviceImageFormatInfo2 info = {
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &external,
			format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
			PRODUCER_USAGE, 0
		};
		VkExternalImageFormatProperties external_props = {
			VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES, NULL, { 0, 0, 0 }
		};
		VkImageFormatProperties2 out_props = {
			VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &external_props,
			{ { 0, 0, 0 }, 0, 0, 0, 0 }
		};

		if (p->fn.GetPhysicalDeviceImageFormatProperties2(p->gpu, &info, &out_props) != VK_SUCCESS)
			continue;
		if (!(external_props.externalMemoryProperties.externalMemoryFeatures &
		      VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT))
			continue;

		out[kept++] = mods[i].drmFormatModifier;
	}

	return kept;
}

static bool memory_type(dmabuf_producer *p, uint32_t bits, VkMemoryPropertyFlags want,
                        uint32_t *out)
{
	for (uint32_t i = 0; i < p->memory.memoryTypeCount; i++)
		if ((bits & (1u << i)) &&
		    (p->memory.memoryTypes[i].propertyFlags & want) == want)
		{
			*out = i;
			return true;
		}
	return false;
}

static void plane_free(dmabuf_producer *p, plane *pl)
{
	if (pl->fd >= 0)
		close(pl->fd);
	if (pl->image)
		p->fn.DestroyImage(p->device, pl->image, NULL);
	if (pl->memory)
		p->fn.FreeMemory(p->device, pl->memory, NULL);
	memset(pl, 0, sizeof(*pl));
	pl->fd = -1;
}

static bool plane_create(dmabuf_producer *p, plane *pl, VkFormat format,
                         const uint64_t *modifiers, uint32_t modifier_count,
                         uint32_t width, uint32_t height, char *why, size_t why_size)
{
	memset(pl, 0, sizeof(*pl));
	pl->fd = -1;
	pl->width = width;
	pl->height = height;

	const VkImageDrmFormatModifierListCreateInfoEXT modifier_list = {
		VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, NULL,
		modifier_count, modifiers
	};
	const VkExternalMemoryImageCreateInfo external = {
		VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &modifier_list,
		VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
	};
	const VkImageCreateInfo create = {
		VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external, 0,
		VK_IMAGE_TYPE_2D, format, { width, height, 1 }, 1, 1,
		VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
		PRODUCER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED
	};

	if (p->fn.CreateImage(p->device, &create, NULL, &pl->image) != VK_SUCCESS)
	{
		say(why, why_size, "vkCreateImage failed for a %ux%u exportable plane", width, height);
		return false;
	}

	VkMemoryRequirements requirements;
	p->fn.GetImageMemoryRequirements(p->device, pl->image, &requirements);

	uint32_t type = 0;
	if (!memory_type(p, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type))
	{
		say(why, why_size, "no device-local memory type for an exportable plane");
		goto fail;
	}

	/* Dedicated, because an exported image's memory is the thing the
	 * descriptor names: a suballocation out of a shared block would export
	 * the whole block and the offsets would be somebody else's business. */
	const VkMemoryDedicatedAllocateInfo dedicated = {
		VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, NULL, pl->image, VK_NULL_HANDLE
	};
	const VkExportMemoryAllocateInfo export_info = {
		VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &dedicated,
		VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
	};
	const VkMemoryAllocateInfo allocate = {
		VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &export_info, requirements.size, type
	};

	if (p->fn.AllocateMemory(p->device, &allocate, NULL, &pl->memory) != VK_SUCCESS)
	{
		say(why, why_size, "vkAllocateMemory failed for a %ux%u exportable plane", width, height);
		goto fail;
	}
	if (p->fn.BindImageMemory(p->device, pl->image, pl->memory, 0) != VK_SUCCESS)
	{
		say(why, why_size, "vkBindImageMemory failed");
		goto fail;
	}

	const VkMemoryGetFdInfoKHR get_fd = {
		VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, NULL, pl->memory,
		VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
	};
	if (p->fn.GetMemoryFdKHR(p->device, &get_fd, &pl->fd) != VK_SUCCESS)
	{
		say(why, why_size, "vkGetMemoryFdKHR could not export a dma-buf");
		goto fail;
	}

	/* The offset and pitch the driver actually laid the plane out at. These
	 * are the two numbers that cross the ABI; guessing them would make this
	 * a test of arithmetic rather than of sharing. */
	const VkImageSubresource subresource = { VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0 };
	VkSubresourceLayout layout;
	p->fn.GetImageSubresourceLayout(p->device, pl->image, &subresource, &layout);
	pl->offset = layout.offset;
	pl->pitch = layout.rowPitch;

	return true;

fail:
	plane_free(p, pl);
	return false;
}

dmabuf_frame *dmabuf_frame_create(dmabuf_producer *p, const int width[3], const int height[3],
                                  int bytes_per_sample, char *why, size_t why_size)
{
	dmabuf_frame *f = calloc(1, sizeof(*f));
	if (!f)
		return NULL;
	f->producer = p;
	f->bytes_per_sample = bytes_per_sample;
	for (int i = 0; i < PLANES; i++)
		f->plane[i].fd = -1;

	const VkFormat format = plane_format(p, bytes_per_sample);

	uint64_t modifiers[64];
	const uint32_t count = allowed_modifiers(p, format, modifiers,
	                                         (uint32_t)(sizeof(modifiers) / sizeof(modifiers[0])));
	if (!count)
	{
		say(why, why_size, "this device offers no exportable single-plane DRM format "
		                   "modifier for a %d-byte sample", bytes_per_sample);
		free(f);
		return NULL;
	}

	for (int i = 0; i < PLANES; i++)
		if (!plane_create(p, &f->plane[i], format, modifiers, count,
		                  (uint32_t)width[i], (uint32_t)height[i], why, why_size))
		{
			dmabuf_frame_destroy(f);
			return NULL;
		}

	/* Which one the driver chose -- asked, not assumed, and the same call
	 * upstream's own interop test makes. All three planes are created alike,
	 * so plane 0's answer is the frame's, and ruling 10 says a frame has one. */
	VkImageDrmFormatModifierPropertiesEXT chosen = {
		VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT, NULL, 0
	};
	if (p->fn.GetImageDrmFormatModifierPropertiesEXT(p->device, f->plane[0].image, &chosen) !=
	    VK_SUCCESS)
	{
		say(why, why_size, "could not read back the DRM format modifier the driver chose");
		dmabuf_frame_destroy(f);
		return NULL;
	}
	f->modifier = chosen.drmFormatModifier;

	return f;
}

void dmabuf_frame_destroy(dmabuf_frame *f)
{
	if (!f)
		return;
	f->producer->fn.DeviceWaitIdle(f->producer->device);
	for (int i = 0; i < PLANES; i++)
		plane_free(f->producer, &f->plane[i]);
	free(f);
}

/* --- moving bytes in and out, outside anybody's timing ----------------- */

static bool staging(dmabuf_producer *p, VkDeviceSize size, VkBufferUsageFlags usage,
                    VkBuffer *buffer, VkDeviceMemory *memory, void **mapped,
                    char *why, size_t why_size)
{
	const VkBufferCreateInfo create = {
		VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage,
		VK_SHARING_MODE_EXCLUSIVE, 0, NULL
	};
	if (p->fn.CreateBuffer(p->device, &create, NULL, buffer) != VK_SUCCESS)
	{
		say(why, why_size, "vkCreateBuffer failed for a %llu byte staging buffer",
		    (unsigned long long)size);
		return false;
	}

	VkMemoryRequirements requirements;
	p->fn.GetBufferMemoryRequirements(p->device, *buffer, &requirements);

	uint32_t type = 0;
	if (!memory_type(p, requirements.memoryTypeBits,
	                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
	                 &type))
	{
		say(why, why_size, "no host-visible coherent memory type for staging");
		return false;
	}

	const VkMemoryAllocateInfo allocate = {
		VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, requirements.size, type
	};
	if (p->fn.AllocateMemory(p->device, &allocate, NULL, memory) != VK_SUCCESS ||
	    p->fn.BindBufferMemory(p->device, *buffer, *memory, 0) != VK_SUCCESS ||
	    p->fn.MapMemory(p->device, *memory, 0, VK_WHOLE_SIZE, 0, mapped) != VK_SUCCESS)
	{
		say(why, why_size, "could not allocate or map a staging buffer");
		return false;
	}

	return true;
}

static bool begin(dmabuf_producer *p, char *why, size_t why_size)
{
	p->fn.ResetCommandBuffer(p->cmd, 0);
	const VkCommandBufferBeginInfo info = {
		VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
		VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL
	};
	if (p->fn.BeginCommandBuffer(p->cmd, &info) != VK_SUCCESS)
	{
		say(why, why_size, "vkBeginCommandBuffer failed");
		return false;
	}
	return true;
}

/* Submit and wait. The producer is synchronous on purpose: with the frame
 * fully written before it is handed over, `acquire_fence_fd` is -1 and the
 * measurement runs the path a host with a finished producer runs. The fence
 * field exists for producers that are not finished; the `dmabuf-fence` probe
 * subcommand is what exercises that one. */
static bool submit_signalling(dmabuf_producer *p, VkSemaphore signal, bool wait,
                              char *why, size_t why_size)
{
	if (p->fn.EndCommandBuffer(p->cmd) != VK_SUCCESS)
	{
		say(why, why_size, "vkEndCommandBuffer failed");
		return false;
	}
	const VkSubmitInfo info = {
		VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &p->cmd,
		signal != VK_NULL_HANDLE ? 1u : 0u, signal != VK_NULL_HANDLE ? &signal : NULL
	};
	if (p->fn.QueueSubmit(p->queue, 1, &info, VK_NULL_HANDLE) != VK_SUCCESS)
	{
		say(why, why_size, "the producer's upload submission failed");
		return false;
	}
	if (wait && p->fn.QueueWaitIdle(p->queue) != VK_SUCCESS)
	{
		say(why, why_size, "the producer's upload did not complete");
		return false;
	}
	return true;
}

static bool submit(dmabuf_producer *p, char *why, size_t why_size)
{
	return submit_signalling(p, VK_NULL_HANDLE, true, why, why_size);
}

void dmabuf_producer_wait_idle(dmabuf_producer *p)
{
	p->fn.DeviceWaitIdle(p->device);
}

static void barrier(dmabuf_producer *p, VkImage image, VkImageLayout from, VkImageLayout to,
                    VkAccessFlags src, VkAccessFlags dst)
{
	const VkImageMemoryBarrier b = {
		VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, src, dst, from, to,
		VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image,
		{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
	};
	p->fn.CmdPipelineBarrier(p->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
	                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

/* One upload, recorded and submitted. `signal`/`wait` are what make the
 * difference between a producer that has finished and one that has not. */
static bool upload_into(dmabuf_frame *f, uint8_t *const src[3], const size_t src_stride[3],
                        VkSemaphore signal, bool wait, char *why, size_t why_size)
{
	dmabuf_producer *p = f->producer;
	bool ok = false;

	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	void *mapped = NULL;

	VkDeviceSize total = 0;
	VkDeviceSize offset[PLANES];
	for (int i = 0; i < PLANES; i++)
	{
		offset[i] = total;
		total += (VkDeviceSize)src_stride[i] * f->plane[i].height;
	}

	if (!staging(p, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &buffer, &memory, &mapped,
	             why, why_size))
		goto done;

	for (int i = 0; i < PLANES; i++)
		memcpy((uint8_t *)mapped + offset[i], src[i], src_stride[i] * f->plane[i].height);

	if (!begin(p, why, why_size))
		goto done;

	for (int i = 0; i < PLANES; i++)
	{
		barrier(p, f->plane[i].image, VK_IMAGE_LAYOUT_UNDEFINED,
		        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);

		/* bufferRowLength counts texels, not bytes -- the same trap the
		 * decode copy-back has on the other side. */
		const VkBufferImageCopy copy = {
			offset[i],
			(uint32_t)(src_stride[i] / (size_t)f->bytes_per_sample),
			f->plane[i].height,
			{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
			{ 0, 0, 0 },
			{ f->plane[i].width, f->plane[i].height, 1 }
		};
		p->fn.CmdCopyBufferToImage(p->cmd, buffer, f->plane[i].image,
		                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);

		/* Left in GENERAL, which is the layout PyroWave assumes every
		 * external image is in and performs no transition of its own to. */
		barrier(p, f->plane[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		        VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
		        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
	}

	ok = submit_signalling(p, signal, wait, why, why_size);

	/* Only safe to free the staging buffer once the copy has landed, which is
	 * why an async upload keeps it and waits here after exporting the fence.
	 * The fence tells the *plugin* when the image is ready; it says nothing
	 * about when this buffer stops being read. */
	if (!wait)
		p->fn.QueueWaitIdle(p->queue);

done:
	if (mapped)
		p->fn.UnmapMemory(p->device, memory);
	if (buffer)
		p->fn.DestroyBuffer(p->device, buffer, NULL);
	if (memory)
		p->fn.FreeMemory(p->device, memory, NULL);
	return ok;
}

bool dmabuf_frame_upload(dmabuf_frame *f, uint8_t *const src[3], const size_t src_stride[3],
                         char *why, size_t why_size)
{
	return upload_into(f, src, src_stride, VK_NULL_HANDLE, true, why, why_size);
}

bool dmabuf_frame_upload_async(dmabuf_frame *f, uint8_t *const src[3],
                              const size_t src_stride[3], int *fence_fd,
                              char *why, size_t why_size)
{
	dmabuf_producer *p = f->producer;
	*fence_fd = -1;

	p->fn.GetSemaphoreFdKHR =
		(PFN_vkGetSemaphoreFdKHR)p->fn.GetDeviceProcAddr(p->device, "vkGetSemaphoreFdKHR");
	if (!p->fn.GetSemaphoreFdKHR)
		return upload_into(f, src, src_stride, VK_NULL_HANDLE, true, why, why_size);

	const VkExportSemaphoreCreateInfo export_info = {
		VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, NULL,
		VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT
	};
	const VkSemaphoreCreateInfo create = {
		VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &export_info, 0
	};

	VkSemaphore semaphore = VK_NULL_HANDLE;
	if (p->fn.CreateSemaphore(p->device, &create, NULL, &semaphore) != VK_SUCCESS)
	{
		say(why, why_size, "this device cannot make an exportable sync_file semaphore");
		return false;
	}

	/* Submitted, not waited for: the queue is still working on the frame when
	 * the descriptor below is handed across the ABI. */
	if (!upload_into(f, src, src_stride, semaphore, false, why, why_size))
	{
		p->fn.DestroySemaphore(p->device, semaphore, NULL);
		return false;
	}

	const VkSemaphoreGetFdInfoKHR get_fd = {
		VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, NULL, semaphore,
		VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT
	};
	const VkResult exported = p->fn.GetSemaphoreFdKHR(p->device, &get_fd, fence_fd);
	p->fn.DestroySemaphore(p->device, semaphore, NULL);

	if (exported != VK_SUCCESS)
	{
		say(why, why_size, "vkGetSemaphoreFdKHR could not export a sync_file");
		return false;
	}

	return true;
}

bool dmabuf_frame_readback(dmabuf_frame *f, uint8_t *const dst[3], const size_t dst_stride[3],
                           char *why, size_t why_size)
{
	dmabuf_producer *p = f->producer;
	bool ok = false;

	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	void *mapped = NULL;

	VkDeviceSize total = 0;
	VkDeviceSize offset[PLANES];
	for (int i = 0; i < PLANES; i++)
	{
		offset[i] = total;
		total += (VkDeviceSize)dst_stride[i] * f->plane[i].height;
	}

	if (!staging(p, total, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &buffer, &memory, &mapped,
	             why, why_size))
		goto done;

	if (!begin(p, why, why_size))
		goto done;

	for (int i = 0; i < PLANES; i++)
	{
		barrier(p, f->plane[i].image, VK_IMAGE_LAYOUT_GENERAL,
		        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);

		const VkBufferImageCopy copy = {
			offset[i],
			(uint32_t)(dst_stride[i] / (size_t)f->bytes_per_sample),
			f->plane[i].height,
			{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
			{ 0, 0, 0 },
			{ f->plane[i].width, f->plane[i].height, 1 }
		};
		p->fn.CmdCopyImageToBuffer(p->cmd, f->plane[i].image,
		                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);

		barrier(p, f->plane[i].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		        VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_READ_BIT,
		        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
	}

	if (!submit(p, why, why_size))
		goto done;

	for (int i = 0; i < PLANES; i++)
		memcpy(dst[i], (const uint8_t *)mapped + offset[i],
		       dst_stride[i] * f->plane[i].height);
	ok = true;

done:
	if (mapped)
		p->fn.UnmapMemory(p->device, memory);
	if (buffer)
		p->fn.DestroyBuffer(p->device, buffer, NULL);
	if (memory)
		p->fn.FreeMemory(p->device, memory, NULL);
	return ok;
}

void dmabuf_frame_planes(const dmabuf_frame *f, lunalux_codec_dmabuf_plane out[3])
{
	for (int i = 0; i < PLANES; i++)
	{
		memset(&out[i], 0, sizeof(out[i]));
		out[i].struct_size = (uint32_t)sizeof(lunalux_codec_dmabuf_plane);
		out[i].fd = f->plane[i].fd;
		out[i].offset = f->plane[i].offset;
		out[i].pitch = f->plane[i].pitch;
		out[i].modifier = f->modifier;
		/* The producer submitted and waited, so there is nothing to wait on. */
		out[i].acquire_fence_fd = -1; /* "already complete" (ruling 10) */
		out[i].reserved = 0;
	}
}

uint64_t dmabuf_frame_modifier(const dmabuf_frame *f)
{
	return f->modifier;
}
