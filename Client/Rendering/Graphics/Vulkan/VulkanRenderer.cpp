#include "VulkanRenderer.h"

#include "VulkanLoader.h"
#include "VulkanShaderBlobs.h"

#include <G3D/GImage.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <X11/Xlib.h>
#endif

// Xlib defines `None` as a macro, which clashes with BlendMode::None.
#undef None

namespace RBX::Graphics {

namespace Shaders = Vulkan::Shaders;

namespace {

using V = Vulkan::API;

constexpr VkFormat kColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
constexpr int kObjectSlots = 4096;
constexpr std::size_t kPushConstantSize = 32;
constexpr std::uint32_t kSkyVertexCount = 36;

struct LightUniform
{
	float posRange[4];
	float dirAngle[4];
	float rightHalfWidth[4];
	float upHalfHeight[4];
	float colorBrightness[4];
	float meta[4];
};

struct SceneUniform
{
	float viewProjection[16];
	float lightViewProjection[16];
	float cameraPosition[4];
	float lightDirection[4];
	float lightColor[4];
	float ambientTop[4];
	float ambientBottom[4];
	float params[4];
	float celestialParams[4];
	LightUniform lights[kMaxLocalLights];
	// Local-light shadow maps: view-projections for spot/surface slots and
	// per-slot meta (filled for every slot, zero when unused).
	float localShadowVP[4][16];
	float localShadowMeta[4][4];
};

static_assert(sizeof(SceneUniform) == 1328, "Scene UBO must match the GLSL std140 block");
static_assert(sizeof(LightUniform) == 96, "Local light UBO layout");

struct PushConstants
{
	float tint[4];
	float flags[4];
};

static_assert(sizeof(PushConstants) == kPushConstantSize, "Push constant layout");

struct MeshVertex
{
	float position[3];
	float normal[3];
	float uv[2];
	float color[4];
};

struct SpriteVertex
{
	float position[2];
	float uv[2];
	float color[4];
};

struct CelestialVertex
{
	float position[3];
	float uv[2];
};

struct VulkanTexture final : Texture
{
	int textureWidth = 0;
	int textureHeight = 0;
	bool hasCubeFaces = false;
	bool alpha = false;
	VkImage image = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	VkImageView view = VK_NULL_HANDLE;
	VkSampler sampler = VK_NULL_HANDLE;
	VkDescriptorSet descriptor = VK_NULL_HANDLE;
	std::uint32_t mipLevels = 1;

	int width() const override { return textureWidth; }
	int height() const override { return textureHeight; }
	bool hasAlpha() const override { return alpha; }
};

struct VulkanMesh final : Mesh
{
	AABox meshBounds;
	std::size_t triangleCountValue = 0;
	std::uint32_t indexCount = 0;
	VkBuffer vertexBuffer = VK_NULL_HANDLE;
	VkDeviceMemory vertexMemory = VK_NULL_HANDLE;
	VkBuffer indexBuffer = VK_NULL_HANDLE;
	VkDeviceMemory indexMemory = VK_NULL_HANDLE;

	const AABox& bounds() const override { return meshBounds; }
	std::size_t triangleCount() const override { return triangleCountValue; }
};

enum class PipelineKind
{
	Mesh,
	Line,
	Triangle,
	Sky,
	Celestial,
	Sprite,
	Shadow,
};

struct PipelineKey
{
	PipelineKind kind = PipelineKind::Mesh;
	BlendMode blend = BlendMode::None;
	bool textured = false;
	bool alphaTest = false;
	bool doubleSided = false;
	bool depthWrite = true;
	bool depthTest = true;
	bool polygonOffset = false;

	bool operator<(const PipelineKey& other) const
	{
		return std::tie(kind, blend, textured, alphaTest, doubleSided, depthWrite, depthTest, polygonOffset) <
			   std::tie(
																									other.kind,
																									other.blend,
																									other.textured,
																									other.alphaTest,
																									other.doubleSided,
																									other.depthWrite,
																									other.depthTest,
																									other.polygonOffset
																								);
	}
};

struct PendingMesh
{
	MeshRef mesh;
	Material material;
	Mat4 transform;
	bool shadowOnly = false;
	bool transient = false;
	bool lines = false;
	std::vector<Vertex> cpuVertices;
	std::vector<std::uint32_t> cpuIndices;
	float sortDistanceSq = -1.0f; // Negative: endFrame derives one from the transform.
};

struct PendingSprite
{
	TextureRef texture;
	Rect destination;
	Rect source;
	Color4 color;
	BlendMode blend;
};

struct CelestialRange
{
	std::uint32_t first = 0;
	std::uint32_t count = 0;
	VkDescriptorSet descriptor = VK_NULL_HANDLE;
	Color4 tint;
	BlendMode blend = BlendMode::Alpha;
};

void copyMat4(float destination[16], const Mat4& matrix)
{
	std::memcpy(destination, matrix.m, sizeof(matrix.m));
}

void copyColor(float destination[4], const Color4& color)
{
	destination[0] = color.r;
	destination[1] = color.g;
	destination[2] = color.b;
	destination[3] = color.a;
}

VkFormat colorFormatForDesc(TextureFormat format)
{
	(void) format;
	return kColorFormat;
}

const char* resultName(VkResult result)
{
	switch (result) {
	case VK_SUCCESS:
		return "VK_SUCCESS";
	case VK_ERROR_OUT_OF_HOST_MEMORY:
		return "VK_ERROR_OUT_OF_HOST_MEMORY";
	case VK_ERROR_OUT_OF_DEVICE_MEMORY:
		return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
	case VK_ERROR_INITIALIZATION_FAILED:
		return "VK_ERROR_INITIALIZATION_FAILED";
	case VK_ERROR_EXTENSION_NOT_PRESENT:
		return "VK_ERROR_EXTENSION_NOT_PRESENT";
	case VK_ERROR_FEATURE_NOT_PRESENT:
		return "VK_ERROR_FEATURE_NOT_PRESENT";
	case VK_ERROR_INCOMPATIBLE_DRIVER:
		return "VK_ERROR_INCOMPATIBLE_DRIVER";
	case VK_ERROR_OUT_OF_DATE_KHR:
		return "VK_ERROR_OUT_OF_DATE_KHR";
	case VK_ERROR_SURFACE_LOST_KHR:
		return "VK_ERROR_SURFACE_LOST_KHR";
	default:
		return "Vulkan error";
	}
}

} // namespace

struct VulkanRenderer::Impl
{
	explicit Impl(bool offscreen_, int width_, int height_)
		: offscreen(offscreen_), requestedWidth(std::max(1, width_)), requestedHeight(std::max(1, height_))
	{
	}

	bool offscreen = false;
	bool initialized = false;
	bool inFrame = false;
	bool recorded = false;
	int requestedWidth = 1;
	int requestedHeight = 1;
	int renderWidth = 1;
	int renderHeight = 1;
	int uiWidth = 1;
	int uiHeight = 1;
	int samples = 0;
	Statistics stats;

	VkInstance instance = VK_NULL_HANDLE;
	VkPhysicalDevice physical = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	VkQueue queue = VK_NULL_HANDLE;
	std::uint32_t queueFamily = 0;
	VkSurfaceKHR surface = VK_NULL_HANDLE;
#ifndef _WIN32
	Display* display = nullptr;
	Window window = 0;
#endif

	VkPhysicalDeviceProperties deviceProperties{};
	VkExtent2D swapExtent{1, 1};
	VkFormat swapFormat = kColorFormat;
	VkColorSpaceKHR swapColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	VkSwapchainKHR swapchain = VK_NULL_HANDLE;
	std::vector<VkImage> swapchainImages;
	std::vector<VkImageView> swapchainViews;
	std::vector<VkFramebuffer> swapchainFramebuffers;
	std::uint32_t currentImage = 0;

	VkImage colorImage = VK_NULL_HANDLE;
	VkDeviceMemory colorMemory = VK_NULL_HANDLE;
	VkImageView colorView = VK_NULL_HANDLE;
	VkImage depthImage = VK_NULL_HANDLE;
	VkDeviceMemory depthMemory = VK_NULL_HANDLE;
	VkImageView depthView = VK_NULL_HANDLE;
	VkFramebuffer targetFramebuffer = VK_NULL_HANDLE;
	VkFramebuffer shadowFramebuffer = VK_NULL_HANDLE;

	VkImage shadowImage = VK_NULL_HANDLE;
	VkDeviceMemory shadowMemory = VK_NULL_HANDLE;
	VkImageView shadowView = VK_NULL_HANDLE;
	VkSampler shadowSampler = VK_NULL_HANDLE;
	int shadowSize = 0;

	// Local-light shadow slots (nearest four casting lights). Scratch
	// scene-UBO copies 1..24 hold per-pass light view-projections for the
	// shadow pipeline (slot*6+face); copy 0 is the main-pass frame.
	struct LocalShadowTexture
	{
		VkImage image = VK_NULL_HANDLE;
		VkDeviceMemory memory = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		VkSampler sampler = VK_NULL_HANDLE;
		VkFramebuffer framebuffers[6] = {};
		VkImageView faceViews[6] = {};
		int size = 0;
		bool cube = false;
	};
	LocalShadowTexture localShadowTextures[4];
	VkImage fallbackDepthImage = VK_NULL_HANDLE;
	VkDeviceMemory fallbackDepthMemory = VK_NULL_HANDLE;
	VkImageView fallbackDepth2DView = VK_NULL_HANDLE;
	VkImageView fallbackDepthCubeView = VK_NULL_HANDLE;
	VkSampler fallbackDepthSampler = VK_NULL_HANDLE;
	std::array<int, 4> localShadowLightIndex = {-1, -1, -1, -1};
	std::array<bool, 4> localShadowCube = {false, false, false, false};
	bool localShadowDescriptorsDirty = true;
	std::uint32_t sceneStride = 0;

	VkRenderPass renderPass = VK_NULL_HANDLE;
	VkRenderPass shadowRenderPass = VK_NULL_HANDLE;

	VkDescriptorSetLayout commonLayout = VK_NULL_HANDLE;
	VkDescriptorSetLayout textureLayout = VK_NULL_HANDLE;
	VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
	std::vector<VkDescriptorPool> descriptorPools;
	VkDescriptorSet commonDescriptor = VK_NULL_HANDLE;
	std::uint32_t uboAlignment = 256;

	VkBuffer sceneBuffer = VK_NULL_HANDLE;
	VkDeviceMemory sceneMemory = VK_NULL_HANDLE;
	void* sceneMapped = nullptr;
	VkBuffer objectBuffer = VK_NULL_HANDLE;
	VkDeviceMemory objectMemory = VK_NULL_HANDLE;
	void* objectMapped = nullptr;
	std::uint32_t objectSlot = 0;
	std::uint32_t objectSlotCapacity = kObjectSlots;

	VkSampler whiteSampler = VK_NULL_HANDLE;
	VkImage whiteImage = VK_NULL_HANDLE;
	VkDeviceMemory whiteMemory = VK_NULL_HANDLE;
	VkImageView white2DView = VK_NULL_HANDLE;
	VkImageView whiteCubeView = VK_NULL_HANDLE;
	std::shared_ptr<VulkanTexture> whiteTexture;
	std::shared_ptr<VulkanTexture> whiteCubeTexture;

	std::map<const Shaders::Blob*, VkShaderModule> shaderModules;
	std::map<PipelineKey, VkPipeline> pipelines;

	VkBuffer skyBuffer = VK_NULL_HANDLE;
	VkDeviceMemory skyMemory = VK_NULL_HANDLE;
	VkBuffer transientBuffer = VK_NULL_HANDLE;
	VkDeviceMemory transientMemory = VK_NULL_HANDLE;
	VkDeviceSize transientCapacity = 0;
	VkBuffer celestialBuffer = VK_NULL_HANDLE;
	VkDeviceMemory celestialMemory = VK_NULL_HANDLE;
	VkDeviceSize celestialCapacity = 0;
	std::uint32_t transientVertexOffset = 0;
	std::uint32_t transientIndexOffset = 0;
	std::uint32_t celestialOffset = 0;
	std::vector<std::uint32_t> transientVertexOffsets;
	std::vector<std::uint32_t> transientIndexOffsets;
	std::vector<std::uint32_t> spriteVertexOffsets;

	VkCommandPool commandPool = VK_NULL_HANDLE;
	VkCommandBuffer frameCommand = VK_NULL_HANDLE;
	VkCommandBuffer uploadCommand = VK_NULL_HANDLE;
	VkCommandBuffer readbackCommand = VK_NULL_HANDLE;
	VkFence frameFence = VK_NULL_HANDLE;
	VkFence uploadFence = VK_NULL_HANDLE;
	VkFence readbackFence = VK_NULL_HANDLE;
	VkSemaphore imageAvailable = VK_NULL_HANDLE;
	VkSemaphore renderFinished = VK_NULL_HANDLE;

	Camera camera;
	Light light;
	Mat4 viewProjection;
	Mat4 lightViewProjection;
	Mat4 skyCubeTransform;

	TextureRef skyBox;
	TextureRef sunTexture;
	TextureRef moonTexture;
	TextureRef sunRaysTexture;
	std::vector<CelestialRange> celestialRanges;
	std::vector<CelestialVertex> celestialVertices;

	std::vector<PendingMesh> pendingMeshes;
	std::vector<PendingSprite> pendingSprites;
	std::vector<std::shared_ptr<VulkanMesh>> meshes;
	std::vector<std::shared_ptr<VulkanTexture>> textures;

	V& vk() { return Vulkan::api(); }

	bool resultOk(VkResult result, const char* operation)
	{
		if (result == VK_SUCCESS) {
			return true;
		}
		char message[192];
		std::snprintf(message, sizeof(message), "%s failed (%s)", operation, resultName(result));
		Vulkan::setVulkanError(message);
		return false;
	}

	std::uint32_t findMemoryType(std::uint32_t filter, VkMemoryPropertyFlags requirements)
	{
		VkPhysicalDeviceMemoryProperties properties{};
		vk().vkGetPhysicalDeviceMemoryProperties(physical, &properties);
		for (std::uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
			if (filter & (1u << i) && (properties.memoryTypes[i].propertyFlags & requirements) == requirements) {
				return i;
			}
		}
		return std::numeric_limits<std::uint32_t>::max();
	}

	void freeDeviceMemory(VkDeviceMemory& memory)
	{
		if (memory != VK_NULL_HANDLE) {
			vk().vkFreeMemory(device, memory, nullptr);
			memory = VK_NULL_HANDLE;
		}
	}

	// Finds a memory type matching @p requiredFlags within @p memoryTypeBits and allocates @p size bytes from
	// it. On failure the caller unwinds whatever it created before this call (a buffer or an image).
	bool allocateDeviceMemory(
		VkDeviceSize size,
		std::uint32_t memoryTypeBits,
		VkMemoryPropertyFlags requiredFlags,
		VkDeviceMemory& memory,
		const char* noSuitableMemoryTypeError
	)
	{
		const std::uint32_t type = findMemoryType(memoryTypeBits, requiredFlags);
		if (type == std::numeric_limits<std::uint32_t>::max()) {
			Vulkan::setVulkanError(noSuitableMemoryTypeError);
			return false;
		}
		VkMemoryAllocateInfo allocate{};
		allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		allocate.allocationSize = size;
		allocate.memoryTypeIndex = type;
		return resultOk(vk().vkAllocateMemory(device, &allocate, nullptr, &memory), "vkAllocateMemory");
	}

	bool createBuffer(
		VkDeviceSize size,
		VkBufferUsageFlags usage,
		VkMemoryPropertyFlags properties,
		VkBuffer& buffer,
		VkDeviceMemory& memory
	)
	{
		VkBufferCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		info.size = size;
		info.usage = usage;
		info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		if (!resultOk(vk().vkCreateBuffer(device, &info, nullptr, &buffer), "vkCreateBuffer")) {
			return false;
		}
		VkMemoryRequirements requirements{};
		vk().vkGetBufferMemoryRequirements(device, buffer, &requirements);
		if (!allocateDeviceMemory(
				requirements.size,
				requirements.memoryTypeBits,
				properties,
				memory,
				"No suitable Vulkan memory type for a buffer"
			)) {
			vk().vkDestroyBuffer(device, buffer, nullptr);
			buffer = VK_NULL_HANDLE;
			return false;
		}
		if (!resultOk(vk().vkBindBufferMemory(device, buffer, memory, 0), "vkBindBufferMemory")) {
			freeDeviceMemory(memory);
			vk().vkDestroyBuffer(device, buffer, nullptr);
			buffer = VK_NULL_HANDLE;
			return false;
		}
		return true;
	}

	void destroyBuffer(VkBuffer& buffer, VkDeviceMemory& memory)
	{
		if (buffer != VK_NULL_HANDLE) {
			vk().vkDestroyBuffer(device, buffer, nullptr);
			buffer = VK_NULL_HANDLE;
		}
		freeDeviceMemory(memory);
	}

	bool createImage(
		int width,
		int height,
		VkFormat format,
		VkImageUsageFlags usage,
		std::uint32_t layers,
		VkImage& image,
		VkDeviceMemory& memory,
		std::uint32_t mipLevels = 1,
		VkImageCreateFlags createFlags = 0
	)
	{
		VkImageCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		info.flags = createFlags;
		info.imageType = VK_IMAGE_TYPE_2D;
		info.format = format;
		info.extent = VkExtent3D{static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), 1};
		info.mipLevels = mipLevels;
		info.arrayLayers = layers;
		info.samples = VK_SAMPLE_COUNT_1_BIT;
		info.tiling = VK_IMAGE_TILING_OPTIMAL;
		info.usage = usage;
		info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		if (!resultOk(vk().vkCreateImage(device, &info, nullptr, &image), "vkCreateImage")) {
			return false;
		}
		VkMemoryRequirements requirements{};
		vk().vkGetImageMemoryRequirements(device, image, &requirements);
		if (!allocateDeviceMemory(
				requirements.size,
				requirements.memoryTypeBits,
				VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
				memory,
				"No suitable Vulkan memory type for an image"
			)) {
			vk().vkDestroyImage(device, image, nullptr);
			image = VK_NULL_HANDLE;
			return false;
		}
		if (!resultOk(vk().vkBindImageMemory(device, image, memory, 0), "vkBindImageMemory")) {
			freeDeviceMemory(memory);
			vk().vkDestroyImage(device, image, nullptr);
			image = VK_NULL_HANDLE;
			return false;
		}
		return true;
	}

	void destroyImage(VkImage& image, VkDeviceMemory& memory, VkImageView& view)
	{
		if (view != VK_NULL_HANDLE) {
			vk().vkDestroyImageView(device, view, nullptr);
			view = VK_NULL_HANDLE;
		}
		if (image != VK_NULL_HANDLE) {
			vk().vkDestroyImage(device, image, nullptr);
			image = VK_NULL_HANDLE;
		}
		freeDeviceMemory(memory);
	}

	VkImageView createView(
		VkImage image,
		VkFormat format,
		VkImageAspectFlags aspect,
		VkImageViewType type,
		std::uint32_t baseLayer,
		std::uint32_t layerCount,
		std::uint32_t mipLevels
	)
	{
		VkImageViewCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		info.image = image;
		info.viewType = type;
		info.format = format;
		info.subresourceRange.aspectMask = aspect;
		info.subresourceRange.baseMipLevel = 0;
		info.subresourceRange.levelCount = mipLevels;
		info.subresourceRange.baseArrayLayer = baseLayer;
		info.subresourceRange.layerCount = layerCount;
		VkImageView view = VK_NULL_HANDLE;
		resultOk(vk().vkCreateImageView(device, &info, nullptr, &view), "vkCreateImageView");
		return view;
	}

	VkSampler createSampler(bool nearest, bool repeat)
	{
		VkSamplerCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
		info.magFilter = nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
		info.minFilter = nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
		info.mipmapMode = nearest ? VK_SAMPLER_MIPMAP_MODE_NEAREST : VK_SAMPLER_MIPMAP_MODE_LINEAR;
		info.addressModeU = repeat ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		info.addressModeV = info.addressModeU;
		info.addressModeW = info.addressModeU;
		info.minLod = 0.0f;
		info.maxLod = 16.0f;
		VkSampler sampler = VK_NULL_HANDLE;
		resultOk(vk().vkCreateSampler(device, &info, nullptr, &sampler), "vkCreateSampler");
		return sampler;
	}

	void transitionImage(
		VkImage image,
		VkImageAspectFlags aspect,
		VkImageLayout oldLayout,
		VkImageLayout newLayout,
		std::uint32_t baseMip,
		std::uint32_t mipLevels,
		std::uint32_t baseLayer,
		std::uint32_t layerCount
	)
	{
		VkImageMemoryBarrier barrier{};
		barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		barrier.oldLayout = oldLayout;
		barrier.newLayout = newLayout;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = image;
		barrier.subresourceRange.aspectMask = aspect;
		barrier.subresourceRange.baseMipLevel = baseMip;
		barrier.subresourceRange.levelCount = mipLevels;
		barrier.subresourceRange.baseArrayLayer = baseLayer;
		barrier.subresourceRange.layerCount = layerCount;
		barrier.srcAccessMask =
			oldLayout == VK_IMAGE_LAYOUT_UNDEFINED
				? 0
				: (oldLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
					   ? VK_ACCESS_TRANSFER_READ_BIT
					   : (oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
							  ? VK_ACCESS_SHADER_READ_BIT
							  : VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT));
		barrier.dstAccessMask = newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
									? VK_ACCESS_TRANSFER_WRITE_BIT
									: VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
		VkPipelineStageFlags sourceStage = oldLayout == VK_IMAGE_LAYOUT_UNDEFINED
											   ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
											   : (oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
													  ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
													  : VK_PIPELINE_STAGE_TRANSFER_BIT);
		VkPipelineStageFlags destinationStage =
			(newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL || newLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
				? VK_PIPELINE_STAGE_TRANSFER_BIT
				: VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		vk().vkCmdPipelineBarrier(uploadCommand, sourceStage, destinationStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
	}

	bool beginUpload()
	{
		if (!resultOk(vk().vkWaitForFences(device, 1, &uploadFence, VK_TRUE, UINT64_MAX), "upload fence")) {
			return false;
		}
		vk().vkResetFences(device, 1, &uploadFence);
		VkCommandBufferBeginInfo begin{};
		begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		if (!resultOk(vk().vkBeginCommandBuffer(uploadCommand, &begin), "upload command buffer")) {
			return false;
		}
		return true;
	}

	bool finishUpload()
	{
		if (!resultOk(vk().vkEndCommandBuffer(uploadCommand), "vkEndCommandBuffer")) {
			return false;
		}
		VkSubmitInfo submit{};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &uploadCommand;
		if (!resultOk(vk().vkQueueSubmit(queue, 1, &submit, uploadFence), "upload submit")) {
			return false;
		}
		return resultOk(vk().vkWaitForFences(device, 1, &uploadFence, VK_TRUE, UINT64_MAX), "upload completion");
	}

	bool uploadBuffer(VkBuffer destination, const void* data, VkDeviceSize size)
	{
		VkBuffer staging = VK_NULL_HANDLE;
		VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
		if (!createBuffer(
				size,
				VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				staging,
				stagingMemory
			)) {
			return false;
		}
		void* mapped = nullptr;
		if (!resultOk(vk().vkMapMemory(device, stagingMemory, 0, size, 0, &mapped), "vkMapMemory")) {
			destroyBuffer(staging, stagingMemory);
			return false;
		}
		std::memcpy(mapped, data, static_cast<std::size_t>(size));
		vk().vkUnmapMemory(device, stagingMemory);

		if (!beginUpload()) {
			destroyBuffer(staging, stagingMemory);
			return false;
		}
		VkBufferCopy region{};
		region.size = size;
		vk().vkCmdCopyBuffer(uploadCommand, staging, destination, 1, &region);
		const bool ok = finishUpload();
		destroyBuffer(staging, stagingMemory);
		return ok;
	}

	void createDescriptorPool()
	{
		VkDescriptorPoolSize sizes[3] = {};
		sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		sizes[0].descriptorCount = 512;
		sizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		sizes[1].descriptorCount = 8;
		sizes[2].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		sizes[2].descriptorCount = 8;
		VkDescriptorPoolCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		info.maxSets = 600;
		info.poolSizeCount = 3;
		info.pPoolSizes = sizes;
		VkDescriptorPool pool = VK_NULL_HANDLE;
		if (resultOk(vk().vkCreateDescriptorPool(device, &info, nullptr, &pool), "descriptor pool")) {
			descriptorPools.push_back(pool);
		}
	}

	VkDescriptorSet allocateDescriptor(VkDescriptorSetLayout layout)
	{
		VkDescriptorSetAllocateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		info.descriptorSetCount = 1;
		info.pSetLayouts = &layout;
		for (int attempt = 0; attempt < 2; ++attempt) {
			if (descriptorPools.empty()) {
				createDescriptorPool();
			}
			if (descriptorPools.empty()) {
				Vulkan::setVulkanError("Could not create a Vulkan descriptor pool");
				return VK_NULL_HANDLE;
			}
			info.descriptorPool = descriptorPools.back();
			VkDescriptorSet set = VK_NULL_HANDLE;
			VkResult result = vk().vkAllocateDescriptorSets(device, &info, &set);
			if (result == VK_SUCCESS) {
				return set;
			}
			if (attempt == 0) {
				createDescriptorPool();
				continue;
			}
			resultOk(result, "vkAllocateDescriptorSets");
			return VK_NULL_HANDLE;
		}
		return VK_NULL_HANDLE;
	}

	bool supportsExtensions(VkPhysicalDevice physicalDevice, const std::vector<const char*>& required)
	{
		std::uint32_t count = 0;
		vk().vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, nullptr);
		std::vector<VkExtensionProperties> available(count);
		vk().vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, available.data());
		for (const char* name : required) {
			bool found = false;
			for (const VkExtensionProperties& extension : available) {
				if (std::strcmp(extension.extensionName, name) == 0) {
					found = true;
					break;
				}
			}
			if (!found) {
				return false;
			}
		}
		return true;
	}

	bool selectPhysicalDevice(const std::vector<const char*>& required)
	{
		std::uint32_t count = 0;
		vk().vkEnumeratePhysicalDevices(instance, &count, nullptr);
		if (count == 0) {
			Vulkan::setVulkanError("No Vulkan physical device found");
			return false;
		}
		std::vector<VkPhysicalDevice> devices(count);
		vk().vkEnumeratePhysicalDevices(instance, &count, devices.data());
		for (VkPhysicalDevice candidate : devices) {
			if (!supportsExtensions(candidate, required)) {
				continue;
			}
			std::uint32_t familyCount = 0;
			vk().vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, nullptr);
			std::vector<VkQueueFamilyProperties> families(familyCount);
			vk().vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, families.data());
			for (std::uint32_t i = 0; i < familyCount; ++i) {
				if (!(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
					continue;
				}
				if (!offscreen) {
					VkBool32 present = VK_FALSE;
					vk().vkGetPhysicalDeviceSurfaceSupportKHR(candidate, i, surface, &present);
					if (present == VK_FALSE) {
						continue;
					}
				}
				physical = candidate;
				queueFamily = i;
				vk().vkGetPhysicalDeviceProperties(candidate, &deviceProperties);
				return true;
			}
		}
		Vulkan::setVulkanError("No Vulkan device with a graphics/present queue found");
		return false;
	}

	bool createSurface(void* nativeParent)
	{
#ifdef _WIN32
		VkWin32SurfaceCreateInfoKHR info{};
		info.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
		info.hinstance = GetModuleHandle(nullptr);
		info.hwnd = static_cast<HWND>(nativeParent);
		return resultOk(vk().vkCreateWin32SurfaceKHR(instance, &info, nullptr, &surface), "vkCreateWin32SurfaceKHR");
#else
		if (!nativeParent) {
			Vulkan::setVulkanError("No native X11 parent window for the Vulkan surface");
			return false;
		}
		display = XOpenDisplay(nullptr);
		if (!display) {
			Vulkan::setVulkanError("Could not open the X display for Vulkan");
			return false;
		}
		window = XCreateWindow(
			display,
			static_cast<Window>(reinterpret_cast<std::uintptr_t>(nativeParent)),
			0,
			0,
			requestedWidth,
			requestedHeight,
			0,
			CopyFromParent,
			InputOutput,
			CopyFromParent,
			0,
			nullptr
		);
		if (!window) {
			Vulkan::setVulkanError("Could not create the Vulkan X11 child window");
			return false;
		}
		XMapWindow(display, window);
		XSync(display, False);

		VkXlibSurfaceCreateInfoKHR info{};
		info.sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
		info.dpy = display;
		info.window = window;
		if (!resultOk(vk().vkCreateXlibSurfaceKHR(instance, &info, nullptr, &surface), "vkCreateXlibSurfaceKHR")) {
			return false;
		}
		return true;
#endif
	}

	bool pickSwapFormat()
	{
		std::uint32_t count = 0;
		vk().vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, nullptr);
		std::vector<VkSurfaceFormatKHR> formats(count);
		vk().vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, formats.data());
		if (formats.empty()) {
			Vulkan::setVulkanError("Surface has no Vulkan formats");
			return false;
		}
		for (const VkSurfaceFormatKHR& format : formats) {
			if (format.format == VK_FORMAT_B8G8R8A8_UNORM || format.format == VK_FORMAT_R8G8B8A8_UNORM) {
				swapFormat = format.format;
				swapColorSpace = format.colorSpace;
				return true;
			}
		}
		swapFormat = formats.front().format;
		swapColorSpace = formats.front().colorSpace;
		return true;
	}

	void destroyTargets()
	{
		if (!initialized && device == VK_NULL_HANDLE) {
			return;
		}
		for (VkFramebuffer framebuffer : swapchainFramebuffers) {
			vk().vkDestroyFramebuffer(device, framebuffer, nullptr);
		}
		swapchainFramebuffers.clear();
		if (targetFramebuffer != VK_NULL_HANDLE) {
			vk().vkDestroyFramebuffer(device, targetFramebuffer, nullptr);
			targetFramebuffer = VK_NULL_HANDLE;
		}
		for (VkImageView view : swapchainViews) {
			vk().vkDestroyImageView(device, view, nullptr);
		}
		swapchainViews.clear();
		swapchainImages.clear();
		if (swapchain != VK_NULL_HANDLE) {
			vk().vkDestroySwapchainKHR(device, swapchain, nullptr);
			swapchain = VK_NULL_HANDLE;
		}
		destroyImage(colorImage, colorMemory, colorView);
		destroyImage(depthImage, depthMemory, depthView);
	}

	bool recreateTargets()
	{
		destroyTargets();
		if (!offscreen) {
			VkSurfaceCapabilitiesKHR capabilities{};
			if (!resultOk(
					vk().vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &capabilities),
					"surface capabilities"
				)) {
				return false;
			}
			VkExtent2D extent = capabilities.currentExtent;
			if (extent.width == std::numeric_limits<std::uint32_t>::max()) {
				extent.width = static_cast<std::uint32_t>(requestedWidth);
				extent.height = static_cast<std::uint32_t>(requestedHeight);
			}
			extent.width =
				std::clamp(extent.width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width);
			extent.height =
				std::clamp(extent.height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height);
			if (extent.width == 0 || extent.height == 0) {
				Vulkan::setVulkanError("Surface has a zero-sized extent");
				return false;
			}
			swapExtent = extent;
			renderWidth = static_cast<int>(extent.width);
			renderHeight = static_cast<int>(extent.height);

			std::uint32_t imageCount = std::max(2u, capabilities.minImageCount);
			if (capabilities.maxImageCount > 0) {
				imageCount = std::min(imageCount, capabilities.maxImageCount);
			}
			std::uint32_t presentModeCount = 0;
			vk().vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &presentModeCount, nullptr);
			std::vector<VkPresentModeKHR> modes(presentModeCount);
			vk().vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &presentModeCount, modes.data());
			VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
			if (std::find(modes.begin(), modes.end(), presentMode) == modes.end() && !modes.empty()) {
				presentMode = modes.front();
			}

			VkSwapchainCreateInfoKHR info{};
			info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
			info.surface = surface;
			info.minImageCount = imageCount;
			info.imageFormat = swapFormat;
			info.imageColorSpace = swapColorSpace;
			info.imageExtent = extent;
			info.imageArrayLayers = 1;
			info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
			info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
			info.preTransform = capabilities.currentTransform;
			info.compositeAlpha = (capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
									  ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
									  : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
			info.presentMode = presentMode;
			info.clipped = VK_TRUE;
			if (!resultOk(vk().vkCreateSwapchainKHR(device, &info, nullptr, &swapchain), "vkCreateSwapchainKHR")) {
				return false;
			}
			std::uint32_t count = 0;
			vk().vkGetSwapchainImagesKHR(device, swapchain, &count, nullptr);
			swapchainImages.resize(count);
			vk().vkGetSwapchainImagesKHR(device, swapchain, &count, swapchainImages.data());
			swapchainViews.reserve(count);
			for (VkImage image : swapchainImages) {
				VkImageView view =
					createView(image, swapFormat, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_VIEW_TYPE_2D, 0, 1, 1);
				if (view == VK_NULL_HANDLE) {
					return false;
				}
				swapchainViews.push_back(view);
			}
			if (!createImage(
					renderWidth,
					renderHeight,
					kDepthFormat,
					VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
					1,
					depthImage,
					depthMemory
				)) {
				return false;
			}
			depthView = createView(depthImage, kDepthFormat, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_VIEW_TYPE_2D, 0, 1, 1);
			if (depthView == VK_NULL_HANDLE) {
				return false;
			}
			swapchainFramebuffers.reserve(swapchainViews.size());
			for (VkImageView view : swapchainViews) {
				VkImageView attachments[2] = {view, depthView};
				VkFramebufferCreateInfo framebufferInfo{};
				framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
				framebufferInfo.renderPass = renderPass;
				framebufferInfo.attachmentCount = 2;
				framebufferInfo.pAttachments = attachments;
				framebufferInfo.width = static_cast<std::uint32_t>(renderWidth);
				framebufferInfo.height = static_cast<std::uint32_t>(renderHeight);
				framebufferInfo.layers = 1;
				VkFramebuffer framebuffer = VK_NULL_HANDLE;
				if (!resultOk(
						vk().vkCreateFramebuffer(device, &framebufferInfo, nullptr, &framebuffer), "vkCreateFramebuffer"
					)) {
					return false;
				}
				swapchainFramebuffers.push_back(framebuffer);
			}
			return true;
		}

		renderWidth = std::max(1, requestedWidth);
		renderHeight = std::max(1, requestedHeight);
		if (!createImage(
				renderWidth,
				renderHeight,
				kColorFormat,
				VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
					VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
				1,
				colorImage,
				colorMemory
			)) {
			return false;
		}
		colorView = createView(colorImage, kColorFormat, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_VIEW_TYPE_2D, 0, 1, 1);
		if (!createImage(
				renderWidth,
				renderHeight,
				kDepthFormat,
				VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
				1,
				depthImage,
				depthMemory
			)) {
			return false;
		}
		depthView = createView(depthImage, kDepthFormat, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_VIEW_TYPE_2D, 0, 1, 1);
		VkImageView attachments[2] = {colorView, depthView};
		VkFramebufferCreateInfo framebufferInfo{};
		framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		framebufferInfo.renderPass = renderPass;
		framebufferInfo.attachmentCount = 2;
		framebufferInfo.pAttachments = attachments;
		framebufferInfo.width = static_cast<std::uint32_t>(renderWidth);
		framebufferInfo.height = static_cast<std::uint32_t>(renderHeight);
		framebufferInfo.layers = 1;
		return resultOk(
			vk().vkCreateFramebuffer(device, &framebufferInfo, nullptr, &targetFramebuffer), "offscreen framebuffer"
		);
	}

	bool createRenderPasses()
	{
		VkAttachmentDescription color{};
		color.format = offscreen ? kColorFormat : swapFormat;
		color.samples = VK_SAMPLE_COUNT_1_BIT;
		color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		color.finalLayout = offscreen ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

		VkAttachmentDescription depth{};
		depth.format = kDepthFormat;
		depth.samples = VK_SAMPLE_COUNT_1_BIT;
		depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

		VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
		VkAttachmentReference depthRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
		VkSubpassDescription subpass{};
		subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		subpass.colorAttachmentCount = 1;
		subpass.pColorAttachments = &colorRef;
		subpass.pDepthStencilAttachment = &depthRef;

		VkSubpassDependency dependency{};
		dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
		dependency.dstSubpass = 0;
		dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

		VkAttachmentDescription attachments[2] = {color, depth};
		VkRenderPassCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
		info.attachmentCount = 2;
		info.pAttachments = attachments;
		info.subpassCount = 1;
		info.pSubpasses = &subpass;
		info.dependencyCount = 1;
		info.pDependencies = &dependency;
		if (!resultOk(vk().vkCreateRenderPass(device, &info, nullptr, &renderPass), "main render pass")) {
			return false;
		}

		VkAttachmentDescription shadowAttachment = depth;
		shadowAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		shadowAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		shadowAttachment.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		VkAttachmentReference shadowRef{0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
		VkSubpassDescription shadowSubpass{};
		shadowSubpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		shadowSubpass.pDepthStencilAttachment = &shadowRef;
		VkSubpassDependency shadowDependency{};
		shadowDependency.srcSubpass = VK_SUBPASS_EXTERNAL;
		shadowDependency.dstSubpass = 0;
		shadowDependency.srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		shadowDependency.dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
		shadowDependency.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
		shadowDependency.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		VkRenderPassCreateInfo shadowInfo{};
		shadowInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
		shadowInfo.attachmentCount = 1;
		shadowInfo.pAttachments = &shadowAttachment;
		shadowInfo.subpassCount = 1;
		shadowInfo.pSubpasses = &shadowSubpass;
		shadowInfo.dependencyCount = 1;
		shadowInfo.pDependencies = &shadowDependency;
		return resultOk(vk().vkCreateRenderPass(device, &shadowInfo, nullptr, &shadowRenderPass), "shadow render pass");
	}

	bool createDescriptors()
	{
		VkDescriptorSetLayoutBinding commonBindings[11] = {};
		commonBindings[0].binding = 0;
		commonBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		commonBindings[0].descriptorCount = 1;
		commonBindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
		commonBindings[1].binding = 1;
		commonBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		commonBindings[1].descriptorCount = 1;
		commonBindings[1].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
		commonBindings[2].binding = 2;
		commonBindings[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		commonBindings[2].descriptorCount = 1;
		commonBindings[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		// Local-light shadow depth: perspective slots on 3..6, cube on 7..10.
		for (std::uint32_t binding = 3; binding < 11; ++binding) {
			commonBindings[binding].binding = binding;
			commonBindings[binding].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			commonBindings[binding].descriptorCount = 1;
			commonBindings[binding].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		}
		VkDescriptorSetLayoutCreateInfo commonInfo{};
		commonInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		commonInfo.bindingCount = 11;
		commonInfo.pBindings = commonBindings;
		if (!resultOk(
				vk().vkCreateDescriptorSetLayout(device, &commonInfo, nullptr, &commonLayout),
				"common descriptor layout"
			)) {
			return false;
		}

		VkDescriptorSetLayoutBinding textureBindings[2] = {};
		textureBindings[0].binding = 0;
		textureBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		textureBindings[0].descriptorCount = 1;
		textureBindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		textureBindings[1].binding = 1;
		textureBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		textureBindings[1].descriptorCount = 1;
		textureBindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		VkDescriptorSetLayoutCreateInfo textureInfo{};
		textureInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		textureInfo.bindingCount = 2;
		textureInfo.pBindings = textureBindings;
		if (!resultOk(
				vk().vkCreateDescriptorSetLayout(device, &textureInfo, nullptr, &textureLayout),
				"texture descriptor layout"
			)) {
			return false;
		}

		VkDescriptorSetLayout layouts[2] = {commonLayout, textureLayout};
		VkPushConstantRange range{};
		range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
		range.offset = 0;
		range.size = static_cast<std::uint32_t>(kPushConstantSize);
		VkPipelineLayoutCreateInfo layoutInfo{};
		layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		layoutInfo.setLayoutCount = 2;
		layoutInfo.pSetLayouts = layouts;
		layoutInfo.pushConstantRangeCount = 1;
		layoutInfo.pPushConstantRanges = &range;
		if (!resultOk(vk().vkCreatePipelineLayout(device, &layoutInfo, nullptr, &pipelineLayout), "pipeline layout")) {
			return false;
		}

		createDescriptorPool();
		uboAlignment = std::max<std::uint32_t>(256, deviceProperties.limits.minUniformBufferOffsetAlignment);
		sceneStride =
			static_cast<std::uint32_t>((sizeof(SceneUniform) + uboAlignment - 1) / uboAlignment) * uboAlignment;
		if (!createBuffer(
				static_cast<VkDeviceSize>(sceneStride) * 25,
				VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				sceneBuffer,
				sceneMemory
			)) {
			return false;
		}
		vk().vkMapMemory(device, sceneMemory, 0, static_cast<VkDeviceSize>(sceneStride) * 25, 0, &sceneMapped);

		if (!createBuffer(
				uboAlignment * kObjectSlots,
				VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				objectBuffer,
				objectMemory
			)) {
			return false;
		}
		vk().vkMapMemory(
			device, objectMemory, 0, static_cast<VkDeviceSize>(uboAlignment) * kObjectSlots, 0, &objectMapped
		);
		commonDescriptor = allocateDescriptor(commonLayout);
		if (commonDescriptor == VK_NULL_HANDLE) {
			return false;
		}

		VkDescriptorBufferInfo sceneInfo{};
		sceneInfo.buffer = sceneBuffer;
		sceneInfo.range = sizeof(SceneUniform);
		VkDescriptorBufferInfo objectInfo{};
		objectInfo.buffer = objectBuffer;
		objectInfo.range = sizeof(Mat4);
		VkWriteDescriptorSet writes[2] = {};
		writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[0].dstSet = commonDescriptor;
		writes[0].dstBinding = 0;
		writes[0].descriptorCount = 1;
		writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		writes[0].pBufferInfo = &sceneInfo;
		writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[1].dstSet = commonDescriptor;
		writes[1].dstBinding = 1;
		writes[1].descriptorCount = 1;
		writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		writes[1].pBufferInfo = &objectInfo;
		vk().vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
		return true;
	}

	void installTextureDescriptor(VulkanTexture* texture)
	{
		if (!texture || texture->descriptor == VK_NULL_HANDLE) {
			return;
		}
		VkDescriptorImageInfo image2D{};
		image2D.sampler = whiteSampler;
		image2D.imageView = white2DView;
		image2D.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		VkDescriptorImageInfo imageCube{};
		imageCube.sampler = whiteSampler;
		imageCube.imageView = whiteCubeView;
		imageCube.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		if (texture->view != VK_NULL_HANDLE) {
			if (texture->hasCubeFaces) {
				imageCube.sampler = texture->sampler;
				imageCube.imageView = texture->view;
			}
			else {
				image2D.sampler = texture->sampler;
				image2D.imageView = texture->view;
			}
		}
		VkWriteDescriptorSet writes[2] = {};
		writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[0].dstSet = texture->descriptor;
		writes[0].dstBinding = 0;
		writes[0].descriptorCount = 1;
		writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		writes[0].pImageInfo = &image2D;
		writes[1] = writes[0];
		writes[1].dstBinding = 1;
		writes[1].pImageInfo = &imageCube;
		vk().vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
	}

	bool createWhiteTextures()
	{
		if (!createImage(
				1,
				1,
				kColorFormat,
				VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
				6,
				whiteImage,
				whiteMemory
			)) {
			return false;
		}
		white2DView = createView(whiteImage, kColorFormat, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_VIEW_TYPE_2D, 0, 1, 1);
		whiteCubeView =
			createView(whiteImage, kColorFormat, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_VIEW_TYPE_CUBE, 0, 6, 1);
		whiteSampler = createSampler(false, false);
		if (white2DView == VK_NULL_HANDLE || whiteCubeView == VK_NULL_HANDLE || whiteSampler == VK_NULL_HANDLE) {
			return false;
		}

		const std::uint8_t white[4] = {255, 255, 255, 255};
		VkBuffer staging = VK_NULL_HANDLE;
		VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
		if (!createBuffer(
				6 * 4,
				VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				staging,
				stagingMemory
			)) {
			return false;
		}
		void* mapped = nullptr;
		vk().vkMapMemory(device, stagingMemory, 0, 6 * 4, 0, &mapped);
		for (int face = 0; face < 6; ++face) {
			std::memcpy(static_cast<std::uint8_t*>(mapped) + face * 4, white, 4);
		}
		vk().vkUnmapMemory(device, stagingMemory);

		if (!beginUpload()) {
			destroyBuffer(staging, stagingMemory);
			return false;
		}
		transitionImage(
			whiteImage,
			VK_IMAGE_ASPECT_COLOR_BIT,
			VK_IMAGE_LAYOUT_UNDEFINED,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			0,
			1,
			0,
			6
		);
		VkBufferImageCopy copies[6] = {};
		for (int face = 0; face < 6; ++face) {
			copies[face].bufferOffset = face * 4;
			copies[face].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			copies[face].imageSubresource.baseArrayLayer = static_cast<std::uint32_t>(face);
			copies[face].imageSubresource.layerCount = 1;
			copies[face].imageExtent = VkExtent3D{1, 1, 1};
		}
		vk().vkCmdCopyBufferToImage(
			uploadCommand, staging, whiteImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 6, copies
		);
		transitionImage(
			whiteImage,
			VK_IMAGE_ASPECT_COLOR_BIT,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			0,
			1,
			0,
			6
		);
		const bool ok = finishUpload();
		destroyBuffer(staging, stagingMemory);
		if (!ok) {
			return false;
		}

		VkDescriptorSet descriptor = allocateDescriptor(textureLayout);
		if (descriptor == VK_NULL_HANDLE) {
			return false;
		}
		whiteTexture = std::make_shared<VulkanTexture>();
		whiteTexture->textureWidth = 1;
		whiteTexture->textureHeight = 1;
		whiteTexture->sampler = whiteSampler;
		whiteTexture->view = white2DView;
		whiteTexture->descriptor = descriptor;
		textures.push_back(whiteTexture);
		installTextureDescriptor(whiteTexture.get());

		whiteCubeTexture = std::make_shared<VulkanTexture>();
		whiteCubeTexture->textureWidth = 1;
		whiteCubeTexture->textureHeight = 1;
		whiteCubeTexture->hasCubeFaces = true;
		whiteCubeTexture->sampler = whiteSampler;
		whiteCubeTexture->view = whiteCubeView;
		whiteCubeTexture->descriptor = descriptor;
		textures.push_back(whiteCubeTexture);
		// The white image and its views are owned by the renderer, not by these
		// lightweight Texture objects.
		whiteTexture->image = VK_NULL_HANDLE;
		whiteTexture->memory = VK_NULL_HANDLE;
		whiteCubeTexture->image = VK_NULL_HANDLE;
		whiteCubeTexture->memory = VK_NULL_HANDLE;
		// The sampler is owned by the renderer as well.
		whiteTexture->sampler = VK_NULL_HANDLE;
		whiteCubeTexture->sampler = VK_NULL_HANDLE;
		return true;
	}

	VkShaderModule moduleFor(const Shaders::Blob& blob)
	{
		auto found = shaderModules.find(&blob);
		if (found != shaderModules.end()) {
			return found->second;
		}
		VkShaderModuleCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		info.codeSize = blob.size * sizeof(std::uint32_t);
		info.pCode = blob.words;
		VkShaderModule module = VK_NULL_HANDLE;
		if (!resultOk(vk().vkCreateShaderModule(device, &info, nullptr, &module), "vkCreateShaderModule")) {
			return VK_NULL_HANDLE;
		}
		shaderModules.emplace(&blob, module);
		return module;
	}

	VkPipeline getPipeline(const PipelineKey& key)
	{
		auto found = pipelines.find(key);
		if (found != pipelines.end()) {
			return found->second;
		}

		const Shaders::Blob* vertex = &Shaders::mesh_vert;
		const Shaders::Blob* fragment = &Shaders::mesh_frag;
		switch (key.kind) {
		case PipelineKind::Line:
		case PipelineKind::Triangle:
			vertex = &Shaders::line_vert;
			fragment = &Shaders::line_frag;
			break;
		case PipelineKind::Sky:
			vertex = &Shaders::sky_vert;
			fragment = &Shaders::sky_frag;
			break;
		case PipelineKind::Celestial:
			vertex = &Shaders::celestial_vert;
			fragment = &Shaders::celestial_frag;
			break;
		case PipelineKind::Sprite:
			vertex = &Shaders::sprite_vert;
			fragment = &Shaders::sprite_frag;
			break;
		case PipelineKind::Shadow:
			vertex = &Shaders::shadow_vert;
			fragment = &Shaders::shadow_frag;
			break;
		case PipelineKind::Mesh:
			break;
		}

		VkPipelineShaderStageCreateInfo stages[2] = {};
		stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
		stages[0].module = moduleFor(*vertex);
		stages[0].pName = "main";
		stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
		stages[1].module = moduleFor(*fragment);
		stages[1].pName = "main";
		if (!stages[0].module || !stages[1].module) {
			return VK_NULL_HANDLE;
		}

		VkVertexInputBindingDescription binding{};
		binding.binding = 0;
		binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
		binding.stride = key.kind == PipelineKind::Sprite
							 ? sizeof(SpriteVertex)
							 : (key.kind == PipelineKind::Celestial ? sizeof(CelestialVertex) : sizeof(MeshVertex));
		std::vector<VkVertexInputAttributeDescription> attributes;
		auto attribute = [&attributes](std::uint32_t location, std::uint32_t offset, VkFormat format) {
			VkVertexInputAttributeDescription description{};
			description.location = location;
			description.binding = 0;
			description.format = format;
			description.offset = offset;
			attributes.push_back(description);
		};
		if (key.kind == PipelineKind::Sprite) {
			attribute(0, 0, VK_FORMAT_R32G32_SFLOAT);
			attribute(1, 8, VK_FORMAT_R32G32_SFLOAT);
			attribute(2, 16, VK_FORMAT_R32G32B32A32_SFLOAT);
		}
		else if (key.kind == PipelineKind::Celestial) {
			attribute(0, 0, VK_FORMAT_R32G32B32_SFLOAT);
			attribute(1, 12, VK_FORMAT_R32G32_SFLOAT);
		}
		else {
			attribute(0, 0, VK_FORMAT_R32G32B32_SFLOAT);
			if (key.kind != PipelineKind::Shadow) {
				attribute(1, 12, VK_FORMAT_R32G32B32_SFLOAT);
				attribute(2, 24, VK_FORMAT_R32G32_SFLOAT);
				attribute(3, 32, VK_FORMAT_R32G32B32A32_SFLOAT);
			}
		}
		VkPipelineVertexInputStateCreateInfo vertexInput{};
		vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
		vertexInput.vertexBindingDescriptionCount = 1;
		vertexInput.pVertexBindingDescriptions = &binding;
		vertexInput.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(attributes.size());
		vertexInput.pVertexAttributeDescriptions = attributes.data();

		VkPipelineInputAssemblyStateCreateInfo assembly{};
		assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
		assembly.topology =
			key.kind == PipelineKind::Line ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

		VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
		VkPipelineDynamicStateCreateInfo dynamic{};
		dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
		dynamic.dynamicStateCount = 2;
		dynamic.pDynamicStates = dynamicStates;

		VkViewport viewport{};
		viewport.width = static_cast<float>(renderWidth);
		viewport.height = static_cast<float>(renderHeight);
		viewport.maxDepth = 1.0f;
		VkRect2D scissor{{0, 0}, {static_cast<std::uint32_t>(renderWidth), static_cast<std::uint32_t>(renderHeight)}};
		VkPipelineViewportStateCreateInfo viewportState{};
		viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
		viewportState.viewportCount = 1;
		viewportState.pViewports = &viewport;
		viewportState.scissorCount = 1;
		viewportState.pScissors = &scissor;

		VkPipelineRasterizationStateCreateInfo rasterization{};
		rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
		rasterization.polygonMode = VK_POLYGON_MODE_FILL;
		rasterization.lineWidth = 1.0f;
		// Empirically CCW here: with the corrected view-projection and
		// this codebase's lookAt convention, authored front faces land
		// CCW in framebuffer space (CW culled every front face in tests).
		rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
		// Core Vulkan has no polygon offset; depth bias is its equivalent.
		// Materials with polygonOffset (decals) get a negative bias variant
		// so coplanar quads win the depth test against their surface.
		rasterization.depthBiasEnable =
			(key.kind == PipelineKind::Shadow || key.polygonOffset) ? VK_TRUE : VK_FALSE;
		rasterization.depthBiasConstantFactor = key.kind == PipelineKind::Shadow ? 1.5f : -2.0f;
		rasterization.depthBiasSlopeFactor = key.kind == PipelineKind::Shadow ? 2.0f : -2.0f;
		switch (key.kind) {
		case PipelineKind::Sky:
		case PipelineKind::Celestial:
		case PipelineKind::Sprite:
		case PipelineKind::Line:
		case PipelineKind::Triangle:
			rasterization.cullMode = VK_CULL_MODE_NONE;
			break;
		case PipelineKind::Shadow:
			rasterization.cullMode = VK_CULL_MODE_BACK_BIT;
			break;
		case PipelineKind::Mesh:
			rasterization.cullMode = key.doubleSided ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
			break;
		}

		VkPipelineMultisampleStateCreateInfo multisample{};
		multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
		multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

		VkPipelineDepthStencilStateCreateInfo depthStencil{};
		depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
		depthStencil.depthTestEnable = (key.kind == PipelineKind::Sprite || key.depthTest) ? VK_TRUE : VK_FALSE;
		depthStencil.depthWriteEnable = key.kind == PipelineKind::Sprite
											? VK_FALSE
											: (key.kind == PipelineKind::Shadow || key.depthWrite ? VK_TRUE : VK_FALSE);
		depthStencil.depthCompareOp = (key.kind == PipelineKind::Sky || key.kind == PipelineKind::Celestial)
										  ? VK_COMPARE_OP_LESS_OR_EQUAL
										  : VK_COMPARE_OP_LESS;

		VkPipelineColorBlendAttachmentState colorAttachment{};
		colorAttachment.colorWriteMask =
			VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
		colorAttachment.blendEnable = key.blend == BlendMode::None ? VK_FALSE : VK_TRUE;
		colorAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
		colorAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
		colorAttachment.colorBlendOp = VK_BLEND_OP_ADD;
		colorAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		colorAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
		if (key.blend == BlendMode::Additive) {
			colorAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
			colorAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
		}
		VkPipelineColorBlendStateCreateInfo colorBlend{};
		colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
		colorBlend.attachmentCount = key.kind == PipelineKind::Shadow ? 0 : 1;
		colorBlend.pAttachments = &colorAttachment;

		VkGraphicsPipelineCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
		info.stageCount = 2;
		info.pStages = stages;
		info.pVertexInputState = &vertexInput;
		info.pInputAssemblyState = &assembly;
		info.pViewportState = &viewportState;
		info.pRasterizationState = &rasterization;
		info.pMultisampleState = &multisample;
		info.pDepthStencilState = &depthStencil;
		info.pColorBlendState = &colorBlend;
		info.pDynamicState = &dynamic;
		info.layout = pipelineLayout;
		info.renderPass = key.kind == PipelineKind::Shadow ? shadowRenderPass : renderPass;
		info.subpass = 0;
		VkPipeline pipeline = VK_NULL_HANDLE;
		if (!resultOk(
				vk().vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline),
				"vkCreateGraphicsPipelines"
			)) {
			return VK_NULL_HANDLE;
		}
		pipelines.emplace(key, pipeline);
		return pipeline;
	}

	bool ensureShadowMap(int size)
	{
		if (shadowSize == size && shadowImage != VK_NULL_HANDLE) {
			return true;
		}
		if (shadowFramebuffer != VK_NULL_HANDLE) {
			vk().vkDestroyFramebuffer(device, shadowFramebuffer, nullptr);
			shadowFramebuffer = VK_NULL_HANDLE;
		}
		destroyImage(shadowImage, shadowMemory, shadowView);
		if (shadowSampler != VK_NULL_HANDLE) {
			vk().vkDestroySampler(device, shadowSampler, nullptr);
			shadowSampler = VK_NULL_HANDLE;
		}
		shadowSize = 0;
		if (!createImage(
				size,
				size,
				kDepthFormat,
				VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
				1,
				shadowImage,
				shadowMemory
			)) {
			return false;
		}
		shadowView = createView(shadowImage, kDepthFormat, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_VIEW_TYPE_2D, 0, 1, 1);
		shadowSampler = createSampler(true, false);
		VkFramebufferCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		info.renderPass = shadowRenderPass;
		info.attachmentCount = 1;
		info.pAttachments = &shadowView;
		info.width = static_cast<std::uint32_t>(size);
		info.height = static_cast<std::uint32_t>(size);
		info.layers = 1;
		if (!resultOk(vk().vkCreateFramebuffer(device, &info, nullptr, &shadowFramebuffer), "shadow framebuffer")) {
			return false;
		}
		if (!beginUpload()) {
			return false;
		}
		transitionImage(
			shadowImage,
			VK_IMAGE_ASPECT_DEPTH_BIT,
			VK_IMAGE_LAYOUT_UNDEFINED,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			0,
			1,
			0,
			1
		);
		if (!finishUpload()) {
			return false;
		}
		VkDescriptorImageInfo shadowInfo{};
		shadowInfo.sampler = shadowSampler;
		shadowInfo.imageView = shadowView;
		shadowInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		VkWriteDescriptorSet write{};
		write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write.dstSet = commonDescriptor;
		write.dstBinding = 2;
		write.descriptorCount = 1;
		write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		write.pImageInfo = &shadowInfo;
		vk().vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
		shadowSize = size;
		return true;
	}

	void ensureScratchBuffers(std::size_t vertexBytes, std::size_t indexBytes, std::size_t celestialBytes)
	{
		const VkDeviceSize alignedVertices = (static_cast<VkDeviceSize>(vertexBytes) + 15) & ~VkDeviceSize(15);
		const VkDeviceSize required = alignedVertices + indexBytes;
		if (required > transientCapacity) {
			destroyBuffer(transientBuffer, transientMemory);
			transientCapacity = std::max<VkDeviceSize>(1 << 20, required);
			createBuffer(
				transientCapacity,
				VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				transientBuffer,
				transientMemory
			);
		}
		transientVertexOffset = 0;
		transientIndexOffset = static_cast<std::uint32_t>(alignedVertices);
		if (celestialBytes > celestialCapacity) {
			destroyBuffer(celestialBuffer, celestialMemory);
			celestialCapacity = std::max<VkDeviceSize>(4096, celestialBytes);
			createBuffer(
				celestialCapacity,
				VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				celestialBuffer,
				celestialMemory
			);
		}
		celestialOffset = 0;

		if (skyBuffer == VK_NULL_HANDLE) {
			// The sky pipeline draws a unit cube scaled by the camera
			// far-scale uniform; vertex data was never created before.
			constexpr float corners[8][3] = {
				{-1.0f, -1.0f, -1.0f},
				{1.0f, -1.0f, -1.0f},
				{1.0f, 1.0f, -1.0f},
				{-1.0f, 1.0f, -1.0f},
				{-1.0f, -1.0f, 1.0f},
				{1.0f, -1.0f, 1.0f},
				{1.0f, 1.0f, 1.0f},
				{-1.0f, 1.0f, 1.0f},
			};
			constexpr int faces[36] = {0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1,
									   1, 5, 6, 1, 6, 2, 2, 6, 7, 2, 7, 3, 3, 7, 4, 3, 4, 0};
			if (createBuffer(
					kSkyVertexCount * sizeof(MeshVertex),
					VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
					VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
					skyBuffer,
					skyMemory
				)) {
				void* mapped = nullptr;
				if (resultOk(vk().vkMapMemory(device, skyMemory, 0, kSkyVertexCount * sizeof(MeshVertex), 0, &mapped), "sky map")) {
					MeshVertex* vertices = static_cast<MeshVertex*>(mapped);
					for (std::uint32_t i = 0; i < kSkyVertexCount; ++i) {
						vertices[i] = MeshVertex{};
						const float* corner = corners[faces[i]];
						vertices[i].position[0] = corner[0];
						vertices[i].position[1] = corner[1];
						vertices[i].position[2] = corner[2];
					}
					vk().vkUnmapMemory(device, skyMemory);
				}
			}
		}
	}

	std::uint32_t writeObject(const Mat4& transform)
	{
		if (!objectMapped || objectSlotCapacity == 0) {
			return 0;
		}
		const std::uint32_t slot = objectSlot++ % objectSlotCapacity;
		std::memcpy(static_cast<std::uint8_t*>(objectMapped) + slot * uboAlignment, transform.m, sizeof(transform.m));
		return slot * uboAlignment;
	}

	void uploadSceneUniforms()
	{
		SceneUniform uniforms{};
		const Mat4 correction = [] {
			Mat4 value;
			for (float& valueEntry : value.m) {
				valueEntry = 0.0f;
			}
			value.m[0] = 1.0f;
			// Negate Y: GL conventions are y-up, Vulkan clip space is y-down.
			value.m[5] = -1.0f;
			value.m[10] = 0.5f;
			value.m[15] = 1.0f;
			value.m[14] = 0.5f;
			return value;
		}();
		viewProjection = correction * camera.viewProjection();
		copyMat4(uniforms.viewProjection, viewProjection);

		const Vec3 forward = Vec3(camera.view.m[2], camera.view.m[6], camera.view.m[10]) * -1.0f;
		const Vec3 focus = camera.position + forward.normalized() * std::min(camera.farPlane * 0.35f, 300.0f);
		const Vec3 towardLight = light.direction.normalized();
		const float shadowRange = std::max(50.0f, std::min(light.shadowDistance, 2000.0f));
		const Vec3 lightPosition = focus + towardLight * shadowRange;
		const float halfExtent = shadowRange * 0.85f;
		// The correction maps GL-style depth (-1..1) into Vulkan's 0..1
		// range. It must apply to the light matrix too: without it the
		// near half of the light frustum clips away in the shadow pass
		// and receiver depths compare against the wrong half, which
		// showed up as long acne streaks from the sun.
		lightViewProjection = correction *
							  Mat4::ortho(-halfExtent, halfExtent, -halfExtent, halfExtent, 1.0f, shadowRange * 2.0f) *
							  Mat4::lookAt(lightPosition, focus, Vec3(0.0f, 1.0f, 0.0f));
		copyMat4(uniforms.lightViewProjection, lightViewProjection);

		const float skyScale = std::max(camera.farPlane * 0.45f, 100.0f);
		uniforms.cameraPosition[0] = camera.position.x;
		uniforms.cameraPosition[1] = camera.position.y;
		uniforms.cameraPosition[2] = camera.position.z;
		uniforms.cameraPosition[3] = skyScale;
		copyColor(uniforms.lightDirection, Color4(towardLight.x, towardLight.y, towardLight.z, 0.0f));
		uniforms.lightDirection[3] =
			(light.shadowsEnabled && light.shadowTechnique != ShadowTechnique::None && shadowSize > 0) ? 1.0f : 0.0f;
		copyColor(
			uniforms.lightColor,
			Color4(
				light.color.r * light.sunTint.r,
				light.color.g * light.sunTint.g,
				light.color.b * light.sunTint.b,
				light.shadowBias
			)
		);
		copyColor(uniforms.ambientTop, light.ambientTop);
		copyColor(uniforms.ambientBottom, light.ambientBottom);
		uniforms.params[0] = static_cast<float>(std::clamp(light.shadowPcfQuality, 0, 3));
		uniforms.params[1] = light.starsVisible ? 1.0f : 0.0f;
		uniforms.params[2] = 1.0f / static_cast<float>(std::max(1, shadowSize));
		// World-space normal bias of one shadow texel (floor), raised to
		// the configured normal bias when better-bias is enabled.
		const float texelBias = shadowSize > 0 ? (2.0f * halfExtent) / shadowSize : 0.0f;
		uniforms.params[3] = light.shadowBetterBias ? std::max(light.shadowNormalBias, texelBias) : texelBias;
		uniforms.celestialParams[0] = light.sunRaysAlpha;
		uniforms.celestialParams[1] = light.sunAngularSize;
		uniforms.celestialParams[2] = light.moonBrightness;

		const std::size_t count = std::min<std::size_t>(kMaxLocalLights, light.localLights.size());
		for (std::size_t i = 0; i < count; ++i) {
			const LocalLight& source = light.localLights[i];
			LightUniform& target = uniforms.lights[i];
			target.posRange[0] = source.position.x;
			target.posRange[1] = source.position.y;
			target.posRange[2] = source.position.z;
			target.posRange[3] = source.range;
			target.dirAngle[0] = source.direction.x;
			target.dirAngle[1] = source.direction.y;
			target.dirAngle[2] = source.direction.z;
			target.dirAngle[3] = std::cos(source.angleDegrees * 0.5f * 3.14159265f / 180.0f);
			target.rightHalfWidth[0] = source.right.x;
			target.rightHalfWidth[1] = source.right.y;
			target.rightHalfWidth[2] = source.right.z;
			target.rightHalfWidth[3] = source.halfWidth;
			target.upHalfHeight[0] = source.up.x;
			target.upHalfHeight[1] = source.up.y;
			target.upHalfHeight[2] = source.up.z;
			target.upHalfHeight[3] = source.halfHeight;
			target.colorBrightness[0] = source.color.r;
			target.colorBrightness[1] = source.color.g;
			target.colorBrightness[2] = source.color.b;
			target.colorBrightness[3] = source.brightness;
			target.meta[0] =
				source.type == LocalLightType::Point ? 0.0f : (source.type == LocalLightType::Spot ? 1.0f : 2.0f);
		}

		// Local-light shadow slots: nearest casting lights win, mirroring
		// the GL backend. Per-pass view-projections go into scratch copies
		// 1..24 of the scene UBO (slot*6+face), bound dynamically by the
		// shadow pipeline; cube faces use plain proj*view (direction-based
		// sampling needs no Y correction), perspective uses the corrected
		// matrix like the directional shadow.
		localShadowLightIndex.fill(-1);
		localShadowCube.fill(false);
		Mat4 scratchViewProjections[24];
		bool scratchFilled[24] = {};
		{
			const bool shadowsOn = light.shadowsEnabled && light.shadowTechnique != ShadowTechnique::None;
			const auto finiteVec = [](const Vec3& v) {
				return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
			};
			std::vector<std::size_t> candidates;
			for (std::size_t i = 0; i < count && shadowsOn; ++i) {
				const LocalLight& source = light.localLights[i];
				const bool valid = finiteVec(source.position) && finiteVec(source.direction) &&
								   finiteVec(source.right) && finiteVec(source.up) &&
								   std::isfinite(source.brightness) && std::isfinite(source.range) &&
								   std::isfinite(source.angleDegrees) && source.range > 0.0f &&
								   source.brightness > 0.0f &&
								   source.color.r + source.color.g + source.color.b > 0.0f;
				if (source.castShadows && valid) {
					candidates.push_back(i);
				}
			}
			std::sort(candidates.begin(), candidates.end(), [&](std::size_t a, std::size_t b) {
				const Vec3 deltaA = light.localLights[a].position - camera.position;
				const Vec3 deltaB = light.localLights[b].position - camera.position;
				return dot(deltaA, deltaA) < dot(deltaB, deltaB);
			});
			if (candidates.size() > 4) {
				candidates.resize(4);
			}
			const float pi = 3.14159265f;
			static const Vec3 cubeForward[6] = {
				Vec3(1, 0, 0), Vec3(-1, 0, 0), Vec3(0, 1, 0), Vec3(0, -1, 0), Vec3(0, 0, 1), Vec3(0, 0, -1)
			};
			static const Vec3 cubeUp[6] = {
				Vec3(0, -1, 0), Vec3(0, -1, 0), Vec3(0, 0, 1), Vec3(0, 0, -1), Vec3(0, -1, 0), Vec3(0, -1, 0)
			};
			for (std::size_t slot = 0; slot < candidates.size(); ++slot) {
				const std::size_t lightIndex = candidates[slot];
				const LocalLight& source = light.localLights[lightIndex];
				const bool cube = source.type == LocalLightType::Point;
				localShadowLightIndex[slot] = static_cast<int>(lightIndex);
				localShadowCube[slot] = cube;
				uniforms.lights[lightIndex].meta[1] = static_cast<float>(slot) + 1.0f;
				uniforms.lights[lightIndex].meta[2] = cube ? 2.0f : 1.0f;
				uniforms.localShadowMeta[slot][0] = 1.0f;
				uniforms.localShadowMeta[slot][1] = cube ? 1.0f : 0.0f;
				uniforms.localShadowMeta[slot][2] = source.range;
				if (cube) {
					const Mat4 projection =
						Mat4::perspective(pi * 0.5f, 1.0f, 0.05f, std::max(source.range, 0.1f));
					for (int face = 0; face < 6; ++face) {
						const Mat4 view =
							Mat4::lookAt(source.position, source.position + cubeForward[face], cubeUp[face]);
						scratchViewProjections[slot * 6 + face] = projection * view;
						scratchFilled[slot * 6 + face] = true;
					}
				}
				else {
					Vec3 direction = source.direction.normalized();
					if (direction.length() < 0.001f) {
						direction = Vec3(0.0f, 0.0f, -1.0f);
					}
					Vec3 up = source.up - direction * dot(direction, source.up);
					if (up.length() < 0.001f) {
						up = std::abs(direction.y) > 0.9f ? Vec3(1.0f, 0.0f, 0.0f) : Vec3(0.0f, 1.0f, 0.0f);
						up = up - direction * dot(direction, up);
					}
					up = up.normalized();
					const float halfAngle = std::clamp(source.angleDegrees * 0.5f, 0.5f, 89.0f);
					float aspect = 1.0f;
					if (source.type == LocalLightType::Surface && source.halfHeight > 0.001f) {
						aspect = std::clamp(
							source.halfWidth / std::max(source.halfHeight, 0.001f), 0.05f, 20.0f
						);
					}
					const Mat4 viewProjection = correction *
												Mat4::perspective(
													halfAngle * 2.0f * pi / 180.0f,
													aspect,
													0.05f,
													std::max(source.range, 0.1f)
												) *
												Mat4::lookAt(source.position, source.position + direction, up);
					copyMat4(uniforms.localShadowVP[slot], viewProjection);
					scratchViewProjections[slot * 6] = viewProjection;
					scratchFilled[slot * 6] = true;
				}
			}
		}
		// Create local shadow textures and publish their descriptors BEFORE
		// recording begins (updating a set already bound in the recorded
		// directional pass is unreliable on some drivers).
		{
			const int perspectiveSize = std::clamp(light.shadowMapSize / 2, 256, 1024);
			const int cubeSize = std::max(64, perspectiveSize / 2);
			for (int slot = 0; slot < 4; ++slot) {
				if (localShadowLightIndex[slot] < 0) {
					continue;
				}
				const bool cube = localShadowCube[slot];
				ensureLocalShadowTexture(slot, cube, cube ? cubeSize : perspectiveSize);
			}
			updateLocalShadowDescriptors();
		}
		std::memcpy(sceneMapped, &uniforms, sizeof(uniforms));
		for (std::size_t i = 0; i < 24; ++i) {
			if (!scratchFilled[i]) {
				continue;
			}
			SceneUniform scratch = uniforms;
			copyMat4(scratch.lightViewProjection, scratchViewProjections[i]);
			std::memcpy(
				static_cast<std::uint8_t*>(sceneMapped) + sceneStride * (1 + i), &scratch, sizeof(scratch)
			);
		}
	}

	void buildCelestialGeometry()
	{
		celestialVertices.clear();
		celestialRanges.clear();
		const Vec3 right(camera.view.m[0], camera.view.m[4], camera.view.m[8]);
		const Vec3 up(camera.view.m[1], camera.view.m[5], camera.view.m[9]);
		const float distance = std::max(100.0f, camera.farPlane * 0.7f);
		auto addQuad =
			[this, &right, &up, distance](
				const TextureRef& texture, const Vec3& direction, float angularSize, const Color4& tint, BlendMode blend
			) {
				auto typed = std::dynamic_pointer_cast<VulkanTexture>(texture);
				if (!typed || typed->hasCubeFaces || tint.a <= 0.0f) {
					return;
				}
				const float size = distance * std::tan(angularSize * 0.5f * 3.14159265f / 180.0f);
				const Vec3 center = camera.position + direction.normalized() * distance;
				const Vec3 corners[4] = {
					center - right * size + up * size,
					center + right * size + up * size,
					center + right * size - up * size,
					center - right * size - up * size,
				};
				const float uvs[4][2] = {{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}};
				const std::uint32_t indices[6] = {0, 1, 2, 0, 2, 3};
				const std::uint32_t first = static_cast<std::uint32_t>(celestialVertices.size());
				for (std::uint32_t index : indices) {
					CelestialVertex vertex;
					const Vec3& corner = corners[index];
					vertex.position[0] = corner.x;
					vertex.position[1] = corner.y;
					vertex.position[2] = corner.z;
					vertex.uv[0] = uvs[index][0];
					vertex.uv[1] = uvs[index][1];
					celestialVertices.push_back(vertex);
				}
				celestialRanges.push_back({first, 6, typed->descriptor, tint, blend});
			};
		addQuad(sunTexture, light.sunPosition, light.sunAngularSize, light.sunTint, BlendMode::Alpha);
		addQuad(
			moonTexture, light.moonPosition, 10.0f, Color4(1.0f, 1.0f, 1.0f, light.moonBrightness), BlendMode::Alpha
		);
		addQuad(
			sunRaysTexture,
			light.sunPosition,
			light.sunAngularSize * 5.0f,
			Color4(light.sunTint.r, light.sunTint.g, light.sunTint.b, light.sunRaysAlpha),
			BlendMode::Additive
		);
	}

	void releaseMesh(const std::shared_ptr<VulkanMesh>& mesh)
	{
		if (!mesh || device == VK_NULL_HANDLE) {
			return;
		}
		// Buffers may still be referenced by the in-flight frame; releases
		// are rare (cache flush / teardown), so wait for the device.
		vk().vkDeviceWaitIdle(device);
		std::erase(meshes, mesh);
		destroyBuffer(mesh->vertexBuffer, mesh->vertexMemory);
		destroyBuffer(mesh->indexBuffer, mesh->indexMemory);
	}

	void releaseTexture(const std::shared_ptr<VulkanTexture>& texture)
	{
		if (!texture || texture == whiteTexture || texture == whiteCubeTexture || device == VK_NULL_HANDLE) {
			return;
		}
		vk().vkDeviceWaitIdle(device);
		std::erase(textures, texture);
		if (texture->view != VK_NULL_HANDLE) {
			vk().vkDestroyImageView(device, texture->view, nullptr);
			texture->view = VK_NULL_HANDLE;
		}
		if (texture->sampler != VK_NULL_HANDLE) {
			vk().vkDestroySampler(device, texture->sampler, nullptr);
			texture->sampler = VK_NULL_HANDLE;
		}
		destroyImage(texture->image, texture->memory, texture->view);
		texture->image = VK_NULL_HANDLE;
	}

	bool acquireImage()
	{
		VkResult result =
			vk().vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, imageAvailable, VK_NULL_HANDLE, &currentImage);
		if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
			return true;
		}
		if (result == VK_ERROR_OUT_OF_DATE_KHR) {
			if (recreateTargets()) {
				result = vk().vkAcquireNextImageKHR(
					device, swapchain, UINT64_MAX, imageAvailable, VK_NULL_HANDLE, &currentImage
				);
				return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
			}
		}
		resultOk(result, "vkAcquireNextImageKHR");
		return false;
	}

	bool initialize(void* nativeParent)
	{
		V& vkApi = vk();
		if (!vkApi.loadGlobal()) {
			return false;
		}
		std::uint32_t extensionCount = 0;
		vkApi.vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr);
		std::vector<VkExtensionProperties> instanceExtensions(extensionCount);
		vkApi.vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, instanceExtensions.data());
		auto hasInstanceExtension = [&instanceExtensions](const char* name) {
			for (const VkExtensionProperties& extension : instanceExtensions) {
				if (std::strcmp(extension.extensionName, name) == 0) {
					return true;
				}
			}
			return false;
		};

		std::vector<const char*> enabledExtensions;
		if (!offscreen) {
			const char* surfaceExtension =
#ifdef _WIN32
				VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
#else
				VK_KHR_XLIB_SURFACE_EXTENSION_NAME;
#endif
			for (const char* name : {VK_KHR_SURFACE_EXTENSION_NAME, surfaceExtension}) {
				if (!hasInstanceExtension(name)) {
					Vulkan::setVulkanError("Vulkan instance extension unavailable");
					return false;
				}
				enabledExtensions.push_back(name);
			}
		}

		VkApplicationInfo application{};
		application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
		application.pApplicationName = "OpenRBX";
		application.applicationVersion = 1;
		application.pEngineName = "RBX::Graphics Vulkan";
		application.engineVersion = 1;
		application.apiVersion = VK_API_VERSION_1_1;
		VkInstanceCreateInfo instanceInfo{};
		instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
		instanceInfo.pApplicationInfo = &application;
		instanceInfo.enabledExtensionCount = static_cast<std::uint32_t>(enabledExtensions.size());
		instanceInfo.ppEnabledExtensionNames = enabledExtensions.data();
		if (!resultOk(vkApi.vkCreateInstance(&instanceInfo, nullptr, &instance), "vkCreateInstance")) {
			return false;
		}
		if (!vkApi.loadInstance(instance)) {
			return false;
		}

		if (!offscreen && !createSurface(nativeParent)) {
			return false;
		}
		std::vector<const char*> deviceExtensions;
		if (!offscreen) {
			deviceExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
		}
		if (!selectPhysicalDevice(deviceExtensions)) {
			return false;
		}
		if (!offscreen && !pickSwapFormat()) {
			return false;
		}

		const float priority = 1.0f;
		VkDeviceQueueCreateInfo queueInfo{};
		queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
		queueInfo.queueFamilyIndex = queueFamily;
		queueInfo.queueCount = 1;
		queueInfo.pQueuePriorities = &priority;
		VkDeviceCreateInfo deviceInfo{};
		deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
		deviceInfo.queueCreateInfoCount = 1;
		deviceInfo.pQueueCreateInfos = &queueInfo;
		deviceInfo.enabledExtensionCount = static_cast<std::uint32_t>(deviceExtensions.size());
		deviceInfo.ppEnabledExtensionNames = deviceExtensions.data();
		if (!resultOk(vkApi.vkCreateDevice(physical, &deviceInfo, nullptr, &device), "vkCreateDevice")) {
			return false;
		}
		vkApi.vkGetDeviceQueue(device, queueFamily, 0, &queue);

		VkCommandPoolCreateInfo poolInfo{};
		poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		poolInfo.queueFamilyIndex = queueFamily;
		if (!resultOk(vkApi.vkCreateCommandPool(device, &poolInfo, nullptr, &commandPool), "vkCreateCommandPool")) {
			return false;
		}
		VkCommandBufferAllocateInfo buffersInfo{};
		buffersInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		buffersInfo.commandPool = commandPool;
		buffersInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		buffersInfo.commandBufferCount = 3;
		VkCommandBuffer buffers[3] = {};
		if (!resultOk(vkApi.vkAllocateCommandBuffers(device, &buffersInfo, buffers), "vkAllocateCommandBuffers")) {
			return false;
		}
		frameCommand = buffers[0];
		uploadCommand = buffers[1];
		readbackCommand = buffers[2];

		VkFenceCreateInfo fenceInfo{};
		fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
		fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
		if (!resultOk(vkApi.vkCreateFence(device, &fenceInfo, nullptr, &frameFence), "frame fence") ||
			!resultOk(vkApi.vkCreateFence(device, &fenceInfo, nullptr, &uploadFence), "upload fence") ||
			!resultOk(vkApi.vkCreateFence(device, &fenceInfo, nullptr, &readbackFence), "readback fence")) {
			return false;
		}
		VkSemaphoreCreateInfo semaphoreInfo{};
		semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
		if (!resultOk(vkApi.vkCreateSemaphore(device, &semaphoreInfo, nullptr, &imageAvailable), "image semaphore") ||
			!resultOk(vkApi.vkCreateSemaphore(device, &semaphoreInfo, nullptr, &renderFinished), "render semaphore")) {
			return false;
		}

		if (!createRenderPasses() || !createDescriptors() || !createWhiteTextures() || !recreateTargets()) {
			return false;
		}
		initialized = true;
		return true;
	}
	std::shared_ptr<VulkanTexture> createTextureInternal(const TextureDesc* faces, int faceCount)
	{
		const TextureDesc& first = faces[0];
		const int width = std::max(1, first.width);
		const int height = std::max(1, first.height);
		const std::uint32_t layers = faceCount == 6 ? 6u : 1u;
		const std::uint32_t maxMip =
			1u + static_cast<std::uint32_t>(std::log2(static_cast<float>(std::max(1, std::min(width, height)))));
		const std::uint32_t mipLevels = first.generateMipmaps ? maxMip : 1u;
		const VkDeviceSize faceBytes = static_cast<VkDeviceSize>(width) * height * 4;
		std::vector<std::uint8_t> pixels(static_cast<std::size_t>(faceBytes * layers));
		// Vulkan layer order is +X,-X,+Y,-Y,+Z,-Z; the TextureDesc face
		// order is front(-Z), back(+Z), left(-X), right(+X), up(+Y), down(-Y).
		static const int layerToApiFace[6] = {3, 2, 4, 5, 1, 0};
		for (int layer = 0; layer < faceCount; ++layer) {
			const int face = faceCount == 6 ? layerToApiFace[layer] : layer;
			const TextureDesc& source = faces[face];
			const std::uint8_t* input = static_cast<const std::uint8_t*>(source.pixels);
			std::uint8_t* output = pixels.data() + static_cast<std::size_t>(layer * faceBytes);
			const int copyWidth = std::min(width, std::max(0, source.width));
			const int copyHeight = std::min(height, std::max(0, source.height));
			const int sourceChannels = source.channels != 0 ? source.channels
				: (source.format == TextureFormat::RGBA8 ? 4 : (source.format == TextureFormat::Alpha8 ? 1 : 3));
			for (int row = 0; row < copyHeight; ++row) {
				for (int col = 0; col < copyWidth; ++col) {
					const std::size_t pixel = static_cast<std::size_t>(row) * static_cast<std::size_t>(source.width) + col;
					std::uint8_t* dst = output + (static_cast<std::size_t>(row) * width + col) * 4;
					if (!input) {
						dst[0] = dst[1] = dst[2] = dst[3] = 255;
					}
					else if (sourceChannels == 1 && source.format != TextureFormat::Alpha8) {
						dst[0] = dst[1] = dst[2] = input[pixel];
						dst[3] = 255;
					}
					else if (source.format == TextureFormat::RGB8) {
						dst[0] = input[pixel * 3 + 0];
						dst[1] = input[pixel * 3 + 1];
						dst[2] = input[pixel * 3 + 2];
						dst[3] = 255;
					}
					else if (source.format == TextureFormat::Alpha8) {
						dst[0] = dst[1] = dst[2] = 255;
						dst[3] = input[pixel];
					}
					else {
						std::memcpy(dst, input + pixel * 4, 4);
					}
				}
			}
		}

		VkImage image = VK_NULL_HANDLE;
		VkDeviceMemory memory = VK_NULL_HANDLE;
		if (!createImage(
				width,
				height,
				kColorFormat,
				VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
				layers,
				image,
				memory,
				mipLevels,
				faceCount == 6 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : VkImageCreateFlags(0)
			)) {
			return nullptr;
		}
		VkImageView view = createView(
			image,
			kColorFormat,
			VK_IMAGE_ASPECT_COLOR_BIT,
			faceCount == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D,
			0,
			layers,
			mipLevels
		);
		VkSampler sampler = createSampler(first.nearest, first.repeat);
		VkDescriptorSet descriptor = allocateDescriptor(textureLayout);
		if (view == VK_NULL_HANDLE || sampler == VK_NULL_HANDLE || descriptor == VK_NULL_HANDLE) {
			if (view) {
				vk().vkDestroyImageView(device, view, nullptr);
			}
			if (sampler) {
				vk().vkDestroySampler(device, sampler, nullptr);
			}
			destroyImage(image, memory, view);
			return nullptr;
		}

		VkBuffer staging = VK_NULL_HANDLE;
		VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
		if (!createBuffer(
				pixels.size(),
				VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				staging,
				stagingMemory
			)) {
			vk().vkDestroyImageView(device, view, nullptr);
			vk().vkDestroySampler(device, sampler, nullptr);
			destroyImage(image, memory, view);
			return nullptr;
		}
		void* mapped = nullptr;
		vk().vkMapMemory(device, stagingMemory, 0, pixels.size(), 0, &mapped);
		std::memcpy(mapped, pixels.data(), pixels.size());
		vk().vkUnmapMemory(device, stagingMemory);

		if (!beginUpload()) {
			destroyBuffer(staging, stagingMemory);
			return nullptr;
		}
		transitionImage(
			image,
			VK_IMAGE_ASPECT_COLOR_BIT,
			VK_IMAGE_LAYOUT_UNDEFINED,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			0,
			mipLevels,
			0,
			layers
		);
		std::vector<VkBufferImageCopy> copies(faceCount);
		for (int face = 0; face < faceCount; ++face) {
			copies[face].bufferOffset = static_cast<VkDeviceSize>(face) * faceBytes;
			copies[face].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			copies[face].imageSubresource.mipLevel = 0;
			copies[face].imageSubresource.baseArrayLayer = static_cast<std::uint32_t>(face);
			copies[face].imageSubresource.layerCount = 1;
			copies[face].imageExtent =
				VkExtent3D{static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), 1};
		}
		vk().vkCmdCopyBufferToImage(
			uploadCommand,
			staging,
			image,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			static_cast<std::uint32_t>(copies.size()),
			copies.data()
		);
		for (std::uint32_t layer = 0; layer < layers; ++layer) {
			transitionImage(
				image,
				VK_IMAGE_ASPECT_COLOR_BIT,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				0,
				1,
				layer,
				1
			);
			for (std::uint32_t level = 1; level < mipLevels; ++level) {
				const std::uint32_t sourceWidth = std::max(1u, static_cast<std::uint32_t>(width) >> (level - 1));
				const std::uint32_t sourceHeight = std::max(1u, static_cast<std::uint32_t>(height) >> (level - 1));
				const std::uint32_t targetWidth = std::max(1u, static_cast<std::uint32_t>(width) >> level);
				const std::uint32_t targetHeight = std::max(1u, static_cast<std::uint32_t>(height) >> level);
				transitionImage(
					image,
					VK_IMAGE_ASPECT_COLOR_BIT,
					VK_IMAGE_LAYOUT_UNDEFINED,
					VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
					level,
					1,
					layer,
					1
				);
				VkImageBlit blit{};
				blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				blit.srcSubresource.mipLevel = level - 1;
				blit.srcSubresource.baseArrayLayer = layer;
				blit.srcSubresource.layerCount = 1;
				blit.srcOffsets[1] =
					VkOffset3D{static_cast<std::int32_t>(sourceWidth), static_cast<std::int32_t>(sourceHeight), 1};
				blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				blit.dstSubresource.mipLevel = level;
				blit.dstSubresource.baseArrayLayer = layer;
				blit.dstSubresource.layerCount = 1;
				blit.dstOffsets[1] =
					VkOffset3D{static_cast<std::int32_t>(targetWidth), static_cast<std::int32_t>(targetHeight), 1};
				vk().vkCmdBlitImage(
					uploadCommand,
					image,
					VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
					image,
					VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
					1,
					&blit,
					VK_FILTER_LINEAR
				);
				transitionImage(
					image,
					VK_IMAGE_ASPECT_COLOR_BIT,
					VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
					VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
					level,
					1,
					layer,
					1
				);
			}
			transitionImage(
				image,
				VK_IMAGE_ASPECT_COLOR_BIT,
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				0,
				mipLevels,
				layer,
				1
			);
		}
		const bool uploaded = finishUpload();
		destroyBuffer(staging, stagingMemory);
		if (!uploaded) {
			vk().vkDestroyImageView(device, view, nullptr);
			vk().vkDestroySampler(device, sampler, nullptr);
			destroyImage(image, memory, view);
			return nullptr;
		}

		auto texture = std::make_shared<VulkanTexture>();
		texture->textureWidth = width;
		texture->textureHeight = height;
		texture->hasCubeFaces = faceCount == 6;
		texture->alpha = first.format == TextureFormat::RGBA8 || first.format == TextureFormat::Alpha8;
		texture->image = image;
		texture->memory = memory;
		texture->view = view;
		texture->sampler = sampler;
		texture->descriptor = descriptor;
		texture->mipLevels = mipLevels;
		textures.push_back(texture);
		installTextureDescriptor(texture.get());
		return texture;
	}

	std::shared_ptr<VulkanMesh> createMeshInternal(const MeshData& data)
	{
		if (data.vertices.empty() || data.indices.empty()) {
			return nullptr;
		}
		std::vector<MeshVertex> vertices(data.vertices.size());
		AABox bounds = data.hasBounds ? data.bounds : AABox();
		for (std::size_t i = 0; i < data.vertices.size(); ++i) {
			const Vertex& source = data.vertices[i];
			MeshVertex& target = vertices[i];
			target.position[0] = source.x;
			target.position[1] = source.y;
			target.position[2] = source.z;
			target.normal[0] = source.nx;
			target.normal[1] = source.ny;
			target.normal[2] = source.nz;
			target.uv[0] = source.u;
			target.uv[1] = source.v;
			target.color[0] = static_cast<float>(source.color & 0xff) / 255.0f;
			target.color[1] = static_cast<float>((source.color >> 8) & 0xff) / 255.0f;
			target.color[2] = static_cast<float>((source.color >> 16) & 0xff) / 255.0f;
			target.color[3] = static_cast<float>((source.color >> 24) & 0xff) / 255.0f;
			if (!data.hasBounds) {
				const Vec3 position(source.x, source.y, source.z);
				bounds.minimum = i == 0 ? position : min(bounds.minimum, position);
				bounds.maximum = i == 0 ? position : max(bounds.maximum, position);
			}
		}
		auto mesh = std::make_shared<VulkanMesh>();
		mesh->meshBounds = bounds;
		mesh->triangleCountValue = data.indices.size() / 3;
		mesh->indexCount = static_cast<std::uint32_t>(data.indices.size());
		if (!createBuffer(
				vertices.size() * sizeof(MeshVertex),
				VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
				VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
				mesh->vertexBuffer,
				mesh->vertexMemory
			) ||
			!uploadBuffer(mesh->vertexBuffer, vertices.data(), vertices.size() * sizeof(MeshVertex))) {
			destroyBuffer(mesh->vertexBuffer, mesh->vertexMemory);
			return nullptr;
		}
		if (!createBuffer(
				data.indices.size() * sizeof(std::uint32_t),
				VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
				VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
				mesh->indexBuffer,
				mesh->indexMemory
			) ||
			!uploadBuffer(mesh->indexBuffer, data.indices.data(), data.indices.size() * sizeof(std::uint32_t))) {
			destroyBuffer(mesh->vertexBuffer, mesh->vertexMemory);
			destroyBuffer(mesh->indexBuffer, mesh->indexMemory);
			return nullptr;
		}
		meshes.push_back(mesh);
		return mesh;
	}

	void growObjectBufferIfNeeded()
	{
		// Object transforms are written once per mesh/caster/sprite per
		// frame; the ring must hold a whole frame or early draws are
		// overwritten before execution. Runs after the previous frame's
		// fence wait (see recordFrame), so recreating is safe.
		const std::size_t needed = pendingMeshes.size() * 2 + pendingSprites.size() + 64;
		if (needed <= objectSlotCapacity) {
			return;
		}
		std::uint32_t newCapacity = objectSlotCapacity;
		while (newCapacity < needed) {
			newCapacity *= 2;
		}
		if (objectMapped) {
			vk().vkUnmapMemory(device, objectMemory);
			objectMapped = nullptr;
		}
		destroyBuffer(objectBuffer, objectMemory);
		if (!createBuffer(
				static_cast<VkDeviceSize>(uboAlignment) * newCapacity,
				VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				objectBuffer,
				objectMemory
			)) {
			return;
		}
		vk().vkMapMemory(device, objectMemory, 0, static_cast<VkDeviceSize>(uboAlignment) * newCapacity, 0, &objectMapped);
		VkDescriptorBufferInfo objectInfo{};
		objectInfo.buffer = objectBuffer;
		objectInfo.range = sizeof(Mat4);
		VkWriteDescriptorSet write{};
		write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write.dstSet = commonDescriptor;
		write.dstBinding = 1;
		write.descriptorCount = 1;
		write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		write.pBufferInfo = &objectInfo;
		vk().vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
		objectSlotCapacity = newCapacity;
	}

	bool prepareScratchData()
	{
		growObjectBufferIfNeeded();
		std::size_t vertexBytes = 0;
		std::size_t indexBytes = 0;
		std::size_t spriteCount = 0;
		for (const PendingMesh& pending : pendingMeshes) {
			if (!pending.transient) {
				continue;
			}
			vertexBytes += pending.cpuVertices.size() * sizeof(MeshVertex);
			indexBytes += pending.cpuIndices.size() * sizeof(std::uint32_t);
		}
		for (const PendingSprite& sprite : pendingSprites) {
			(void) sprite;
			++spriteCount;
		}
		vertexBytes += spriteCount * 6 * sizeof(SpriteVertex);
		buildCelestialGeometry();
		ensureScratchBuffers(vertexBytes, indexBytes, celestialVertices.size() * sizeof(CelestialVertex));

		transientVertexOffsets.clear();
		transientIndexOffsets.clear();
		spriteVertexOffsets.clear();
		std::uint32_t vertexOffset = 0;
		std::uint32_t indexOffset = transientIndexOffset;
		if (transientBuffer != VK_NULL_HANDLE) {
			void* mapped = nullptr;
			vk().vkMapMemory(device, transientMemory, 0, transientCapacity, 0, &mapped);
			for (const PendingMesh& pending : pendingMeshes) {
				if (!pending.transient) {
					transientVertexOffsets.push_back(0);
					transientIndexOffsets.push_back(0);
					continue;
				}
				std::vector<MeshVertex> converted(pending.cpuVertices.size());
				for (std::size_t i = 0; i < pending.cpuVertices.size(); ++i) {
					const Vertex& source = pending.cpuVertices[i];
					MeshVertex& target = converted[i];
					target.position[0] = source.x;
					target.position[1] = source.y;
					target.position[2] = source.z;
					target.normal[0] = source.nx;
					target.normal[1] = source.ny;
					target.normal[2] = source.nz;
					target.uv[0] = source.u;
					target.uv[1] = source.v;
					target.color[0] = static_cast<float>(source.color & 0xff) / 255.0f;
					target.color[1] = static_cast<float>((source.color >> 8) & 0xff) / 255.0f;
					target.color[2] = static_cast<float>((source.color >> 16) & 0xff) / 255.0f;
					target.color[3] = static_cast<float>((source.color >> 24) & 0xff) / 255.0f;
				}
				std::memcpy(
					static_cast<std::uint8_t*>(mapped) + vertexOffset,
					converted.data(),
					converted.size() * sizeof(MeshVertex)
				);
				std::memcpy(
					static_cast<std::uint8_t*>(mapped) + indexOffset,
					pending.cpuIndices.data(),
					pending.cpuIndices.size() * sizeof(std::uint32_t)
				);
				transientVertexOffsets.push_back(vertexOffset);
				transientIndexOffsets.push_back(indexOffset);
				vertexOffset += static_cast<std::uint32_t>(converted.size() * sizeof(MeshVertex));
				indexOffset += static_cast<std::uint32_t>(pending.cpuIndices.size() * sizeof(std::uint32_t));
			}
			for (const PendingSprite& sprite : pendingSprites) {
				const std::uint32_t white = packColor(Color4::white());
				const float colors[4] = {
					static_cast<float>(white & 0xff) / 255.0f,
					static_cast<float>((white >> 8) & 0xff) / 255.0f,
					static_cast<float>((white >> 16) & 0xff) / 255.0f,
					static_cast<float>((white >> 24) & 0xff) / 255.0f
				};
				const float positions[4][2] = {
					{sprite.destination.x0, sprite.destination.y0},
					{sprite.destination.x1, sprite.destination.y0},
					{sprite.destination.x1, sprite.destination.y1},
					{sprite.destination.x0, sprite.destination.y1},
				};
				const float uvs[4][2] = {
					{sprite.source.x0, sprite.source.y0},
					{sprite.source.x1, sprite.source.y0},
					{sprite.source.x1, sprite.source.y1},
					{sprite.source.x0, sprite.source.y1},
				};
				const std::uint32_t indices[6] = {0, 1, 2, 0, 2, 3};
				SpriteVertex quad[6] = {};
				for (std::size_t i = 0; i < 6; ++i) {
					const std::uint32_t corner = indices[i];
					quad[i].position[0] = positions[corner][0];
					quad[i].position[1] = positions[corner][1];
					quad[i].uv[0] = uvs[corner][0];
					quad[i].uv[1] = uvs[corner][1];
					std::memcpy(quad[i].color, colors, sizeof(colors));
				}
				std::memcpy(static_cast<std::uint8_t*>(mapped) + vertexOffset, quad, sizeof(quad));
				spriteVertexOffsets.push_back(vertexOffset);
				vertexOffset += sizeof(quad);
			}
			vk().vkUnmapMemory(device, transientMemory);
		}
		if (celestialBuffer != VK_NULL_HANDLE && !celestialVertices.empty()) {
			void* mapped = nullptr;
			vk().vkMapMemory(device, celestialMemory, 0, celestialCapacity, 0, &mapped);
			std::memcpy(mapped, celestialVertices.data(), celestialVertices.size() * sizeof(CelestialVertex));
			vk().vkUnmapMemory(device, celestialMemory);
		}
		return true;
	}

	void bindCommon(VkCommandBuffer command, std::uint32_t sceneOffset, std::uint32_t dynamicOffset)
	{
		const std::uint32_t offsets[2] = {sceneOffset, dynamicOffset};
		vk().vkCmdBindDescriptorSets(
			command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 0, 1, &commonDescriptor, 2, offsets
		);
	}

	void push(
		VkCommandBuffer command, const Color4& tint, float unlit, float vertexColor, float alphaTest, float specular
	)
	{
		PushConstants constants{};
		copyColor(constants.tint, tint);
		constants.flags[0] = unlit;
		constants.flags[1] = vertexColor;
		constants.flags[2] = alphaTest;
		constants.flags[3] = specular;
		vk().vkCmdPushConstants(
			command,
			pipelineLayout,
			VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
			0,
			static_cast<std::uint32_t>(sizeof(constants)),
			&constants
		);
	}

	void setViewport(VkCommandBuffer command, int width, int height)
	{
		VkViewport viewport{};
		viewport.width = static_cast<float>(width);
		viewport.height = static_cast<float>(height);
		viewport.maxDepth = 1.0f;
		VkRect2D scissor{{0, 0}, {static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)}};
		vk().vkCmdSetViewport(command, 0, 1, &viewport);
		vk().vkCmdSetScissor(command, 0, 1, &scissor);
	}

	void bindGeometry(
		VkCommandBuffer command,
		VkBuffer vertices,
		VkBuffer indices,
		VkDeviceSize vertexOffset,
		VkDeviceSize indexOffset,
		VkIndexType indexType
	)
	{
		vk().vkCmdBindVertexBuffers(command, 0, 1, &vertices, &vertexOffset);
		vk().vkCmdBindIndexBuffer(command, indices, indexOffset, indexType);
	}

	void destroyLocalShadowTexture(LocalShadowTexture& texture)
	{
		for (VkFramebuffer framebuffer : texture.framebuffers) {
			if (framebuffer != VK_NULL_HANDLE) {
				vk().vkDestroyFramebuffer(device, framebuffer, nullptr);
			}
		}
		for (VkImageView faceView : texture.faceViews) {
			if (faceView != VK_NULL_HANDLE) {
				vk().vkDestroyImageView(device, faceView, nullptr);
			}
		}
		if (texture.sampler != VK_NULL_HANDLE) {
			vk().vkDestroySampler(device, texture.sampler, nullptr);
		}
		destroyImage(texture.image, texture.memory, texture.view);
		texture = LocalShadowTexture{};
	}

	bool ensureFallbackDepth()
	{
		if (fallbackDepthImage != VK_NULL_HANDLE) {
			return true;
		}
		if (!createImage(
				1,
				1,
				kDepthFormat,
				VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
				6,
				fallbackDepthImage,
				fallbackDepthMemory,
				1,
				VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT
			)) {
			return false;
		}
		fallbackDepth2DView =
			createView(fallbackDepthImage, kDepthFormat, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_VIEW_TYPE_2D, 0, 1, 1);
		fallbackDepthCubeView =
			createView(fallbackDepthImage, kDepthFormat, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_VIEW_TYPE_CUBE, 0, 6, 1);
		fallbackDepthSampler = createSampler(true, false);
		if (fallbackDepth2DView == VK_NULL_HANDLE || fallbackDepthCubeView == VK_NULL_HANDLE ||
			fallbackDepthSampler == VK_NULL_HANDLE) {
			return false;
		}
		localShadowDescriptorsDirty = true;
		return true;
	}

	void updateLocalShadowDescriptors()
	{
		if (!localShadowDescriptorsDirty || !ensureFallbackDepth()) {
			return;
		}
		VkDescriptorImageInfo infos[8] = {};
		VkWriteDescriptorSet writes[8] = {};
		for (int slot = 0; slot < 4; ++slot) {
			const LocalShadowTexture& texture = localShadowTextures[slot];
			const bool perspReady = texture.image != VK_NULL_HANDLE && !texture.cube;
			const bool cubeReady = texture.image != VK_NULL_HANDLE && texture.cube;
			infos[slot].sampler = perspReady ? texture.sampler : fallbackDepthSampler;
			infos[slot].imageView = perspReady ? texture.view : fallbackDepth2DView;
			infos[slot].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			infos[4 + slot].sampler = cubeReady ? texture.sampler : fallbackDepthSampler;
			infos[4 + slot].imageView = cubeReady ? texture.view : fallbackDepthCubeView;
			infos[4 + slot].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		}
		for (std::uint32_t i = 0; i < 8; ++i) {
			writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[i].dstSet = commonDescriptor;
			writes[i].dstBinding = 3 + i;
			writes[i].descriptorCount = 1;
			writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			writes[i].pImageInfo = &infos[i];
		}
		vk().vkUpdateDescriptorSets(device, 8, writes, 0, nullptr);
		localShadowDescriptorsDirty = false;
	}

	bool ensureLocalShadowTexture(int slot, bool cube, int size)
	{
		LocalShadowTexture& texture = localShadowTextures[slot];
		if (texture.image != VK_NULL_HANDLE && texture.cube == cube && texture.size == size) {
			return true;
		}
		// Only called from recordLocalShadowPass, after the previous
		// frame's fence wait, so destroying the old maps is safe.
		destroyLocalShadowTexture(texture);
		const std::uint32_t layers = cube ? 6 : 1;
		if (!createImage(
				static_cast<std::uint32_t>(size),
				static_cast<std::uint32_t>(size),
				kDepthFormat,
				VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
				layers,
				texture.image,
				texture.memory,
				1,
				cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : VkImageCreateFlags(0)
			)) {
			return false;
		}
		texture.view = createView(
			texture.image,
			kDepthFormat,
			VK_IMAGE_ASPECT_DEPTH_BIT,
			cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D,
			0,
			layers,
			1
		);
		texture.sampler = createSampler(true, false);
		texture.size = size;
		texture.cube = cube;
		if (texture.view == VK_NULL_HANDLE || texture.sampler == VK_NULL_HANDLE) {
			destroyLocalShadowTexture(texture);
			return false;
		}
		const int faces = cube ? 6 : 1;
		for (int face = 0; face < faces; ++face) {
			VkImageView attachment = texture.view;
			if (cube) {
				texture.faceViews[face] = createView(
					texture.image, kDepthFormat, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_VIEW_TYPE_2D,
					static_cast<std::uint32_t>(face), 1, 1
				);
				attachment = texture.faceViews[face];
			}
			VkFramebufferCreateInfo info{};
			info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
			info.renderPass = shadowRenderPass;
			info.attachmentCount = 1;
			info.pAttachments = &attachment;
			info.width = static_cast<std::uint32_t>(size);
			info.height = static_cast<std::uint32_t>(size);
			info.layers = 1;
			if (attachment == VK_NULL_HANDLE ||
				!resultOk(vk().vkCreateFramebuffer(device, &info, nullptr, &texture.framebuffers[face]), "local shadow framebuffer")) {
				destroyLocalShadowTexture(texture);
				return false;
			}
		}
		localShadowDescriptorsDirty = true;
		updateLocalShadowDescriptors();
		return true;
	}

	void recordLocalShadowPass()
	{
		updateLocalShadowDescriptors();
		bool anyAssigned = false;
		for (int slot : localShadowLightIndex) {
			anyAssigned = anyAssigned || slot >= 0;
		}
		if (!anyAssigned) {
			return;
		}
		PipelineKey key;
		key.kind = PipelineKind::Shadow;
		key.depthWrite = true;
		VkPipeline pipeline = getPipeline(key);
		if (pipeline == VK_NULL_HANDLE) {
			return;
		}
		struct Caster
		{
			const PendingMesh* pending;
			VulkanMesh* mesh;
			AABox bounds;
		};
		std::vector<Caster> casters;
		for (const PendingMesh& pending : pendingMeshes) {
			if (pending.transient || pending.lines || !pending.mesh || pending.material.unlit ||
				!pending.material.castShadows || pending.material.blend == BlendMode::Additive) {
				continue;
			}
			auto mesh = std::dynamic_pointer_cast<VulkanMesh>(pending.mesh);
			if (!mesh || mesh->vertexBuffer == VK_NULL_HANDLE) {
				continue;
			}
			const AABox& source = mesh->bounds();
			AABox bounds(
				Vec3(pending.transform.m[12], pending.transform.m[13], pending.transform.m[14]),
				Vec3(pending.transform.m[12], pending.transform.m[13], pending.transform.m[14])
			);
			for (int corner = 0; corner < 8; ++corner) {
				const Vec3 local(
					(corner & 1) ? source.maximum.x : source.minimum.x,
					(corner & 2) ? source.maximum.y : source.minimum.y,
					(corner & 4) ? source.maximum.z : source.minimum.z
				);
				const Vec3 world(
					pending.transform.m[0] * local.x + pending.transform.m[4] * local.y +
						pending.transform.m[8] * local.z + pending.transform.m[12],
					pending.transform.m[1] * local.x + pending.transform.m[5] * local.y +
						pending.transform.m[9] * local.z + pending.transform.m[13],
					pending.transform.m[2] * local.x + pending.transform.m[6] * local.y +
						pending.transform.m[10] * local.z + pending.transform.m[14]
				);
				bounds.minimum.x = std::min(bounds.minimum.x, world.x);
				bounds.minimum.y = std::min(bounds.minimum.y, world.y);
				bounds.minimum.z = std::min(bounds.minimum.z, world.z);
				bounds.maximum.x = std::max(bounds.maximum.x, world.x);
				bounds.maximum.y = std::max(bounds.maximum.y, world.y);
				bounds.maximum.z = std::max(bounds.maximum.z, world.z);
			}
			casters.push_back({&pending, mesh.get(), bounds});
		}
		if (casters.empty()) {
			return;
		}

		const int perspectiveSize = std::clamp(light.shadowMapSize / 2, 256, 1024);
		const int cubeSize = std::max(64, perspectiveSize / 2);
		VkClearValue clear{};
		clear.depthStencil.depth = 1.0f;
		for (int slot = 0; slot < 4; ++slot) {
			const int lightIndex = localShadowLightIndex[slot];
			if (lightIndex < 0) {
				continue;
			}
			const LocalLight& local = light.localLights[static_cast<std::size_t>(lightIndex)];
			const bool cube = localShadowCube[slot];
			const int size = cube ? cubeSize : perspectiveSize;
			if (!ensureLocalShadowTexture(slot, cube, size)) {
				continue;
			}
			LocalShadowTexture& texture = localShadowTextures[slot];
			const int faces = cube ? 6 : 1;
			for (int face = 0; face < faces; ++face) {
				VkRenderPassBeginInfo begin{};
				begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
				begin.renderPass = shadowRenderPass;
				begin.framebuffer = texture.framebuffers[face];
				begin.renderArea = {{0, 0}, {static_cast<std::uint32_t>(size), static_cast<std::uint32_t>(size)}};
				begin.clearValueCount = 1;
				begin.pClearValues = &clear;
				vk().vkCmdBeginRenderPass(frameCommand, &begin, VK_SUBPASS_CONTENTS_INLINE);
				vk().vkCmdBindPipeline(frameCommand, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
				setViewport(frameCommand, size, size);
				const std::uint32_t sceneOffset = sceneStride * (1 + slot * 6 + face);
				for (const Caster& caster : casters) {
					const Vec3 delta = caster.bounds.center() - local.position;
					const float reach = local.range + caster.bounds.radius();
					if (dot(delta, delta) > reach * reach) {
						continue;
					}
					bindCommon(frameCommand, sceneOffset, writeObject(caster.pending->transform));
					bindGeometry(frameCommand, caster.mesh->vertexBuffer, caster.mesh->indexBuffer, 0, 0, VK_INDEX_TYPE_UINT32);
					vk().vkCmdDrawIndexed(frameCommand, caster.mesh->indexCount, 1, 0, 0, 0);
					++stats.drawCalls;
					stats.triangles += caster.mesh->indexCount / 3;
				}
				vk().vkCmdEndRenderPass(frameCommand);
			}
		}
	}

	void recordShadowPass()
	{
		VkClearValue clear{};
		clear.depthStencil.depth = 1.0f;
		VkRenderPassBeginInfo begin{};
		begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		begin.renderPass = shadowRenderPass;
		begin.framebuffer = shadowFramebuffer;
		begin.renderArea = {{0, 0}, {static_cast<std::uint32_t>(shadowSize), static_cast<std::uint32_t>(shadowSize)}};
		begin.clearValueCount = 1;
		begin.pClearValues = &clear;
		vk().vkCmdBeginRenderPass(frameCommand, &begin, VK_SUBPASS_CONTENTS_INLINE);
		PipelineKey key;
		key.kind = PipelineKind::Shadow;
		key.depthWrite = true;
		VkPipeline pipeline = getPipeline(key);
		if (pipeline == VK_NULL_HANDLE) {
			vk().vkCmdEndRenderPass(frameCommand);
			return;
		}
		vk().vkCmdBindPipeline(frameCommand, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
		setViewport(frameCommand, shadowSize, shadowSize);
		for (const PendingMesh& pending : pendingMeshes) {
			if (!pending.material.castShadows || pending.transient || pending.material.unlit) {
				continue;
			}
			auto mesh = std::dynamic_pointer_cast<VulkanMesh>(pending.mesh);
			if (!mesh || mesh->vertexBuffer == VK_NULL_HANDLE) {
				continue;
			}
			bindCommon(frameCommand, 0, writeObject(pending.transform));
			bindGeometry(frameCommand, mesh->vertexBuffer, mesh->indexBuffer, 0, 0, VK_INDEX_TYPE_UINT32);
			vk().vkCmdDrawIndexed(frameCommand, mesh->indexCount, 1, 0, 0, 0);
			++stats.drawCalls;
			stats.triangles += mesh->indexCount / 3;
		}
		vk().vkCmdEndRenderPass(frameCommand);

		VkImageMemoryBarrier barrier{};
		barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = shadowImage;
		barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		barrier.subresourceRange.levelCount = 1;
		barrier.subresourceRange.layerCount = 1;
		barrier.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		vk().vkCmdPipelineBarrier(
			frameCommand,
			VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			0,
			0,
			nullptr,
			0,
			nullptr,
			1,
			&barrier
		);
	}

	void recordMesh(const PendingMesh& pending, std::size_t transientIndex)
	{
		auto typed = std::dynamic_pointer_cast<VulkanMesh>(pending.mesh);
		if (!pending.transient && !typed) {
			return;
		}
		PipelineKey key;
		key.kind =
			pending.lines ? PipelineKind::Line : (pending.transient ? PipelineKind::Triangle : PipelineKind::Mesh);
		key.blend = pending.material.blend;
		auto texture = std::dynamic_pointer_cast<VulkanTexture>(pending.material.texture);
		key.textured = texture && !texture->hasCubeFaces;
		key.alphaTest = pending.material.alphaTest;
		key.doubleSided = pending.material.doubleSided;
		key.polygonOffset = pending.material.polygonOffset != 0.0f;
		key.depthWrite = pending.material.depthWrite && pending.material.blend == BlendMode::None;
		key.depthTest = pending.material.depthTest;
		VkPipeline pipeline = getPipeline(key);
		if (pipeline == VK_NULL_HANDLE) {
			return;
		}
		vk().vkCmdBindPipeline(frameCommand, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
		bindCommon(frameCommand, 0, writeObject(pending.transform));
		VkDescriptorSet descriptor = texture && !texture->hasCubeFaces && whiteTexture
										 ? texture->descriptor
										 : (whiteTexture ? whiteTexture->descriptor : VK_NULL_HANDLE);
		if (descriptor != VK_NULL_HANDLE) {
			vk().vkCmdBindDescriptorSets(
				frameCommand, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 1, 1, &descriptor, 0, nullptr
			);
		}
		push(
			frameCommand,
			pending.material.color,
			pending.material.unlit ? 1.0f : 0.0f,
			pending.material.useVertexColor ? 1.0f : 0.0f,
			pending.material.alphaTest ? 1.0f : 0.0f,
			pending.material.specular
		);
		if (pending.transient) {
			bindGeometry(
				frameCommand,
				transientBuffer,
				transientBuffer,
				transientVertexOffsets[transientIndex],
				transientIndexOffsets[transientIndex],
				VK_INDEX_TYPE_UINT32
			);
			vk().vkCmdDrawIndexed(frameCommand, static_cast<std::uint32_t>(pending.cpuIndices.size()), 1, 0, 0, 0);
			stats.triangles += pending.lines ? 0 : pending.cpuIndices.size() / 3;
		}
		else {
			bindGeometry(frameCommand, typed->vertexBuffer, typed->indexBuffer, 0, 0, VK_INDEX_TYPE_UINT32);
			vk().vkCmdDrawIndexed(frameCommand, typed->indexCount, 1, 0, 0, 0);
			stats.triangles += typed->indexCount / 3;
		}
		++stats.drawCalls;
	}

	void recordMainPass(VkFramebuffer framebuffer)
	{
		VkClearValue clear[2] = {};
		clear[0].color.float32[0] = camera.clearColor.r;
		clear[0].color.float32[1] = camera.clearColor.g;
		clear[0].color.float32[2] = camera.clearColor.b;
		clear[0].color.float32[3] = camera.clearColor.a;
		clear[1].depthStencil.depth = 1.0f;
		VkRenderPassBeginInfo begin{};
		begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		begin.renderPass = renderPass;
		begin.framebuffer = framebuffer;
		begin.renderArea = {
			{0, 0}, {static_cast<std::uint32_t>(renderWidth), static_cast<std::uint32_t>(renderHeight)}
		};
		begin.clearValueCount = 2;
		begin.pClearValues = clear;
		vk().vkCmdBeginRenderPass(frameCommand, &begin, VK_SUBPASS_CONTENTS_INLINE);
		setViewport(frameCommand, renderWidth, renderHeight);

		auto sky = std::dynamic_pointer_cast<VulkanTexture>(skyBox);
		if (sky && sky->hasCubeFaces && skyBuffer != VK_NULL_HANDLE) {
			PipelineKey key;
			key.kind = PipelineKind::Sky;
			key.depthWrite = false;
			VkPipeline pipeline = getPipeline(key);
			if (pipeline != VK_NULL_HANDLE) {
				vk().vkCmdBindPipeline(frameCommand, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
				bindCommon(frameCommand, 0, writeObject(Mat4::identity()));
				VkDescriptorSet set = sky->descriptor;
				vk().vkCmdBindDescriptorSets(
					frameCommand, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 1, 1, &set, 0, nullptr
				);
				push(frameCommand, Color4::white(), 0.0f, 0.0f, 0.0f, 0.0f);
				VkDeviceSize zero = 0;
				vk().vkCmdBindVertexBuffers(frameCommand, 0, 1, &skyBuffer, &zero);
				vk().vkCmdDraw(frameCommand, kSkyVertexCount, 1, 0, 0);
				++stats.drawCalls;
			}
		}

		if (!celestialRanges.empty() && celestialBuffer != VK_NULL_HANDLE) {
			VkDeviceSize zero = 0;
			vk().vkCmdBindVertexBuffers(frameCommand, 0, 1, &celestialBuffer, &zero);
			for (const CelestialRange& range : celestialRanges) {
				PipelineKey key;
				key.kind = PipelineKind::Celestial;
				key.blend = range.blend;
				key.depthWrite = false;
				VkPipeline pipeline = getPipeline(key);
				if (pipeline == VK_NULL_HANDLE) {
					continue;
				}
				vk().vkCmdBindPipeline(frameCommand, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
				bindCommon(frameCommand, 0, writeObject(Mat4::identity()));
				vk().vkCmdBindDescriptorSets(
					frameCommand, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 1, 1, &range.descriptor, 0, nullptr
				);
				push(frameCommand, range.tint, 0.0f, 0.0f, 0.0f, 0.0f);
				vk().vkCmdDraw(frameCommand, range.count, 1, range.first, 0);
				++stats.drawCalls;
			}
		}

		std::vector<std::size_t> opaque;
		std::vector<std::size_t> transparent;
		for (std::size_t i = 0; i < pendingMeshes.size(); ++i) {
			if (pendingMeshes[i].shadowOnly) {
				continue;
			}
			if (pendingMeshes[i].material.blend == BlendMode::None) {
				opaque.push_back(i);
			}
			else {
				transparent.push_back(i);
			}
		}
		std::sort(transparent.begin(), transparent.end(), [this](std::size_t a, std::size_t b) {
			return pendingMeshes[a].sortDistanceSq > pendingMeshes[b].sortDistanceSq;
		});
		for (std::size_t index : opaque) {
			recordMesh(pendingMeshes[index], index);
		}
		for (std::size_t index : transparent) {
			recordMesh(pendingMeshes[index], index);
		}

		if (!pendingSprites.empty() && transientBuffer != VK_NULL_HANDLE) {
			PipelineKey key;
			key.kind = PipelineKind::Sprite;
			key.depthTest = false;
			BlendMode previous = BlendMode::None;
			bool pipelineBound = false;
			for (std::size_t i = 0; i < pendingSprites.size(); ++i) {
				const PendingSprite& sprite = pendingSprites[i];
				auto texture = std::dynamic_pointer_cast<VulkanTexture>(sprite.texture);
				if (!texture || texture->hasCubeFaces) {
					continue;
				}
				if (!pipelineBound || sprite.blend != previous) {
					key.blend = sprite.blend;
					VkPipeline pipeline = getPipeline(key);
					if (pipeline == VK_NULL_HANDLE) {
						continue;
					}
					vk().vkCmdBindPipeline(frameCommand, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
					pipelineBound = true;
					previous = sprite.blend;
				}
				const Mat4 projection =
					Mat4::ortho(0.0f, static_cast<float>(uiWidth), 0.0f, static_cast<float>(uiHeight), -1.0f, 1.0f);
				bindCommon(frameCommand, 0, writeObject(projection));
				VkDescriptorSet set = texture->descriptor;
				vk().vkCmdBindDescriptorSets(
					frameCommand, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 1, 1, &set, 0, nullptr
				);
				push(frameCommand, sprite.color, 0.0f, 0.0f, 0.0f, 0.0f);
				VkDeviceSize offset = spriteVertexOffsets.empty() ? 0 : spriteVertexOffsets[i];
				vk().vkCmdBindVertexBuffers(frameCommand, 0, 1, &transientBuffer, &offset);
				vk().vkCmdDraw(frameCommand, 6, 1, 0, 0);
				++stats.drawCalls;
			}
			pendingSprites.clear();
		}
		vk().vkCmdEndRenderPass(frameCommand);
	}

	bool submitFrame()
	{
		VkSubmitInfo submit{};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		if (!offscreen) {
			submit.waitSemaphoreCount = 1;
			submit.pWaitSemaphores = &imageAvailable;
			submit.pWaitDstStageMask = &waitStage;
			submit.signalSemaphoreCount = 1;
			submit.pSignalSemaphores = &renderFinished;
		}
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &frameCommand;
		return resultOk(vk().vkQueueSubmit(queue, 1, &submit, frameFence), "frame submit");
	}

	bool recordFrame()
	{
		if (!initialized || !inFrame || recorded) {
			return true;
		}
		// Wait for the previous frame before acquiring: acquireImage may
		// destroy and recreate the swapchain targets the previous frame
		// is still rendering into.
		if (!resultOk(vk().vkWaitForFences(device, 1, &frameFence, VK_TRUE, UINT64_MAX), "frame fence")) {
			return false;
		}
		vk().vkResetFences(device, 1, &frameFence);
		if (!offscreen && !acquireImage()) {
			return false;
		}

		const bool shadowsActive =
			light.shadowsEnabled && light.shadowTechnique != ShadowTechnique::None && !pendingMeshes.empty();
		if (shadowsActive) {
			const int size = std::clamp(light.shadowMapSize, 256, 2048);
			if (!ensureShadowMap(size)) {
				return false;
			}
		}
		uploadSceneUniforms();
		if (!prepareScratchData()) {
			return false;
		}
		objectSlot = 0;

		VkCommandBufferBeginInfo begin{};
		begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		if (!resultOk(vk().vkBeginCommandBuffer(frameCommand, &begin), "frame command buffer")) {
			return false;
		}
		if (shadowsActive) {
			recordShadowPass();
			recordLocalShadowPass();
		}
		if (!offscreen && currentImage >= swapchainFramebuffers.size()) {
			vk().vkEndCommandBuffer(frameCommand);
			return false;
		}
		VkFramebuffer framebuffer = offscreen ? targetFramebuffer : swapchainFramebuffers[currentImage];
		if (framebuffer == VK_NULL_HANDLE) {
			vk().vkEndCommandBuffer(frameCommand);
			return false;
		}
		recordMainPass(framebuffer);
		if (!resultOk(vk().vkEndCommandBuffer(frameCommand), "frame command end")) {
			return false;
		}
		if (!submitFrame()) {
			return false;
		}
		recorded = true;
		// Meshes submitted before beginFrame (adornments) must survive into
		// this recording; clear only after it is safely submitted.
		pendingMeshes.clear();
		return true;
	}

	bool readback(int x, int y, int readWidth, int readHeight, std::vector<std::uint8_t>& rgba)
	{
		if (!initialized || readWidth <= 0 || readHeight <= 0) {
			return false;
		}
		rgba.assign(static_cast<std::size_t>(readWidth) * readHeight * 4, 0);
		if (x < 0 || y < 0 || x + readWidth > renderWidth || y + readHeight > renderHeight) {
			return false;
		}
		if (!recordFrame()) {
			return false;
		}
		if (!offscreen && currentImage >= swapchainImages.size()) {
			return false;
		}
		const VkImage source = offscreen ? colorImage : swapchainImages[currentImage];
		const VkImageLayout sourceLayout =
			offscreen ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
		const VkDeviceSize bufferBytes = static_cast<VkDeviceSize>(readWidth) * readHeight * 4;
		VkBuffer staging = VK_NULL_HANDLE;
		VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
		if (!createBuffer(
				bufferBytes,
				VK_BUFFER_USAGE_TRANSFER_DST_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				staging,
				stagingMemory
			)) {
			return false;
		}
		if (!resultOk(vk().vkWaitForFences(device, 1, &readbackFence, VK_TRUE, UINT64_MAX), "readback fence")) {
			destroyBuffer(staging, stagingMemory);
			return false;
		}
		vk().vkResetFences(device, 1, &readbackFence);
		VkImageMemoryBarrier barriers[2] = {};
		barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		barriers[0].oldLayout = sourceLayout;
		barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barriers[0].image = source;
		barriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		barriers[0].subresourceRange.levelCount = 1;
		barriers[0].subresourceRange.layerCount = 1;
		barriers[0].srcAccessMask = offscreen ? VK_ACCESS_MEMORY_READ_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		barriers[1] = barriers[0];
		barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		barriers[1].newLayout = sourceLayout;
		barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		barriers[1].dstAccessMask = 0;

		// Record the barriers and copy into the dedicated one-shot buffer.
		VkCommandBufferBeginInfo rerecord{};
		rerecord.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		rerecord.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		vk().vkResetCommandBuffer(readbackCommand, 0);
		if (!resultOk(vk().vkBeginCommandBuffer(readbackCommand, &rerecord), "readback command")) {
			destroyBuffer(staging, stagingMemory);
			return false;
		}
		vk().vkCmdPipelineBarrier(
			readbackCommand,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			0,
			0,
			nullptr,
			0,
			nullptr,
			1,
			&barriers[0]
		);
		VkBufferImageCopy region{};
		region.bufferRowLength = static_cast<std::uint32_t>(readWidth);
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.imageSubresource.mipLevel = 0;
		region.imageSubresource.baseArrayLayer = 0;
		region.imageSubresource.layerCount = 1;
		// Callers use the GL bottom-up convention; image rows are top-down.
		region.imageOffset = VkOffset3D{x, renderHeight - y - readHeight, 0};
		region.imageExtent =
			VkExtent3D{static_cast<std::uint32_t>(readWidth), static_cast<std::uint32_t>(readHeight), 1};
		vk().vkCmdCopyImageToBuffer(readbackCommand, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &region);
		vk().vkCmdPipelineBarrier(
			readbackCommand,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			0,
			0,
			nullptr,
			0,
			nullptr,
			1,
			&barriers[1]
		);
		if (!resultOk(vk().vkEndCommandBuffer(readbackCommand), "readback command end")) {
			destroyBuffer(staging, stagingMemory);
			return false;
		}
		VkSubmitInfo submit{};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &readbackCommand;
		if (!resultOk(vk().vkQueueSubmit(queue, 1, &submit, readbackFence), "readback submit") ||
			!resultOk(vk().vkWaitForFences(device, 1, &readbackFence, VK_TRUE, UINT64_MAX), "readback completion")) {
			destroyBuffer(staging, stagingMemory);
			return false;
		}
		void* data = nullptr;
		if (!resultOk(vk().vkMapMemory(device, stagingMemory, 0, bufferBytes, 0, &data), "readback map")) {
			destroyBuffer(staging, stagingMemory);
			return false;
		}
		const std::size_t rowBytes = static_cast<std::size_t>(readWidth) * 4;
		for (int row = 0; row < readHeight; ++row) {
			const std::uint8_t* sourceRow =
				static_cast<const std::uint8_t*>(data) + static_cast<std::size_t>(readHeight - 1 - row) * rowBytes;
			std::memcpy(rgba.data() + static_cast<std::size_t>(row) * rowBytes, sourceRow, rowBytes);
		}
		vk().vkUnmapMemory(device, stagingMemory);
		destroyBuffer(staging, stagingMemory);
		return true;
	}
	void destroy()
	{
		V& vulkan = vk();
		if (device != VK_NULL_HANDLE) {
			vulkan.vkDeviceWaitIdle(device);
			if (frameFence) {
				vulkan.vkWaitForFences(device, 1, &frameFence, VK_TRUE, UINT64_MAX);
			}
			if (uploadFence) {
				vulkan.vkWaitForFences(device, 1, &uploadFence, VK_TRUE, UINT64_MAX);
			}
			if (readbackFence) {
				vulkan.vkWaitForFences(device, 1, &readbackFence, VK_TRUE, UINT64_MAX);
			}
			if (sceneMapped) {
				vulkan.vkUnmapMemory(device, sceneMemory);
			}
			if (objectMapped) {
				vulkan.vkUnmapMemory(device, objectMemory);
			}
			sceneMapped = nullptr;
			objectMapped = nullptr;
			for (auto& entry : pipelines) {
				vulkan.vkDestroyPipeline(device, entry.second, nullptr);
			}
			pipelines.clear();
			for (auto& entry : shaderModules) {
				vulkan.vkDestroyShaderModule(device, entry.second, nullptr);
			}
			shaderModules.clear();

			for (const auto& texture : textures) {
				if (texture->image != VK_NULL_HANDLE) {
					destroyImage(texture->image, texture->memory, texture->view);
				}
				if (texture->sampler != VK_NULL_HANDLE) {
					vulkan.vkDestroySampler(device, texture->sampler, nullptr);
					texture->sampler = VK_NULL_HANDLE;
				}
			}
			textures.clear();
			whiteTexture.reset();
			whiteCubeTexture.reset();
			for (const auto& mesh : meshes) {
				destroyBuffer(mesh->vertexBuffer, mesh->vertexMemory);
				destroyBuffer(mesh->indexBuffer, mesh->indexMemory);
			}
			meshes.clear();
			destroyBuffer(skyBuffer, skyMemory);
			destroyBuffer(transientBuffer, transientMemory);
			destroyBuffer(celestialBuffer, celestialMemory);
			destroyBuffer(sceneBuffer, sceneMemory);
			destroyBuffer(objectBuffer, objectMemory);
			if (white2DView != VK_NULL_HANDLE) {
				vulkan.vkDestroyImageView(device, white2DView, nullptr);
			}
			if (whiteCubeView != VK_NULL_HANDLE) {
				vulkan.vkDestroyImageView(device, whiteCubeView, nullptr);
			}
			white2DView = VK_NULL_HANDLE;
			whiteCubeView = VK_NULL_HANDLE;
			if (whiteSampler != VK_NULL_HANDLE) {
				vulkan.vkDestroySampler(device, whiteSampler, nullptr);
			}
			whiteSampler = VK_NULL_HANDLE;
			if (whiteImage != VK_NULL_HANDLE) {
				vulkan.vkDestroyImage(device, whiteImage, nullptr);
			}
			if (whiteMemory != VK_NULL_HANDLE) {
				vulkan.vkFreeMemory(device, whiteMemory, nullptr);
			}
			whiteImage = VK_NULL_HANDLE;
			whiteMemory = VK_NULL_HANDLE;
			if (shadowFramebuffer != VK_NULL_HANDLE) {
				vulkan.vkDestroyFramebuffer(device, shadowFramebuffer, nullptr);
				shadowFramebuffer = VK_NULL_HANDLE;
			}
			if (shadowSampler != VK_NULL_HANDLE) {
				vulkan.vkDestroySampler(device, shadowSampler, nullptr);
				shadowSampler = VK_NULL_HANDLE;
			}
			destroyImage(shadowImage, shadowMemory, shadowView);
			shadowSize = 0;
			for (LocalShadowTexture& texture : localShadowTextures) {
				destroyLocalShadowTexture(texture);
			}
			if (fallbackDepthSampler != VK_NULL_HANDLE) {
				vulkan.vkDestroySampler(device, fallbackDepthSampler, nullptr);
				fallbackDepthSampler = VK_NULL_HANDLE;
			}
			destroyImage(fallbackDepthImage, fallbackDepthMemory, fallbackDepth2DView);
			if (fallbackDepthCubeView != VK_NULL_HANDLE) {
				vulkan.vkDestroyImageView(device, fallbackDepthCubeView, nullptr);
				fallbackDepthCubeView = VK_NULL_HANDLE;
			}
			fallbackDepth2DView = VK_NULL_HANDLE;
			localShadowDescriptorsDirty = true;
			destroyTargets();
			if (renderPass != VK_NULL_HANDLE) {
				vulkan.vkDestroyRenderPass(device, renderPass, nullptr);
			}
			if (shadowRenderPass != VK_NULL_HANDLE) {
				vulkan.vkDestroyRenderPass(device, shadowRenderPass, nullptr);
			}
			renderPass = VK_NULL_HANDLE;
			shadowRenderPass = VK_NULL_HANDLE;
			for (VkDescriptorPool pool : descriptorPools) {
				vulkan.vkDestroyDescriptorPool(device, pool, nullptr);
			}
			descriptorPools.clear();
			if (pipelineLayout != VK_NULL_HANDLE) {
				vulkan.vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
			}
			if (textureLayout != VK_NULL_HANDLE) {
				vulkan.vkDestroyDescriptorSetLayout(device, textureLayout, nullptr);
			}
			if (commonLayout != VK_NULL_HANDLE) {
				vulkan.vkDestroyDescriptorSetLayout(device, commonLayout, nullptr);
			}
			pipelineLayout = VK_NULL_HANDLE;
			textureLayout = VK_NULL_HANDLE;
			commonLayout = VK_NULL_HANDLE;
			if (imageAvailable) {
				vulkan.vkDestroySemaphore(device, imageAvailable, nullptr);
			}
			if (renderFinished) {
				vulkan.vkDestroySemaphore(device, renderFinished, nullptr);
			}
			if (frameFence) {
				vulkan.vkDestroyFence(device, frameFence, nullptr);
			}
			if (uploadFence) {
				vulkan.vkDestroyFence(device, uploadFence, nullptr);
			}
			if (readbackFence) {
				vulkan.vkDestroyFence(device, readbackFence, nullptr);
			}
			imageAvailable = renderFinished = VK_NULL_HANDLE;
			frameFence = uploadFence = readbackFence = VK_NULL_HANDLE;
			if (commandPool) {
				vulkan.vkDestroyCommandPool(device, commandPool, nullptr);
			}
			commandPool = VK_NULL_HANDLE;
			frameCommand = uploadCommand = readbackCommand = VK_NULL_HANDLE;
			vulkan.vkDestroyDevice(device, nullptr);
			device = VK_NULL_HANDLE;
			queue = VK_NULL_HANDLE;
		}
		if (surface != VK_NULL_HANDLE && instance != VK_NULL_HANDLE) {
			vk().vkDestroySurfaceKHR(instance, surface, nullptr);
			surface = VK_NULL_HANDLE;
		}
		if (instance != VK_NULL_HANDLE) {
			vk().vkDestroyInstance(instance, nullptr);
			instance = VK_NULL_HANDLE;
		}
#ifndef _WIN32
		if (window != 0 && display) {
			XDestroyWindow(display, window);
			window = 0;
		}
		if (display) {
			XCloseDisplay(display);
			display = nullptr;
		}
#endif
		initialized = false;
		inFrame = false;
		recorded = false;
		pendingMeshes.clear();
		pendingSprites.clear();
		celestialVertices.clear();
		celestialRanges.clear();
		skyBox.reset();
		sunTexture.reset();
		moonTexture.reset();
		sunRaysTexture.reset();
		stats = Statistics();
	}
};

Renderer* createVulkanRenderer(bool offscreen, int width, int height)
{
	auto renderer = std::make_unique<VulkanRenderer>(offscreen, width, height);
	if (offscreen && !renderer->attach(nullptr, width, height)) {
		return nullptr;
	}
	return renderer.release();
}

bool isVulkanBackendAvailable()
{
	return Vulkan::api().loadGlobal();
}

VulkanRenderer::VulkanRenderer(bool offscreen, int width, int height)
	: m_impl(std::make_unique<Impl>(offscreen, width, height))
{
}

VulkanRenderer::~VulkanRenderer()
{
	shutdown();
}

bool VulkanRenderer::attach(void* nativeParent, int width, int height, int samples)
{
	m_impl->destroy();
	m_impl->requestedWidth = std::max(1, width);
	m_impl->requestedHeight = std::max(1, height);
	m_impl->samples = samples;
	return m_impl->initialize(nativeParent);
}

void VulkanRenderer::shutdown()
{
	m_impl->destroy();
}

void VulkanRenderer::resize(int width, int height)
{
	if (!m_impl->initialized) {
		m_impl->requestedWidth = std::max(1, width);
		m_impl->requestedHeight = std::max(1, height);
		return;
	}
	m_impl->requestedWidth = std::max(1, width);
	m_impl->requestedHeight = std::max(1, height);
	m_impl->vk().vkDeviceWaitIdle(m_impl->device);
	if (m_impl->recreateTargets()) {
		m_impl->uiWidth = m_impl->renderWidth;
		m_impl->uiHeight = m_impl->renderHeight;
	}
	m_impl->recorded = false;
}

int VulkanRenderer::width() const
{
	return m_impl->renderWidth;
}

int VulkanRenderer::height() const
{
	return m_impl->renderHeight;
}

void VulkanRenderer::beginFrame(const Camera& camera, const Light& light)
{
	if (!m_impl->initialized) {
		return;
	}
	m_impl->camera = camera;
	m_impl->light = light;
	m_impl->inFrame = true;
	m_impl->recorded = false;
	m_impl->stats = Statistics();
}

void VulkanRenderer::endFrame()
{
	if (!m_impl->initialized || !m_impl->inFrame) {
		return;
	}
	for (PendingMesh& pending : m_impl->pendingMeshes) {
		if (pending.sortDistanceSq >= 0.0f) {
			continue;
		}
		const float dx = pending.transform.m[12] - m_impl->camera.position.x;
		const float dy = pending.transform.m[13] - m_impl->camera.position.y;
		const float dz = pending.transform.m[14] - m_impl->camera.position.z;
		pending.sortDistanceSq = dx * dx + dy * dy + dz * dz;
	}
}

void VulkanRenderer::swapBuffers()
{
	if (!m_impl->initialized) {
		return;
	}
	m_impl->recordFrame();
	if (m_impl->offscreen || !m_impl->recorded) {
		return;
	}
	VkPresentInfoKHR present{};
	present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	present.waitSemaphoreCount = 1;
	present.pWaitSemaphores = &m_impl->renderFinished;
	present.swapchainCount = 1;
	present.pSwapchains = &m_impl->swapchain;
	present.pImageIndices = &m_impl->currentImage;
	const VkResult result = m_impl->vk().vkQueuePresentKHR(m_impl->queue, &present);
	if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) {
		resize(m_impl->renderWidth, m_impl->renderHeight);
	}
}

MeshRef VulkanRenderer::createMesh(const MeshData& data)
{
	if (!m_impl->initialized) {
		return nullptr;
	}
	return m_impl->createMeshInternal(data);
}

TextureRef VulkanRenderer::createTexture(const TextureDesc& desc)
{
	if (!m_impl->initialized) {
		return nullptr;
	}
	return m_impl->createTextureInternal(&desc, 1);
}

TextureRef VulkanRenderer::createTextureCube(const TextureDesc faces[6])
{
	if (!m_impl->initialized || !faces) {
		return nullptr;
	}
	return m_impl->createTextureInternal(faces, 6);
}

TextureRef VulkanRenderer::loadTexture(const std::string& filename, bool repeat, bool mipmaps)
{
	if (!m_impl->initialized) {
		return nullptr;
	}
	try {
		G3D::GImage image(filename, G3D::GImage::AUTODETECT);
		TextureDesc desc;
		desc.width = image.width;
		desc.height = image.height;
		desc.format = image.channels == 4 ? TextureFormat::RGBA8 : TextureFormat::RGB8;
		desc.channels = image.channels;
		desc.pixels = image.byte();
		desc.generateMipmaps = mipmaps;
		desc.repeat = repeat;
		return m_impl->createTextureInternal(&desc, 1);
	}
	catch (const std::exception&) {
		return nullptr;
	}
	catch (...) {
		return nullptr;
	}
}

void VulkanRenderer::drawMesh(
	const MeshRef& mesh, const Material& material, const Mat4& transform, bool shadowOnly, float sortDistanceSq
)
{
	if (!m_impl->initialized || !mesh) {
		return;
	}
	PendingMesh pending;
	pending.mesh = mesh;
	pending.material = material;
	pending.transform = transform;
	pending.shadowOnly = shadowOnly;
	pending.sortDistanceSq = sortDistanceSq;
	m_impl->pendingMeshes.push_back(std::move(pending));
}

void VulkanRenderer::drawTriangles(
	const std::vector<Vertex>& vertices,
	const std::vector<std::uint32_t>& indices,
	const Mat4& transform,
	const Color4& color,
	BlendMode blend
)
{
	if (!m_impl->initialized || vertices.empty() || indices.empty()) {
		return;
	}
	PendingMesh pending;
	pending.transient = true;
	pending.lines = false;
	pending.cpuVertices = vertices;
	pending.cpuIndices = indices;
	pending.transform = transform;
	pending.material.color = color;
	pending.material.unlit = true;
	pending.material.blend = blend;
	pending.material.depthWrite = blend == BlendMode::None;
	pending.material.castShadows = false;
	m_impl->pendingMeshes.push_back(std::move(pending));
}

void VulkanRenderer::drawLines(
	const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices, const Mat4& transform
)
{
	if (!m_impl->initialized || vertices.empty() || indices.empty()) {
		return;
	}
	PendingMesh pending;
	pending.transient = true;
	pending.lines = true;
	pending.cpuVertices = vertices;
	pending.cpuIndices = indices;
	pending.transform = transform;
	pending.material.color = Color4::white();
	pending.material.unlit = true;
	pending.material.useVertexColor = true;
	pending.material.blend = BlendMode::Alpha;
	pending.material.depthWrite = false;
	pending.material.castShadows = false;
	m_impl->pendingMeshes.push_back(std::move(pending));
}

void VulkanRenderer::setSkyBox(const TextureRef& cubeMap)
{
	TextureRef previous = m_impl->skyBox;
	m_impl->skyBox = cubeMap;
	if (previous && previous != cubeMap) {
		releaseTexture(previous);
	}
}

void VulkanRenderer::releaseMesh(const MeshRef& mesh)
{
	m_impl->releaseMesh(std::dynamic_pointer_cast<VulkanMesh>(mesh));
}

void VulkanRenderer::releaseTexture(const TextureRef& texture)
{
	m_impl->releaseTexture(std::dynamic_pointer_cast<VulkanTexture>(texture));
}

void VulkanRenderer::setCelestialTextures(const TextureRef& sun, const TextureRef& moon, const TextureRef& sunRays)
{
	const auto replace = [this](TextureRef& slot, const TextureRef& next) {
		TextureRef previous = slot;
		slot = next;
		if (previous && previous != next) {
			releaseTexture(previous);
		}
	};
	replace(m_impl->sunTexture, sun);
	replace(m_impl->moonTexture, moon);
	replace(m_impl->sunRaysTexture, sunRays);
}

bool VulkanRenderer::isOffscreen() const
{
	return m_impl->offscreen;
}

bool VulkanRenderer::readPixels(int x, int y, int pixelWidth, int pixelHeight, std::vector<std::uint8_t>& rgba)
{
	return m_impl->readback(x, y, pixelWidth, pixelHeight, rgba);
}

void VulkanRenderer::begin2D(int uiWidth, int uiHeight)
{
	m_impl->uiWidth = std::max(1, uiWidth);
	m_impl->uiHeight = std::max(1, uiHeight);
	m_impl->pendingSprites.clear();
}

void VulkanRenderer::end2D()
{
	// Sprites are recorded with the rest of the frame in swapBuffers, so this
	// is intentionally a no-op.
}

void VulkanRenderer::drawSprite(
	const TextureRef& texture, const Rect& destination, const Rect& source, const Color4& color, BlendMode blend
)
{
	if (!m_impl->initialized || !texture) {
		return;
	}
	PendingSprite sprite;
	sprite.texture = texture;
	sprite.destination = destination;
	sprite.source = source;
	sprite.color = color;
	sprite.blend = blend;
	m_impl->pendingSprites.push_back(std::move(sprite));
}

void VulkanRenderer::drawRect(const Rect& rect, const Color4& color, BlendMode blend)
{
	if (m_impl->whiteTexture) {
		drawSprite(m_impl->whiteTexture, rect, Rect::xyxy(0.0f, 0.0f, 1.0f, 1.0f), color, blend);
	}
}

const Statistics& VulkanRenderer::statistics() const
{
	return m_impl->stats;
}

void VulkanRenderer::resetStatistics()
{
	m_impl->stats = Statistics();
}

std::string VulkanRenderer::backendName() const
{
	return "Vulkan";
}

} // namespace RBX::Graphics
