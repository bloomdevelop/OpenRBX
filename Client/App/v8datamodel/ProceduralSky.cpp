#include "v8datamodel/ProceduralSky.h"

#include <G3D/Color3.h>
#include <GLG3D/Sky.h>
#include <GLG3D/TextureFormat.h>

#include <algorithm>
#include <cmath>

namespace RBX {

char sProceduralSky[] = "ProceduralSky";

using namespace Reflection;

BoundProp<G3D::Color3, 1> ProceduralSky::prop_SkyTint("SkyTint", "Appearance", &ProceduralSky::skyTint);

BoundProp<G3D::Color3, 1> ProceduralSky::prop_HorizonColor(
	"HorizonColor", "Appearance", &ProceduralSky::horizonColor
);

BoundProp<G3D::Color3, 1> ProceduralSky::prop_GroundColor(
	"GroundColor", "Appearance", &ProceduralSky::groundColor
);

BoundProp<float, 1> ProceduralSky::prop_SunSize("SunSize", "Appearance", &ProceduralSky::sunSize);

BoundProp<float, 1> ProceduralSky::prop_Exposure("Exposure", "Appearance", &ProceduralSky::exposure);

namespace {

G3D::uint8 colorByte(float value)
{
	if (!std::isfinite(value)) {
		return 0;
	}

	return static_cast<G3D::uint8>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
}

} // namespace

ProceduralSky::ProceduralSky()
	: skyTint(0.385f, 0.454f, 0.55f), horizonColor(0.6463f, 0.6558f, 0.6708f),
	  groundColor(0.2f, 0.169f, 0.133f), sunSize(0.04f), exposure(1.0f)
{
	setName("ProceduralSky");
}

G3D::Color3 ProceduralSky::sampleDirection(const G3D::Vector3& direction) const
{
	if (!std::isfinite(direction.y)) {
		return horizonColor;
	}

	// This mirrors Godot 4.4's ProceduralSkyMaterial, which is what
	// Polytoria's ProceduralSky is built on.
	static constexpr float halfPi = 1.57079632679489661923f;
	static constexpr float skyCurve = 0.15f;
	static constexpr float groundCurve = 0.02f;

	const float vAngle = std::acos(std::clamp(direction.y, -1.0f, 1.0f));
	const float skyT = std::clamp(1.0f - vAngle / halfPi, 0.0f, 1.0f);
	const float groundT = std::clamp((vAngle - halfPi) / halfPi, 0.0f, 1.0f);

	const float skyBlend =
		std::clamp(1.0f - std::pow(1.0f - skyT, 1.0f / skyCurve), 0.0f, 1.0f);
	const float groundBlend =
		std::clamp(1.0f - std::pow(1.0f - groundT, 1.0f / groundCurve), 0.0f, 1.0f);

	const G3D::Color3 sky = horizonColor.lerp(skyTint, skyBlend);
	const G3D::Color3 ground = horizonColor.lerp(groundColor, groundBlend);
	const G3D::Color3 color = direction.y >= 0.0f ? sky : ground;

	const float safeExposure = std::isfinite(exposure) ? exposure : 1.0f;
	return color * safeExposure;
}

G3D::Vector3 ProceduralSky::directionForFacePixel(Face face, float u, float v)
{
	const float x = 2.0f * u - 1.0f;
	const float y = 1.0f - 2.0f * v;

	G3D::Vector3 direction;

	switch (face) {
	case FACE_FRONT:
		direction = G3D::Vector3(x, y, -1.0f);
		break;
	case FACE_BACK:
		direction = G3D::Vector3(-x, y, 1.0f);
		break;
	case FACE_LEFT:
		direction = G3D::Vector3(-1.0f, y, -x);
		break;
	case FACE_RIGHT:
		direction = G3D::Vector3(1.0f, y, x);
		break;
	case FACE_UP:
		direction = G3D::Vector3(x, 1.0f, y);
		break;
	case FACE_DOWN:
		direction = G3D::Vector3(x, -1.0f, -y);
		break;
	default:
		direction = G3D::Vector3(x, y, -1.0f);
		break;
	}

	return direction.direction();
}

void ProceduralSky::renderFaces(G3D::uint8* out, int faceSize) const
{
	if (!out || faceSize <= 0) {
		return;
	}

	const int pixelCount = faceSize * faceSize;

	for (int face = 0; face < FACE_COUNT; ++face) {
		G3D::uint8* faceBytes = out + face * pixelCount * 3;

		for (int y = 0; y < faceSize; ++y) {
			const float v = (y + 0.5f) / faceSize;

			for (int x = 0; x < faceSize; ++x) {
				const float u = (x + 0.5f) / faceSize;
				const G3D::Vector3 direction = directionForFacePixel(static_cast<Face>(face), u, v);
				const G3D::Color3 color = sampleDirection(direction);

				G3D::uint8* pixel = faceBytes + (y * faceSize + x) * 3;
				pixel[0] = colorByte(color.r);
				pixel[1] = colorByte(color.g);
				pixel[2] = colorByte(color.b);
			}
		}
	}
}

G3D::SkyRef ProceduralSky::getG3DSky() const
{
	constexpr int faceSize = DEFAULT_FACE_SIZE;
	const int faceBytes = facePixelCount(faceSize);

	std::vector<G3D::uint8> pixels(static_cast<size_t>(faceBytes) * FACE_COUNT);
	renderFaces(pixels.data(), faceSize);

	// G3D's cube map storage order (FT, BK, UP, DN, RT, LF) maps to the
	// OpenGL faces +X, -X, +Y, -Y, +Z, -Z.
	const G3D::uint8* faces[6] = {
		pixels.data() + faceBytes * FACE_RIGHT,
		pixels.data() + faceBytes * FACE_LEFT,
		pixels.data() + faceBytes * FACE_UP,
		pixels.data() + faceBytes * FACE_DOWN,
		pixels.data() + faceBytes * FACE_BACK,
		pixels.data() + faceBytes * FACE_FRONT,
	};

	G3D::TextureRef cubeMap = G3D::Texture::fromMemory(
		"proceduralSkyCube",
		faces,
		G3D::TextureFormat::RGB8,
		faceSize,
		faceSize,
		1,
		G3D::TextureFormat::RGB8,
		G3D::Texture::CLAMP,
		G3D::Texture::BILINEAR_NO_MIPMAP,
		G3D::Texture::DIM_CUBE_MAP
	);

	G3D::SkyRef g3dSky =
		G3D::Sky::fromCubeMap(nullptr, cubeMap, assetFolder(), drawCelestialBodies, 1.0);

	if (g3dSky.notNull()) {
		g3dSky->setNumStars(numStars);
	}

	return g3dSky;
}

} // namespace RBX

template class RBX::FactoryProduct<RBX::ProceduralSky, RBX::Sky, RBX::sProceduralSky>;
template class RBX::Reflection::Described<
	RBX::ProceduralSky,
	RBX::sProceduralSky,
	RBX::FactoryProduct<RBX::ProceduralSky, RBX::Sky, RBX::sProceduralSky>>;
template class RBX::DescribedCreatable<RBX::ProceduralSky, RBX::Sky, RBX::sProceduralSky>;
