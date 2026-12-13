#include "MaterialFactory.h"

#include "util/ContentProvider.h"

#include <G3D/GImage.h>
#include <algorithm>
#include <rbxgraphics/Renderer.h>
#include <stdexcept>

namespace RBX::ViewNew {

static float megaSpecular = 0.9f;
static float megaShininess = 50.0f;

class MegaTextureProxy : public RenderNew::TextureProxy
{
	friend class MaterialFactory;

private:
	MegaTextureProxy(G3D::TextureManager& textureManager, const std::string& filename)
		: TextureProxy(textureManager, filename, false)
	{
	}

public:
	static const unsigned int numStrips = 32;

	virtual std::shared_ptr<RBX::Graphics::Texture> resolveGL(
		const std::shared_ptr<RBX::Graphics::Renderer>& renderer
	) override;
};

std::shared_ptr<RBX::Graphics::Texture> MegaTextureProxy::resolveGL(
	const std::shared_ptr<RBX::Graphics::Renderer>& renderer
)
{
	if (!renderer) {
		return m_glTexture;
	}
	if (prepareGLTexture(renderer)) {
		return m_glTexture;
	}

	try {
		unsigned int maxColors = std::min(numStrips, static_cast<unsigned int>(BrickColor::colorPalette().size()));
		G3D::GImage image(filename, G3D::GImage::AUTODETECT);
		G3D::GImage strip(image.width * numStrips, image.height, 3);

		for (unsigned int i = 0; i < maxColors; ++i) {
			G3D::Color3uint8 tint = BrickColor::colorPalette()[i].color3();
			G3D::Color3uint8 table[256];
			for (unsigned int j = 0; j < 256; ++j) {
				table[j] = G3D::Color3uint8(j, j, j);
				shadePixel(tint, table[j]);
			}

			for (int x = 0; x < image.width; ++x) {
				for (int y = 0; y < image.height; ++y) {
					const G3D::Color3uint8& source = image.pixel3(x, y);
					G3D::Color3uint8& target = strip.pixel3(i * image.width + x, y);
					target = table[source.r];
				}
			}
		}

		RBX::Graphics::TextureDesc desc;
		desc.width = strip.width;
		desc.height = strip.height;
		desc.format = RBX::Graphics::TextureFormat::RGB8;
		desc.pixels = strip.byte();
		desc.generateMipmaps = true;
		desc.repeat = true;
		m_glTexture = renderer->createTexture(desc);
		loaded = true;
		return m_glTexture;
	}
	catch (...) {
		// GImage::Error (corrupt/missing surfaces strip) must not escape.
		loaded = true;
		return nullptr;
	}
}

G3D::ReferenceCountedPointer<RenderNew::TextureProxy> MaterialFactory::getSurfacesTexture(G3D::Color3 tint)
{
	return surfacesTexture->shade(tint, RenderNew::TextureProxyRef());
}

G3D::ReferenceCountedPointer<RenderNew::Material> MaterialFactory::getMegaMaterial(Attributes attributes)
{
	Attributes filteredAttributes = {BrickColor::legoGray(), attributes.transparency, attributes.reflectance};

	G3D::ReferenceCountedPointer<RenderNew::Material> result;
	Database::iterator iter = megaDatabase.find(filteredAttributes);
	if (iter != megaDatabase.end()) {
		result = iter->second.createStrongPtr();
	}

	if (result.isNull()) {
		result = new RenderNew::Material();
		// No shadow tint here: this material is shared by every colour in the
		// mega texture. Per-part tints come from Chunk::shadowTint() instead.
		if (attributes.transparency == 1.0f) {
			result->appendEmptyLevel();
		}
		else {
			result->appendLevel(
				megaTexture,
				G3D::Color3::white(),
				megaSpecular,
				megaShininess,
				attributes.reflectance,
				attributes.transparency
			);
		}
		megaDatabase[filteredAttributes] = result;
	}

	return result;
}

G3D::ReferenceCountedPointer<RenderNew::Material> MaterialFactory::getMaterial(Attributes attributes)
{
	G3D::ReferenceCountedPointer<RenderNew::Material> result;
	Database::iterator iter = database.find(attributes);
	if (iter != database.end()) {
		result = iter->second.createStrongPtr();
	}

	if (result.isNull()) {
		G3D::Color3 color3 = attributes.color.color3();
		G3D::ReferenceCountedPointer<RenderNew::TextureProxy> texture = getSurfacesTexture(color3);

		result = new RenderNew::Material();
		result->setShadowTint(color3);
		if (attributes.transparency == 1.0f) {
			result->appendEmptyLevel();
		}
		else {
			result->appendLevel(
				texture,
				G3D::Color3::WHITE,
				megaSpecular,
				megaShininess,
				attributes.reflectance,
				attributes.transparency
			);
		}
		database[attributes] = result;
	}

	return result;
}

MaterialFactory::MaterialFactory(G3D::TextureManager* textureManager)
{
	surfacesTexture = new RenderNew::TextureProxy(
		*textureManager, ContentProvider::singleton().getAssetFile("textures\\surfaces.png"), true
	);
	fileMeshTexture = new RenderNew::TextureProxy(
		*textureManager, ContentProvider::singleton().getAssetFile("textures\\JohnTex.png"), false
	);
	megaTexture =
		new MegaTextureProxy(*textureManager, ContentProvider::singleton().getAssetFile("textures\\SurfacesStrip.png"));
}

} // namespace RBX::ViewNew
