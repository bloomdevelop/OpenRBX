#include "RenderSettings.h"

#include "ViewBase.h"
#include "renderlibnew/AggregatingSceneManager.h"

#include <GLG3D/DXCaps.h>
#include <algorithm>

const float defaultMinShadingQuality = 20.0f;
const float defaultMaxShadingQuality = 20.0f;
const float defaultMinMeshDetail = 50.0f;
const float defaultMaxMeshDetail = 50.0f;

const char sRenderSettings[] = "RenderSettings";

CRenderSettings::AASamples aaSamples = CRenderSettings::c_aaSamplesNone;
CRenderSettings::GraphicsMode latchedGraphicsMode;

static RBX::Reflection::EnumPropDescriptor<CRenderSettings, CRenderSettings::GraphicsMode> prop_graphicsMode(
	"graphicsMode", "General", &CRenderSettings::getGraphicsMode, &CRenderSettings::setGraphicsMode
);

static RBX::Reflection::EnumPropDescriptor<CRenderSettings, CRenderSettings::FrameRateManagerMode>
	prop_frameRateManager(
		"frameRateManager",
		"General",
		&CRenderSettings::getFrameRateManagerMode,
		&CRenderSettings::setFrameRateManagerMode
	);

static RBX::Reflection::EnumPropDescriptor<CRenderSettings, CRenderSettings::BevelMode> prop_Bevels(
	"Bevels", "General", &CRenderSettings::getBevelMode, &CRenderSettings::setBevelMode
);

static RBX::Reflection::EnumPropDescriptor<CRenderSettings, CRenderSettings::ShadowMode> prop_Shadow(
	"Shadow", "General", &CRenderSettings::getShadowMode, &CRenderSettings::setShadowMode
);

static RBX::Reflection::EnumPropDescriptor<CRenderSettings, CRenderSettings::ShadowTechnique> prop_ShadowTechnique(
	"ShadowTechnique", "Shadow", &CRenderSettings::getShadowTechnique, &CRenderSettings::setShadowTechnique
);

static RBX::Reflection::PropDescriptor<CRenderSettings, int> prop_ShadowMapSize(
	"ShadowMapSize", "Shadow", &CRenderSettings::getShadowMapSize, &CRenderSettings::setShadowMapSize
);

static RBX::Reflection::PropDescriptor<CRenderSettings, float> prop_ShadowBias(
	"ShadowBias", "Shadow", &CRenderSettings::getShadowBias, &CRenderSettings::setShadowBias
);

static RBX::Reflection::PropDescriptor<CRenderSettings, float> prop_ShadowDistance(
	"ShadowDistance", "Shadow", &CRenderSettings::getShadowDistance, &CRenderSettings::setShadowDistance
);

static RBX::Reflection::PropDescriptor<CRenderSettings, bool> prop_ShadowFrustumFit(
	"ShadowFrustumFit", "Shadow", &CRenderSettings::getShadowFrustumFit, &CRenderSettings::setShadowFrustumFit
);

static RBX::Reflection::PropDescriptor<CRenderSettings, bool> prop_ShadowTexelSnap(
	"ShadowTexelSnap", "Shadow", &CRenderSettings::getShadowTexelSnap, &CRenderSettings::setShadowTexelSnap
);

static RBX::Reflection::PropDescriptor<CRenderSettings, int> prop_ShadowPcfQuality(
	"ShadowPcfQuality", "Shadow", &CRenderSettings::getShadowPcfQuality, &CRenderSettings::setShadowPcfQuality
);

static RBX::Reflection::PropDescriptor<CRenderSettings, int> prop_ShadowCascadeCount(
	"ShadowCascadeCount", "Shadow", &CRenderSettings::getShadowCascadeCount, &CRenderSettings::setShadowCascadeCount
);

static RBX::Reflection::PropDescriptor<CRenderSettings, bool> prop_ShadowBetterBias(
	"ShadowBetterBias", "Shadow", &CRenderSettings::getShadowBetterBias, &CRenderSettings::setShadowBetterBias
);

static RBX::Reflection::PropDescriptor<CRenderSettings, float> prop_ShadowSlopeBias(
	"ShadowSlopeBias", "Shadow", &CRenderSettings::getShadowSlopeBias, &CRenderSettings::setShadowSlopeBias
);

static RBX::Reflection::PropDescriptor<CRenderSettings, float> prop_ShadowNormalBias(
	"ShadowNormalBias", "Shadow", &CRenderSettings::getShadowNormalBias, &CRenderSettings::setShadowNormalBias
);

static RBX::Reflection::EnumPropDescriptor<CRenderSettings, CRenderSettings::AntialiasingMode> prop_Antialiasing(
	"Antialiasing", "General", &CRenderSettings::getAntialiasingMode, &CRenderSettings::setAntialiasingMode
);

static RBX::Reflection::PropDescriptor<CRenderSettings, G3D::Vector2int16> prop_FullscreenSize(
	"FullscreenSize", "Screen", &CRenderSettings::getFullscreenSize, &CRenderSettings::setFullscreenSize
);

static RBX::Reflection::PropDescriptor<CRenderSettings, float> prop_minShadingQuality(
	"minShadingQuality", "Qaulity", &CRenderSettings::getMinShadingQuality, &CRenderSettings::setMinShadingQuality
);

static RBX::Reflection::PropDescriptor<CRenderSettings, float> prop_maxShadingQuality(
	"maxShadingQuality", "Qaulity", &CRenderSettings::getMaxShadingQuality, &CRenderSettings::setMaxShadingQuality
);

static RBX::Reflection::PropDescriptor<CRenderSettings, float> prop_minMeshDetail(
	"minMeshDetail", "Qaulity", &CRenderSettings::getMinMeshDetail, &CRenderSettings::setMinMeshDetail
);

static RBX::Reflection::PropDescriptor<CRenderSettings, float> prop_maxMeshDetail(
	"maxMeshDetail", "Qaulity", &CRenderSettings::getMaxMeshDetail, &CRenderSettings::setMaxMeshDetail
);

static RBX::Reflection::PropDescriptor<CRenderSettings, float> prop_AggregateSize(
	"_AggregateSize", "Performance", &CRenderSettings::getAggregateSize, &CRenderSettings::setAggregateSize
);

static RBX::Reflection::EnumPropDescriptor<CRenderSettings, CRenderSettings::AASamples> prop_AASamples(
	"AASamples", "Qaulity", &CRenderSettings::getAASamples, &CRenderSettings::setAASamples
);

RBX::Reflection::BoundProp<bool, 1> prop_delaySwapBuffer(
	"delaySwapBuffer", "Performance", &CRenderSettings::m_delaySwapBuffer
);

static RBX::Reflection::BoundProp<std::string, 1> prop_profileName(
	"profileName", "Qaulity", &CRenderSettings::m_profileName, RBX::Reflection::PropertyDescriptor::STREAMING
);

static const char* currentQualityProfile = "profiled5";

static G3D::Vector2int16 defaultFullscreenSize()
{
	if (static_cast<unsigned int>(G3D::DXCaps::videoMemorySize()) >= 16000000) {
		return G3D::Vector2int16(1024, 768);
	}
	return G3D::Vector2int16(800, 600);
}

CRenderSettings::BevelMode CRenderSettings::getBevelMode() const
{
	return m_bevelMode;
}

CRenderSettings::AntialiasingMode CRenderSettings::getAntialiasingMode() const
{
	return m_antialiasingMode;
}

CRenderSettings::AASamples CRenderSettings::getAASamples() const
{
	return aaSamples;
}

G3D::Vector2int16 CRenderSettings::getFullscreenSize() const
{
	return m_fullscreenSize;
}

int CRenderSettings::getAggregateSize() const
{
	return static_cast<int>(RBX::RenderNew::AggregatingSceneManager::aggregationSize);
}

template <>
RBX::Reflection::EnumDesc<CRenderSettings::AASamples>::EnumDesc()
	: EnumDescriptor("AASamples", typeid(CRenderSettings::AASamples))
{
	addPair(CRenderSettings::c_aaSamplesNone, "None");
	addPair(CRenderSettings::c_aaSamples4, "4");
	addPair(CRenderSettings::c_aaSamples8, "8");
}

template <>
RBX::Reflection::EnumDesc<CRenderSettings::GraphicsMode>::EnumDesc()
	: EnumDescriptor("GraphicsMode", typeid(CRenderSettings::GraphicsMode))
{
	addPair(CRenderSettings::c_graphicsModeAutomatic, "Automatic");
	addPair(CRenderSettings::c_graphicsModeOpenGLStable, "OpenGL (legacy stable)");
#ifdef _WIN32
	addPair(CRenderSettings::c_graphicsModeDirect3D, "Direct3D (legacy)");
#endif
	addPair(CRenderSettings::c_graphicsModeOpenGL, "OpenGL (legacy experimental)");
	addPair(CRenderSettings::c_graphicsModeOpenGLNew, "OpenGL");
	addPair(CRenderSettings::c_graphicsModeGLES, "OpenGL ES 3");
	addPair(CRenderSettings::c_graphicsModeVulkan, "Vulkan (fallback: OpenGL)");
	addPair(CRenderSettings::c_graphicsModeNoGraphics, "No Graphics");
	addLegacyName("OpenGL (new renderer)", CRenderSettings::c_graphicsModeOpenGLNew);
	addLegacyName("OpenGL stable", CRenderSettings::c_graphicsModeOpenGLStable);
	addLegacyName("OpenGL experimental", CRenderSettings::c_graphicsModeOpenGL);
	addLegacyName("Direct3D experimental", CRenderSettings::c_graphicsModeDirect3D);
}
template <>
RBX::Reflection::EnumDesc<CRenderSettings::FrameRateManagerMode>::EnumDesc()
	: EnumDescriptor("Framerate Manager", typeid(CRenderSettings::FrameRateManagerMode))
{
	addPair(CRenderSettings::c_frameRateManagerModeAutomatic, "Automatic");
	addPair(CRenderSettings::c_frameRateManagerModeOn, "On");
	addPair(CRenderSettings::c_frameRateManagerModeOff, "Off");
}

template <>
RBX::Reflection::EnumDesc<CRenderSettings::AntialiasingMode>::EnumDesc()
	: EnumDescriptor("Antialiasing", typeid(CRenderSettings::AntialiasingMode))
{
	addPair(CRenderSettings::c_antialiasingModeAutomatic, "Automatic");
	addPair(CRenderSettings::c_antialiasingModeOff, "Off");
	addPair(CRenderSettings::c_antialiasingModeOn, "On");
}

template <>
RBX::Reflection::EnumDesc<CRenderSettings::BevelMode>::EnumDesc()
	: EnumDescriptor("Bevels", typeid(CRenderSettings::BevelMode))
{
	addPair(CRenderSettings::c_bevelModeAutomatic, "Automatic");
	addPair(CRenderSettings::c_bevelModeOn, "On");
	addPair(CRenderSettings::c_bevelModeOff, "Off");
}

template <>
RBX::Reflection::EnumDesc<CRenderSettings::ShadowMode>::EnumDesc()
	: EnumDescriptor("Shadow", typeid(CRenderSettings::ShadowMode))
{
	addPair(CRenderSettings::c_shadowModeAutomatic, "Automatic");
	addPair(CRenderSettings::c_shadowModeOn, "On");
	addPair(CRenderSettings::c_shadowModeOff, "Off");
}

template <>
RBX::Reflection::EnumDesc<CRenderSettings::ShadowTechnique>::EnumDesc()
	: EnumDescriptor("ShadowTechnique", typeid(CRenderSettings::ShadowTechnique))
{
	addPair(CRenderSettings::c_shadowTechniqueShadowMap, "Shadow Map");
	addPair(CRenderSettings::c_shadowTechniqueStencil, "Stencil (experimental)");
	// Keep settings saved before the experimental marker still loading.
	addLegacyName("Stencil", CRenderSettings::c_shadowTechniqueStencil);
}

CRenderSettings::CRenderSettings()
	: m_graphicsMode(c_graphicsModeAutomatic), m_bevelMode(c_bevelModeAutomatic),
	  m_antialiasingMode(c_antialiasingModeOff), m_shadowMode(c_shadowModeAutomatic),
	  m_frameRateManagerMode(c_frameRateManagerModeAutomatic), m_minShadingQuality(defaultMinShadingQuality),
	  m_maxShadingQuality(defaultMaxShadingQuality), m_minMeshDetail(defaultMinMeshDetail),
	  m_maxMeshDetail(defaultMaxMeshDetail), m_delaySwapBuffer(true), m_fullscreenSize(defaultFullscreenSize()),
	  m_shadowTechnique(c_shadowTechniqueShadowMap), m_shadowMapSize(1024), m_shadowBias(0.0005f),
	  m_shadowDistance(200.0f), m_shadowFrustumFit(true), m_shadowTexelSnap(true), m_shadowPcfQuality(2),
	  m_shadowBetterBias(true), m_shadowSlopeBias(0.001f), m_shadowNormalBias(0.05f), m_shadowCascadeCount(4)
{
	setName("Rendering");
	RBX::RenderNew::AggregatingSceneManager::aggregationSize = 1;
}

void CRenderSettings::setAASamples(AASamples value)
{
	if (value != aaSamples) {
		aaSamples = value;
		raisePropertyChanged(prop_AASamples);
	}
}

void CRenderSettings::setFullscreenSize(G3D::Vector2int16 value)
{
	if (value != m_fullscreenSize) {
		m_fullscreenSize = value;
		raisePropertyChanged(prop_FullscreenSize);
	}
}

void CRenderSettings::setMinShadingQuality(float value)
{
	if (value > m_maxShadingQuality) {
		setMaxShadingQuality(value);
	}

	value = std::min(m_maxShadingQuality, value);
	value = std::max(0.0f, value);
	if (value != m_minShadingQuality) {
		m_minShadingQuality = value;
		raisePropertyChanged(prop_minShadingQuality);
	}
}

void CRenderSettings::setMaxShadingQuality(float value)
{
	if (value < m_minShadingQuality) {
		setMinShadingQuality(value);
	}

	value = std::max(m_minShadingQuality, value);
	value = std::min(100.0f, value);
	if (value != m_maxShadingQuality) {
		m_maxShadingQuality = value;
		raisePropertyChanged(prop_maxShadingQuality);
	}
}

void CRenderSettings::setMinMeshDetail(float value)
{
	value = std::min(m_maxMeshDetail, std::max(0.0f, value));
	if (value != m_minMeshDetail) {
		m_minMeshDetail = value;
		raisePropertyChanged(prop_minMeshDetail);
	}
}

void CRenderSettings::setMaxMeshDetail(float value)
{
	value = std::min(100.0f, std::max(m_minMeshDetail, value));
	if (value != m_maxMeshDetail) {
		m_maxMeshDetail = value;
		raisePropertyChanged(prop_maxMeshDetail);
	}
}

void CRenderSettings::setAggregateSize(int value)
{
	int size = std::min(1000, std::max(1, value));
	auto& aggregationSize = RBX::RenderNew::AggregatingSceneManager::aggregationSize;
	if (size != static_cast<int>(aggregationSize)) {
		aggregationSize = static_cast<unsigned int>(size);
		raisePropertyChanged(prop_AggregateSize);
	}
}

void CRenderSettings::setGraphicsMode(GraphicsMode value)
{
	// Persisted values are read as raw ints, so reject anything not in the enum description.
	if (!RBX::Reflection::EnumDesc<GraphicsMode>::singleton().isValue(static_cast<int>(value))) {
		value = c_graphicsModeAutomatic;
	}
	if (value != m_graphicsMode) {
		m_graphicsMode = value;
		raisePropertyChanged(prop_graphicsMode);
	}
}

void CRenderSettings::setFrameRateManagerMode(FrameRateManagerMode value)
{
	if (value != m_frameRateManagerMode) {
		m_frameRateManagerMode = value;
		raisePropertyChanged(prop_frameRateManager);
	}
}

void CRenderSettings::setBevelMode(BevelMode value)
{
	if (value != m_bevelMode) {
		m_bevelMode = value;
		raisePropertyChanged(prop_Bevels);
	}
}

void CRenderSettings::setAntialiasingMode(AntialiasingMode value)
{
	if (value != m_antialiasingMode) {
		m_antialiasingMode = value;
		raisePropertyChanged(prop_Antialiasing);
	}
}

void CRenderSettings::setShadowMode(ShadowMode value)
{
	// Automatic means "on, subject to Lighting.ShadowsEnabled" (the
	// per-place switch in View), not off: only Off disables shadows
	// globally here. Sync the global even when the mode value itself is
	// unchanged (e.g. a saved Automatic applied at load), otherwise the
	// global keeps whatever default it started with.
	const bool enabled = value != c_shadowModeOff;
	if (enabled != RBX::ViewBase::getShadowsEnabled()) {
		RBX::ViewBase::getShadowsEnabled() = enabled;
		raisePropertyChanged(prop_Shadow);
	}
	if (value != m_shadowMode) {
		m_shadowMode = value;
		raisePropertyChanged(prop_Shadow);
	}
}

void CRenderSettings::setShadowTechnique(ShadowTechnique value)
{
	if (!RBX::Reflection::EnumDesc<ShadowTechnique>::singleton().isValue(static_cast<int>(value))) {
		value = c_shadowTechniqueShadowMap;
	}
	if (value != m_shadowTechnique) {
		m_shadowTechnique = value;
		raisePropertyChanged(prop_ShadowTechnique);
	}
}

void CRenderSettings::setShadowMapSize(int value)
{
	value = std::clamp(value, 256, 4096);
	if (value != m_shadowMapSize) {
		m_shadowMapSize = value;
		raisePropertyChanged(prop_ShadowMapSize);
	}
}

void CRenderSettings::setShadowBias(float value)
{
	if (value != m_shadowBias) {
		m_shadowBias = value;
		raisePropertyChanged(prop_ShadowBias);
	}
}

void CRenderSettings::setShadowDistance(float value)
{
	value = std::max(value, 1.0f);
	if (value != m_shadowDistance) {
		m_shadowDistance = value;
		raisePropertyChanged(prop_ShadowDistance);
	}
}

void CRenderSettings::setShadowFrustumFit(bool value)
{
	if (value != m_shadowFrustumFit) {
		m_shadowFrustumFit = value;
		raisePropertyChanged(prop_ShadowFrustumFit);
	}
}

void CRenderSettings::setShadowTexelSnap(bool value)
{
	if (value != m_shadowTexelSnap) {
		m_shadowTexelSnap = value;
		raisePropertyChanged(prop_ShadowTexelSnap);
	}
}

void CRenderSettings::setShadowPcfQuality(int value)
{
	value = std::clamp(value, 0, 3);
	if (value != m_shadowPcfQuality) {
		m_shadowPcfQuality = value;
		raisePropertyChanged(prop_ShadowPcfQuality);
	}
}

void CRenderSettings::setShadowBetterBias(bool value)
{
	if (value != m_shadowBetterBias) {
		m_shadowBetterBias = value;
		raisePropertyChanged(prop_ShadowBetterBias);
	}
}

void CRenderSettings::setShadowSlopeBias(float value)
{
	value = std::clamp(value, 0.0f, 0.02f);
	if (value != m_shadowSlopeBias) {
		m_shadowSlopeBias = value;
		raisePropertyChanged(prop_ShadowSlopeBias);
	}
}

void CRenderSettings::setShadowNormalBias(float value)
{
	value = std::clamp(value, 0.0f, 0.5f);
	if (value != m_shadowNormalBias) {
		m_shadowNormalBias = value;
		raisePropertyChanged(prop_ShadowNormalBias);
	}
}

void CRenderSettings::setShadowCascadeCount(int value)
{
	value = std::clamp(value, 1, 4);
	if (value != m_shadowCascadeCount) {
		m_shadowCascadeCount = value;
		raisePropertyChanged(prop_ShadowCascadeCount);
	}
}

void CRenderSettings::updateQualityProfile(bool value)
{
	if (value || m_profileName != currentQualityProfile) {
		setMaxMeshDetail(100.0f);
		setMinMeshDetail(100.0f);
		setMaxMeshDetail(100.0f);
		setMaxShadingQuality(100.0f);
		setMinShadingQuality(100.0f);
		setMaxShadingQuality(100.0f);
		prop_profileName.setValue(this, currentQualityProfile);
	}
}

template class RBX::FactoryProduct<CRenderSettings, RBX::GlobalSettings::Item, sRenderSettings>;
template class RBX::Reflection::Described<
	CRenderSettings,
	sRenderSettings,
	RBX::FactoryProduct<CRenderSettings, RBX::GlobalSettings::Item, sRenderSettings>>;
template class RBX::DescribedCreatable<CRenderSettings, RBX::GlobalSettings::Item, sRenderSettings>;
