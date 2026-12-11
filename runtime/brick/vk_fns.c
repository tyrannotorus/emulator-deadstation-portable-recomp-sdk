/* See vk_fns.h. */
#include "vk_fns.h"

#include <stdio.h>

#define BRICK_VK_DEFINE(name) PFN_##name name;
BRICK_VK_INSTANCE(BRICK_VK_DEFINE)
BRICK_VK_DEVICE(BRICK_VK_DEFINE)
#undef BRICK_VK_DEFINE

int brick_vk_load(void *instance, void *device, void *get_instance_proc_addr)
{
	const PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)get_instance_proc_addr;
	const VkInstance inst = (VkInstance)instance;
	const VkDevice dev = (VkDevice)device;
	const PFN_vkGetDeviceProcAddr gdpa = gipa != NULL ? (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr") : NULL;
	if (gdpa == NULL) {
		fprintf(stderr, "brick: Vulkan: the driver has no vkGetDeviceProcAddr\n");
		return 0;
	}
	int ok = 1;
#define BRICK_VK_LOAD_INSTANCE(name) \
	if ((name = (PFN_##name)gipa(inst, #name)) == NULL) { \
		fprintf(stderr, "brick: Vulkan: the driver has no %s\n", #name); \
		ok = 0; \
	}
#define BRICK_VK_LOAD_DEVICE(name) \
	if ((name = (PFN_##name)gdpa(dev, #name)) == NULL) { \
		fprintf(stderr, "brick: Vulkan: the driver has no %s\n", #name); \
		ok = 0; \
	}
	BRICK_VK_INSTANCE(BRICK_VK_LOAD_INSTANCE)
	BRICK_VK_DEVICE(BRICK_VK_LOAD_DEVICE)
#undef BRICK_VK_LOAD_INSTANCE
#undef BRICK_VK_LOAD_DEVICE
	return ok;
}
