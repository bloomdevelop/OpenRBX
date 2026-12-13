#ifndef RBXGRAPHICS_GLRENDERER_H
#define RBXGRAPHICS_GLRENDERER_H

#include "GLContext.h"
#include "GLTypes.h"
#include "rbxgraphics/Renderer.h"

#include <array>
#include <memory>
#include <vector>

namespace RBX::Graphics {

/** Shader dialect compiled for the context's client API. */
enum class ShaderDialect
{
	Desktop,
	GLES2,
	GLES3,
};

class GLMesh;
class GLTexture;

/**
 CPU-side triangle/edge description used to build shadow volumes. Built once
 per mesh; silhouettes are selected against the current light each frame.
 */
struct ShadowGeometry
{
	struct Edge
	{
		std::uint32_t vertex[2] = {0, 0};
		int face[2] = {-1, -1};
	};

	std::vector<Vec3> positions;
	std::vector<std::uint32_t> indices;
	std::vector<Edge> edges;
};

class GLRenderer : public Renderer
{
public:
	explicit GLRenderer(RendererBackend backend = RendererBackend::OpenGL, bool offscreen = false);
	~GLRenderer() override;

	bool attach(void* nativeParent, int width, int height, int samples = 0) override;
	int samples() const override { return m_context.samples(); }
	void shutdown() override;

	void resize(int width, int height) override;
	int width() const override;
	int height() const override;

	void beginFrame(const Camera& camera, const Light& light) override;
	void endFrame() override;
	void swapBuffers() override;

	bool isOffscreen() const override { return m_offscreen; }
	bool readPixels(int x, int y, int width, int height, std::vector<std::uint8_t>& rgba) override;

	// Optional G3D-parity post effects. Off by default; the client passes
	// the existing EffectSettings flags through these setters.
	void setPostEffects(bool toneMapping, bool depthBlur) override;

	MeshRef createMesh(const MeshData& data) override;
	TextureRef createTexture(const TextureDesc& desc) override;
	TextureRef createTextureCube(const TextureDesc faces[6]) override;
	int maxHardwareLights() const override { return m_maxHardwareLights; }
	void releaseMesh(const MeshRef& mesh) override;
	void releaseTexture(const TextureRef& texture) override;
	TextureRef loadTexture(const std::string& filename, bool repeat, bool mipmaps) override;

	void drawMesh(
		const MeshRef& mesh,
		const Material& material,
		const Mat4& transform,
		bool shadowOnly = false,
		float sortDistanceSq = -1.0f
	) override;
	void drawTriangles(
		const std::vector<Vertex>& vertices,
		const std::vector<std::uint32_t>& indices,
		const Mat4& transform,
		const Color4& color,
		BlendMode blend
	) override;
	void drawLines(
		const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices, const Mat4& transform
	) override;

	void setSkyBox(const TextureRef& cubeMap) override;
	void clearSkyBox();
	void setCelestialTextures(const TextureRef& sun, const TextureRef& moon, const TextureRef& sunRays) override;

	void begin2D(int width, int height) override;
	void end2D() override;
	void drawSprite(
		const TextureRef& texture, const Rect& destination, const Rect& source, const Color4& color, BlendMode blend
	) override;
	void drawRect(const Rect& rect, const Color4& color, BlendMode blend) override;

	const Statistics& statistics() const override { return m_statistics; }
	void resetStatistics() override { m_statistics = Statistics(); }

	std::string backendName() const override;

private:
	struct MeshShader;
	struct ShadowShader;
	struct SkyShader;
	struct SpriteShader;
	struct StencilShader;

	struct PostShader
	{
		GLuint program = 0;
		GLint scene = -1;
		GLint depth = -1;
		GLint texelSize = -1;
		GLint blurAmount = -1;
		GLint toneMapEnabled = -1;
		GLint blurEnabled = -1;
		GLuint quadBuffer = 0;
	};

	// One shadow-casting local light's maps. Perspective slots (spot /
	// surface) mirror the sun atlas layout at a single cascade; point slots
	// use cube maps whose red channel stores distance / range (there is no
	// portable cube depth-compare sampler in GLSL 1.20).
	struct LocalShadowMap
	{
		// Perspective slot.
		unsigned int framebuffer = 0;
		unsigned int texture = 0;
		unsigned int colorTexture = 0;
		unsigned int tintDepthTexture = 0;
		unsigned int tintDepthFramebuffer = 0;
		// Point (cube) slot.
		unsigned int cubeDepthTexture = 0;
		unsigned int cubeColorTexture = 0;
		unsigned int cubeTintDepthTexture = 0;
		unsigned int cubeDepthFramebuffer = 0;
		unsigned int cubeColorFramebuffer = 0;
		unsigned int cubeTintDepthFramebuffer = 0;
		unsigned int cubeDepthRenderbuffer = 0;
		unsigned int cubeColorRenderbuffer = 0;
		unsigned int cubeTintDepthRenderbuffer = 0;
		int size = 0;
		bool cube = false;
	};

	struct ShadowMap
	{
		unsigned int framebuffer = 0;
		unsigned int texture = 0;
		// RGBA transmittance of the nearest translucent caster per texel;
		// white where no tinted caster covers the texel.
		unsigned int colorTexture = 0;
		// Nearest translucent caster depth per texel. Receivers ignore the
		// colour tint when this is behind them, so panes behind a surface do
		// not leak colour onto it.
		unsigned int tintDepthTexture = 0;
		unsigned int tintDepthFramebuffer = 0;
		int size = 0;
		int columns = 1;
		int rows = 1;
		int cascadeCount = 1;
	};

	struct PendingSprite
	{
		TextureRef texture;
		Rect destination;
		Rect source;
		Color4 color;
		BlendMode blend;
	};

	struct PendingMesh
	{
		MeshRef mesh;
		Material material;
		Mat4 transform;
		bool lines = false;
		bool shadowOnly = false;
		// Transient adornment geometry (drawTriangles/drawLines): kept on the
		// CPU and streamed into one reusable buffer pair at draw time.
		bool transient = false;
		std::vector<Vertex> cpuVertices;
		std::vector<std::uint32_t> cpuIndices;
		float sortDistanceSq = 0.0f;
		bool sortDistanceProvided = false;
	};

	struct ShadowCaster
	{
		const PendingMesh* mesh = nullptr;
		GLMesh* glMesh = nullptr;
		// a > 0 marks a translucent caster; rgb is its light transmittance.
		Color4 shadowColor;
		// Precomputed once so sorting and run grouping never repack colours.
		std::uint32_t tintKey = 0;
		bool colored() const { return shadowColor.a > 0.0f; }
		float minX = 0.0f, maxX = 0.0f;
		float minY = 0.0f, maxY = 0.0f;
		float minZ = 0.0f, maxZ = 0.0f;
	};

	// Stencil casters sorted once by tintKey (0 = opaque grey group), so each
	// tint group builds its volume from one contiguous range.
	struct StencilCaster
	{
		const PendingMesh* mesh = nullptr;
		std::uint32_t tintKey = 0;
	};

	void createShaders();
	void ensurePostShader();
	void destroyPostShader();
	void renderPostEffects();
	void destroyShaders();
	bool createShadows();
	void destroyShadows();
	void drawSky();
	void drawCelestials();
	void ensureCelestialMeshes();
	void renderShadowPass();
	void renderLocalShadowPass();
	bool createLocalShadowMap(int slot, bool cube, int size);
	void destroyLocalShadowMap(int slot);
	void renderStencilShadows();
	// Builds the extruded volume for casters [begin,end); directional lights
	// extrude along -direction (toward-light vector), point lights radially
	// away from lightPosition out to range (finite, with a closing far cap).
	void buildStencilShadowVolume(
		std::size_t begin,
		std::size_t end,
		const std::vector<StencilCaster>& casters,
		bool directional,
		const Vec3& direction,
		const Vec3& lightPosition,
		float range,
		float extrusion
	);
	void countStencilVolume(const std::vector<Vec3>& volume, bool twoSided);
	// Adds ambient back after stencil modulation, over the opaque draws only.
	void renderStencilAmbient(std::vector<PendingMesh>::iterator opaqueEnd);
	void renderStencilLocalLights();
	void uploadFrameUniforms();
	void uploadLocalLightUniforms(int onlyIndex);

	void createSceneFramebuffer();
	void destroySceneFramebuffer();
	void setDrawBuffer(unsigned int mode);
	void setReadBuffer(unsigned int mode);
	void clearDepth(float value);

	MeshRef createMeshInternal(const MeshData& data, bool persistent);

	// Cached GL state. Every setter is a no-op when the requested state is
	// already current; invalidate after any direct glBind*/glUseProgram call.
	enum class AttribLayout
	{
		Mesh,
		Shadow,
		Sky,
		Sprite,
		Position,
		Post,
	};
	void invalidateStateCache();
	void useProgramCached(unsigned int program);
	void bindTextureCached(int unit, unsigned int target, unsigned int id);
	void setArrayBuffer(unsigned int buffer);
	void setElementBuffer(unsigned int buffer);
	void setupAttribs(AttribLayout layout, unsigned int vertexBuffer);
	void setDepthTest(bool enabled);
	void setDepthWrite(bool enabled);
	void setCullEnabled(bool enabled);
	void setPolygonOffset(float factor, float units);
	void applyBlendMode(BlendMode blend);
	void drawIndexed(
		unsigned int vertexBuffer,
		unsigned int indexBuffer,
		unsigned int indexCount,
		unsigned int indexType,
		const Mat4& transform,
		const Material& material,
		bool useVertexColor,
		bool lines
	);
	void flushSprites();
	void flushSpriteBatch(const TextureRef& texture, BlendMode blend, const std::vector<Vertex>& vertices);

	GLContext m_context;
	RendererBackend m_backend = RendererBackend::OpenGL;
	ShaderDialect m_dialect = ShaderDialect::Desktop;
	bool m_offscreen = false;
	bool m_initialised = false;

	std::unique_ptr<MeshShader> m_meshShader;
	std::unique_ptr<ShadowShader> m_shadowShader;
	std::unique_ptr<SkyShader> m_skyShader;
	std::unique_ptr<SpriteShader> m_spriteShader;
	std::unique_ptr<StencilShader> m_stencilShader;

	std::unique_ptr<PostShader> m_postShader;
	bool m_toneMapping = false;
	bool m_depthBlur = false;
	bool m_uintIndices = true;

	std::vector<std::uint16_t> m_streamIndices16;

	bool m_sceneDepthBufferIsStencil = false;
	int m_stencilBits = 0;
	bool m_stencilWarningShown = false;

	unsigned int m_skyBox = 0;
	TextureRef m_skyBoxTexture;
	TextureRef m_sunTexture;
	TextureRef m_moonTexture;
	TextureRef m_sunRaysTexture;
	MeshRef m_billboardMesh;
	MeshRef m_starsMesh;
	TextureRef m_whiteTextureRef;
	TextureRef m_whiteCubeTextureRef;

	std::vector<std::shared_ptr<GLMesh>> m_meshes;
	std::vector<std::shared_ptr<GLTexture>> m_textures;

	Camera m_camera;
	Light m_light;
	Mat4 m_viewProjection;
	Mat4 m_skyViewProjection;
	std::array<Mat4, 4> m_cascadeViewProjections;
	std::array<float, 4> m_cascadeSplits = {0.0f, 0.0f, 0.0f, 0.0f};
	int m_activeCascadeCount = 1;
	int m_maxHardwareLights = 8;
	ShadowMap m_shadowMap;
	bool m_shadowsActive = false;

	// Local (point/spot/surface) shadow slots for the current frame. Slot
	// types: 0 none, 1 perspective, 2 cube. Slots beyond the cap stay
	// unshadowed in the mesh shader (mode 0).
	std::array<LocalShadowMap, kMaxLocalShadowLights> m_localShadowMaps;
	std::array<Mat4, kMaxLocalShadowLights> m_localShadowViewProjections;
	std::array<int, kMaxLocalLights> m_localLightShadowSlots = {-1, -1, -1, -1, -1, -1, -1, -1};
	std::array<int, kMaxLocalShadowLights> m_localShadowSlotTypes = {0, 0, 0, 0};
	bool m_localShadowsRendered = false;
	bool m_localStencilDeferred = false;
	// 0 = full lighting, 1 = direct-only main pass, 2 = ambient-only pass.
	int m_lightPassMode = 0;

	// Recorded by begin2D; flushSprites builds its ortho from this size
	// (device-independent pixels) rather than the context size.
	int m_2dWidth = 0;
	int m_2dHeight = 0;
	// Frames to wait before retrying a failed shadow atlas creation.
	int m_shadowRetryCountdown = 0;
	// Readback staging FBO for readPixels scaling (see readPixels).
	unsigned int m_readbackFramebuffer = 0;
	unsigned int m_readbackTexture = 0;
	int m_readbackWidth = 0;
	int m_readbackHeight = 0;

	std::vector<PendingSprite> m_pendingSprites;
	std::vector<PendingMesh> m_pendingMeshes;
	bool m_inFrame = false;

	// Scratch buffers reused every frame (cleared, never shrunk).
	std::vector<ShadowCaster> m_shadowCasters;
	std::vector<Mat4> m_shadowInstanceModels;
	std::vector<Vec3> m_shadowWorldPositions;
	std::vector<unsigned char> m_shadowFacing;
	std::vector<Vec3> m_stencilVolumeVertices;
	std::vector<StencilCaster> m_stencilCasters;
	std::vector<Color4> m_stencilShadowGroups;
	std::vector<std::uint32_t> m_stencilShadowGroupKeys;
	std::vector<Vertex> m_spriteVertices;

	// Streaming buffers for transient adornment geometry.
	unsigned int m_streamVertexBuffer = 0;
	unsigned int m_streamIndexBuffer = 0;

	// Viewport set by beginFrame; restored by the shadow pass instead of
	// querying GL_VIEWPORT.
	int m_viewportWidth = 0;
	int m_viewportHeight = 0;

	// Internal scene resolution, capped so fragment-heavy passes fit the
	// frame budget on integrated GPUs; the window framebuffer still gets
	// the full window size and 2D draws at native resolution. 0 = no FBO.
	unsigned int m_sceneFramebuffer = 0;
	unsigned int m_sceneColorTexture = 0;
	unsigned int m_sceneDepthTexture = 0;
	unsigned int m_sceneDepthStencilBuffer = 0;
	// Whether the current render target (scaled FBO or default framebuffer)
	// actually has a stencil buffer. Stencil shadows must not run otherwise:
	// with no stencil attachment the counting pass silently does nothing.
	bool m_sceneHasStencil = false;
	int m_renderWidth = 0;
	int m_renderHeight = 0;
	int m_shadowFilterApplied = -1;

	// Cached GL state (see invalidateStateCache).
	unsigned int m_currentProgram = 0;
	// 32 units: base/sun/env (0-4), perspective local slots (5-16), cube
	// local slots (17-28); see uploadFrameUniforms.
	std::array<unsigned int, 32> m_boundTextureIds;
	std::array<unsigned int, 32> m_boundTextureTargets = {};
	int m_activeTextureUnit = -1;
	unsigned int m_boundArrayBuffer = ~0u;
	unsigned int m_boundElementBuffer = ~0u;
	AttribLayout m_attribLayout = AttribLayout::Mesh;
	unsigned int m_attribBuffer = 0;
	bool m_attribStateValid = false;
	bool m_depthTest = false;
	bool m_depthTestValid = false;
	bool m_depthWrite = false;
	bool m_depthWriteValid = false;
	bool m_cullEnabled = false;
	bool m_cullValid = false;
	float m_polygonOffsetFactor = 0.0f;
	float m_polygonOffsetUnits = 0.0f;
	bool m_polygonOffsetValid = false;
	BlendMode m_blendMode = BlendMode::None;
	bool m_blendValid = false;

	Statistics m_statistics;
};

/** Creates a GL/GLES renderer for the given backend; attach() is left to the caller. */
Renderer* createGLRenderer(RendererBackend backend);

/** Creates an offscreen GL/GLES renderer with an EGL pbuffer/surfaceless context. */
Renderer* createGLOffscreenRenderer(int width, int height, RendererBackend backend);

} // namespace RBX::Graphics

#endif // RBXGRAPHICS_GLRENDERER_H
