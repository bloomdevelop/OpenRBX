#include "View.h"

#include "BrickMesh.h"
#include "CylinderMesh.h"
#include "HeadMesh.h"
#include "TorsoMesh.h"
#include "WedgeMesh.h"
#include "MaterialFactory.h"
#include "PBBMesh.h"
#include "Part.h"
#include "RenderSettings.h"
#include "SphereMesh.h"
#include "renderlibnew/AggregatingSceneManager.h"
#include "util/ContentProvider.h"
#include "util/Math.h"
#include "util/NormalId.h"
#include "util/standardout.h"
#include "v8datamodel/DataModel.h"
#include "v8datamodel/Decal.h"
#include "v8datamodel/Light.h"
#include "v8datamodel/Lighting.h"
#include "v8datamodel/PartInstance.h"
#include "v8datamodel/ProceduralSky.h"
#include "v8datamodel/Sky.h"
#include "v8datamodel/Workspace.h"

#include <G3D/GImage.h>
#include <GLG3D/TextureManager.h>
#include <cmath>
#include <cstring>
#include <exception>
#include <filesystem>
#include <rbxgraphics/Renderer.h>
#include <vector>

namespace RBX::ViewNew {

// Direction toward the sun in world space, with a sane fallback.
G3D::Vector3 currentSunDir(Lighting* lighting)
{
	G3D::Vector3 sun = lighting ? lighting->getSunPosition() : G3D::Vector3(0.0f, 1.0f, 0.0f);
	if (sun.magnitude() < 1e-6f || !std::isfinite(sun.x) || !std::isfinite(sun.y) || !std::isfinite(sun.z)) {
		return G3D::Vector3(0.0f, 1.0f, 0.0f);
	}
	return sun.direction();
}

// True when the angle between two sun directions exceeds acos(cosThreshold).
bool sunMovedEnough(const G3D::Vector3& a, const G3D::Vector3& b, float cosThreshold)
{
	const float la = a.magnitude();
	const float lb = b.magnitude();
	if (la < 1e-6f || lb < 1e-6f) {
		return true;
	}
	const float cosine = (a.x * b.x + a.y * b.y + a.z * b.z) / (la * lb);
	return cosine < cosThreshold;
}

// The render-settings and rbxgraphics enums do not share ordinals: the
// graphics enum has a leading None. Never cast between them directly, or
// "Shadow Map" (0) turns into None and "Stencil (experimental)" (1) into ShadowMap.
static RBX::Graphics::ShadowTechnique toGraphicsShadowTechnique(CRenderSettings::ShadowTechnique technique)
{
	switch (technique) {
	case CRenderSettings::c_shadowTechniqueStencil:
		return RBX::Graphics::ShadowTechnique::Stencil;
	case CRenderSettings::c_shadowTechniqueShadowMap:
	default:
		return RBX::Graphics::ShadowTechnique::ShadowMap;
	}
}

// Face-local rectangle axes for SurfaceLight, expressed as NormalIds so the
// existing world-normal helper can rotate them. right x up must equal the
// face outward normal (checked per face when this table was written).
struct SurfaceBasis
{
	NormalId right;
	NormalId up;
};

SurfaceBasis surfaceBasisFor(NormalId face)
{
	switch (face) {
	case NORM_X:
		return {NORM_Z_NEG, NORM_Y};
	case NORM_X_NEG:
		return {NORM_Z, NORM_Y};
	case NORM_Y:
		return {NORM_X, NORM_Z_NEG};
	case NORM_Y_NEG:
		return {NORM_X, NORM_Z};
	case NORM_Z:
		return {NORM_X, NORM_Y};
	case NORM_Z_NEG:
	default:
		return {NORM_X_NEG, NORM_Y};
	}
}

RBX::Graphics::Vec3 toVec(const G3D::Vector3& value)
{
	return RBX::Graphics::Vec3(value.x, value.y, value.z);
}

// Collects every enabled Light parented to a part into renderer-local lights
// for this frame. Parents move every frame, so this runs per render rather
// than being cached with the (static) sun lighting.
void collectLocalLights(DataModel* dataModel, RenderNew::RenderScene* scene)
{
	std::vector<RBX::Graphics::LocalLight> lights;
	if (!dataModel || !dataModel->getWorkspace()) {
		scene->setLocalLights(std::move(lights));
		return;
	}

	dataModel->getWorkspace()->visitDescendents([&](const std::shared_ptr<Instance>& descendent) {
		Light* light = dynamic_cast<Light*>(descendent.get());
		if (!light || !light->getEnabled()) {
			return;
		}
		PartInstance* part = dynamic_cast<PartInstance*>(light->getParent());
		if (!part || !part->getPrimitive()) {
			return;
		}

		const G3D::CoordinateFrame& frame = part->getCoordinateFrame();
		const G3D::Vector3& size = part->getPartSizeXml();

		RBX::Graphics::LocalLight local;
		const G3D::Color3& color = light->getColor();
		local.color = RBX::Graphics::Color4(color.r, color.g, color.b, 1.0f);
		local.brightness = light->getBrightness();
		local.castShadows = light->getShadows();
		local.position = toVec(frame.translation);
		local.up = toVec(RBX::Math::getWorldNormal(NORM_Y, frame));

		if (PointLight* point = dynamic_cast<PointLight*>(light)) {
			local.type = RBX::Graphics::LocalLightType::Point;
			local.range = point->sanitizedRange();
		}
		else if (SpotLight* spot = dynamic_cast<SpotLight*>(light)) {
			local.type = RBX::Graphics::LocalLightType::Spot;
			local.direction = toVec(RBX::Math::getWorldNormal(NORM_Z_NEG, frame));
			local.range = spot->sanitizedRange();
			local.angleDegrees = spot->sanitizedAngle();
		}
		else if (SurfaceLight* surface = dynamic_cast<SurfaceLight*>(light)) {
			local.type = RBX::Graphics::LocalLightType::Surface;
			const NormalId face = surface->getFace() == NORM_UNDEFINED ? NORM_Z_NEG : surface->getFace();
			const SurfaceBasis basis = surfaceBasisFor(face);
			local.direction = toVec(RBX::Math::getWorldNormal(face, frame));
			local.right = toVec(RBX::Math::getWorldNormal(basis.right, frame));
			local.up = toVec(RBX::Math::getWorldNormal(basis.up, frame));
			local.halfWidth = std::max(
				0.0f,
				basis.right == NORM_X || basis.right == NORM_X_NEG   ? size.x * 0.5f
				: basis.right == NORM_Y || basis.right == NORM_Y_NEG ? size.y * 0.5f
																	 : size.z * 0.5f
			);
			local.halfHeight = std::max(
				0.0f,
				basis.up == NORM_X || basis.up == NORM_X_NEG   ? size.x * 0.5f
				: basis.up == NORM_Y || basis.up == NORM_Y_NEG ? size.y * 0.5f
															   : size.z * 0.5f
			);
			// Centre of the emitting face, nudged slightly outward so the
			// parent part itself does not shadow its own surface light.
			const G3D::Vector3 normal = normalIdToVector3(face);
			const G3D::Vector3 faceCenterLocal(
				normal.x * size.x * 0.5f, normal.y * size.y * 0.5f, normal.z * size.z * 0.5f
			);
			local.position =
				toVec(frame.pointToWorldSpace(faceCenterLocal) + RBX::Math::getWorldNormal(face, frame) * 0.05f);
			local.range = surface->sanitizedRange();
			local.angleDegrees = surface->sanitizedAngle();
		}
		else {
			return; // abstract base: no concrete emission model
		}

		lights.push_back(local);
	});

	scene->setLocalLights(std::move(lights));
}

constexpr float kCosBakeSunMove = 0.99985f; // ~1 degree, legacy cubemap rebake
constexpr float kCosSkySunMove = 0.99966f;  // ~1.5 degrees, GL sky/reflection cube
constexpr int kSkyCubeFaceSize = 128;

// ProceduralSky::renderFaces() follows the legacy cubemap face convention.
// OpenGL's cubemap axes mirror the four side faces and invert the +Y face,
// so flip those faces in place before uploading the baked sky to GL.
static void flipRgbFace(G3D::uint8* face, int size, bool flipX, bool flipY)
{
	const size_t rowBytes = static_cast<size_t>(size) * 3;

	if (flipX) {
		for (int y = 0; y < size; ++y) {
			G3D::uint8* row = face + static_cast<size_t>(y) * rowBytes;
			for (int x = 0; x < size / 2; ++x) {
				G3D::uint8* left = row + static_cast<size_t>(x) * 3;
				G3D::uint8* right = row + static_cast<size_t>(size - 1 - x) * 3;
				for (int c = 0; c < 3; ++c) {
					const G3D::uint8 tmp = left[c];
					left[c] = right[c];
					right[c] = tmp;
				}
			}
		}
	}

	if (flipY) {
		std::vector<G3D::uint8> row(rowBytes);
		for (int y = 0; y < size / 2; ++y) {
			G3D::uint8* top = face + static_cast<size_t>(y) * rowBytes;
			G3D::uint8* bottom = face + static_cast<size_t>(size - 1 - y) * rowBytes;
			std::memcpy(row.data(), top, rowBytes);
			std::memcpy(top, bottom, rowBytes);
			std::memcpy(bottom, row.data(), rowBytes);
		}
	}
}

void View::invalidateLighting(bool updateSkybox)
{
	lightingValid = false;
	if (updateSkybox) {
		m_skyBoxValid = false;
		m_skyBoxGL.reset();
	}
}

bool bevelsEnabled = true;

void setBevelsEnabled(bool value)
{
	bevelsEnabled = value;
	brickMeshBevels = value;
}

bool getBevelsEnabled()
{
	return bevelsEnabled;
}

Instance* View::getWorkspace()
{
	return dataModel->getWorkspace();
}

float View::getShadingQuality() const
{
	return renderLibScene->getShadingQuality();
}

float View::getMeshDetail() const
{
	return renderLibScene->getMeshDetail();
}

void View::updateSettings(float shadingQuality, float meshDetail, bool shadows, float cameraDistance)
{
	renderLibScene->setThrottle(shadingQuality, meshDetail, shadows, cameraDistance);
}

RenderStats& View::getRenderStats()
{
	return renderLibScene->renderStats;
}

void View::onWorkspaceDescendentAdded(std::shared_ptr<Instance> descendent)
{
	PartInstance* part = dynamic_cast<PartInstance*>(descendent.get());
	if (part) {
		new Part(shared_from(part), this);
	}
	else if (PartInstance* parentPart = dynamic_cast<PartInstance*>(descendent->getParent())) {
		RBX::Texture* texture = dynamic_cast<RBX::Texture*>(descendent.get());
		if (texture) {
			new Texture(*texture, *parentPart, this);
			return;
		}

		RBX::Decal* decal = dynamic_cast<RBX::Decal*>(descendent.get());
		if (decal) {
			new Decal(*decal, *parentPart, this);
			return;
		}
	}
}

void View::suppressSkybox()
{
	Lighting* lighting = dataModel ? dataModel->create<Lighting>() : nullptr;

	renderLibScene->setCelestialBodiesShown(
		lighting == nullptr || lighting->sky == nullptr || lighting->sky->drawCelestialBodies
	);
	renderLibScene->presetLighting(
		nullptr, lighting->getSkyParameters(), lighting->getAmbientTop(), lighting->getAmbientBottom()
	);

	G3D::Color4 clearColor = lighting->getClearColor();
	renderLibScene->colorClearValue = clearColor;

	if (renderer) {
		renderer->clearSkyBox();
		renderer->setCelestialTextures(nullptr, nullptr, nullptr);
		m_skyBoxGL.reset();
		m_skyBoxValid = true;
	}
}

void View::setRenderer(const std::shared_ptr<RBX::Graphics::Renderer>& value)
{
	renderer = value;
	lightingValid = false;
	m_skyBoxValid = false;
	m_skyBoxGL.reset();
	m_hasProceduralSunDir = false;
	m_hasSkySunDir = false;
}

void View::loadSkyBoxGL()
{
	if (!renderer) {
		return;
	}

	Lighting* lighting = dataModel ? dataModel->create<Lighting>() : nullptr;
	ContentId up;
	ContentId lf;
	ContentId rt;
	ContentId bk;
	ContentId ft;
	ContentId dn;

	if (lighting == nullptr || lighting->sky == nullptr) {
		up = ContentId::fromAssets("Sky\\null_plainsky512_up.jpg");
		lf = ContentId::fromAssets("Sky\\null_plainsky512_lf.jpg");
		rt = ContentId::fromAssets("Sky\\null_plainsky512_rt.jpg");
		bk = ContentId::fromAssets("Sky\\null_plainsky512_bk.jpg");
		ft = ContentId::fromAssets("Sky\\null_plainsky512_ft.jpg");
		dn = ContentId::fromAssets("Sky\\null_plainsky512_dn.jpg");
	}
	else {
		up = lighting->sky->skyUp;
		dn = lighting->sky->skyDn;
		lf = lighting->sky->skyLf;
		rt = lighting->sky->skyRt;
		ft = lighting->sky->skyFt;
		bk = lighting->sky->skyBk;
	}

	std::string skyFolder =
		ContentProvider::singleton().getAssetFile("Sky") + (char) std::filesystem::path::preferred_separator;
	std::string fallback[6] = {
		skyFolder + "null_plainsky512_ft.jpg",
		skyFolder + "null_plainsky512_bk.jpg",
		skyFolder + "null_plainsky512_lf.jpg",
		skyFolder + "null_plainsky512_rt.jpg",
		skyFolder + "null_plainsky512_up.jpg",
		skyFolder + "null_plainsky512_dn.jpg",
	};

	std::string files[6];
	// GL cube faces are -Z, +Z, -X, +X, +Y, -Y; the sky images are laid out for a
	// viewer inside the box, so ft is -Z and bk is +Z.
	ContentId ids[6] = {ft, bk, lf, rt, up, dn};
	for (int i = 0; i < 6; ++i) {
		try {
			files[i] = ContentProvider::singleton().getFile(ids[i]);
		}
		catch (...) {
			files[i] = fallback[i];
		}
	}

	std::vector<std::unique_ptr<G3D::GImage>> images;
	images.reserve(6);
	for (int i = 0; i < 6; ++i) {
		try {
			images.emplace_back(new G3D::GImage(files[i], G3D::GImage::AUTODETECT));
		}
		catch (...) {
			images.emplace_back(new G3D::GImage(fallback[i], G3D::GImage::AUTODETECT));
		}
	}

	RBX::Graphics::TextureDesc faces[6];
	for (int i = 0; i < 6; ++i) {
		faces[i].width = images[i]->width;
		faces[i].height = images[i]->height;
		faces[i].format =
			images[i]->channels == 4 ? RBX::Graphics::TextureFormat::RGBA8 : RBX::Graphics::TextureFormat::RGB8;
		faces[i].pixels = images[i]->byte();
		faces[i].generateMipmaps = false;
		faces[i].repeat = false;
	}

	m_skyBoxGL = renderer->createTextureCube(faces);
	renderer->setSkyBox(m_skyBoxGL);
	const bool celestialShown = lighting == nullptr || lighting->sky == nullptr || lighting->sky->drawCelestialBodies;
	renderer->setCelestialTextures(
		celestialShown ? renderer->loadTexture(skyFolder + "sun.jpg", false, false) : nullptr,
		celestialShown ? renderer->loadTexture(skyFolder + "moon.jpg", false, false) : nullptr,
		celestialShown ? renderer->loadTexture(skyFolder + "sun-rays.jpg", false, false) : nullptr
	);
	renderLibScene->setSunAngularSize(21.0f);
}

void View::loadProceduralSkyBoxGL(RBX::ProceduralSky* proceduralSky, const G3D::Vector3& sunDir)
{
	if (!renderer || !proceduralSky) {
		return;
	}

	// The displayed sky and the reflection map share one baked cube. The sky
	// shader only samples it, so the atmosphere integral never runs per
	// screen pixel; refresh the cube when the sun has moved enough.
	const int size = kSkyCubeFaceSize;
	const size_t faceBytes = static_cast<size_t>(RBX::ProceduralSky::facePixelCount(size));
	std::vector<G3D::uint8> pixels(faceBytes * RBX::ProceduralSky::FACE_COUNT);
	proceduralSky->renderFaces(pixels.data(), size, sunDir);
	for (int face = 0; face < RBX::ProceduralSky::FACE_COUNT; ++face) {
		flipRgbFace(
			pixels.data() + faceBytes * face,
			size,
			face <= RBX::ProceduralSky::FACE_RIGHT,
			face == RBX::ProceduralSky::FACE_UP || face == RBX::ProceduralSky::FACE_DOWN
		);
	}

	RBX::Graphics::TextureDesc faces[RBX::ProceduralSky::FACE_COUNT];
	for (int face = 0; face < RBX::ProceduralSky::FACE_COUNT; ++face) {
		faces[face].width = size;
		faces[face].height = size;
		faces[face].format = RBX::Graphics::TextureFormat::RGB8;
		faces[face].pixels = pixels.data() + faceBytes * face;
		faces[face].generateMipmaps = false;
		faces[face].repeat = false;
	}

	m_skyBoxGL = renderer->createTextureCube(faces);
	renderer->setSkyBox(m_skyBoxGL);

	const std::string skyFolder = RBX::Sky::assetFolder();
	renderer->setCelestialTextures(
		proceduralSky->drawCelestialBodies ? renderer->loadTexture(skyFolder + "sun.jpg", false, false) : nullptr,
		proceduralSky->drawCelestialBodies ? renderer->loadTexture(skyFolder + "moon.jpg", false, false) : nullptr,
		proceduralSky->drawCelestialBodies ? renderer->loadTexture(skyFolder + "sun-rays.jpg", false, false) : nullptr
	);
	renderLibScene->setSunAngularSize(proceduralSky->sunAngularDiameterDegrees());
	m_lastSkySunDir = sunDir;
	m_hasSkySunDir = true;
}

void View::updateLightingGL()
{
	if (!renderer || lightingValid) {
		return;
	}

	Lighting* lighting = dataModel ? dataModel->create<Lighting>() : nullptr;
	if (lighting == nullptr) {
		lightingValid = true;
		return;
	}

	if (lighting->isSkySuppressed()) {
		renderer->clearSkyBox();
		m_skyBoxGL.reset();
		m_skyBoxValid = true;
	}
	else if (RBX::ProceduralSky* proceduralSky = dynamic_cast<RBX::ProceduralSky*>(lighting->sky.get())) {
		const G3D::Vector3 sunDir = currentSunDir(lighting);
		const bool skyStale = !m_hasSkySunDir || sunMovedEnough(m_lastSkySunDir, sunDir, kCosSkySunMove);
		if (!m_skyBoxValid || skyStale) {
			loadProceduralSkyBoxGL(proceduralSky, sunDir);
		}
		m_skyBoxValid = true;
	}
	else if (!m_skyBoxValid) {
		try {
			loadSkyBoxGL();
		}
		catch (const std::exception& e) {
			StandardOut::singleton()->print(MESSAGE_WARNING, "Failed to load sky box: %s", e.what());
			renderer->clearSkyBox();
			m_skyBoxGL.reset();
		}
		catch (...) {
			// G3D::GImage::Error is not a std::exception; never let a
			// corrupt sky image terminate the client.
			StandardOut::singleton()->print(MESSAGE_WARNING, "Failed to load sky box");
			renderer->clearSkyBox();
			m_skyBoxGL.reset();
		}
		m_skyBoxValid = true;
	}

	renderLibScene->setCelestialBodiesShown(lighting->sky == nullptr || lighting->sky->drawCelestialBodies);
	renderLibScene->presetLighting(
		G3D::ReferenceCountedPointer<G3D::Sky>(),
		lighting->getSkyParameters(),
		lighting->getAmbientTop(),
		lighting->getAmbientBottom()
	);
	renderLibScene->colorClearValue = lighting->getClearColor();
	const CRenderSettings& settings = CRenderSettings::singleton();
	RenderNew::ShadowSettings shadowSettings;
	shadowSettings.enabled = lighting->getShadowsEnabled() && RBX::ViewBase::getShadowsEnabled();
	shadowSettings.mapSize = settings.getShadowMapSize();
	shadowSettings.bias = settings.getShadowBias();
	shadowSettings.distance = settings.getShadowDistance();
	shadowSettings.frustumFit = settings.getShadowFrustumFit();
	shadowSettings.texelSnap = settings.getShadowTexelSnap();
	shadowSettings.pcfQuality = settings.getShadowPcfQuality();
	shadowSettings.betterBias = settings.getShadowBetterBias();
	shadowSettings.slopeBias = settings.getShadowSlopeBias();
	shadowSettings.normalBias = settings.getShadowNormalBias();
	shadowSettings.cascadeCount = settings.getShadowCascadeCount();
	shadowSettings.technique = toGraphicsShadowTechnique(settings.getShadowTechnique());
	renderLibScene->setShadowSettings(shadowSettings);
	lightingValid = true;
}

void View::render(void* rd)
{
	(void) rd;
	collectLocalLights(dataModel.get(), renderLibScene.get());
	updateLightingGL();
	if (!renderer) {
		return;
	}
	// Drains invalidation sets and the sleeping-chunk queues; previously
	// never called, so both only grew for the life of the View.
	sceneManager->prerender(0.001);
	renderLibScene->renderGL(renderer, dataModel->getWorkspace()->getGCamera());
}

View::View(std::shared_ptr<DataModel> dataModel)
	: dataModel(dataModel), lightingValid(false), renderLibScene(new RenderNew::RenderScene()),
	  textureManager(new G3D::TextureManager()), m_skyBoxValid(false)
{
	sceneManager.reset(new RenderNew::AggregatingSceneManager(renderLibScene.get()));

	materialFactory.reset(new MaterialFactory(textureManager.get()));

	renderLibScene->setThrottle(0, 0, false, 0);

	Lighting* lighting = dataModel ? dataModel->create<Lighting>() : nullptr;
	lightingChangedConnection = Lighting::event_LightingChanged.connect(
		lighting, [this](bool updateSkybox) { invalidateLighting(updateSkybox); }, 10
	);
	renderSettingsChangedConnection = Instance::event_propertyChanged.connect(
		&CRenderSettings::singleton(), [this](const Reflection::PropertyDescriptor*) { invalidateLighting(false); }, 10
	);

	dataModel->getWorkspace()->visitDescendents([this](const std::shared_ptr<Instance>& descendent) {
		onWorkspaceDescendentAdded(descendent);
	});
	workspaceDescendentAddedConnection = Instance::event_descendentAdded.connect(
		dataModel->getWorkspace(),
		[this](const std::shared_ptr<Instance>& descendent) { onWorkspaceDescendentAdded(descendent); },
		10
	);
}

View::~View()
{
	sceneManager->clear();

	if (dataModel) {
		dataModel->find<Lighting>();
	}

	MeshFactory<CylinderAlongXMesh, 1>::flushCache();
	MeshFactory<SphereMesh, 1>::flushCache();
	MeshFactory<PBBMesh, 4>::flushCache();
	MeshFactory<WedgeMesh, 1>::flushCache();
	MeshFactory<HeadMesh, 1>::flushCache();
	MeshFactory<TorsoMesh, 1>::flushCache();
	BrickMesh::flushCache();
}

void View::updateLighting()
{
}

} // namespace RBX::ViewNew
