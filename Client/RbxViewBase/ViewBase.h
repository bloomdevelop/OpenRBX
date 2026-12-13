#ifndef RBXVIEWBASE_VIEWBASE_H
#define RBXVIEWBASE_VIEWBASE_H

#include <memory>

class RenderStats;

namespace RBX {

class Instance;

class ViewBase
{
public:
	ViewBase() {}

	virtual ~ViewBase() = default;

	virtual void render(void* rd) = 0;
	virtual float getShadingQuality() const = 0;
	virtual float getMeshDetail() const = 0;
	virtual void updateSettings(float, float, bool, float) = 0;
	virtual void suppressSkybox() = 0;
	virtual Instance* getWorkspace() = 0;

	static bool& getShadowsEnabled()
	{
		// Shadows are on unless explicitly turned off through
		// RenderSettings.Shadow (Off) or Lighting.ShadowsEnabled; the
		// Automatic mode keeps them enabled. Defaulting to false here
		// silently disabled every shadow (sun and local lights alike)
		// because the Automatic setter path never re-enabled it.
		static bool _shadowsEnabled = true;
		return _shadowsEnabled;
	}

	virtual RenderStats& getRenderStats() = 0;

private:
	virtual void onWorkspaceDescendentAdded(std::shared_ptr<Instance>) = 0;
	virtual void updateLighting() = 0;
	virtual void invalidateLighting(bool) = 0;
};

} // namespace RBX

#endif // RBXVIEWBASE_VIEWBASE_H
