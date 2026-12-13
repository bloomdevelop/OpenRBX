#ifndef RENDERLIBNEW_TEXTUREPROXY_H
#define RENDERLIBNEW_TEXTUREPROXY_H

#include "rbxgraphics/TextureProxyBase.h"

#include <G3D/Color3.h>
#include <G3D/Color3uint8.h>
#include <GLG3D/Texture.h>
#include <GLG3D/TextureManager.h>
#include <memory>

namespace RBX::Graphics {
class Renderer;
class Texture;
} // namespace RBX::Graphics

namespace RBX::RenderNew {

class RenderScene;
class TextureProxy;

using TextureProxyRef = G3D::ReferenceCountedPointer<TextureProxy>;

class TextureProxy : public TextureProxyBase
{
protected:
	bool loaded;
	bool tiled;
	TextureProxyRef root;
	TextureProxyRef shadeTexture;
	G3D::Color3 shadeColor;
	std::shared_ptr<RBX::Graphics::Texture> m_glTexture;
	// Shared: a proxy can outlive the window/view that created its texture
	// (e.g. GUI images in the DataModel die after the renderer window), and
	// ~TextureProxy releases the GPU texture through this renderer.
	std::shared_ptr<RBX::Graphics::Renderer> m_glRenderer;
	bool m_repeat = true;

	TextureProxy(TextureProxyRef root) : loaded(false), root(root) { filename = ""; }

public:
	TextureProxy(const std::string& filename) : loaded(false) { this->filename = filename; }

	TextureProxy(G3D::TextureManager&, const std::string& filename, bool tiled) : loaded(false), tiled(tiled)
	{
		this->filename = filename;
	}

	~TextureProxy() override;

	/** Returns true when the cached texture belongs to renderer; otherwise frees it through its owner. */
	bool prepareGLTexture(const std::shared_ptr<RBX::Graphics::Renderer>& renderer);

	TextureProxyRef shade(const G3D::Color3& baseColor, const TextureProxyRef& baseTex);

	TextureProxyRef alphaOnlyVersion();

	std::shared_ptr<RBX::Graphics::Texture> resolveGL(
		const std::shared_ptr<RBX::Graphics::Renderer>& renderer
	) override;
	void setRepeat(bool repeat) { m_repeat = repeat; }
	std::shared_ptr<RBX::Graphics::Texture> getGLIfResolved() const { return m_glTexture; }

	static void shadePixel(const G3D::Color3uint8& base, G3D::Color3uint8& lighting);

	G3D::Vector2 getSize() override;
};

} // namespace RBX::RenderNew

#endif // RENDERLIBNEW_TEXTUREPROXY_H
