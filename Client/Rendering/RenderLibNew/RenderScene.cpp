#include "renderlibnew/RenderScene.h"

#include "renderlibnew/Chunk.h"

#include <G3D/Color4.h>
#include <G3D/g3dmath.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <rbxgraphics/Renderer.h>

namespace RBX::RenderNew {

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
		G3D::clamp(color.r, 0.0f, 1.0f) * t, G3D::clamp(color.g, 0.0f, 1.0f) * t, G3D::clamp(color.b, 0.0f, 1.0f) * t, t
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
			shadingQuality,
			meshDetail,
			shadows,
			cameraDistance,
			desiredLighting,
			desiredSkyParameters,
			skyParameters,
			activeRenderer
		);
	}
}

void RenderScene::setShadowSettings(const ShadowSettings& settings)
{
	shadowSettings = settings;
}

void RenderScene::setLighting(const G3D::ReferenceCountedPointer<G3D::Lighting>& L)
{
	desiredLighting = L;
	lighting = effectSettings.update(
		shadingQuality,
		meshDetail,
		shadows,
		cameraDistance,
		desiredLighting,
		desiredSkyParameters,
		skyParameters,
		activeRenderer
	);
}

RenderScene::~RenderScene() = default;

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
	: shadingQuality(-1.0f), meshDetail(-1.0f), shadows(false), cameraDistance((float) G3D::inf()),
	  debugShadowVolumes(false), colorClearValue(0.5f, 0.5f, 1.0f, 1.0f)
{
	desiredLighting = lighting = G3D::Lighting::create();
}

void RenderScene::renderGL(const std::shared_ptr<RBX::Graphics::Renderer>& renderer, const G3D::GCamera& camera)
{
	if (!renderer) {
		return;
	}
	// Transient borrow for EffectSettings::update during this call only.
	activeRenderer = renderer.get();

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
	const G3D::Vector3 cameraPositionG3D(cameraFrame.translation);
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
	graphicsCamera.projection =
		RBX::Graphics::Mat4::perspective(static_cast<float>(camera.getFieldOfView()), aspect, nearPlane, farPlane);
	graphicsCamera.position = cameraPosition;
	graphicsCamera.nearPlane = nearPlane;
	graphicsCamera.farPlane = farPlane;
	graphicsCamera.clearColor =
		RBX::Graphics::Color4(colorClearValue.r, colorClearValue.g, colorClearValue.b, colorClearValue.a);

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
			desiredSkyParameters.lightDirection.x,
			desiredSkyParameters.lightDirection.y,
			desiredSkyParameters.lightDirection.z
		);
		light.color = RBX::Graphics::Color4(
			desiredSkyParameters.lightColor.r, desiredSkyParameters.lightColor.g, desiredSkyParameters.lightColor.b
		);
	}
	light.shadowsEnabled = shadowSettings.enabled;
	light.shadowTechnique = shadowSettings.technique;
	light.shadowMapSize = shadowSettings.mapSize;
	light.shadowBias = shadowSettings.bias;
	light.shadowDistance = shadowSettings.distance;
	light.shadowFrustumFit = shadowSettings.frustumFit;
	light.shadowTexelSnap = shadowSettings.texelSnap;
	light.shadowPcfQuality = shadowSettings.pcfQuality;
	light.shadowBetterBias = shadowSettings.betterBias;
	light.shadowSlopeBias = shadowSettings.slopeBias;
	light.shadowNormalBias = shadowSettings.normalBias;
	light.shadowCascadeCount = shadowSettings.cascadeCount;
	light.localLights = localLights;

	// Celestial bodies, mirroring the sun/moon setup of the legacy sky.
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
	light.starsVisible = celestialBodiesShown && moonPosition.y > -0.3f && sunPosition.y < -0.06f;
	light.sunAngularSize = glSunAngularSize;

	renderer->setPostEffects(effectSettings.applyToneMap(), effectSettings.applyDepthBlur());
	renderer->beginFrame(graphicsCamera, light);

	for (int i = 0; i < chunkArray.size(); ++i) {
		Chunk* chunk = chunkArray[i].getPointer();
		if (!chunk) {
			continue;
		}

		G3D::ReferenceCountedPointer<Mesh> mesh = chunk->getMesh();
		G3D::ReferenceCountedPointer<Material> material = chunk->getMaterial();
		if (mesh.isNull() || material.isNull() || mesh->levels.size() == 0) {
			continue;
		}

		const Material::Level* materialLevel = material->detailLevel(0.0f);
		if (!materialLevel) {
			continue;
		}

		// Distance LOD: one step per 80 world units. A two-level mesh switches
		// at the same depth the legacy renderer used for its second level.
		int lod = 0;
		if (mesh->levels.size() > 1) {
			const G3D::Vector3 offset = chunk->cframe().translation - cameraPositionG3D;
			const float distance = std::sqrt(offset.x * offset.x + offset.y * offset.y + offset.z * offset.z);
			lod = std::min(static_cast<int>(distance / 80.0f), static_cast<int>(mesh->levels.size()) - 1);
		}
		Mesh::LevelRef meshLevel = mesh->detailLevel(static_cast<float>(lod) / static_cast<float>(mesh->levels.size()));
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
			if (!graphicsMaterial.texture) {
				// Failed resolution must not paint an opaque white quad.
				continue;
			}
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
			// Alpha-test triangle decals, alpha-blend everything else; a 1/255 test bloats mipmapped quad edges.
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
			transparentDraws.push_back({glMesh, graphicsMaterial, transform, RBX::Graphics::dot(toCenter, toCenter)});
		}
		else {
			if (graphicsMaterial.blend == RBX::Graphics::BlendMode::Alpha && textureHasAlpha) {
				// Alpha-blended decal/texture quad on a possibly translucent
				// parent: both sort by transform origin, and this draw is
				// submitted before the deferred transparent parent, so an
				// exact tie lets the parent blend over its own decal. Nudge
				// the origin toward the camera (invisible at this scale) so
				// the decal sorts strictly nearer and draws after the parent.
				const RBX::Graphics::Vec3 origin(transform.m[12], transform.m[13], transform.m[14]);
				const RBX::Graphics::Vec3 toCamera = cameraPosition - origin;
				const float distance = toCamera.length();
				if (distance > 1e-4f) {
					const float epsilon = std::max(0.01f, distance * 1e-4f);
					const RBX::Graphics::Vec3 offset = toCamera * (epsilon / distance);
					transform.m[12] += offset.x;
					transform.m[13] += offset.y;
					transform.m[14] += offset.z;
				}
			}
			renderer->drawMesh(glMesh, graphicsMaterial, transform);
		}
	}

	std::sort(transparentDraws.begin(), transparentDraws.end(), [](const TransparentDraw& a, const TransparentDraw& b) {
		return a.distanceSquared > b.distanceSquared;
	});
	for (const TransparentDraw& draw : transparentDraws) {
		renderer->drawMesh(draw.mesh, draw.material, draw.transform, false, draw.distanceSquared);
	}

	renderer->endFrame();

	const RBX::Graphics::Statistics& statistics = renderer->statistics();
	renderStats.totalTriangles = static_cast<int>(statistics.triangles);
	renderStats.unshadowedTriangles = renderStats.totalTriangles;
	renderStats.diffuseProxyCount = chunkArray.size();
	renderStats.majorStateChanges = static_cast<int>(statistics.stateChanges);
}

} // namespace RBX::RenderNew
