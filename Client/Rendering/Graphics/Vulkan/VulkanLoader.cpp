#include "VulkanLoader.h"

#include <cstdio>
#include <cstring>

#ifndef _WIN32
#include <dlfcn.h>
#endif

namespace RBX::Graphics::Vulkan {

namespace {

API singleton;
char errorText[256] = "Vulkan backend was not initialized";

void* openLibrary()
{
#ifdef _WIN32
	return reinterpret_cast<void*>(LoadLibraryA("vulkan-1.dll"));
#else
	void* handle = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
	if (!handle) {
		handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
	}
	return handle;
#endif
}

void* findSymbol(void* library, const char* name)
{
#ifdef _WIN32
	return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(library), name));
#else
	return dlsym(library, name);
#endif
}

void formatError(const char* prefix, const char* detail)
{
	std::snprintf(errorText, sizeof(errorText), "%s: %s", prefix, detail);
}

} // namespace

API& api()
{
	return singleton;
}

const char* lastVulkanError()
{
	return errorText;
}

void setVulkanError(const char* message)
{
	std::snprintf(errorText, sizeof(errorText), "%s", message ? message : "unknown Vulkan error");
}

bool API::loadGlobal()
{
	if (library && vkGetInstanceProcAddr && vkCreateInstance) {
		return true;
	}

	library = openLibrary();
	if (!library) {
#ifdef _WIN32
		formatError("Vulkan loader unavailable", "vulkan-1.dll could not be loaded");
#else
		const char* loadError = dlerror();
		formatError("Vulkan loader unavailable", loadError ? loadError : "libvulkan.so.1 not found");
#endif
		return false;
	}
	vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(findSymbol(library, "vkGetInstanceProcAddr"));
	if (!vkGetInstanceProcAddr) {
		formatError("Vulkan loader unavailable", "vkGetInstanceProcAddr not exported");
		return false;
	}

#define RBX_VK_LOAD_GLOBAL(fn) fn = reinterpret_cast<PFN_##fn>(vkGetInstanceProcAddr(nullptr, #fn));
	RBX_VK_GLOBAL_FUNCTIONS(RBX_VK_LOAD_GLOBAL)
#undef RBX_VK_LOAD_GLOBAL

	if (!vkCreateInstance || !vkEnumerateInstanceExtensionProperties) {
		setVulkanError("Vulkan loader unavailable: global entry points missing");
		return false;
	}
	return true;
}

bool API::loadInstance(VkInstance instance)
{
#define RBX_VK_LOAD_INSTANCE(fn) fn = reinterpret_cast<PFN_##fn>(vkGetInstanceProcAddr(instance, #fn));
	RBX_VK_INSTANCE_FUNCTIONS(RBX_VK_LOAD_INSTANCE)
#undef RBX_VK_LOAD_INSTANCE

#ifdef _WIN32
	vkCreateWin32SurfaceKHR =
		reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(vkGetInstanceProcAddr(instance, "vkCreateWin32SurfaceKHR"));
#else
	vkCreateXlibSurfaceKHR =
		reinterpret_cast<PFN_vkCreateXlibSurfaceKHR>(vkGetInstanceProcAddr(instance, "vkCreateXlibSurfaceKHR"));
#endif

	// Extension entry points (surface/swapchain) are only returned when those
	// extensions are enabled; offscreen rendering enables neither. Only the
	// core commands needed by every backend are required here.
#define RBX_VK_REQUIRE(fn)                                                                                             \
	if (!fn) {                                                                                                         \
		setVulkanError("Vulkan loader unavailable: " #fn " missing");                                                  \
		return false;                                                                                                  \
	}
	RBX_VK_REQUIRE(vkDestroyInstance)
	RBX_VK_REQUIRE(vkEnumeratePhysicalDevices)
	RBX_VK_REQUIRE(vkGetPhysicalDeviceQueueFamilyProperties)
	RBX_VK_REQUIRE(vkGetPhysicalDeviceMemoryProperties)
	RBX_VK_REQUIRE(vkCreateDevice)
	RBX_VK_REQUIRE(vkGetDeviceQueue)
	RBX_VK_REQUIRE(vkCreateBuffer)
	RBX_VK_REQUIRE(vkCreateImage)
	RBX_VK_REQUIRE(vkCreateDescriptorSetLayout)
	RBX_VK_REQUIRE(vkCreatePipelineLayout)
	RBX_VK_REQUIRE(vkCreateRenderPass)
	RBX_VK_REQUIRE(vkCreateFramebuffer)
	RBX_VK_REQUIRE(vkCreateGraphicsPipelines)
	RBX_VK_REQUIRE(vkCreateCommandPool)
	RBX_VK_REQUIRE(vkAllocateCommandBuffers)
	RBX_VK_REQUIRE(vkQueueSubmit)
#undef RBX_VK_REQUIRE
	return true;
}

} // namespace RBX::Graphics::Vulkan
