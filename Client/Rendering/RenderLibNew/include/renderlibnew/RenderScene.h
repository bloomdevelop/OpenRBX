#ifndef RENDERLIBNEW_RENDERSCENE_H
#define RENDERLIBNEW_RENDERSCENE_H

#include "renderlib/RenderStats.h"
#include "renderlibnew/EffectSettings.h"
#include "renderlibnew/RenderSurface.h"

#include <G3D/Array.h>
#include <G3D/Color4.h>
#include <G3D/GCamera.h>
#include <G3D/ReferenceCount.h>
#include <GLG3D/LightingParameters.h>
#include <GLG3D/Sky.h>
#include <GLG3D/VAR.h>
#include <GLG3D/VARArea.h>
#include <rbxgraphics/GraphicsTypes.h>
#include <utility>
#include <vector>

namespace G3D {
class RenderDevice;
} // namespace G3D

namespace RBX::Graphics {
class Renderer;
} // namespace RBX::Graphics

namespace RBX::RenderNew {

class Chunk;

struct ShadowSettings
{
	bool enabled = true;
	int mapSize = 2048;
	float bias = 0.0005f;
	float distance = 200.0f;
	bool frustumFit = true;
	bool texelSnap = true;
	int pcfQuality = 2;
	bool betterBias = true;
	float slopeBias = 0.001f;
	float normalBias = 0.05f;
	int cascadeCount = 4;
	RBX::Graphics::ShadowTechnique technique = RBX::Graphics::ShadowTechnique::ShadowMap;
};

class RenderScene
{
	friend class SceneManager;

private:
	G3D::Array<RenderSurface> proxyArray;
	G3D::Array<RenderSurface*> diffuseProxyArray;
	G3D::Array<RenderSurface*> reflectProxyArray;
	G3D::Array<RenderSurface*> transparentProxyArray;
	G3D::Array<RenderSurface> shadowProxyArray;
	G3D::Array<G3D::ReferenceCountedPointer<Chunk>> shadowCachingChunkArray;
	G3D::VAR shadowVAR;
	G3D::ReferenceCountedPointer<G3D::VARArea> shadowVARArea;
	EffectSettings effectSettings;
	RBX::Graphics::Renderer* activeRenderer = nullptr;
	bool celestialBodiesShown = true;
	G3D::ReferenceCountedPointer<G3D::Lighting> desiredLighting;
	G3D::ReferenceCountedPointer<G3D::Lighting> lighting;
	float shadingQuality;
	float meshDetail;
	bool shadows;
	float cameraDistance;

	ShadowSettings shadowSettings;
	float glSunAngularSize = 21.0f;
	// Part-local lights for the next frame, collected by the view from
	// PointLight/SpotLight/SurfaceLight instances. Collected per frame
	// because parent parts move continuously.
	std::vector<RBX::Graphics::LocalLight> localLights;
	G3D::Array<G3D::ReferenceCountedPointer<Chunk>> chunkArray;
	G3D::Array<unsigned int> shadowIndexArray;

public:
	mutable RenderStats renderStats;
	bool debugShadowVolumes;
	G3D::Color4 colorClearValue;

private:

public:
	G3D::LightingParameters desiredSkyParameters;
	G3D::LightingParameters skyParameters;

	RenderScene();
	~RenderScene();

	void setThrottle(float t, float m, bool s, float c);
	void setShadowSettings(const ShadowSettings& settings);
	void setSunAngularSize(float degrees) { glSunAngularSize = degrees; }
	void setLocalLights(std::vector<RBX::Graphics::LocalLight> lights) { localLights = std::move(lights); }
	void setLighting(const G3D::ReferenceCountedPointer<G3D::Lighting>& L);
	void setCelestialBodiesShown(bool shown) { celestialBodiesShown = shown; }

	void presetLighting(
		G3D::ReferenceCountedPointer<G3D::Sky> sky,
		G3D::LightingParameters skyParameters,
		G3D::Color3 ambientTop,
		G3D::Color3 ambientBottom
	);

	float getShadingQuality() const { return shadingQuality; }
	float getMeshDetail() const { return meshDetail; }

	void renderGL(const std::shared_ptr<RBX::Graphics::Renderer>& renderer, const G3D::GCamera& camera);
};

class SceneManager
{
public:
	virtual void invalidateModel(const G3D::ReferenceCountedPointer<Chunk>& chunk, bool isSleeping) = 0;
	virtual void addModel(const G3D::ReferenceCountedPointer<Chunk>& chunk) = 0;
	virtual void removeModel(const G3D::ReferenceCountedPointer<Chunk>& chunk) = 0;
	virtual void clear() = 0;
	virtual void setSleeping(const G3D::ReferenceCountedPointer<Chunk>& chunk, bool sleeping) = 0;
	virtual void prerender(double optimizationTime) = 0;

	virtual ~SceneManager() = default;

	RenderScene* renderScene;

protected:
	SceneManager(RenderScene* renderScene) : renderScene(renderScene) {}

	void clearScene() { renderScene->chunkArray.resize(0); }

	void addToScene(const G3D::ReferenceCountedPointer<Chunk>& chunk);

	void removeFromScene(const G3D::ReferenceCountedPointer<Chunk>& chunk)
	{
		int index = renderScene->chunkArray.findIndex(chunk);
		renderScene->chunkArray.fastRemove(index);
	}
};

} // namespace RBX::RenderNew

#endif // RENDERLIBNEW_RENDERSCENE_H
