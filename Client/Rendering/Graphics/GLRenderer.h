#ifndef RBXGRAPHICS_GLRENDERER_H
#define RBXGRAPHICS_GLRENDERER_H

#include "GLContext.h"
#include "rbxgraphics/Renderer.h"

#include <array>
#include <memory>
#include <vector>

namespace RBX::Graphics {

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
	GLRenderer();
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

	MeshRef createMesh(const MeshData& data) override;
	TextureRef createTexture(const TextureDesc& desc) override;
	TextureRef createTextureCube(const TextureDesc faces[6]) override;
	TextureRef loadTexture(const std::string& filename, bool repeat, bool mipmaps) override;

	void drawMesh(
		const MeshRef& mesh, const Material& material, const Mat4& transform, bool shadowOnly
	) override;
	void drawTriangles(
		const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices, const Mat4& transform,
		const Color4& color, BlendMode blend
	) override;
	void drawLines(
		const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices, const Mat4& transform
	) override;

	void setSkyBox(const TextureRef& cubeMap) override;
	void clearSkyBox() override;
	void setCelestialTextures(const TextureRef& sun, const TextureRef& moon, const TextureRef& sunRays) override;

	void begin2D(int width, int height) override;
	void end2D() override;
	void drawSprite(
		const TextureRef& texture, const Rect& destination, const Rect& source, const Color4& color,
		BlendMode blend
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

	struct ShadowMap
	{
		unsigned int framebuffer = 0;
		unsigned int texture = 0;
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
	};

	struct ShadowCaster
	{
		const PendingMesh* mesh = nullptr;
		GLMesh* glMesh = nullptr;
		float minX = 0.0f, maxX = 0.0f;
		float minY = 0.0f, maxY = 0.0f;
		float minZ = 0.0f, maxZ = 0.0f;
	};

	void createShaders();
	void destroyShaders();
	bool createShadows();
	void destroyShadows();
	void drawSky();
	void drawCelestials();
	void ensureCelestialMeshes();
	void renderShadowPass();
	void renderStencilShadows();
	void uploadFrameUniforms();
	void createSceneFramebuffer();
	void destroySceneFramebuffer();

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
		unsigned int vertexBuffer, unsigned int indexBuffer, unsigned int indexCount, const Mat4& transform,
		const Material& material, bool useVertexColor, bool lines
	);
	void flushSprites();
	void flushSpriteBatch(
		const TextureRef& texture, BlendMode blend, const std::vector<Vertex>& vertices,
		const std::vector<std::uint32_t>& indices
	);

	GLContext m_context;
	bool m_initialised = false;

	std::unique_ptr<MeshShader> m_meshShader;
	std::unique_ptr<ShadowShader> m_shadowShader;
	std::unique_ptr<SkyShader> m_skyShader;
	std::unique_ptr<SpriteShader> m_spriteShader;
	std::unique_ptr<StencilShader> m_stencilShader;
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

	std::vector<std::shared_ptr<GLMesh>> m_meshes;
	std::vector<std::shared_ptr<GLTexture>> m_textures;

	Camera m_camera;
	Light m_light;
	Mat4 m_viewProjection;
	Mat4 m_skyViewProjection;
	std::array<Mat4, 4> m_cascadeViewProjections;
	std::array<float, 4> m_cascadeSplits = {0.0f, 0.0f, 0.0f, 0.0f};
	int m_activeCascadeCount = 1;
	ShadowMap m_shadowMap;
	bool m_shadowsActive = false;

	std::vector<PendingSprite> m_pendingSprites;
	std::vector<PendingMesh> m_pendingMeshes;
	bool m_inFrame = false;

	// Scratch buffers reused every frame (cleared, never shrunk).
	std::vector<ShadowCaster> m_shadowCasters;
	std::vector<Mat4> m_shadowInstanceModels;
	std::vector<Vec3> m_shadowWorldPositions;
	std::vector<unsigned char> m_shadowFacing;
	std::vector<Vec3> m_stencilVolumeVertices;
	std::vector<Vertex> m_spriteVertices;
	std::vector<std::uint32_t> m_spriteIndices;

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
	int m_renderWidth = 0;
	int m_renderHeight = 0;
	int m_shadowFilterApplied = -1;

	// Cached GL state (see invalidateStateCache).
	unsigned int m_currentProgram = 0;
	std::array<unsigned int, 3> m_boundTextureIds = {~0u, ~0u, ~0u};
	std::array<unsigned int, 3> m_boundTextureTargets = {0, 0, 0};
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

} // namespace RBX::Graphics

#endif // RBXGRAPHICS_GLRENDERER_H
