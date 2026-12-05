#ifndef RBXGRAPHICS_RENDERER_H
#define RBXGRAPHICS_RENDERER_H

#include "rbxgraphics/GraphicsTypes.h"

#include <string>

namespace RBX::Graphics {

/**
 Backend independent rendering interface.

 The first implementation is OpenGL 2.1/3.x. A Vulkan (or GLES) backend can
 implement the same interface later: the API deliberately avoids exposing
 backend handles so that scenes do not depend on a particular graphics API.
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

	/**
	 Loads an image file into a texture. Returns null when the file cannot be
	 read. The image formats supported are those understood by G3D::GImage.
	 */
	virtual TextureRef loadTexture(const std::string& filename, bool repeat, bool mipmaps) = 0;

	/** @p shadowOnly submits depth only, for casters outside the camera frustum. */
	virtual void drawMesh(
		const MeshRef& mesh, const Material& material, const Mat4& transform, bool shadowOnly = false
	) = 0;

	/**
	 Draws an unlit colored triangle mesh. Used by adornments.
	 */
	virtual void drawTriangles(
		const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices, const Mat4& transform,
		const Color4& color, BlendMode blend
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
	virtual void clearSkyBox() = 0;

	/** Sun/moon/sun-rays billboard textures; nulls disable the corresponding body. */
	virtual void setCelestialTextures(const TextureRef& sun, const TextureRef& moon, const TextureRef& sunRays) {}

	// ---------------------------------------------------------------------
	// 2D overlay. Coordinates are pixels with the origin in the top left and
	// y growing downwards, matching the Adorn 2D interface.

	virtual void begin2D(int width, int height) = 0;
	virtual void end2D() = 0;

	/**
	 Draws a textured quad. @p source is in normalized texture coordinates.
	 */
	virtual void drawSprite(
		const TextureRef& texture, const Rect& destination, const Rect& source, const Color4& color,
		BlendMode blend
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
		const TextureRef& texture, float x, float y, float width, float height, float u0, float v0, float u1,
		float v1, const Color4& color
	)
	{
		drawSprite(texture, Rect::xywh(x, y, width, height), Rect::xyxy(u0, v0, u1, v1), color, BlendMode::Alpha);
	}

	virtual const Statistics& statistics() const = 0;
	virtual void resetStatistics() = 0;

	virtual std::string backendName() const = 0;
};

/**
 Creates the default renderer for the platform. Returns null if the
 renderer is not available in this build.
 */
Renderer* createRenderer();

} // namespace RBX::Graphics

#endif // RBXGRAPHICS_RENDERER_H
