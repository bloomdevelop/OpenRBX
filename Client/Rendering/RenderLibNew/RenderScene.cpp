#include "renderlibnew/RenderScene.h"

#include "appdraw/RbxEntity.h"
#include "appdraw/RbxSceneNode.h"
#include "appdraw/RbxSubEntity.h"
#include "appdraw/VisualEngine.h"
#include "renderlibnew/Chunk.h"
#include "util/ContentProvider.h"
#include "util/Utilities.h"

#include <G3D/Color4.h>
#include <G3D/g3dmath.h>
#include <OgreCamera.h>
#include <OgreImage.h>
#include <OgreLight.h>
#include <OgreLogManager.h>
#include <OgreMaterialManager.h>
#include <OgreMeshManager.h>
#include <OgrePass.h>
#include <OgreRenderTarget.h>
#include <OgreRoot.h>
#include <OgreSceneManager.h>
#include <OgreSubMesh.h>
#include <OgreTechnique.h>
#include <OgreTextureManager.h>
#include <OgreTextureUnitState.h>
#include <OgreTimer.h>
#include <algorithm>
#include <cstdio>
#include <rbxgraphics/Renderer.h>
#include <stdexcept>

namespace RBX::RenderNew {

static int materialNameCounter;

namespace {

struct FrustumPlane
{
	RBX::Graphics::Vec3 normal;
	float distance;
};

// Rows of a column-major matrix hold the x/y/z/w clip coordinates.
void extractFrustumPlanes(const RBX::Graphics::Mat4& viewProjection, FrustumPlane planes[6])
{
	const float* m = viewProjection.m;
	const RBX::Graphics::Vec3 x(m[0], m[4], m[8]);
	const RBX::Graphics::Vec3 y(m[1], m[5], m[9]);
	const RBX::Graphics::Vec3 z(m[2], m[6], m[10]);
	const RBX::Graphics::Vec3 w(m[3], m[7], m[11]);
	planes[0] = FrustumPlane{w + x, m[15] + m[12]};
	planes[1] = FrustumPlane{w - x, m[15] - m[12]};
	planes[2] = FrustumPlane{w + y, m[15] + m[13]};
	planes[3] = FrustumPlane{w - y, m[15] - m[13]};
	planes[4] = FrustumPlane{w + z, m[15] + m[14]};
	planes[5] = FrustumPlane{w - z, m[15] - m[14]};
}

// A translucent part filters sunlight: no light passes through an opaque one,
// while a tinted one transmits its colour scaled by its transparency. The
// alpha marks the caster as tinted so the renderer can keep ordinary opaque
// silhouettes on the depth-only path.
RBX::Graphics::Color4 shadowColorFor(const G3D::Color3& color, float transparency)
{
	const float t = G3D::clamp(transparency, 0.0f, 1.0f);
	return RBX::Graphics::Color4(
		G3D::clamp(color.r, 0.0f, 1.0f) * t, G3D::clamp(color.g, 0.0f, 1.0f) * t,
		G3D::clamp(color.b, 0.0f, 1.0f) * t, t
	);
}

bool aabbIntersectsFrustum(const RBX::Graphics::AABox& box, const FrustumPlane planes[6])
{
	for (int i = 0; i < 6; ++i) {
		const FrustumPlane& plane = planes[i];
		const RBX::Graphics::Vec3 positive(
			plane.normal.x >= 0.0f ? box.maximum.x : box.minimum.x,
			plane.normal.y >= 0.0f ? box.maximum.y : box.minimum.y,
			plane.normal.z >= 0.0f ? box.maximum.z : box.minimum.z
		);
		if (RBX::Graphics::dot(plane.normal, positive) + plane.distance < 0.0f) {
			return false;
		}
	}
	return true;
}

RBX::Graphics::AABox transformAABB(const RBX::Graphics::AABox& local, const G3D::CoordinateFrame& frame)
{
	RBX::Graphics::Vec3 minimum;
	RBX::Graphics::Vec3 maximum;
	for (int corner = 0; corner < 8; ++corner) {
		const G3D::Vector3 point(
			(corner & 1) ? local.maximum.x : local.minimum.x,
			(corner & 2) ? local.maximum.y : local.minimum.y,
			(corner & 4) ? local.maximum.z : local.minimum.z
		);
		const G3D::Vector3 world = frame.pointToWorldSpace(point);
		const RBX::Graphics::Vec3 translated(world.x, world.y, world.z);
		minimum = corner == 0 ? translated : RBX::Graphics::min(minimum, translated);
		maximum = corner == 0 ? translated : RBX::Graphics::max(maximum, translated);
	}
	return RBX::Graphics::AABox(minimum, maximum);
}

} // namespace

void RenderScene::updateLights(Ogre::VisualEngine* engine, bool useAllLightsInUnshadowedPass)
{
	Ogre::SceneManager* sceneManager = engine->m_sceneManager;
	float radius = 1000.0f;
	Ogre::Vector3 center(0.0f, 0.0f, 0.0f);

	int i;
	for (i = 0; i < lighting->shadowedLightArray.size(); i++) {
		const G3D::GLight& source = lighting->shadowedLightArray[i];
		std::string name = "rbxlight" + StringConverter<int>::convertToString(i);

		Ogre::Light* light;
		if (sceneManager->hasLight(name)) {
			light = sceneManager->getLight(name);
		}
		else {
			light = sceneManager->createLight(name);
			if (light) {
				Ogre::LogManager::getSingleton().logMessage("RbxGfx: created light" + name);
			}
			else {
				Ogre::LogManager::getSingleton().logMessage("RbxGfx : FAILED to create light" + name);
			}
		}
		light->setCastShadows(effectSettings.stencilShadows());

		if (m_entity && !m_entity->m_bounds.isNull()) {
			const Ogre::AxisAlignedBox& box = m_entity->m_bounds;
			Ogre::Vector3 size = box.getSize();
			float extent = size.x > size.y ? size.x : size.y;
			if (extent < size.z) {
				extent = size.z;
			}
			radius = extent * 1.717 * 0.5 * 1.3;
			Ogre::Vector3 boxCenter = box.getCenter();
			center.x = boxCenter.x;
			center.z = boxCenter.z;
			center.y = box.getMinimum().y;
		}

		light->setType(Ogre::Light::LT_POINT);
		light->setDiffuseColour(source.color.r, source.color.g, source.color.b);
		light->setPosition(
			radius * source.position.x + center.x,
			source.position.y * radius + center.y,
			center.z + radius * source.position.z
		);
		light->setSpecularColour(source.color.r, source.color.g, source.color.b);
	}

	for (;; i++) {
		std::string name = "rbxlight" + StringConverter<int>::convertToString(i);
		if (!sceneManager->hasLight(name)) {
			break;
		}
		sceneManager->destroyLight(sceneManager->getLight(name));
	}

	// Part-local lights (PointLight/SpotLight/SurfaceLight) collected by the
	// view each frame. SurfaceLight is approximated as a spot at its face
	// centre: OGRE has no rectangular area light. The legacy path only has
	// stencil shadows, so castShadows follows the same stencil gate as the
	// sun; a light with Shadows=false never casts here either.
	{
		const std::size_t localCount =
			std::min(localLights.size(), static_cast<std::size_t>(RBX::Graphics::kMaxLocalLights));
		for (std::size_t li = 0; li < localCount; ++li) {
			const RBX::Graphics::LocalLight& source = localLights[li];
			const std::string name = "rbxlocallight" + StringConverter<int>::convertToString(static_cast<int>(li));
			Ogre::Light* local;
			if (sceneManager->hasLight(name)) {
				local = sceneManager->getLight(name);
			}
			else {
				local = sceneManager->createLight(name);
			}
			if (!local) {
				continue;
			}
			const bool spot = source.type != RBX::Graphics::LocalLightType::Point;
			local->setType(spot ? Ogre::Light::LT_SPOTLIGHT : Ogre::Light::LT_POINT);
			local->setCastShadows(source.castShadows && effectSettings.stencilShadows());
			local->setPosition(source.position.x, source.position.y, source.position.z);
			if (spot) {
				local->setDirection(source.direction.x, source.direction.y, source.direction.z);
				const float outer = std::max(
					G3D::clamp(source.angleDegrees, 0.0f, 180.0f) * 0.0174532925f, 0.01f
				);
				local->setSpotlightRange(Ogre::Radian(outer * 0.8f), Ogre::Radian(outer), 1.0f);
			}
			const float range = std::max(source.range, 0.0f);
			local->setAttenuation(
				range, 1.0f, 0.0f, range > 0.0f ? 3.0f / (range * range) : 0.0f
			);
			const float r = source.color.r * source.brightness;
			const float g = source.color.g * source.brightness;
			const float b = source.color.b * source.brightness;
			local->setDiffuseColour(r, g, b);
			local->setSpecularColour(r, g, b);
		}
		for (std::size_t li = localCount;; ++li) {
			const std::string name = "rbxlocallight" + StringConverter<int>::convertToString(static_cast<int>(li));
			if (!sceneManager->hasLight(name)) {
				break;
			}
			sceneManager->destroyLight(sceneManager->getLight(name));
		}
	}

	if (lighting->shadowedLightArray.size() == 1) {
		int index = 0;
		std::string name = "rbxlight" + StringConverter<int>::convertToString(index);
		Ogre::Light* light = sceneManager->getLight(name);

		Ogre::Vector3 position;
		if (light->getType() == Ogre::Light::LT_DIRECTIONAL) {
			position = -light->getDirection() * 2000.0;
		}
		else {
			position = light->getPosition();
		}

		G3D::Color3 average = (lighting->ambientBottom + lighting->ambientTop) / 2.0f;

		if (average != lighting->ambientBottom) {
			std::string fillName = "rbxfl";
			Ogre::Light* fill;
			if (sceneManager->hasLight(fillName)) {
				fill = sceneManager->getLight(fillName);
			}
			else {
				fill = sceneManager->createLight(fillName);
				fill->setCastShadows(false);
				fill->setType(Ogre::Light::LT_POINT);
			}
			fill->setPosition(center * 2.0 - position);
			fill->setDiffuseColour(Ogre::toOgreColour(G3D::Color4(lighting->ambientBottom - average, 1.0f)));
		}

		if (average != lighting->ambientTop) {
			std::string fillName = "rbxfl2";
			Ogre::Light* fill;
			if (sceneManager->hasLight(fillName)) {
				fill = sceneManager->getLight(fillName);
			}
			else {
				fill = sceneManager->createLight(fillName);
				fill->setCastShadows(false);
				fill->setType(Ogre::Light::LT_POINT);
			}
			fill->setPosition(Ogre::Vector3(center.x, center.y + radius, center.z));
			fill->setDiffuseColour(Ogre::toOgreColour(G3D::Color4(lighting->ambientTop - average, 1.0f)));
		}
	}

	G3D::Color3 ambient = (lighting->ambientBottom + lighting->ambientTop) / 2.0f;
	if (lighting->shadowedLightArray.size() > 0) {
		G3D::Vector3 direction = lighting->shadowedLightArray[0].position.xyz();
	}
}

void RenderScene::setThrottle(float t, float m, bool s, float c)
{
	t = G3D::clamp(t, 0.0f, 100.0f);

	// EffectSettings::update ignores cameraDistance, so it must not trigger a rebuild.
	if (t != shadingQuality || m != meshDetail || s != shadows) {
		shadingQuality = t;
		meshDetail = m;
		cameraDistance = c;
		shadows = s;

		lighting = effectSettings.update(
			shadingQuality, meshDetail, shadows, cameraDistance, desiredLighting, desiredSkyParameters, skyParameters
		);
	}
}

void RenderScene::setShadowSettings(bool enabled, int mapSize, float bias, float distance,
	bool frustumFit, bool texelSnap, int pcfQuality, bool betterBias, float slopeBias, float normalBias,
	int cascadeCount, RBX::Graphics::ShadowTechnique technique)
{
	glShadowsEnabled = enabled;
	glShadowTechnique = technique;
	glShadowMapSize = mapSize;
	glShadowBias = bias;
	glShadowDistance = distance;
	glShadowFrustumFit = frustumFit;
	glShadowTexelSnap = texelSnap;
	glShadowPcfQuality = pcfQuality;
	glShadowBetterBias = betterBias;
	glShadowSlopeBias = slopeBias;
	glShadowNormalBias = normalBias;
	glShadowCascadeCount = cascadeCount;
}

void RenderScene::setLighting(const G3D::ReferenceCountedPointer<G3D::Lighting>& L)
{
	desiredLighting = L;
	lighting = effectSettings.update(
		shadingQuality, meshDetail, shadows, cameraDistance, desiredLighting, desiredSkyParameters, skyParameters
	);
}

RenderScene::~RenderScene()
{
	if (m_rootNode) {
		m_rootNode->getCreator()->getRootSceneNode()->removeChild(m_rootNode->getName());
		delete m_rootNode;
	}
	delete m_entity;
}

void RenderScene::presetLighting(
	G3D::ReferenceCountedPointer<G3D::Sky> sky,
	G3D::LightingParameters skyParameters,
	G3D::Color3 ambientTop,
	G3D::Color3 ambientBottom
)
{
	desiredSkyParameters = skyParameters;

	G3D::LightingRef lighting = G3D::Lighting::create();
	lighting->ambientTop = ambientTop;
	lighting->ambientBottom = ambientBottom;

	G3D::GLight sun = G3D::GLight::directional(skyParameters.lightDirection, skyParameters.lightColor * 0.9);
	lighting->shadowedLightArray.append(sun);

	setLighting(lighting);
}

void SceneManager::addToScene(const G3D::ReferenceCountedPointer<Chunk>& chunk)
{
	renderScene->chunkArray.append(chunk);
}

RenderScene::RenderScene()
	: m_entity(nullptr), shadingQuality(-1.0f), meshDetail(-1.0f), shadows(false), cameraDistance((float) G3D::inf()),
	  debugShadowVolumes(false), colorClearValue(0.5f, 0.5f, 1.0f, 1.0f)
{
	desiredLighting = lighting = G3D::Lighting::create();
	m_rootNode = nullptr;
}

void RenderScene::renderGL(RBX::Graphics::Renderer* renderer, const G3D::GCamera& camera)
{
	if (!renderer) {
		return;
	}

	G3D::CoordinateFrame cameraFrame = camera.getCoordinateFrame();
	const G3D::Matrix3& rotation = cameraFrame.rotation;

	RBX::Graphics::Mat4 view = RBX::Graphics::Mat4::fromBasis(
		RBX::Graphics::Vec3(rotation[0][0], rotation[0][1], rotation[0][2]),
		RBX::Graphics::Vec3(rotation[1][0], rotation[1][1], rotation[1][2]),
		RBX::Graphics::Vec3(rotation[2][0], rotation[2][1], rotation[2][2]),
		RBX::Graphics::Vec3(0.0f, 0.0f, 0.0f)
	);
	// The columns above form the transpose of the rotation, i.e. the
	// world-to-camera rotation. Compute the matching translation.
	RBX::Graphics::Vec3 cameraPosition(cameraFrame.translation.x, cameraFrame.translation.y, cameraFrame.translation.z);
	RBX::Graphics::Vec3 inverseTranslation(
		-(rotation[0][0] * cameraPosition.x + rotation[1][0] * cameraPosition.y + rotation[2][0] * cameraPosition.z),
		-(rotation[0][1] * cameraPosition.x + rotation[1][1] * cameraPosition.y + rotation[2][1] * cameraPosition.z),
		-(rotation[0][2] * cameraPosition.x + rotation[1][2] * cameraPosition.y + rotation[2][2] * cameraPosition.z)
	);
	view.m[12] = inverseTranslation.x;
	view.m[13] = inverseTranslation.y;
	view.m[14] = inverseTranslation.z;

	float nearPlane = -camera.getNearPlaneZ();
	float farPlane = -camera.getFarPlaneZ();
	float aspect = static_cast<float>(renderer->width()) / static_cast<float>(std::max(1, renderer->height()));

	RBX::Graphics::Camera graphicsCamera;
	graphicsCamera.view = view;
	graphicsCamera.projection = RBX::Graphics::Mat4::perspective(
		static_cast<float>(camera.getFieldOfView()), aspect, nearPlane, farPlane
	);
	graphicsCamera.position = cameraPosition;
	graphicsCamera.nearPlane = nearPlane;
	graphicsCamera.farPlane = farPlane;
	graphicsCamera.clearColor = RBX::Graphics::Color4(
		colorClearValue.r, colorClearValue.g, colorClearValue.b, colorClearValue.a
	);

	FrustumPlane frustumPlanes[6];
	extractFrustumPlanes(graphicsCamera.viewProjection(), frustumPlanes);

	struct TransparentDraw
	{
		std::shared_ptr<RBX::Graphics::Mesh> mesh;
		RBX::Graphics::Material material;
		RBX::Graphics::Mat4 transform;
		float distanceSquared;
	};
	std::vector<TransparentDraw> transparentDraws;

	RBX::Graphics::Light light;
	light.ambientTop = RBX::Graphics::Color4(lighting->ambientTop.r, lighting->ambientTop.g, lighting->ambientTop.b);
	light.ambientBottom =
		RBX::Graphics::Color4(lighting->ambientBottom.r, lighting->ambientBottom.g, lighting->ambientBottom.b);
	if (lighting->shadowedLightArray.size() > 0) {
		const G3D::GLight& sun = lighting->shadowedLightArray[0];
		light.direction = RBX::Graphics::Vec3(sun.position.x, sun.position.y, sun.position.z);
		light.color = RBX::Graphics::Color4(sun.color.r, sun.color.g, sun.color.b);
	}
	else if (!desiredSkyParameters.lightDirection.isZero()) {
		light.direction = RBX::Graphics::Vec3(
			desiredSkyParameters.lightDirection.x, desiredSkyParameters.lightDirection.y,
			desiredSkyParameters.lightDirection.z
		);
		light.color = RBX::Graphics::Color4(
			desiredSkyParameters.lightColor.r, desiredSkyParameters.lightColor.g, desiredSkyParameters.lightColor.b
		);
	}
	light.shadowsEnabled = glShadowsEnabled;
	light.shadowTechnique = glShadowTechnique;
	light.shadowMapSize = glShadowMapSize;
	light.shadowBias = glShadowBias;
	light.shadowDistance = glShadowDistance;
	light.shadowFrustumFit = glShadowFrustumFit;
	light.shadowTexelSnap = glShadowTexelSnap;
	light.shadowPcfQuality = glShadowPcfQuality;
	light.shadowBetterBias = glShadowBetterBias;
	light.shadowSlopeBias = glShadowSlopeBias;
	light.shadowNormalBias = glShadowNormalBias;
	light.shadowCascadeCount = glShadowCascadeCount;
	light.localLights = localLights;

	// Celestial bodies, mirroring RbxSky::updateSun/updateMoon.
	const G3D::LightingParameters& skyParametersRef = desiredSkyParameters;
	const G3D::Vector3& sunPosition =
		skyParametersRef.physicallyCorrect ? skyParametersRef.trueSunPosition : skyParametersRef.sunPosition;
	G3D::Color3 sunColour = skyParametersRef.emissiveScale * 0.8f;
	if (sunPosition.y < 0.0f) {
		sunColour *= std::max(0.0f, (0.1f + sunPosition.y) * 10.0f);
	}
	light.sunPosition = RBX::Graphics::Vec3(sunPosition.x, sunPosition.y, sunPosition.z);
	light.sunTint = RBX::Graphics::Color4(sunColour.r, sunColour.g, sunColour.b, 1.0f);
	if (sunPosition.x > 0.0f && sunPosition.y >= -0.1f) {
		const float rays = std::clamp(1.0f - sunPosition.y * 2.0f / std::sqrt(2.0f), 0.0f, 1.0f);
		light.sunRaysAlpha = rays * 0.256f;
	}
	const G3D::Vector3& moonPosition =
		skyParametersRef.physicallyCorrect ? skyParametersRef.trueMoonPosition : skyParametersRef.moonPosition;
	light.moonPosition = RBX::Graphics::Vec3(moonPosition.x, moonPosition.y, moonPosition.z);
	light.moonBrightness = std::max(0.0f, std::min(1.0f - skyParametersRef.skyAmbient.g + 0.1f, 1.0f));
	// Stars only once the sun is below the horizon (civil twilight); the
	// moon test alone left them drawn in full daylight for some phases.
	light.starsVisible = moonPosition.y > -0.3f && sunPosition.y < -0.06f;
	light.sunAngularSize = glSunAngularSize;

	renderer->beginFrame(graphicsCamera, light);

	for (int i = 0; i < chunkArray.size(); ++i) {
		Chunk* chunk = chunkArray[i].getPointer();
		if (!chunk) {
			continue;
		}

		G3D::ReferenceCountedPointer<Mesh> mesh = chunk->getMesh();
		G3D::ReferenceCountedPointer<Material> material = chunk->getMaterial();
		if (mesh.isNull() || material.isNull()) {
			continue;
		}

		const Material::Level* materialLevel = material->detailLevel(0.0f);
		if (!materialLevel) {
			continue;
		}

		Mesh::LevelRef meshLevel = mesh->detailLevel(0.0f);
		if (meshLevel.isNull()) {
			continue;
		}

		std::shared_ptr<RBX::Graphics::Mesh> glMesh = meshLevel->getGLMesh(renderer);
		if (!glMesh) {
			continue;
		}

		const RBX::Graphics::AABox worldBounds = transformAABB(glMesh->bounds(), chunk->cframe());

		const G3D::CoordinateFrame& frame = chunk->cframe();
		const G3D::Matrix3& chunkRotation = frame.rotation;
		RBX::Graphics::Mat4 transform = RBX::Graphics::Mat4::fromBasis(
			RBX::Graphics::Vec3(chunkRotation[0][0], chunkRotation[1][0], chunkRotation[2][0]),
			RBX::Graphics::Vec3(chunkRotation[0][1], chunkRotation[1][1], chunkRotation[2][1]),
			RBX::Graphics::Vec3(chunkRotation[0][2], chunkRotation[1][2], chunkRotation[2][2]),
			RBX::Graphics::Vec3(frame.translation.x, frame.translation.y, frame.translation.z)
		);

		if (!aabbIntersectsFrustum(worldBounds, frustumPlanes)) {
			// Off-screen casters still cast shadows into the view, including
			// translucent ones whose tinted shadow can reach the viewport.
			const float transparency = materialLevel->transparent();
			if (chunk->castsShadows() && transparency < 1.0f) {
				RBX::Graphics::Material shadowMaterial;
				shadowMaterial.castShadows = true;
				if (transparency > 0.0f) {
					shadowMaterial.shadowColor = shadowColorFor(chunk->shadowTint(), transparency);
				}
				renderer->drawMesh(glMesh, shadowMaterial, transform, true);
			}
			continue;
		}

		RBX::Graphics::Material graphicsMaterial;
		if (!materialLevel->mBaseTexture.isNull()) {
			graphicsMaterial.texture = materialLevel->mBaseTexture->resolveGL(renderer);
		}
		const G3D::Color3& color = materialLevel->color();
		const float transparency = materialLevel->transparent();
		graphicsMaterial.color = RBX::Graphics::Color4(color.r, color.g, color.b, 1.0f - transparency);
		graphicsMaterial.unlit = false;
		// Fully invisible parts neither draw nor cast; translucent ones carry
		// their colour into the shadow pass so it can tint transmitted light.
		graphicsMaterial.castShadows = chunk->castsShadows() && transparency < 1.0f;
		if (transparency > 0.0f) {
			graphicsMaterial.shadowColor = shadowColorFor(chunk->shadowTint(), transparency);
		}
		graphicsMaterial.depthWrite = transparency <= 0.0f;
		graphicsMaterial.depthTest = true;
		graphicsMaterial.polygonOffset = chunk->polygonOffset * 10.0f;
		graphicsMaterial.specular = materialLevel->specular();
		graphicsMaterial.shininess = materialLevel->shiny();
		graphicsMaterial.reflect = materialLevel->reflect();

		bool textureHasAlpha = graphicsMaterial.texture && graphicsMaterial.texture->hasAlpha();
		if (transparency > 0.0f) {
			graphicsMaterial.blend = RBX::Graphics::BlendMode::Alpha;
		}
		else if (textureHasAlpha) {
			// Match OGRE: alpha-test triangle decals, alpha-blend everything else; a 1/255 test bloats mipmapped quad edges.
			if (meshLevel->primitive == G3D::RenderDevice::TRIANGLES) {
				graphicsMaterial.alphaTest = true;
			}
			else {
				graphicsMaterial.blend = RBX::Graphics::BlendMode::Alpha;
				graphicsMaterial.depthWrite = false;
			}
		}

		if (transparency > 0.0f) {
			const RBX::Graphics::Vec3 toCenter = worldBounds.center() - cameraPosition;
			transparentDraws.push_back(
				{glMesh, graphicsMaterial, transform, RBX::Graphics::dot(toCenter, toCenter)}
			);
		}
		else {
			renderer->drawMesh(glMesh, graphicsMaterial, transform);
		}
	}

	std::sort(transparentDraws.begin(), transparentDraws.end(),
		[](const TransparentDraw& a, const TransparentDraw& b) {
			return a.distanceSquared > b.distanceSquared;
		});
	for (const TransparentDraw& draw : transparentDraws) {
		renderer->drawMesh(draw.mesh, draw.material, draw.transform);
	}

	renderer->endFrame();

	const RBX::Graphics::Statistics& statistics = renderer->statistics();
	renderStats.totalTriangles = static_cast<int>(statistics.triangles);
	renderStats.unshadowedTriangles = renderStats.totalTriangles;
	renderStats.diffuseProxyCount = chunkArray.size();
	renderStats.majorStateChanges = static_cast<int>(statistics.stateChanges);
}

void RenderScene::render(G3D::RenderDevice* rd, const G3D::GCamera& camera)
{
	Ogre::VisualEngine* engine = reinterpret_cast<Ogre::VisualEngine*>(rd);
	Ogre::Camera* ogreCamera = engine->m_camera;
	G3D::CoordinateFrame cameraFrame = camera.getCoordinateFrame();

	if (effectSettings.stencilShadows()) {
		engine->m_sceneManager->setShadowTechnique(Ogre::SHADOWTYPE_STENCIL_MODULATIVE);
		engine->m_sceneManager->setShadowColour(Ogre::ColourValue(0.5f, 0.5f, 0.5f, 1.0f));
	}
	else {
		engine->m_sceneManager->setShadowTechnique(Ogre::SHADOWTYPE_NONE);
	}

	Ogre::Quaternion orientation(1.0f, 0.0f, 0.0f, 0.0f);
	orientation.FromRotationMatrix(reinterpret_cast<const Ogre::Matrix3&>(cameraFrame.rotation));
	ogreCamera->setOrientation(orientation);
	ogreCamera->setPosition(cameraFrame.translation.x, cameraFrame.translation.y, cameraFrame.translation.z);
	engine->m_camera->setNearClipDistance(-camera.getNearPlaneZ());
	engine->m_camera->setFarClipDistance(-camera.getFarPlaneZ());
	engine->m_camera->setFOVy(Ogre::Radian((float) camera.getFieldOfView()));

	Ogre::Timer timer;
	timer.reset();

	if (m_rootNode == nullptr) {
		m_rootNode = new Ogre::RbxSceneNode(engine->m_sceneManager, "rbxroot");
		engine->m_sceneManager->getRootSceneNode()->addChild(m_rootNode);
	}

	updateLights(engine, effectSettings.useAllLightsInUnshadowedPass());
	bool hardwareMeshes = engine->m_useLargeVertexBuffer;

	if (m_baseWhite.isNull()) {
		m_baseWhite = Ogre::MaterialManager::getSingleton().getByName("BaseWhite");
	}

	if (m_dummyMesh.isNull()) {
		m_dummyMesh = Ogre::MeshManager::getSingleton().createOrRetrieve("rbxdummymesh", "General").first;
	}

	if (m_entity == nullptr && chunkArray.size() != 0) {
		m_entity = new Ogre::RbxEntity();
		m_rootNode->attachObject(m_entity);
		m_entity->setMesh(m_dummyMesh);
	}

	for (int i = 0; i < chunkArray.size(); i++) {
		Chunk* chunk = chunkArray[i].getPointer();
		if (chunk) {
			chunk->getMesh();
		}
	}

	if (Mesh::varDirty && chunkArray.size() != 0 && hardwareMeshes) {
		Mesh::updateSharedMesh(engine);
		m_entity->setMesh(Mesh::sharedMesh);
		m_entity->setBounds(Mesh::sharedMesh->getBounds());
	}

	G3D::CoordinateFrame viewFrame;
	camera.getCoordinateFrame(viewFrame);

	for (int i = 0; i < chunkArray.size(); i++) {
		Chunk* chunk = chunkArray[i].getPointer();
		if (chunk == nullptr) {
			continue;
		}

		bool hasMesh = chunk->getMesh().notNull();
		bool hasMaterial = chunk->getMaterial().notNull();
		if (!hasMesh || !hasMaterial) {
			continue;
		}

		const Material::Level* materialLevel = chunk->getMaterial()->detailLevel(0.0f);
		if (materialLevel == nullptr) {
			continue;
		}

		G3D::ReferenceCountedPointer<Mesh> mesh = chunk->getMesh();
		if (effectSettings.stencilShadows() && mesh->m_shadowSubMesh == nullptr) {
			mesh->makeShadowSubMesh(engine);
		}

		int lod = 0;
		if (mesh->levels.size() == 2) {
			G3D::Vector3 local = viewFrame.pointToObjectSpace(chunk->cframe().translation);
			lod = 0;
			if (-local.z >= 80.0f) {
				lod = 1;
			}
		}

		Mesh::LevelRef meshLevel = mesh->detailLevel((float) lod);
		bool rebuilt = false;

		if (mesh->m_meshType == 4 && !engine->m_supportDepthBias && meshLevel->m_subMeshDirty) {
			Mesh::LevelRef base = mesh->detailLevel(0.0f);
			if (base->primitive == G3D::RenderDevice::QUADS && base->indexArray.size() == 4) {
				const G3D::Vector3& normal = mesh->getNormal(base->indexArray[0]);
				for (int j = 0; j < 4; j++) {
					mesh->getVertex(base->indexArray[j]) += normal * 0.06f;
				}
			}
		}

		if (!hardwareMeshes) {
			if (meshLevel->m_subMeshDirty) {
				Ogre::AxisAlignedBox box;
				meshLevel->makeSubMesh(engine, box);
				float radius = box.getHalfSize().length();
				Ogre::Sphere sphere(box.getCenter(), radius);
				m_rootNode->setSubMeshSphere(meshLevel->m_subMesh, sphere);
				rebuilt = true;
			}
		}
		else if (meshLevel->m_subMeshDirty) {
			Ogre::AxisAlignedBox box;
			meshLevel->makeHWSubMesh(engine, box);
			float radius = box.getHalfSize().length();
			Ogre::Sphere sphere(box.getCenter(), radius);
			Ogre::SubMesh* subMesh = !meshLevel->m_subMeshDirty && meshLevel->m_sharedSubMeshIndex >= 0
										 ? Mesh::sharedMesh->getSubMesh(meshLevel->m_sharedSubMeshIndex)
										 : nullptr;
			m_rootNode->setSubMeshSphere(subMesh, sphere);
			rebuilt = true;
		}

		bool updateMaterial = false;
		materialLevel->baseTexture(rd);

		if (materialLevel->m_ogreMaterial.isNull()) {
			char name[8];
			snprintf(name, sizeof(name), "m%d", materialNameCounter++);
			materialLevel->m_ogreMaterial = Ogre::MaterialManager::getSingleton().create(name, "General");

			const G3D::Color3& color = materialLevel->color();
			Ogre::Pass* pass = materialLevel->m_ogreMaterial->getTechnique(0)->getPass(0);
			pass->setDiffuse(color.r, color.g, color.b, 1.0f);
			pass->setAmbient(color.r, color.g, color.b);
			pass->setShininess(materialLevel->shiny());
			pass->setSpecular(materialLevel->specular(), materialLevel->specular(), materialLevel->specular(), 1.0f);

			const Ogre::TexturePtr& texture = materialLevel->mBaseTexture->m_texture;
			if (!texture.isNull()) {
				Ogre::TextureUnitState* unit = pass->createTextureUnitState();
				unit->setTextureFiltering(Ogre::FO_LINEAR, Ogre::FO_LINEAR, Ogre::FO_LINEAR);
				unit->setTextureAddressingMode(
					Ogre::TextureUnitState::TAM_WRAP, Ogre::TextureUnitState::TAM_WRAP, Ogre::TextureUnitState::TAM_WRAP
				);
				unit->setTextureBorderColour(Ogre::ColourValue(color.r, color.g, color.b, 1.0f));
				unit->setTextureName(texture->getName(), Ogre::TEX_TYPE_2D);
			}

			bool hasAlpha = !texture.isNull() && texture->hasAlpha();

			if (0.0f < materialLevel->transparent() || hasAlpha) {
				pass->setSceneBlending(Ogre::SBF_SOURCE_ALPHA, Ogre::SBF_ONE_MINUS_SOURCE_ALPHA);
				pass->setDepthWriteEnabled(false);
				pass->setDiffuse(color.r, color.g, color.b, 1.0f - materialLevel->transparent());
				if (pass->getNumTextureUnitStates() != 0) {
					pass->getTextureUnitState(0)->setColourOperation(Ogre::LBO_MODULATE);
				}
			}

			if (!(0.0f < materialLevel->transparent()) && hasAlpha &&
				meshLevel->primitive == G3D::RenderDevice::TRIANGLES) {
				pass->setSceneBlending(Ogre::SBT_REPLACE);
				pass->setDepthWriteEnabled(true);
				pass->setAlphaRejectSettings(Ogre::CMPF_GREATER_EQUAL, 1);
			}

			if (0.0f < materialLevel->reflect()) {
				Ogre::TexturePtr sky = Ogre::TextureManager::getSingleton().getByName("skysphmap");
				if (sky.isNull()) {
					sky = Ogre::TextureManager::getSingleton().create("skysphmap", "General");
					Ogre::Image image;
					std::string path = ContentProvider::singleton().getAssetFile("Sky\\skyspheremap.jpg");
					image.load(path, "General");
					sky->loadImage(image);
				}

				Ogre::Pass* reflection = materialLevel->m_ogreMaterial->getTechnique(0)->createPass();
				reflection->setDiffuse(0.0f, 0.0f, 0.0f, 1.0f);
				reflection->setAmbient(Ogre::ColourValue(2.0f, 2.0f, 2.0f, 2.0f) * materialLevel->reflect());
				reflection->setSceneBlending(Ogre::SBF_ONE, Ogre::SBF_ONE);
				Ogre::TextureUnitState* unit = reflection->createTextureUnitState();
				unit->setTextureName(sky->getName(), Ogre::TEX_TYPE_2D);
				unit->setEnvironmentMap(true, Ogre::TextureUnitState::ENV_CURVED);
			}

			pass->setDepthBias(-chunk->polygonOffset * 100.0, 0.0f);
			Ogre::LogManager::getSingleton().logMessage(std::string("RBX create ") + name);
			updateMaterial = true;
		}

		if (chunk->m_subEntity == nullptr) {
			Ogre::SubMesh* subMesh;
			Ogre::RbxSubEntity* subEntity;
			if (hardwareMeshes) {
				if (meshLevel->m_subMeshDirty || meshLevel->m_sharedSubMeshIndex < 0 ||
					!Mesh::sharedMesh->getSubMesh(meshLevel->m_sharedSubMeshIndex)) {
					throw std::runtime_error(
						"Please restart ROBLOX, if you changed your settings but have not restarted"
					);
				}
				subMesh = !meshLevel->m_subMeshDirty && meshLevel->m_sharedSubMeshIndex >= 0
							  ? Mesh::sharedMesh->getSubMesh(meshLevel->m_sharedSubMeshIndex)
							  : nullptr;
				subEntity = m_entity->createSubEntity(subMesh, lod);
				subEntity->m_castShadows = false;
			}
			else {
				subMesh = meshLevel->m_subMesh;
				if (subMesh == nullptr) {
					throw std::runtime_error(
						"Please restart ROBLOX, if you changed your settings but have not restarted"
					);
				}
				subEntity = m_entity->createSubEntity(subMesh, lod);
			}

			subEntity->setRenderImportance(chunk->getRenderImportance());
			subEntity->m_shadowSubMesh = mesh->m_shadowSubMesh;
			if (mesh->m_shadowSubMesh == nullptr && mesh->m_meshType == 1) {
				subEntity->m_castShadows = false;
			}
			if (mesh->m_meshType == 4) {
				subEntity->m_castShadows = false;
			}

			chunk->m_subEntity = subEntity;
			chunk->m_entity = m_entity;

			const G3D::Vector3& translation = chunk->cframe().translation;
			Ogre::AxisAlignedBox bounds(m_entity->m_bounds);
			if (fabs(translation.x) < 10000.0f && fabs(translation.y) < 10000.0f && fabs(translation.z) < 10000.0f) {
				if (subMesh == meshLevel->m_subMesh) {
					const Ogre::AxisAlignedBox& meshBounds =
						static_cast<Ogre::RbxSubMesh*>(meshLevel->m_subMesh)->m_bounds;
					Ogre::Vector3 offset(translation.x, translation.y, translation.z);
					bounds.merge(
						Ogre::AxisAlignedBox(meshBounds.getMinimum() + offset, meshBounds.getMaximum() + offset)
					);
					m_entity->setBounds(bounds);
				}
				else {
					const Ogre::Sphere& sphere = m_rootNode->getSubMeshSphere(subMesh);
					float radius = sphere.getRadius();
					const G3D::Vector3& position = chunk->cframe().translation;
					Ogre::AxisAlignedBox merged(m_entity->m_bounds);
					Ogre::Vector3 center(
						position.x + sphere.getCenter().x,
						position.y + sphere.getCenter().y,
						position.z + sphere.getCenter().z
					);
					Ogre::Vector3 extent(radius, radius, radius);
					merged.merge(Ogre::AxisAlignedBox(center - extent, center + extent));
					m_entity->setBounds(merged);
				}
			}
		}
		else if (rebuilt || !chunk->m_subEntity->getLodSubMesh(lod)) {
			Ogre::SubMesh* subMesh = nullptr;
			if (hardwareMeshes) {
				if (!meshLevel->m_subMeshDirty && meshLevel->m_sharedSubMeshIndex >= 0 &&
					Mesh::sharedMesh->getSubMesh(meshLevel->m_sharedSubMeshIndex)) {
					subMesh = Mesh::sharedMesh->getSubMesh(meshLevel->m_sharedSubMeshIndex);
				}
			}
			else {
				subMesh = meshLevel->m_subMesh;
			}
			if (subMesh) {
				chunk->m_subEntity->setLodSubMesh(lod, subMesh);
			}
		}

		chunk->m_subEntity->setLodIndex(lod);

		Ogre::RbxSubEntity* subEntity = chunk->m_subEntity;
		if (updateMaterial || subEntity->getMaterial() == m_baseWhite) {
			if (!materialLevel->m_ogreMaterial.isNull()) {
				subEntity->setMaterialName(materialLevel->m_ogreMaterial->getName());
			}
		}

		Ogre::Quaternion rotation(1.0f, 0.0f, 0.0f, 0.0f);
		rotation.FromRotationMatrix(reinterpret_cast<const Ogre::Matrix3&>(chunk->cframe().rotation));
		const G3D::Vector3& position = chunk->cframe().translation;
		Ogre::Matrix4 transform;
		transform.makeTransform(
			Ogre::Vector3(position.x, position.y, position.z), Ogre::Vector3(1.0f, 1.0f, 1.0f), rotation
		);
		subEntity->m_worldTransform = transform;
	}

	if (hardwareMeshes && Mesh::varDirty) {
		Mesh::updateSharedMesh(engine);
		if (m_entity) {
			m_entity->setMesh(Mesh::sharedMesh);
		}
	}

	timer.getMicroseconds();
	timer.reset();

	if (m_entity) {
		m_entity->setFrameRateManager(&engine->m_frameRateManager);
		m_entity->m_visibilityUpdated = false;
		m_entity->setVisible(true);
		if (effectSettings.stencilShadows()) {
			m_entity->m_minVisiblePercent = 15.0f;
			m_entity->m_minVisibleCount = 600;
		}
		else {
			m_entity->m_minVisiblePercent = 20.0f;
			m_entity->m_minVisibleCount = 650;
		}
	}

	if (Ogre::ogreRoot->_fireFrameStarted()) {
		engine->m_renderWindow->update();
		Ogre::ogreRoot->_fireFrameEnded();
		timer.getMicroseconds();
	}
}

} // namespace RBX::RenderNew
