#ifndef V8DATAMODEL_LIGHTING_H
#define V8DATAMODEL_LIGHTING_H

#include "reflection/signal.h"
#include "util/Handle.h"
#include "v8tree/Instance.h"
#include "v8tree/Service.h"

#include <G3D/Color3.h>
#include <G3D/Color4.h>
#include <GLG3D/LightingParameters.h>
#include <chrono>
#include <memory>
#include <string>

namespace RBX {

class Sky;

extern char sLighting[];
class Lighting : public DescribedCreatable<Lighting, Instance, sLighting>, public Service
{
private:
	G3D::LightingParameters skyParameters;
	G3D::Color3 ambientTop;
	G3D::Color3 ambientBottom;
	bool hasSky;
	G3D::Color4 clearColor;
	std::chrono::seconds timeOfDay;

	bool shadowsEnabled = true;
	int shadowMapSize = 2048;
	float shadowBias = 0.0005f;
	float shadowDistance = 200.0f;
	bool shadowFrustumFit = true;
	bool shadowTexelSnap = true;
	int shadowPcfQuality = 2;
	bool shadowBetterBias = true;
	float shadowSlopeBias = 0.001f;
	float shadowNormalBias = 0.05f;
	int shadowCascadeCount = 4;

public:
	Lighting();

	void replaceSky(Sky* sky);

	static Reflection::SignalDesc<Lighting, void(bool)> event_LightingChanged;

	bool isSkySuppressed() const { return !hasSky; }
	void suppressSky(const bool value) { hasSky = !value; }

	std::shared_ptr<Sky> sky;

	const G3D::LightingParameters& getSkyParameters() const { return skyParameters; }
	G3D::Color4 getClearColor() const { return clearColor; }
	void setClearColor(G3D::Color4 value);

	G3D::Color3 getLightColor() const { return skyParameters.lightColor; }
	void setLightColor(G3D::Color3 value);

	G3D::Color3 getAmbientTop() const { return ambientTop; }
	void setAmbientTop(G3D::Color3 value);

	G3D::Color3 getAmbientBottom() const { return ambientBottom; }
	void setAmbientBottom(G3D::Color3 value);

	bool getShadowsEnabled() const { return shadowsEnabled; }
	void setShadowsEnabled(bool value);
	int getShadowMapSize() const { return shadowMapSize; }
	void setShadowMapSize(int value);
	float getShadowBias() const { return shadowBias; }
	void setShadowBias(float value);
	float getShadowDistance() const { return shadowDistance; }
	void setShadowDistance(float value);
	bool getShadowFrustumFit() const { return shadowFrustumFit; }
	void setShadowFrustumFit(bool value);
	bool getShadowTexelSnap() const { return shadowTexelSnap; }
	void setShadowTexelSnap(bool value);
	int getShadowPcfQuality() const { return shadowPcfQuality; }
	void setShadowPcfQuality(int value);
	bool getShadowBetterBias() const { return shadowBetterBias; }
	void setShadowBetterBias(bool value);
	float getShadowSlopeBias() const { return shadowSlopeBias; }
	void setShadowSlopeBias(float value);
	float getShadowNormalBias() const { return shadowNormalBias; }
	void setShadowNormalBias(float value);
	int getShadowCascadeCount() const { return shadowCascadeCount; }
	void setShadowCascadeCount(int value);

	std::string getTimeStr() const;
	void setTimeStr(const std::string& value);
	double getClockTime() const;
	void setClockTime(double value);
	void setTime(std::chrono::seconds value);
	double getGameTime() const;
	double getMinutesAfterMidnight();
	void setMinutesAfterMidnight(double value);

	float getMoonPhase() { return skyParameters.moonPhase; }

	G3D::Vector3 getMoonPosition();
	G3D::Vector3 getSunPosition();

	float getGeographicLatitude() const { return skyParameters.geoLatitude; }
	void setGeographicLatitude(float value);

	G3D::Color3 getClearColor3() const { return G3D::Color3(clearColor.r, clearColor.g, clearColor.b); }

	void setClearColor3(G3D::Color3 value) { setClearColor(G3D::Color4(value, 1.0f)); }

protected:
	void onChildAdded(Instance* child) override;
	void onChildRemoving(Instance* child) override;
	void onChildRemoved(Instance* child) override;
	void onChildChanged(Instance* instance, const PropertyChanged& event) override;
	bool askAddChild(const Instance* instance) const override;

private:
	void refreshSky();
	void refreshSky(const Instance* ignoreChild);
	void fireLightingChanged(bool skyChanged);
};

} // namespace RBX

#endif // V8DATAMODEL_LIGHTING_H
