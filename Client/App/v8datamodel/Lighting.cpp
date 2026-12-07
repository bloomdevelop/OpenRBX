#include "v8datamodel/Lighting.h"

#include "util/RunStateOwner.h"
#include "util/Utilities.h"
#include "v8datamodel/ProceduralSky.h"
#include "v8datamodel/Sky.h"

#include <G3D/format.h>
#include <algorithm>
#include <vector>

namespace RBX {

char sLighting[] = "Lighting";

Reflection::SignalDesc<Lighting, void(bool)> Lighting::event_LightingChanged("LightingChanged", "skyboxChanged");

namespace {

// Express a sky-derived color as a multiplier on the value it replaces. This
// keeps the default lighting unchanged at the reference sun while letting
// time of day and sky properties shift the hue and strength of the light.
G3D::Color3 lightingTint(const G3D::Color3& derived, const G3D::Color3& reference, float minimum)
{
	const auto channel = [minimum](float value, float ref) {
		return std::clamp(value / std::max(ref, 0.01f), minimum, 4.0f);
	};
	return G3D::Color3(
		channel(derived.r, reference.r), channel(derived.g, reference.g), channel(derived.b, reference.b)
	);
}

} // namespace

} // namespace RBX

static RBX::Reflection::PropDescriptor<RBX::Lighting, G3D::Color3> desc_AmbientTop(
	"TopAmbientV9", "Appearance", &RBX::Lighting::getAmbientTop, &RBX::Lighting::setAmbientTop
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, G3D::Color3> desc_AmbientBottom(
	"BottomAmbientV9", "Appearance", &RBX::Lighting::getAmbientBottom, &RBX::Lighting::setAmbientBottom
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, G3D::Color3> desc_LightColor(
	"SpotLightV9", "Appearance", &RBX::Lighting::getLightColor, &RBX::Lighting::setLightColor
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, G3D::Color3> desc_ClearColor(
	"ClearColor", "Appearance", &RBX::Lighting::getClearColor3, &RBX::Lighting::setClearColor3
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, std::string> prop_Time(
	"TimeOfDay", "Data", &RBX::Lighting::getTimeStr, &RBX::Lighting::setTimeStr
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, double> prop_ClockTime(
	"ClockTime", "Data", &RBX::Lighting::getClockTime, &RBX::Lighting::setClockTime
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, bool> desc_ShadowsEnabled(
	"ShadowsEnabled", "Appearance", &RBX::Lighting::getShadowsEnabled, &RBX::Lighting::setShadowsEnabled
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, bool> desc_SkyLightingEnabled(
	"SkyLightingEnabled", "Appearance", &RBX::Lighting::getSkyLightingEnabled, &RBX::Lighting::setSkyLightingEnabled
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, float> prop_GeographicLatitude(
	"GeographicLatitude", "Data", &RBX::Lighting::getGeographicLatitude, &RBX::Lighting::setGeographicLatitude
);

static RBX::Reflection::BoundFuncDesc<RBX::Lighting, float(), 0> prop_GetMoonPhase(
	&RBX::Lighting::getMoonPhase, "GetMoonPhase", RBX::Reflection::FunctionDescriptor::AnyCaller
);

static RBX::Reflection::BoundFuncDesc<RBX::Lighting, G3D::Vector3(), 0> prop_GetMoonPosition(
	&RBX::Lighting::getMoonPosition, "GetMoonDirection", RBX::Reflection::FunctionDescriptor::AnyCaller
);

static RBX::Reflection::BoundFuncDesc<RBX::Lighting, G3D::Vector3(), 0> prop_GetSunPosition(
	&RBX::Lighting::getSunPosition, "GetSunDirection", RBX::Reflection::FunctionDescriptor::AnyCaller
);

static RBX::Reflection::BoundFuncDesc<RBX::Lighting, double(), 0> func_GetMinutesAfterMidnight(
	&RBX::Lighting::getMinutesAfterMidnight, "GetMinutesAfterMidnight", RBX::Reflection::FunctionDescriptor::AnyCaller
);

static RBX::Reflection::BoundFuncDesc<RBX::Lighting, void(double), 1> func_SetMinutesAfterMidnight(
	&RBX::Lighting::setMinutesAfterMidnight,
	"SetMinutesAfterMidnight",
	"minutes",
	RBX::Reflection::FunctionDescriptor::AnyCaller
);

namespace RBX {

void Lighting::fireLightingChanged(bool skyChanged)
{
	event_LightingChanged.fire(this, skyChanged);

	if (RunService* runService = ServiceProvider::find<RunService>(this)) {
		runService->invalidateRunViews();
	}
}

G3D::Vector3 Lighting::getMoonPosition()
{
	return skyParameters.physicallyCorrect ? skyParameters.trueMoonPosition : skyParameters.moonPosition;
}

G3D::Vector3 Lighting::getSunPosition()
{
	return skyParameters.physicallyCorrect ? skyParameters.trueSunPosition : skyParameters.sunPosition;
}

bool Lighting::askAddChild(const Instance* instance) const
{
	return dynamic_cast<const Sky*>(instance) != nullptr;
}

void Lighting::replaceSky(Sky* newSky)
{
	while (Sky* oldSky = findFirstChildOfType<Sky>()) {
		oldSky->setParent(nullptr);
	}

	newSky->setParent(this);
}

double Lighting::getMinutesAfterMidnight()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(timeOfDay).count() / 60000.0;
}

double Lighting::getClockTime() const
{
	return static_cast<double>(timeOfDay.count()) / 3600.0;
}

void Lighting::setClockTime(double value)
{
	setTime(std::chrono::round<std::chrono::seconds>(std::chrono::duration<double>(value * 3600.0)));
}

std::string Lighting::getTimeStr() const
{
	const long long total = std::chrono::abs(timeOfDay).count();

	return G3D::format(
		"%s%02d:%02d:%02d",
		timeOfDay.count() < 0 ? "-" : "",
		static_cast<int>(total / 3600),
		static_cast<int>(total / 60 % 60),
		static_cast<int>(total % 60)
	);
}

Lighting::Lighting()
	: ambientTop(209 / 255.0f, 208 / 255.0f, 217 / 255.0f), ambientBottom(122 / 255.0f, 134 / 255.0f, 120 / 255.0f),
	  hasSky(true), clearColor(G3D::Color3::white()), timeOfDay(std::chrono::hours(14))
{
	skyParameters.lightColor = G3D::Color3(152 / 255.0f, 137 / 255.0f, 102 / 255.0f);
	skyParameters.setTime(static_cast<int>(timeOfDay.count()));

	baseAmbientTop = ambientTop;
	baseAmbientBottom = ambientBottom;
	baseLightColor = skyParameters.lightColor;

	// The neutral sky at the default time is the reference for the tints.
	const ProceduralSky neutralSky;
	const ProceduralSky::LightingContribution reference = neutralSky.lightingForSun(getSunPosition());
	referenceAmbientTop = reference.ambientTop;
	referenceAmbientBottom = reference.ambientBottom;
	referenceLightColor = reference.lightColor;

	setName("Lighting");
}

void Lighting::setClearColor(G3D::Color4 value)
{
	if (value != clearColor) {
		clearColor = value;
		raisePropertyChanged(desc_ClearColor);
		fireLightingChanged(false);
	}
}

void Lighting::setLightColor(G3D::Color3 value)
{
	if (value != skyParameters.lightColor) {
		skyParameters.lightColor = value;
		baseLightColor = value;
		raisePropertyChanged(desc_LightColor);
		fireLightingChanged(false);
	}
}

void Lighting::setAmbientBottom(G3D::Color3 value)
{
	if (value != ambientBottom) {
		ambientBottom = value;
		baseAmbientBottom = value;
		raisePropertyChanged(desc_AmbientBottom);
		fireLightingChanged(false);
	}
}

void Lighting::refreshSky()
{
	refreshSky(nullptr);
}

void Lighting::refreshSky(const Instance* ignoreChild)
{
	ProceduralSky* proceduralSky = nullptr;
	Sky* plainSky = nullptr;

	for_eachChild([&](Instance* child) {
		if (child == ignoreChild) {
			return;
		}

		if (ProceduralSky* candidate = dynamic_cast<ProceduralSky*>(child)) {
			if (!proceduralSky) {
				proceduralSky = candidate;
			}
		}
		else if (Sky* candidate = dynamic_cast<Sky*>(child)) {
			if (!plainSky) {
				plainSky = candidate;
			}
		}
	});

	if (proceduralSky) {
		sky = shared_from(proceduralSky);
	}
	else if (plainSky) {
		sky = shared_from(plainSky);
	}
	else {
		sky.reset();
	}

	applySkyLighting();
}

void Lighting::onChildRemoving(Instance* child)
{
	if (dynamic_cast<Sky*>(child)) {
		const std::shared_ptr<Sky> previousSky = sky;

		// The child is still in our list here, so select a fallback without it.
		refreshSky(child);

		if (sky != previousSky) {
			fireLightingChanged(true);
		}
	}
}

void Lighting::onChildAdded(Instance* child)
{
	if (dynamic_cast<Sky*>(child)) {
		refreshSky();
		fireLightingChanged(true);
	}
}

void Lighting::onChildRemoved(Instance* child)
{
	if (dynamic_cast<Sky*>(child)) {
		const std::shared_ptr<Sky> previousSky = sky;

		refreshSky();

		if (sky != previousSky) {
			fireLightingChanged(true);
		}
	}
}

void Lighting::onChildChanged(Instance* instance, const PropertyChanged& event)
{
	Instance::onChildChanged(instance, event);
	if (sky.get() == instance) {
		applySkyLighting();
		fireLightingChanged(true);
	}
}

void Lighting::setTime(std::chrono::seconds value)
{
	int seconds = static_cast<int>(value.count());
	seconds = seconds % 86400;

	if (timeOfDay.count() != seconds) {
		timeOfDay = std::chrono::seconds(seconds);

		skyParameters.setTime(seconds);
		applySkyLighting();
		raisePropertyChanged(prop_Time);
		raisePropertyChanged(prop_ClockTime);
		fireLightingChanged(false);
	}
}

void Lighting::setAmbientTop(G3D::Color3 value)
{
	if (value != ambientTop) {
		ambientTop = value;
		baseAmbientTop = value;
		raisePropertyChanged(desc_AmbientTop);
		fireLightingChanged(false);
	}
}

void Lighting::setSkyLightingEnabled(bool value)
{
	if (value != skyLightingEnabled) {
		skyLightingEnabled = value;
		if (value) {
			applySkyLighting();
		}
		else {
			restoreSkyLighting();
		}
		raisePropertyChanged(desc_SkyLightingEnabled);
		fireLightingChanged(false);
	}
}

void Lighting::applySkyLighting()
{
	ProceduralSky* proceduralSky = dynamic_cast<ProceduralSky*>(sky.get());
	if (!skyLightingEnabled || isSkySuppressed() || !proceduralSky) {
		restoreSkyLighting();
		return;
	}

	if (!skyLightingApplied) {
		baseAmbientTop = ambientTop;
		baseAmbientBottom = ambientBottom;
		baseLightColor = skyParameters.lightColor;
		skyLightingApplied = true;
	}

	const ProceduralSky::LightingContribution contribution = proceduralSky->lightingForSun(getSunPosition());
	const G3D::Color3 top = baseAmbientTop * lightingTint(contribution.ambientTop, referenceAmbientTop, 0.12f);
	const G3D::Color3 bottom =
		baseAmbientBottom * lightingTint(contribution.ambientBottom, referenceAmbientBottom, 0.12f);
	const G3D::Color3 light = baseLightColor * lightingTint(contribution.lightColor, referenceLightColor, 0.2f);

	if (top != ambientTop) {
		ambientTop = top;
		raisePropertyChanged(desc_AmbientTop);
	}
	if (bottom != ambientBottom) {
		ambientBottom = bottom;
		raisePropertyChanged(desc_AmbientBottom);
	}
	if (light != skyParameters.lightColor) {
		skyParameters.lightColor = light;
		raisePropertyChanged(desc_LightColor);
	}
}

void Lighting::restoreSkyLighting()
{
	if (!skyLightingApplied) {
		return;
	}
	skyLightingApplied = false;

	if (baseAmbientTop != ambientTop) {
		ambientTop = baseAmbientTop;
		raisePropertyChanged(desc_AmbientTop);
	}
	if (baseAmbientBottom != ambientBottom) {
		ambientBottom = baseAmbientBottom;
		raisePropertyChanged(desc_AmbientBottom);
	}
	if (baseLightColor != skyParameters.lightColor) {
		skyParameters.lightColor = baseLightColor;
		raisePropertyChanged(desc_LightColor);
	}
}

void Lighting::setShadowsEnabled(bool value)
{
	if (value != shadowsEnabled) {
		shadowsEnabled = value;
		raisePropertyChanged(desc_ShadowsEnabled);
		fireLightingChanged(false);
	}
}

void Lighting::setGeographicLatitude(float value)
{
	if (value != skyParameters.geoLatitude) {
		skyParameters.geoLatitude = value;
		// Recompute the sun vector for the new latitude without disturbing a
		// manually set light color when sky-driven lighting is off.
		const G3D::Color3 previousLightColor = skyParameters.lightColor;
		skyParameters.setTime(static_cast<int>(timeOfDay.count()));
		if (!skyLightingApplied) {
			skyParameters.lightColor = previousLightColor;
		}
		applySkyLighting();
		raisePropertyChanged(prop_GeographicLatitude);
		fireLightingChanged(false);
	}
}

void Lighting::setMinutesAfterMidnight(double value)
{
	setTime(std::chrono::seconds(static_cast<long>(value * 60.0)));
}

void Lighting::setTimeStr(const std::string& value)
{
	const bool negative = value.at(0) == '-';
	const std::vector<std::string> tokens = tokenize(value, "-:,.");

	int hours = 0;
	unsigned short minutes = 0;
	unsigned short seconds = 0;
	long long fraction = 0;

	for (std::vector<std::string>::size_type i = 0; i < tokens.size() && i < 4; ++i) {
		switch (i) {
		case 0:
			hours = lexicalCast<int>(tokens[i]);
			break;
		case 1:
			minutes = lexicalCast<unsigned short>(tokens[i]);
			break;
		case 2:
			seconds = lexicalCast<unsigned short>(tokens[i]);
			break;
		case 3: {
			const std::string::size_type precision = 6;

			fraction = lexicalCast<long long>(tokens[i].substr(0, precision));

			for (std::string::size_type digits = tokens[i].size(); digits < precision; ++digits) {
				fraction *= 10;
			}
		} break;
		}
	}

	long long microseconds = (static_cast<long long>(hours) * 3600 + minutes * 60 + seconds) * 1000000 + fraction;

	if (negative) {
		microseconds = -microseconds;
	}

	setTime(std::chrono::seconds(microseconds / 1000000));
}

} // namespace RBX

template class RBX::FactoryProduct<RBX::Lighting, RBX::Instance, RBX::sLighting>;
template class RBX::Reflection::
	Described<RBX::Lighting, RBX::sLighting, RBX::FactoryProduct<RBX::Lighting, RBX::Instance, RBX::sLighting>>;
template class RBX::DescribedCreatable<RBX::Lighting, RBX::Instance, RBX::sLighting>;
template const RBX::FactoryProduct<RBX::Sky, RBX::Instance, RBX::sSky>::Creator
	RBX::FactoryProduct<RBX::Sky, RBX::Instance, RBX::sSky>::creator;
