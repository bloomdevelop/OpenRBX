#include "rbxgraphics/Renderer.h"

#include <array>
#include <cstddef>
#include <memory>
namespace RBX::Graphics {

// Implemented by the OpenGL / OpenGL ES and Vulkan backends.
Renderer* createGLRenderer(RendererBackend backend);
Renderer* createGLOffscreenRenderer(int width, int height, RendererBackend backend);
Renderer* createVulkanRenderer(bool offscreen, int width, int height);

namespace {

Renderer* createGLWindowed(RendererBackend backend)
{
	return createGLRenderer(backend);
}

Renderer* createGLOffscreen(int width, int height, RendererBackend backend)
{
	return createGLOffscreenRenderer(width, height, backend);
}

Renderer* createVulkanWindowed(RendererBackend)
{
	return createVulkanRenderer(false, 0, 0);
}

Renderer* createVulkanOffscreen(int width, int height, RendererBackend)
{
	return createVulkanRenderer(true, width, height);
}

struct BackendEntry
{
	const char* name;
	Renderer* (*windowed)(RendererBackend);
	Renderer* (*offscreen)(int width, int height, RendererBackend);
};

// Indexed by RendererBackend; entries must stay in enum order.
const std::array<BackendEntry, 3> backendTable = {{
	{"OpenGL", createGLWindowed, createGLOffscreen},
	{"OpenGL ES", createGLWindowed, createGLOffscreen},
	{"Vulkan", createVulkanWindowed, createVulkanOffscreen},
}};

const BackendEntry* backendEntry(RendererBackend backend)
{
	const auto index = static_cast<std::size_t>(backend);
	if (index >= backendTable.size()) {
		return nullptr;
	}
	return &backendTable[index];
}

} // namespace

Renderer* createRenderer(RendererBackend backend)
{
	const BackendEntry* entry = backendEntry(backend);
	return entry ? entry->windowed(backend) : nullptr;
}

Renderer* createOffscreenRenderer(int width, int height, RendererBackend backend)
{
	const BackendEntry* entry = backendEntry(backend);
	return entry ? entry->offscreen(width, height, backend) : nullptr;
}

const char* backendName(RendererBackend backend)
{
	const BackendEntry* entry = backendEntry(backend);
	return entry ? entry->name : "Unknown";
}

bool isBackendAvailable(RendererBackend backend)
{
	std::unique_ptr<Renderer> renderer(createRenderer(backend));
	return renderer != nullptr;
}

} // namespace RBX::Graphics
