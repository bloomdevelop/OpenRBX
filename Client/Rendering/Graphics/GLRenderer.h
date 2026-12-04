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

class GLRenderer : public Renderer
{
public:
	GLRenderer();
	~GLRenderer() override;

	bool attach(void* nativeParent, int width, int height) override;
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
	};

	void createShaders();
	void destroyShaders();
	bool createShadows();
	void destroyShadows();
	void drawSky();
	void renderShadowPass();

	MeshRef createMeshInternal(const MeshData& data, bool persistent);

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

	unsigned int m_skyBox = 0;
	TextureRef m_skyBoxTexture;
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

	Statistics m_statistics;
};

} // namespace RBX::Graphics

#endif // RBXGRAPHICS_GLRENDERER_H
