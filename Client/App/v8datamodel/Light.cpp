#include "v8datamodel/Light.h"

#include "v8datamodel/PartInstance.h"

#include <algorithm>
#include <cmath>

namespace RBX {

const char sLight[] = "Light";
char sPointLight[] = "PointLight";
char sSpotLight[] = "SpotLight";
char sSurfaceLight[] = "SurfaceLight";

using namespace Reflection;

const PropDescriptor<Light, G3D::Color3> Light::prop_Color("Color", "Appearance", &Light::getColor, &Light::setColor);
const PropDescriptor<Light, float> Light::prop_Brightness(
	"Brightness", "Appearance", &Light::getBrightness, &Light::setBrightness
);
const PropDescriptor<Light, bool> Light::prop_Enabled("Enabled", "Appearance", &Light::getEnabled, &Light::setEnabled);
const PropDescriptor<Light, bool> Light::prop_Shadows("Shadows", "Appearance", &Light::getShadows, &Light::setShadows);

const PropDescriptor<PointLight, float> PointLight::prop_Range(
	"Range", "Appearance", &PointLight::getRange, &PointLight::setRange
);

const PropDescriptor<SpotLight, float> SpotLight::prop_Range(
	"Range", "Appearance", &SpotLight::getRange, &SpotLight::setRange
);
const PropDescriptor<SpotLight, float> SpotLight::prop_Angle(
	"Angle", "Appearance", &SpotLight::getAngle, &SpotLight::setAngle
);

const PropDescriptor<SurfaceLight, float> SurfaceLight::prop_Range(
	"Range", "Appearance", &SurfaceLight::getRange, &SurfaceLight::setRange
);
const PropDescriptor<SurfaceLight, float> SurfaceLight::prop_Angle(
	"Angle", "Appearance", &SurfaceLight::getAngle, &SurfaceLight::setAngle
);
const EnumPropDescriptor<SurfaceLight, NormalId> SurfaceLight::prop_Face(
	"Face", "Data", &SurfaceLight::getFace, &SurfaceLight::setFace
);

namespace {

bool finite(float value)
{
	return std::isfinite(value);
}

} // namespace

Light::Light() : color(G3D::Color3::white()), brightness(1.0f), enabled(true), shadows(true)
{
}

bool Light::askSetParent(const Instance* instance) const
{
	// A light's position and facing come from its part, so it can only be
	// parented directly to a part (mirrors FaceInstance/Decal).
	return dynamic_cast<const PartInstance*>(instance) != nullptr;
}

void Light::setColor(G3D::Color3 value)
{
	if (!finite(value.r) || !finite(value.g) || !finite(value.b)) {
		return;
	}
	value.r = std::max(value.r, 0.0f);
	value.g = std::max(value.g, 0.0f);
	value.b = std::max(value.b, 0.0f);
	if (color != value) {
		color = value;
		raisePropertyChanged(prop_Color);
	}
}

void Light::setBrightness(float value)
{
	if (!finite(value)) {
		return;
	}
	value = std::max(value, 0.0f);
	if (brightness != value) {
		brightness = value;
		raisePropertyChanged(prop_Brightness);
	}
}

void Light::setEnabled(bool value)
{
	if (enabled != value) {
		enabled = value;
		raisePropertyChanged(prop_Enabled);
	}
}

void Light::setShadows(bool value)
{
	if (shadows != value) {
		shadows = value;
		raisePropertyChanged(prop_Shadows);
	}
}

PointLight::PointLight() : range(8.0f)
{
	setName("PointLight");
}

void PointLight::setRange(float value)
{
	if (!finite(value)) {
		return;
	}
	value = std::max(value, 0.0f);
	if (range != value) {
		range = value;
		raisePropertyChanged(prop_Range);
	}
}

SpotLight::SpotLight() : range(8.0f), angle(70.0f)
{
	setName("SpotLight");
}

void SpotLight::setRange(float value)
{
	if (!finite(value)) {
		return;
	}
	value = std::max(value, 0.0f);
	if (range != value) {
		range = value;
		raisePropertyChanged(prop_Range);
	}
}

void SpotLight::setAngle(float value)
{
	if (!finite(value)) {
		return;
	}
	value = std::clamp(value, 0.0f, 180.0f);
	if (angle != value) {
		angle = value;
		raisePropertyChanged(prop_Angle);
	}
}

SurfaceLight::SurfaceLight() : range(8.0f), angle(90.0f), face(NORM_Z_NEG)
{
	setName("SurfaceLight");
}

void SurfaceLight::setRange(float value)
{
	if (!finite(value)) {
		return;
	}
	value = std::max(value, 0.0f);
	if (range != value) {
		range = value;
		raisePropertyChanged(prop_Range);
	}
}

void SurfaceLight::setAngle(float value)
{
	if (!finite(value)) {
		return;
	}
	value = std::clamp(value, 0.0f, 180.0f);
	if (angle != value) {
		angle = value;
		raisePropertyChanged(prop_Angle);
	}
}

void SurfaceLight::setFace(NormalId value)
{
	if (value == NORM_UNDEFINED) {
		return;
	}
	if (face != value) {
		face = value;
		raisePropertyChanged(prop_Face);
	}
}

} // namespace RBX

template class RBX::FactoryProduct<RBX::PointLight, RBX::Light, RBX::sPointLight>;
template class RBX::Reflection::
	Described<RBX::PointLight, RBX::sPointLight, RBX::FactoryProduct<RBX::PointLight, RBX::Light, RBX::sPointLight>>;
template class RBX::DescribedCreatable<RBX::PointLight, RBX::Light, RBX::sPointLight>;

template class RBX::FactoryProduct<RBX::SpotLight, RBX::Light, RBX::sSpotLight>;
template class RBX::Reflection::
	Described<RBX::SpotLight, RBX::sSpotLight, RBX::FactoryProduct<RBX::SpotLight, RBX::Light, RBX::sSpotLight>>;
template class RBX::DescribedCreatable<RBX::SpotLight, RBX::Light, RBX::sSpotLight>;

template class RBX::FactoryProduct<RBX::SurfaceLight, RBX::Light, RBX::sSurfaceLight>;
template class RBX::Reflection::Described<
	RBX::SurfaceLight,
	RBX::sSurfaceLight,
	RBX::FactoryProduct<RBX::SurfaceLight, RBX::Light, RBX::sSurfaceLight>>;
template class RBX::DescribedCreatable<RBX::SurfaceLight, RBX::Light, RBX::sSurfaceLight>;
