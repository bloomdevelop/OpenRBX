#ifndef RBXGRAPHICS_VULKAN_VULKANLOADER_H
#define RBXGRAPHICS_VULKAN_VULKANLOADER_H

// The renderer loads libvulkan at run time so this build has no link-time
// dependency on the Vulkan loader (and degrades gracefully when it is absent).
// Only the functions listed below are resolved.

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define VK_USE_PLATFORM_WIN32_KHR 1
#else
#define VK_USE_PLATFORM_XLIB_KHR 1
#endif

#include <vulkan/vulkan.h>

#define RBX_VK_GLOBAL_FUNCTIONS(X)                                                                                     \
	X(vkCreateInstance)                                                                                                \
	X(vkEnumerateInstanceExtensionProperties)

#define RBX_VK_INSTANCE_FUNCTIONS(X)                                                                                   \
	X(vkDestroyInstance)                                                                                               \
	X(vkEnumeratePhysicalDevices)                                                                                      \
	X(vkGetPhysicalDeviceProperties)                                                                                   \
	X(vkGetPhysicalDeviceFeatures)                                                                                     \
	X(vkGetPhysicalDeviceQueueFamilyProperties)                                                                        \
	X(vkGetPhysicalDeviceMemoryProperties)                                                                             \
	X(vkEnumerateDeviceExtensionProperties)                                                                            \
	X(vkGetPhysicalDeviceSurfaceSupportKHR)                                                                            \
	X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)                                                                       \
	X(vkGetPhysicalDeviceSurfaceFormatsKHR)                                                                            \
	X(vkGetPhysicalDeviceSurfacePresentModesKHR)                                                                       \
	X(vkDestroySurfaceKHR)                                                                                             \
	X(vkCreateDevice)                                                                                                  \
	X(vkDestroyDevice)                                                                                                 \
	X(vkDeviceWaitIdle)                                                                                                \
	X(vkGetDeviceQueue)                                                                                                \
	X(vkQueueSubmit)                                                                                                   \
	X(vkQueueWaitIdle)                                                                                                 \
	X(vkQueuePresentKHR)                                                                                               \
	X(vkAllocateMemory)                                                                                                \
	X(vkFreeMemory)                                                                                                    \
	X(vkMapMemory)                                                                                                     \
	X(vkUnmapMemory)                                                                                                   \
	X(vkFlushMappedMemoryRanges)                                                                                       \
	X(vkInvalidateMappedMemoryRanges)                                                                                  \
	X(vkGetBufferMemoryRequirements)                                                                                   \
	X(vkBindBufferMemory)                                                                                              \
	X(vkGetImageMemoryRequirements)                                                                                    \
	X(vkBindImageMemory)                                                                                               \
	X(vkCreateBuffer)                                                                                                  \
	X(vkDestroyBuffer)                                                                                                 \
	X(vkCreateImage)                                                                                                   \
	X(vkDestroyImage)                                                                                                  \
	X(vkCreateImageView)                                                                                               \
	X(vkDestroyImageView)                                                                                              \
	X(vkCreateSampler)                                                                                                 \
	X(vkDestroySampler)                                                                                                \
	X(vkCreateShaderModule)                                                                                            \
	X(vkDestroyShaderModule)                                                                                           \
	X(vkCreateDescriptorSetLayout)                                                                                     \
	X(vkDestroyDescriptorSetLayout)                                                                                    \
	X(vkCreateDescriptorPool)                                                                                          \
	X(vkDestroyDescriptorPool)                                                                                         \
	X(vkAllocateDescriptorSets)                                                                                        \
	X(vkFreeDescriptorSets)                                                                                            \
	X(vkUpdateDescriptorSets)                                                                                          \
	X(vkCreatePipelineLayout)                                                                                          \
	X(vkDestroyPipelineLayout)                                                                                         \
	X(vkCreateGraphicsPipelines)                                                                                       \
	X(vkDestroyPipeline)                                                                                               \
	X(vkCreateRenderPass)                                                                                              \
	X(vkDestroyRenderPass)                                                                                             \
	X(vkCreateFramebuffer)                                                                                             \
	X(vkDestroyFramebuffer)                                                                                            \
	X(vkCreateCommandPool)                                                                                             \
	X(vkDestroyCommandPool)                                                                                            \
	X(vkAllocateCommandBuffers)                                                                                        \
	X(vkFreeCommandBuffers)                                                                                            \
	X(vkResetCommandBuffer)                                                                                            \
	X(vkBeginCommandBuffer)                                                                                            \
	X(vkEndCommandBuffer)                                                                                              \
	X(vkCmdBeginRenderPass)                                                                                            \
	X(vkCmdEndRenderPass)                                                                                              \
	X(vkCmdBindPipeline)                                                                                               \
	X(vkCmdSetViewport)                                                                                                \
	X(vkCmdSetScissor)                                                                                                 \
	X(vkCmdBindDescriptorSets)                                                                                         \
	X(vkCmdBindVertexBuffers)                                                                                          \
	X(vkCmdBindIndexBuffer)                                                                                            \
	X(vkCmdDrawIndexed)                                                                                                \
	X(vkCmdDraw)                                                                                                       \
	X(vkCmdPushConstants)                                                                                              \
	X(vkCmdPipelineBarrier)                                                                                            \
	X(vkCmdCopyBuffer)                                                                                                 \
	X(vkCmdCopyBufferToImage)                                                                                          \
	X(vkCmdCopyImageToBuffer)                                                                                          \
	X(vkCmdBlitImage)                                                                                                  \
	X(vkCreateSemaphore)                                                                                               \
	X(vkDestroySemaphore)                                                                                              \
	X(vkCreateFence)                                                                                                   \
	X(vkDestroyFence)                                                                                                  \
	X(vkWaitForFences)                                                                                                 \
	X(vkResetFences)                                                                                                   \
	X(vkCreateSwapchainKHR)                                                                                            \
	X(vkDestroySwapchainKHR)                                                                                           \
	X(vkGetSwapchainImagesKHR)                                                                                         \
	X(vkAcquireNextImageKHR)

#define RBX_VK_DECLARE_FUNCTION(fn) PFN_##fn fn = nullptr;

namespace RBX::Graphics::Vulkan {

struct API
{
	PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
	RBX_VK_GLOBAL_FUNCTIONS(RBX_VK_DECLARE_FUNCTION)
	RBX_VK_INSTANCE_FUNCTIONS(RBX_VK_DECLARE_FUNCTION)
#ifdef _WIN32
	PFN_vkCreateWin32SurfaceKHR vkCreateWin32SurfaceKHR = nullptr;
#else
	PFN_vkCreateXlibSurfaceKHR vkCreateXlibSurfaceKHR = nullptr;
#endif

	void* library = nullptr;

	/** Loads the shared library and the two global entry points. Idempotent. */
	bool loadGlobal();
	/** Resolves the remaining entry points once an instance exists. */
	bool loadInstance(VkInstance instance);
};

API& api();
/** Human readable reason the last load/backend creation failed. */
const char* lastVulkanError();
void setVulkanError(const char* message);

} // namespace RBX::Graphics::Vulkan

#endif // RBXGRAPHICS_VULKAN_VULKANLOADER_H
