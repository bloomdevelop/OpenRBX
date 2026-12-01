#ifndef V8DATAMODEL_PROCEDURALSKY_H
#define V8DATAMODEL_PROCEDURALSKY_H

#include "v8datamodel/Sky.h"

namespace RBX {

extern char sProceduralSky[];

/**
 * A Sky that is generated from colors and a sun size instead of six
 * skybox textures.
 *
 * The gradient follows Godot 4.4's ProceduralSkyMaterial, which is also what
 * Polytoria's ProceduralSky is built on. The shader uses the angle from the
 * zenith and an easing curve rather than a plain linear blend:
 *
 *   v_angle = acos(clamp(dir.y, -1, 1))
 *   sky     = mix(HorizonColor, SkyTint,
 *                1 - pow(1 - (1 - v_angle / (pi/2)), 1 / 0.15))
 *   ground  = mix(HorizonColor, GroundColor,
 *                1 - pow(1 - ((v_angle - pi/2) / (pi/2)), 1 / 0.02))
 *   color   = (dir.y >= 0 ? sky : ground) * Exposure
 *
 * The sun, moon and stars still come from RbxSky's billboards in the Ogre
 * path, so they keep moving with Lighting.TimeOfDay without rebuilding the
 * sky texture.
 */
class ProceduralSky : public DescribedCreatable<ProceduralSky, Sky, sProceduralSky>
{
public:
	static constexpr int DEFAULT_FACE_SIZE = 256;
	enum Face
	{
		FACE_FRONT = 0,
		FACE_BACK,
		FACE_LEFT,
		FACE_RIGHT,
		FACE_UP,
		FACE_DOWN,
		FACE_COUNT
	};

	static Reflection::BoundProp<G3D::Color3, 1> prop_SkyTint;
	static Reflection::BoundProp<G3D::Color3, 1> prop_HorizonColor;
	static Reflection::BoundProp<G3D::Color3, 1> prop_GroundColor;
	static Reflection::BoundProp<float, 1> prop_SunSize;
	static Reflection::BoundProp<float, 1> prop_Exposure;

	G3D::Color3 skyTint;
	G3D::Color3 horizonColor;
	G3D::Color3 groundColor;
	float sunSize;
	float exposure;

	ProceduralSky();

	/** Color for one view direction, without the celestial bodies. */
	G3D::Color3 sampleDirection(const G3D::Vector3& direction) const;

	/**
	 * Fills six square RGB faces in FACE_* order.
	 * out must contain 6 * faceSize * faceSize * 3 bytes.
	 */
	void renderFaces(G3D::uint8* out, int faceSize) const;

	/** Builds a G3D sky for the legacy renderer / thumbnail generator. */
	G3D::SkyRef getG3DSky() const;

	static G3D::Vector3 directionForFacePixel(Face face, float u, float v);
	static int facePixelCount(int faceSize) { return faceSize * faceSize * 3; }
};

} // namespace RBX

#endif // V8DATAMODEL_PROCEDURALSKY_H
