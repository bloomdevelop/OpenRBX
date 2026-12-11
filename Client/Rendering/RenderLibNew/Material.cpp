#include "renderlibnew/Material.h"

namespace RBX::RenderNew {

bool Material::veryTransparent() const
{
	return levels.size() > 0 && levels[0].transparent() > 0.25f;
}

Material::Level::Level()
	: emptyLevel(true), mColor(G3D::Color3::white()), mSpecular(0), mShiny(0), mReflect(0), mTransparent(0)
{
}

Material::Level::Level(
	TextureProxyRef baseTexture, G3D::Color3 color, float specular, float shiny, float reflect, float transparent
)
	: emptyLevel(false), mBaseTexture(baseTexture), mColor(color), mSpecular(specular), mShiny(shiny),
	  mReflect(reflect), mTransparent(transparent)
{
	if (!baseTexture.isNull()) {
		mMatte = baseTexture->alphaOnlyVersion();
	}
}

Material::Level::~Level() = default;

Material::~Material() = default;

const Material::Level& Material::appendEmptyLevel()
{
	levels.resize(levels.size() + 1, false);
	return levels.last();
}

const Material::Level& Material::appendLevel(
	TextureProxyRef baseTexture, G3D::Color3 color, float specular, float shiny, float reflect, float transparent
)
{
	levels.append(Level(baseTexture, color, specular, shiny, reflect, transparent));

	return levels.last();
}

Material::Material() = default;

} // namespace RBX::RenderNew
