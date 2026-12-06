#ifndef RENDERLIBNEW_VIEW_H
#define RENDERLIBNEW_VIEW_H

#include "ViewBase.h"
#include "renderlibnew/RenderScene.h"
#include "util/Signals.h"

#include <G3D/Vector3.h>
#include <map>
#include <memory>

namespace G3D {
class TextureManager;
} // namespace G3D

namespace RBX {

class DataModel;
class Instance;
class ProceduralSky;

namespace Graphics {
class Renderer;
class Texture;
} // namespace Graphics

namespace RenderNew {
class Model;
} // namespace RenderNew

namespace ViewNew {

class MaterialFactory;

class View : public ViewBase
{
private:
	std::shared_ptr<DataModel> dataModel;
	std::map<Instance*, RenderNew::Model*> models;
	Signals::ScopedConnection lightingChangedConnection;
	Signals::ScopedConnection renderSettingsChangedConnection;
	Signals::ScopedConnection workspaceDescendentAddedConnection;
	bool lightingValid;

public:
	std::unique_ptr<RenderNew::SceneManager> sceneManager;
	std::unique_ptr<RenderNew::RenderScene> renderLibScene;
	std::unique_ptr<G3D::TextureManager> textureManager;
	std::unique_ptr<MaterialFactory> materialFactory;

private:
	bool m_skyBoxValid;
	RBX::Graphics::Renderer* renderer = nullptr;
	std::shared_ptr<RBX::Graphics::Texture> m_skyBoxGL;
	// Sun directions each baked cubemap was last generated for; rebaked
	// when the sun has moved enough (Ogre and GL have different resolutions).
	G3D::Vector3 m_lastProceduralSunDir;
	bool m_hasProceduralSunDir = false;
	G3D::Vector3 m_lastSkySunDir;
	bool m_hasSkySunDir = false;

public:
	View(std::shared_ptr<DataModel> dataModel);
	~View() override;

	void setRenderer(RBX::Graphics::Renderer* value);
	void render(void* rd) override;

	float getShadingQuality() const override;
	float getMeshDetail() const override;
	void updateSettings(float shadingQuality, float meshDetail, bool shadows, float cameraDistance) override;
	void suppressSkybox() override;
	Instance* getWorkspace() override;
	RenderStats& getRenderStats() override;

private:
	void onWorkspaceDescendentAdded(std::shared_ptr<Instance> descendent) override;
	void updateLighting() override;
	void invalidateLighting(bool updateSkybox) override;

	void loadSkyBox(void* rd);
	void loadProceduralSkyBox(void* rd, RBX::ProceduralSky* proceduralSky, const G3D::Vector3& sunDir);
	void updateLighting(void* rd);

	void loadSkyBoxGL();
	void loadProceduralSkyBoxGL(RBX::ProceduralSky* proceduralSky, const G3D::Vector3& sunDir);
	void updateLightingGL();
};

extern bool bevelsEnabled;

void setBevelsEnabled(bool value);
bool getBevelsEnabled();

} // namespace ViewNew
} // namespace RBX

#endif // RENDERLIBNEW_VIEW_H
