#ifndef RBXGRAPHICS_RENDERER_H
#define RBXGRAPHICS_RENDERER_H

#include "rbxgraphics/GraphicsTypes.h"

#include <string>

namespace RBX::Graphics {

/** Backends exposed by the client's rendering settings. */
enum class RendererBackend
{
	OpenGL,
	GLES,
	Vulkan,
};

/**
 Backend independent rendering interface.

 All scene code talks to this interface. OpenGL, OpenGL ES and Vulkan
 implementations live behind it; no backend handle is exposed to callers.
 */
class Renderer
{
public:
	virtual ~Renderer() = default;

	/**
	 Creates a window embedded in the given native parent window.

	 On X11 @p nativeParent is the parent X window id; on Windows it is the
	 parent HWND. Returns false if a context could not be created.
	 */
	virtual bool attach(void* nativeParent, int width, int height, int samples = 0) = 0;

	/** MSAA samples actually obtained at attach, 0 when unavailable. */
	virtual int samples() const { return 0; }

	virtual void shutdown() = 0;

	virtual void resize(int width, int height) = 0;

	virtual int width() const = 0;
	virtual int height() const = 0;

	virtual void beginFrame(const Camera& camera, const Light& light) = 0;
	virtual void endFrame() = 0;

	/**
	 Presents the finished frame. Kept separate from endFrame so callers can
	 perform additional work (for example capturing a screenshot) first.
	 */
	virtual void swapBuffers() = 0;

	virtual MeshRef createMesh(const MeshData& data) = 0;
	virtual TextureRef createTexture(const TextureDesc& desc) = 0;

	/**
	 Creates a cube map from six faces. The order is front, back, left,
	 right, up, down and matches the sky assets used by the engine.
	 */
	virtual TextureRef createTextureCube(const TextureDesc faces[6]) = 0;

	/** Hardware light limit for legacy light-count clamping. */
	virtual int maxHardwareLights() const { return 8; }

	/** Frees GPU resources for a mesh/texture created by this renderer. */
	virtual void releaseMesh(const MeshRef& mesh) {}
	virtual void releaseTexture(const TextureRef& texture) {}

	/**
	 Loads an image file into a texture. Returns null when the file cannot be
	 read. The image formats supported are those understood by G3D::GImage.
	 */
	virtual TextureRef loadTexture(const std::string& filename, bool repeat, bool mipmaps) = 0;

	/**
	 * @p shadowOnly submits depth only, for casters outside the camera
	 * frustum. @p sortDistanceSq is an optional back-to-front sort key from
	 * the scene; negative means the backend derives one from the transform.
	 */
	virtual void drawMesh(
		const MeshRef& mesh,
		const Material& material,
		const Mat4& transform,
		bool shadowOnly = false,
		float sortDistanceSq = -1.0f
	) = 0;

	/**
	 Draws an unlit colored triangle mesh. Used by adornments.
	 */
	virtual void drawTriangles(
		const std::vector<Vertex>& vertices,
		const std::vector<std::uint32_t>& indices,
		const Mat4& transform,
		const Color4& color,
		BlendMode blend
	) = 0;

	/**
	 Draws 3D lines with per-vertex colors.
	 */
	virtual void drawLines(
		const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices, const Mat4& transform
	) = 0;

	/**
	 Sets the sky box cube map. Passing null disables the sky.
	 */
	virtual void setSkyBox(const TextureRef& cubeMap) = 0;
	virtual void clearSkyBox() { setSkyBox(TextureRef()); }

	/** Sun/moon/sun-rays billboard textures; nulls disable the corresponding body. */
	virtual void setCelestialTextures(const TextureRef& sun, const TextureRef& moon, const TextureRef& sunRays) {}

	/** True when the renderer was created for offscreen work (thumbnails). */
	virtual bool isOffscreen() const { return false; }

	/** Reads RGBA8 pixels, bottom-up, for thumbnails and screenshots. */
	virtual bool readPixels(int x, int y, int width, int height, std::vector<std::uint8_t>& rgba) { return false; }

	/** Enables legacy-compatible tone mapping and depth blur where supported. */
	virtual void setPostEffects(bool toneMapping, bool depthBlur) {}

	/**
	 * True when this backend implements the full legacy feature set
	 * (post effects and tinted/stencil shadows). MSAA is not part of the
	 * claim: the GL backend ignores sample requests (see attach()).
	 * Windowed creation falls back when it returns false.
	 */
	virtual bool supportsFullParity() const { return true; }

	// ---------------------------------------------------------------------
	// 2D overlay. Coordinates are pixels with the origin in the top left and
	// y growing downwards, matching the Adorn 2D interface.

	virtual void begin2D(int width, int height) = 0;
	virtual void end2D() = 0;

	/**
	 Draws a textured quad. @p source is in normalized texture coordinates.
	 */
	virtual void drawSprite(
		const TextureRef& texture, const Rect& destination, const Rect& source, const Color4& color, BlendMode blend
	) = 0;

	virtual void drawRect(const Rect& rect, const Color4& color, BlendMode blend) = 0;

	virtual void drawTexturedRect(const TextureRef& texture, const Rect& rect, const Rect& uv, const Color4& color)
	{
		drawSprite(texture, rect, uv, color, BlendMode::Alpha);
	}

	/**
	 Helper used by the font renderer: draws an alpha-only glyph with the
	 given tint.
	 */
	virtual void drawGlyph(
		const TextureRef& texture,
		float x,
		float y,
		float width,
		float height,
		float u0,
		float v0,
		float u1,
		float v1,
		const Color4& color
	)
	{
		drawSprite(texture, Rect::xywh(x, y, width, height), Rect::xyxy(u0, v0, u1, v1), color, BlendMode::Alpha);
	}

	virtual const Statistics& statistics() const = 0;
	virtual void resetStatistics() = 0;

	virtual std::string backendName() const = 0;
};

/**
 Creates a renderer for the requested backend. Returns null when the backend
 is unavailable in this build or on this machine. Shared ownership: scene
 objects (textures, meshes, views) may outlive the window that created the
 renderer, and their destructors release GPU resources through it.
 */
std::shared_ptr<Renderer> createRenderer(RendererBackend backend);

/** Creates an offscreen renderer of the given size. */
std::shared_ptr<Renderer> createOffscreenRenderer(int width, int height, RendererBackend backend);

/** Human-readable name used by the settings UI and diagnostics. */
const char* backendName(RendererBackend backend);

/** Whether this build can attempt the backend at all. */
bool isBackendAvailable(RendererBackend backend);

} // namespace RBX::Graphics

#endif // RBXGRAPHICS_RENDERER_H
