#ifndef V8DATAMODEL_LIGHT_H
#define V8DATAMODEL_LIGHT_H

#include "reflection/property.h"
#include "util/NormalId.h"
#include "v8tree/Instance.h"

#include <G3D/Color3.h>
#include <cmath>

namespace RBX {

extern const char sLight[];
extern char sPointLight[];
extern char sSpotLight[];
extern char sSurfaceLight[];

/**
 * Base class for local lights that live inside a part. A light only has an
 * effect while parented to a PartInstance: PointLight shines from the part
 * centre in all directions, SpotLight shines out of the part's Front face,
 * and SurfaceLight shines out of one chosen face (see Face).
 *
 * Shadows defaults to true so a light casts shadows as soon as it is placed;
 * set Shadows to false to light the scene without paying for (or seeing) a
 * shadow map / shadow volume from that light. The global Lighting
 * ShadowsEnabled switch still disables every light's shadows at once.
 *
 * Range is in studs: a light contributes nothing at or beyond Range, and a
 * Range of 0 disables the light. SpotLight/SurfaceLight Angle is the full
 * cone angle in degrees, clamped to 0..180, along the facing direction.
 */
class Light : public Reflection::Described<Light, sLight, Instance>
{
private:
	G3D::Color3 color;
	float brightness;
	bool enabled;
	bool shadows;

protected:
	Light();

	bool askSetParent(const Instance* instance) const override;

public:
	static const Reflection::PropDescriptor<Light, G3D::Color3> prop_Color;
	static const Reflection::PropDescriptor<Light, float> prop_Brightness;
	static const Reflection::PropDescriptor<Light, bool> prop_Enabled;
	static const Reflection::PropDescriptor<Light, bool> prop_Shadows;

	G3D::Color3 getColor() const { return color; }
	void setColor(G3D::Color3 value);

	float getBrightness() const { return brightness; }
	void setBrightness(float value);

	bool getEnabled() const { return enabled; }
	void setEnabled(bool value);

	bool getShadows() const { return shadows; }
	void setShadows(bool value);
};

class PointLight : public DescribedCreatable<PointLight, Light, sPointLight>
{
private:
	float range;

public:
	PointLight();

	static const Reflection::PropDescriptor<PointLight, float> prop_Range;

	float getRange() const { return range; }
	void setRange(float value);

	/** Range with non-finite values sanitized to "off". */
	float sanitizedRange() const { return std::isfinite(range) ? std::max(range, 0.0f) : 0.0f; }
};

class SpotLight : public DescribedCreatable<SpotLight, Light, sSpotLight>
{
private:
	float range;
	float angle;

public:
	SpotLight();

	static const Reflection::PropDescriptor<SpotLight, float> prop_Range;
	static const Reflection::PropDescriptor<SpotLight, float> prop_Angle;

	float getRange() const { return range; }
	void setRange(float value);

	float getAngle() const { return angle; }
	void setAngle(float value);

	float sanitizedRange() const { return std::isfinite(range) ? std::max(range, 0.0f) : 0.0f; }
	float sanitizedAngle() const { return std::isfinite(angle) ? std::clamp(angle, 0.0f, 180.0f) : 0.0f; }
};

class SurfaceLight : public DescribedCreatable<SurfaceLight, Light, sSurfaceLight>
{
private:
	float range;
	float angle;
	NormalId face;

public:
	SurfaceLight();

	static const Reflection::PropDescriptor<SurfaceLight, float> prop_Range;
	static const Reflection::PropDescriptor<SurfaceLight, float> prop_Angle;
	static const Reflection::EnumPropDescriptor<SurfaceLight, NormalId> prop_Face;

	float getRange() const { return range; }
	void setRange(float value);

	float getAngle() const { return angle; }
	void setAngle(float value);

	NormalId getFace() const { return face; }
	void setFace(NormalId value);

	float sanitizedRange() const { return std::isfinite(range) ? std::max(range, 0.0f) : 0.0f; }
	float sanitizedAngle() const { return std::isfinite(angle) ? std::clamp(angle, 0.0f, 180.0f) : 0.0f; }
};

} // namespace RBX

#endif // V8DATAMODEL_LIGHT_H
