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

static RBX::Reflection::PropDescriptor<RBX::Lighting, int> desc_ShadowMapSize(
	"ShadowMapSize", "Appearance", &RBX::Lighting::getShadowMapSize, &RBX::Lighting::setShadowMapSize
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, float> desc_ShadowBias(
	"ShadowBias", "Appearance", &RBX::Lighting::getShadowBias, &RBX::Lighting::setShadowBias
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, float> desc_ShadowDistance(
	"ShadowDistance", "Appearance", &RBX::Lighting::getShadowDistance, &RBX::Lighting::setShadowDistance
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, bool> desc_ShadowFrustumFit(
	"ShadowFrustumFit", "Appearance", &RBX::Lighting::getShadowFrustumFit, &RBX::Lighting::setShadowFrustumFit
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, bool> desc_ShadowTexelSnap(
	"ShadowTexelSnap", "Appearance", &RBX::Lighting::getShadowTexelSnap, &RBX::Lighting::setShadowTexelSnap
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, int> desc_ShadowPcfQuality(
	"ShadowPcfQuality", "Appearance", &RBX::Lighting::getShadowPcfQuality, &RBX::Lighting::setShadowPcfQuality
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, int> desc_ShadowCascadeCount(
	"ShadowCascadeCount", "Appearance", &RBX::Lighting::getShadowCascadeCount, &RBX::Lighting::setShadowCascadeCount
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, bool> desc_ShadowBetterBias(
	"ShadowBetterBias", "Appearance", &RBX::Lighting::getShadowBetterBias, &RBX::Lighting::setShadowBetterBias
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, float> desc_ShadowSlopeBias(
	"ShadowSlopeBias", "Appearance", &RBX::Lighting::getShadowSlopeBias, &RBX::Lighting::setShadowSlopeBias
);

static RBX::Reflection::PropDescriptor<RBX::Lighting, float> desc_ShadowNormalBias(
	"ShadowNormalBias", "Appearance", &RBX::Lighting::getShadowNormalBias, &RBX::Lighting::setShadowNormalBias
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
		raisePropertyChanged(desc_LightColor);
		fireLightingChanged(false);
	}
}

void Lighting::setAmbientBottom(G3D::Color3 value)
{
	if (value != ambientBottom) {
		ambientBottom = value;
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
		raisePropertyChanged(prop_Time);
		raisePropertyChanged(prop_ClockTime);
		fireLightingChanged(false);
	}
}

void Lighting::setAmbientTop(G3D::Color3 value)
{
	if (value != ambientTop) {
		ambientTop = value;
		raisePropertyChanged(desc_AmbientTop);
		fireLightingChanged(false);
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

void Lighting::setShadowMapSize(int value)
{
	value = std::clamp(value, 256, 4096);
	if (value != shadowMapSize) {
		shadowMapSize = value;
		raisePropertyChanged(desc_ShadowMapSize);
		fireLightingChanged(false);
	}
}

void Lighting::setShadowBias(float value)
{
	if (value != shadowBias) {
		shadowBias = value;
		raisePropertyChanged(desc_ShadowBias);
		fireLightingChanged(false);
	}
}

void Lighting::setShadowDistance(float value)
{
	value = std::max(value, 1.0f);
	if (value != shadowDistance) {
		shadowDistance = value;
		raisePropertyChanged(desc_ShadowDistance);
		fireLightingChanged(false);
	}
}

void Lighting::setShadowFrustumFit(bool value)
{
	if (value != shadowFrustumFit) {
		shadowFrustumFit = value;
		raisePropertyChanged(desc_ShadowFrustumFit);
		fireLightingChanged(false);
	}
}

void Lighting::setShadowTexelSnap(bool value)
{
	if (value != shadowTexelSnap) {
		shadowTexelSnap = value;
		raisePropertyChanged(desc_ShadowTexelSnap);
		fireLightingChanged(false);
	}
}

void Lighting::setShadowPcfQuality(int value)
{
	value = std::clamp(value, 0, 3);
	if (value != shadowPcfQuality) {
		shadowPcfQuality = value;
		raisePropertyChanged(desc_ShadowPcfQuality);
		fireLightingChanged(false);
	}
}

void Lighting::setShadowBetterBias(bool value)
{
	if (value != shadowBetterBias) {
		shadowBetterBias = value;
		raisePropertyChanged(desc_ShadowBetterBias);
		fireLightingChanged(false);
	}
}

void Lighting::setShadowSlopeBias(float value)
{
	value = std::clamp(value, 0.0f, 0.02f);
	if (value != shadowSlopeBias) {
		shadowSlopeBias = value;
		raisePropertyChanged(desc_ShadowSlopeBias);
		fireLightingChanged(false);
	}
}

void Lighting::setShadowNormalBias(float value)
{
	value = std::clamp(value, 0.0f, 0.5f);
	if (value != shadowNormalBias) {
		shadowNormalBias = value;
		raisePropertyChanged(desc_ShadowNormalBias);
		fireLightingChanged(false);
	}
}

void Lighting::setShadowCascadeCount(int value)
{
	value = std::clamp(value, 1, 4);
	if (value != shadowCascadeCount) {
		shadowCascadeCount = value;
		raisePropertyChanged(desc_ShadowCascadeCount);
		fireLightingChanged(false);
	}
}

void Lighting::setGeographicLatitude(float value)
{
	if (value != skyParameters.geoLatitude) {
		skyParameters.geoLatitude = value;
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
