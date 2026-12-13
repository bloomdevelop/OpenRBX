#ifndef RBXGRAPHICS_TEXTUREPROXYBASE_H
#define RBXGRAPHICS_TEXTUREPROXYBASE_H

#include <G3D/ReferenceCount.h>
#include <G3D/Vector2.h>
#include <memory>
#include <string>

namespace RBX {

namespace Graphics {
class Renderer;
class Texture;
} // namespace Graphics

class TextureProxyBase : public G3D::ReferenceCountedObject
{
public:
	std::string filename;

	TextureProxyBase() {}

	~TextureProxyBase() override = default;

	virtual G3D::Vector2 getSize() = 0;

	// Backends with a native texture handle override this; the legacy OGRE
	// adapter leaves it null.
	virtual std::shared_ptr<Graphics::Texture> resolveGL(const std::shared_ptr<Graphics::Renderer>&) { return nullptr; }
};

} // namespace RBX

#endif // RBXGRAPHICS_TEXTUREPROXYBASE_H
