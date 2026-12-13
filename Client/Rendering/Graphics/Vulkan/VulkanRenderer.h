#ifndef RBXGRAPHICS_VULKAN_VULKANRENDERER_H
#define RBXGRAPHICS_VULKAN_VULKANRENDERER_H

#include "rbxgraphics/Renderer.h"

#include <memory>
#include <string>

namespace RBX::Graphics {

/**
 Vulkan implementation of Renderer.

 The Vulkan loader is opened dynamically; no Vulkan library is needed at link
 time. Windows uses VK_KHR_win32_surface and X11 uses VK_KHR_xlib_surface.
 */
class VulkanRenderer final : public Renderer
{
public:
	VulkanRenderer(bool offscreen, int width, int height);
	~VulkanRenderer() override;

	bool attach(void* nativeParent, int width, int height, int samples = 0) override;
	void shutdown() override;

	void resize(int width, int height) override;
	int width() const override;
	int height() const override;

	void beginFrame(const Camera& camera, const Light& light) override;
	void endFrame() override;
	void swapBuffers() override;

	MeshRef createMesh(const MeshData& data) override;
	TextureRef createTexture(const TextureDesc& desc) override;
	TextureRef createTextureCube(const TextureDesc faces[6]) override;
	void releaseMesh(const MeshRef& mesh) override;
	void releaseTexture(const TextureRef& texture) override;
	TextureRef loadTexture(const std::string& filename, bool repeat, bool mipmaps) override;

	void drawMesh(
		const MeshRef& mesh,
		const Material& material,
		const Mat4& transform,
		bool shadowOnly = false,
		float sortDistanceSq = -1.0f
	) override;
	void drawTriangles(
		const std::vector<Vertex>& vertices,
		const std::vector<std::uint32_t>& indices,
		const Mat4& transform,
		const Color4& color,
		BlendMode blend
	) override;
	void drawLines(
		const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices, const Mat4& transform
	) override;

	void setSkyBox(const TextureRef& cubeMap) override;
	void setCelestialTextures(const TextureRef& sun, const TextureRef& moon, const TextureRef& sunRays) override;
	// Vulkan lacks post effects, translucent transmittance, stencil volumes and MSAA.
	bool supportsFullParity() const override { return false; }

	bool isOffscreen() const override;
	bool readPixels(int x, int y, int width, int height, std::vector<std::uint8_t>& rgba) override;

	void begin2D(int width, int height) override;
	void end2D() override;
	void drawSprite(
		const TextureRef& texture, const Rect& destination, const Rect& source, const Color4& color, BlendMode blend
	) override;
	void drawRect(const Rect& rect, const Color4& color, BlendMode blend) override;

	const Statistics& statistics() const override;
	void resetStatistics() override;
	std::string backendName() const override;

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

/** Factory used by RendererFactory; returns null when Vulkan is unavailable. */
Renderer* createVulkanRenderer(bool offscreen, int width, int height);

/** Cheap capability probe used by isBackendAvailable(RendererBackend::Vulkan). */
bool isVulkanBackendAvailable();

} // namespace RBX::Graphics

#endif // RBXGRAPHICS_VULKAN_VULKANRENDERER_H
