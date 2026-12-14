/* Vulkan for Nakagawa's GE renderer (gpu_sdl3vk/ge_gpu.c, this header included first there): the functions it calls, as
 * pointers of the same names, loaded from the presenter's driver once its device is made (brick_vk_load: video.cpp). No
 * Vulkan library is linked, so the module starts where there is no loader: an H700's driver is the one Deadstation Portable
 * names (video.cpp). A function the renderer calls that is not in this list does not link. */
#pragma once
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the physical device's, from the instance */
#define BRICK_VK_INSTANCE(X) \
	X(vkGetPhysicalDeviceFeatures) X(vkGetPhysicalDeviceFormatProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceProperties) \
	X(vkGetPhysicalDeviceQueueFamilyProperties)
/* the device's */
#define BRICK_VK_DEVICE(X) \
	X(vkAllocateCommandBuffers) X(vkAllocateDescriptorSets) X(vkAllocateMemory) X(vkBeginCommandBuffer) \
	X(vkBindBufferMemory) X(vkBindImageMemory) X(vkCmdBeginQuery) X(vkCmdBeginRenderPass) X(vkCmdBindDescriptorSets) \
	X(vkCmdBindIndexBuffer) X(vkCmdBindPipeline) X(vkCmdBindVertexBuffers) X(vkCmdBlitImage) X(vkCmdClearColorImage) \
	X(vkCmdClearDepthStencilImage) X(vkCmdCopyBufferToImage) X(vkCmdCopyImage) X(vkCmdCopyImageToBuffer) X(vkCmdDraw) \
	X(vkCmdDrawIndexed) X(vkCmdEndQuery) X(vkCmdEndRenderPass) X(vkCmdPipelineBarrier) X(vkCmdPushConstants) X(vkCmdResetQueryPool) \
	X(vkCmdSetBlendConstants) X(vkCmdSetScissor) X(vkCmdSetViewport) X(vkCmdWriteTimestamp) X(vkCreateBuffer) \
	X(vkCmdSetCullModeEXT) X(vkCmdSetDepthCompareOpEXT) X(vkCmdSetDepthTestEnableEXT) X(vkCmdSetDepthWriteEnableEXT) \
	X(vkCreateCommandPool) X(vkCreateDescriptorPool) X(vkCreateDescriptorSetLayout) X(vkCreateFence) \
	X(vkCreateFramebuffer) X(vkCreateGraphicsPipelines) X(vkCreateImage) X(vkCreateImageView) X(vkCreatePipelineCache) \
	X(vkCreatePipelineLayout) X(vkCreateQueryPool) X(vkCreateRenderPass) X(vkCreateSampler) X(vkCreateShaderModule) \
	X(vkDestroyBuffer) X(vkDestroyCommandPool) X(vkDestroyDescriptorPool) X(vkDestroyDescriptorSetLayout) \
	X(vkDestroyFence) X(vkDestroyFramebuffer) X(vkDestroyImage) X(vkDestroyImageView) X(vkDestroyPipeline) \
	X(vkDestroyPipelineCache) X(vkDestroyPipelineLayout) X(vkDestroyQueryPool) X(vkDestroyRenderPass) \
	X(vkDestroySampler) X(vkDestroyShaderModule) X(vkDeviceWaitIdle) X(vkEndCommandBuffer) X(vkFreeDescriptorSets) \
	X(vkFreeMemory) X(vkGetBufferMemoryRequirements) X(vkGetFenceStatus) X(vkGetImageMemoryRequirements) X(vkInvalidateMappedMemoryRanges) \
	X(vkGetPipelineCacheData) X(vkGetQueryPoolResults) X(vkMapMemory) X(vkQueueSubmit) X(vkResetCommandBuffer) \
	X(vkResetFences) X(vkUnmapMemory) X(vkUpdateDescriptorSets) X(vkWaitForFences)

#define BRICK_VK_DECLARE(name) extern PFN_##name name;
BRICK_VK_INSTANCE(BRICK_VK_DECLARE)
BRICK_VK_DEVICE(BRICK_VK_DECLARE)
#undef BRICK_VK_DECLARE

/* every one loaded from the driver behind get_instance_proc_addr (a PFN_vkGetInstanceProcAddr), for this instance and
 * device; 0, with each missing one in the log, if it lacks any */
int brick_vk_load(void *instance, void *device, void *get_instance_proc_addr);

#ifdef __cplusplus
}
#endif
