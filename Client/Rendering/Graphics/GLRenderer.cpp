#include "GLRenderer.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "GLFunctions.h"

#include "util/standardout.h"

#include <G3D/GImage.h>

#include <GL/glu.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace RBX::Graphics {

namespace {

const char* meshVertexShader = R"(#version 120
attribute vec3 a_position;
attribute vec3 a_normal;
attribute vec2 a_uv;
attribute vec4 a_color;

uniform mat4 u_model;
uniform mat4 u_viewProjection;

varying vec3 v_worldNormal;
varying vec3 v_worldPosition;
varying vec2 v_uv;
varying vec4 v_color;

void main()
{
	vec4 world = u_model * vec4(a_position, 1.0);
	v_worldPosition = world.xyz;
	v_worldNormal = normalize(mat3(u_model) * a_normal);
	v_uv = a_uv;
	v_color = a_color;
	gl_Position = u_viewProjection * world;
}
)";

const char* meshFragmentShader = R"(#version 120
uniform sampler2D u_texture;
uniform bool u_hasTexture;
uniform bool u_unlit;
uniform bool u_useVertexColor;
uniform bool u_alphaTest;
uniform vec4 u_color;
uniform vec3 u_ambientTop;
uniform vec3 u_ambientBottom;
uniform vec3 u_sunDirection;
uniform vec3 u_sunColor;
uniform sampler2DShadow u_shadowMap;
uniform bool u_shadowsEnabled;
uniform float u_shadowBias;
uniform float u_shadowSlopeBias;
uniform float u_shadowNormalBias;
uniform vec2 u_shadowTexelSize;
uniform int u_shadowPcf;

// Cascades share one atlas texture; each gets a matrix and a quadrant offset.
uniform mat4 u_cascadeViewProjection[4];
uniform vec4 u_cascadeOffsetX;
uniform vec4 u_cascadeOffsetY;
uniform vec4 u_cascadeSplits;  // xyz: split distances, w: far distance
uniform vec2 u_cascadeUvScale; // 1/columns, 1/rows of the atlas
uniform int u_cascadeCount;
uniform vec3 u_cameraPosition;

varying vec3 v_worldNormal;
varying vec3 v_worldPosition;
varying vec2 v_uv;
varying vec4 v_color;

float sampleOneCascade(mat4 lightVP, vec2 origin, vec3 world, float bias)
{
	vec4 clip = lightVP * vec4(world, 1.0);
	vec3 coord = clip.xyz / clip.w;
	coord = coord * 0.5 + 0.5;
	if (coord.x < 0.0 || coord.x > 1.0 || coord.y < 0.0 || coord.y > 1.0 || coord.z > 1.0) {
		return 1.0;
	}

	vec2 uv = coord.xy * u_cascadeUvScale + origin * u_cascadeUvScale;
	vec2 lower = origin * u_cascadeUvScale + u_shadowTexelSize;
	vec2 upper = (origin + vec2(1.0)) * u_cascadeUvScale - u_shadowTexelSize;
	uv = clamp(uv, lower, upper);
	float compare = coord.z - bias;
	if (u_shadowPcf <= 1) {
		// Linear compare filtering averages four neighbouring comparisons in hardware.
		return shadow2D(u_shadowMap, vec3(uv, compare)).r;
	}

	int radius = u_shadowPcf >= 3 ? 2 : 1;
	float total = 0.0;
	for (int y = -2; y <= 2; ++y) {
		if (y < -radius || y > radius) {
			continue;
		}
		for (int x = -2; x <= 2; ++x) {
			if (x < -radius || x > radius) {
				continue;
			}
			vec2 offset = vec2(float(x), float(y)) * u_shadowTexelSize;
			total += shadow2D(u_shadowMap, vec3(uv + offset, compare)).r;
		}
	}
	return total / float((2 * radius + 1) * (2 * radius + 1));
}

float sampleCascade(int index, vec3 world, float bias)
{
	if (index == 0) {
		return sampleOneCascade(u_cascadeViewProjection[0], vec2(u_cascadeOffsetX.x, u_cascadeOffsetY.x), world, bias);
	}
	if (index == 1) {
		return sampleOneCascade(u_cascadeViewProjection[1], vec2(u_cascadeOffsetX.y, u_cascadeOffsetY.y), world, bias);
	}
	if (index == 2) {
		return sampleOneCascade(u_cascadeViewProjection[2], vec2(u_cascadeOffsetX.z, u_cascadeOffsetY.z), world, bias);
	}
	return sampleOneCascade(u_cascadeViewProjection[3], vec2(u_cascadeOffsetX.w, u_cascadeOffsetY.w), world, bias);
}

float splitFor(int index)
{
	if (index == 0) { return u_cascadeSplits.x; }
	if (index == 1) { return u_cascadeSplits.y; }
	if (index == 2) { return u_cascadeSplits.z; }
	return u_cascadeSplits.w;
}
void main()
{
	vec4 base = u_color;
	if (u_useVertexColor) {
		base *= v_color;
	}
	if (u_hasTexture) {
		base *= texture2D(u_texture, v_uv);
	}
	if (u_alphaTest && base.a < (1.0 / 255.0)) {
		discard;
	}

	if (u_unlit) {
		gl_FragColor = base;
	}
	else {
		vec3 normal = normalize(v_worldNormal);
		float hemisphere = normal.y * 0.5 + 0.5;
		vec3 ambient = mix(u_ambientBottom, u_ambientTop, hemisphere);
		float sun = max(dot(normal, normalize(u_sunDirection)), 0.0);
		float shadow = 1.0;
		if (u_shadowsEnabled) {
			float bias = u_shadowBias;
			if (u_shadowSlopeBias > 0.0) {
				float slope = 1.0 - clamp(dot(normal, normalize(u_sunDirection)), 0.0, 1.0);
				bias += u_shadowSlopeBias * slope;
			}
			vec3 shadowWorld = v_worldPosition + normal * u_shadowNormalBias;
			float viewDistance = length(v_worldPosition - u_cameraPosition);
			int cascade = 0;
			if (viewDistance > u_cascadeSplits.x) { cascade = 1; }
			if (viewDistance > u_cascadeSplits.y) { cascade = 2; }
			if (viewDistance > u_cascadeSplits.z) { cascade = 3; }
			if (cascade >= u_cascadeCount) { cascade = u_cascadeCount - 1; }

			shadow = sampleCascade(cascade, shadowWorld, bias);
			float split = splitFor(cascade);
			float band = max(1.0, 0.05 * split);
			if (cascade < u_cascadeCount - 1 && viewDistance > split - band) {
				// Blend across the split so the change in texel density is not visible.
				float t = clamp((viewDistance - (split - band)) / (2.0 * band), 0.0, 1.0);
				shadow = mix(shadow, sampleCascade(cascade + 1, shadowWorld, bias), t);
			}
			else if (cascade > 0) {
				float lowerSplit = splitFor(cascade - 1);
				float lowerBand = max(1.0, 0.05 * lowerSplit);
				if (viewDistance < lowerSplit + lowerBand) {
					float t = clamp((viewDistance - (lowerSplit - lowerBand)) / (2.0 * lowerBand), 0.0, 1.0);
					shadow = mix(sampleCascade(cascade - 1, shadowWorld, bias), shadow, t);
				}
			}		}
		gl_FragColor = vec4(base.rgb * (ambient + u_sunColor * sun * shadow), base.a);
	}
}
)";

const char* shadowVertexShader = R"(#version 120
attribute vec3 a_position;

uniform mat4 u_model;
uniform mat4 u_lightViewProjection;

void main()
{
	gl_Position = u_lightViewProjection * u_model * vec4(a_position, 1.0);
}
)";

// Depth-only: there is no colour attachment on the shadow framebuffer.
const char* shadowFragmentShader = R"(#version 120
void main()
{
}
)";

const char* skyVertexShader = R"(#version 120
attribute vec3 a_position;

uniform mat4 u_viewProjection;
uniform vec3 u_cameraPosition;
uniform float u_scale;

varying vec3 v_direction;

void main()
{
	v_direction = a_position;
	gl_Position = u_viewProjection * vec4(a_position * u_scale + u_cameraPosition, 1.0);
}
)";

const char* skyFragmentShader = R"(#version 120
uniform samplerCube u_sky;

varying vec3 v_direction;

void main()
{
	gl_FragColor = textureCube(u_sky, normalize(v_direction));
}
)";

const char* spriteVertexShader = R"(#version 120
attribute vec2 a_position;
attribute vec2 a_uv;
attribute vec4 a_color;

uniform mat4 u_projection;

varying vec2 v_uv;
varying vec4 v_color;

void main()
{
	v_uv = a_uv;
	v_color = a_color;
	gl_Position = u_projection * vec4(a_position, 0.0, 1.0);
}
)";

const char* spriteFragmentShader = R"(#version 120
uniform sampler2D u_texture;

varying vec2 v_uv;
varying vec4 v_color;

void main()
{
	gl_FragColor = texture2D(u_texture, v_uv) * v_color;
}
)";

GLuint compileShader(GLenum type, const char* source, std::string& error)
{
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &source, nullptr);
	glCompileShader(shader);

	GLint result = GL_FALSE;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &result);
	if (result == GL_FALSE) {
		GLint length = 0;
		glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &length);
		std::vector<char> log(std::max(length, 1));
		glGetShaderInfoLog(shader, static_cast<GLsizei>(log.size()), nullptr, log.data());
		error = log.data();
		glDeleteShader(shader);
		return 0;
	}
	return shader;
}

GLuint linkProgram(
	const char* vertexSource, const char* fragmentSource, const char* const attributeNames[], int attributeCount,
	std::string& error
)
{
	GLuint vertexShader = compileShader(GL_VERTEX_SHADER, vertexSource, error);
	if (!vertexShader) {
		return 0;
	}
	GLuint fragmentShader = compileShader(GL_FRAGMENT_SHADER, fragmentSource, error);
	if (!fragmentShader) {
		glDeleteShader(vertexShader);
		return 0;
	}

	GLuint program = glCreateProgram();
	glAttachShader(program, vertexShader);
	glAttachShader(program, fragmentShader);
	for (int i = 0; i < attributeCount; ++i) {
		glBindAttribLocation(program, i, attributeNames[i]);
	}
	glLinkProgram(program);

	GLint result = GL_FALSE;
	glGetProgramiv(program, GL_LINK_STATUS, &result);
	if (result == GL_FALSE) {
		GLint length = 0;
		glGetProgramiv(program, GL_INFO_LOG_LENGTH, &length);
		std::vector<char> log(std::max(length, 1));
		glGetProgramInfoLog(program, static_cast<GLsizei>(log.size()), nullptr, log.data());
		error = log.data();
		glDeleteProgram(program);
		program = 0;
	}

	glDeleteShader(vertexShader);
	glDeleteShader(fragmentShader);
	return program;
}

GLint uniform(GLuint program, const char* name)
{
	return glGetUniformLocation(program, name);
}

bool validTextureSize(const TextureDesc& desc)
{
	constexpr int maxDimension = 16384;
	constexpr std::size_t maxPixels = 1u << 26;
	return desc.width > 0 && desc.height > 0 && desc.width <= maxDimension && desc.height <= maxDimension
		&& static_cast<std::size_t>(desc.width) * static_cast<std::size_t>(desc.height) <= maxPixels;
}

std::vector<unsigned char> convertToRGBA(const TextureDesc& desc)
{
	const std::size_t pixelCount = static_cast<std::size_t>(desc.width) * static_cast<std::size_t>(desc.height);
	std::vector<unsigned char> result(pixelCount * 4, 255);

	if (!desc.pixels) {
		return result;
	}

	const unsigned char* source = static_cast<const unsigned char*>(desc.pixels);
	switch (desc.format) {
	case TextureFormat::RGBA8:
		std::memcpy(result.data(), source, pixelCount * 4);
		break;
	case TextureFormat::RGB8:
		for (std::size_t i = 0; i < pixelCount; ++i) {
			result[i * 4 + 0] = source[i * 3 + 0];
			result[i * 4 + 1] = source[i * 3 + 1];
			result[i * 4 + 2] = source[i * 3 + 2];
			result[i * 4 + 3] = 255;
		}
		break;
	case TextureFormat::Alpha8:
		for (std::size_t i = 0; i < pixelCount; ++i) {
			result[i * 4 + 0] = 255;
			result[i * 4 + 1] = 255;
			result[i * 4 + 2] = 255;
			result[i * 4 + 3] = source[i];
		}
		break;
	}
	return result;
}

// FBO entry points are optional: the shared loader would fail context creation
// on drivers without them, so shadows degrade gracefully instead.
GL::PFNGLGENFRAMEBUFFERSPROC shadowGenFramebuffers = nullptr;
GL::PFNGLDELETEFRAMEBUFFERSPROC shadowDeleteFramebuffers = nullptr;
GL::PFNGLBINDFRAMEBUFFERPROC shadowBindFramebuffer = nullptr;
GL::PFNGLFRAMEBUFFERTEXTURE2DPROC shadowFramebufferTexture2D = nullptr;
GL::PFNGLCHECKFRAMEBUFFERSTATUSPROC shadowCheckFramebufferStatus = nullptr;

bool loadShadowFunctions()
{
	if (shadowGenFramebuffers) {
		return true;
	}
	void* (*getProcAddress)(const char*) = GL::platformGetProcAddress();
	if (!getProcAddress) {
		return false;
	}
	shadowGenFramebuffers = reinterpret_cast<GL::PFNGLGENFRAMEBUFFERSPROC>(getProcAddress("glGenFramebuffers"));
	shadowDeleteFramebuffers = reinterpret_cast<GL::PFNGLDELETEFRAMEBUFFERSPROC>(getProcAddress("glDeleteFramebuffers"));
	shadowBindFramebuffer = reinterpret_cast<GL::PFNGLBINDFRAMEBUFFERPROC>(getProcAddress("glBindFramebuffer"));
	shadowFramebufferTexture2D = reinterpret_cast<GL::PFNGLFRAMEBUFFERTEXTURE2DPROC>(getProcAddress("glFramebufferTexture2D"));
	shadowCheckFramebufferStatus = reinterpret_cast<GL::PFNGLCHECKFRAMEBUFFERSTATUSPROC>(getProcAddress("glCheckFramebufferStatus"));
	return shadowGenFramebuffers && shadowDeleteFramebuffers && shadowBindFramebuffer
		&& shadowFramebufferTexture2D && shadowCheckFramebufferStatus;
}

void computeBounds(const MeshData& data, AABox& box)
{
	if (data.hasBounds) {
		box = data.bounds;
		return;
	}

	Vec3 minimum(1e30f, 1e30f, 1e30f);
	Vec3 maximum(-1e30f, -1e30f, -1e30f);
	for (const Vertex& vertex : data.vertices) {
		minimum = min(minimum, Vec3(vertex.x, vertex.y, vertex.z));
		maximum = max(maximum, Vec3(vertex.x, vertex.y, vertex.z));
	}
	box = AABox(minimum, maximum);
}

Vec3 transformPoint(const Mat4& matrix, const Vec3& point)
{
	const float* m = matrix.m;
	Vec3 result(
		m[0] * point.x + m[4] * point.y + m[8] * point.z + m[12],
		m[1] * point.x + m[5] * point.y + m[9] * point.z + m[13],
		m[2] * point.x + m[6] * point.y + m[10] * point.z + m[14]
	);
	float w = m[3] * point.x + m[7] * point.y + m[11] * point.z + m[15];
	return std::abs(w) > 0.0001f ? result / w : result;
}

AABox transformBounds(const Mat4& matrix, const AABox& box)
{
	Vec3 minimum(1e30f, 1e30f, 1e30f);
	Vec3 maximum(-1e30f, -1e30f, -1e30f);
	for (int i = 0; i < 8; ++i) {
		Vec3 corner(
			(i & 1) ? box.maximum.x : box.minimum.x,
			(i & 2) ? box.maximum.y : box.minimum.y,
			(i & 4) ? box.maximum.z : box.minimum.z
		);
		Vec3 transformed = transformPoint(matrix, corner);
		minimum = min(minimum, transformed);
		maximum = max(maximum, transformed);
	}
	return AABox(minimum, maximum);
}

} // namespace

class GLTexture : public Texture
{
public:
	GLTexture() = default;
	~GLTexture() override
	{
		if (id) {
			glDeleteTextures(1, &id);
		}
	}

	int width() const override { return m_width; }
	int height() const override { return m_height; }
	bool hasAlpha() const override { return m_hasAlpha; }

	GLuint id = 0;
	unsigned int target = GL_TEXTURE_2D;
	int m_width = 0;
	int m_height = 0;
	bool m_hasAlpha = false;
};

class GLMesh : public Mesh
{
public:
	GLMesh() = default;
	~GLMesh() override
	{
		if (vertexBuffer) {
			glDeleteBuffers(1, &vertexBuffer);
		}
		if (indexBuffer) {
			glDeleteBuffers(1, &indexBuffer);
		}
	}

	const AABox& bounds() const override { return m_bounds; }
	std::size_t triangleCount() const override { return static_cast<std::size_t>(indexCount / 3); }

	GLuint vertexBuffer = 0;
	GLuint indexBuffer = 0;
	GLsizei indexCount = 0;
	AABox m_bounds;
};

struct GLRenderer::MeshShader
{
	GLuint program = 0;
	GLint model = -1;
	GLint viewProjection = -1;
	GLint color = -1;
	GLint texture = -1;
	GLint hasTexture = -1;
	GLint unlit = -1;
	GLint useVertexColor = -1;
	GLint alphaTest = -1;
	GLint ambientTop = -1;
	GLint ambientBottom = -1;
	GLint sunDirection = -1;
	GLint sunColor = -1;
	GLint cascadeViewProjection = -1;
	GLint cascadeOffsetX = -1;
	GLint cascadeOffsetY = -1;
	GLint cascadeSplits = -1;
	GLint cascadeUvScale = -1;
	GLint cascadeCount = -1;
	GLint cameraPosition = -1;
	GLint shadowMap = -1;
	GLint shadowsEnabled = -1;
	GLint shadowBias = -1;
	GLint shadowSlopeBias = -1;
	GLint shadowNormalBias = -1;
	GLint shadowTexelSize = -1;
	GLint shadowPcf = -1;
};

struct GLRenderer::ShadowShader
{
	GLuint program = 0;
	GLint model = -1;
	GLint lightViewProjection = -1;
};

struct GLRenderer::SkyShader
{
	GLuint program = 0;
	GLint viewProjection = -1;
	GLint cameraPosition = -1;
	GLint scale = -1;
	GLint sky = -1;
	GLuint cubeVertexBuffer = 0;
	GLuint cubeIndexBuffer = 0;
	GLsizei cubeIndexCount = 0;
};

struct GLRenderer::SpriteShader
{
	GLuint program = 0;
	GLint projection = -1;
	GLint texture = -1;
	GLuint vertexBuffer = 0;
};

GLRenderer::GLRenderer() = default;

GLRenderer::~GLRenderer()
{
	shutdown();
}

bool GLRenderer::attach(void* nativeParent, int width, int height)
{
	shutdown();

	std::string error;
	if (!m_context.create(nativeParent, width, height, error)) {
		StandardOut::singleton()->print(MESSAGE_ERROR, "OpenGL renderer: %s", error.c_str());
		return false;
	}

	m_context.makeCurrent();

	createShaders();
	if (!m_meshShader || !m_skyShader || !m_spriteShader || !m_meshShader->program || !m_skyShader->program || !m_spriteShader->program) {
		StandardOut::singleton()->print(MESSAGE_ERROR, "OpenGL renderer: could not create shaders");
		shutdown();
		return false;
	}

	// A 1x1 white texture used for untextured rectangles and lines.
	{
		TextureDesc desc;
		desc.width = 1;
		desc.height = 1;
		desc.format = TextureFormat::RGBA8;
		const unsigned char white[4] = {255, 255, 255, 255};
		desc.pixels = white;
		desc.generateMipmaps = false;
		m_whiteTextureRef = createTexture(desc);
	}

	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glEnable(GL_TEXTURE_2D);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

	m_initialised = true;
	StandardOut::singleton()->print(MESSAGE_INFO, "OpenGL renderer: %s", backendName().c_str());
	return true;
}

void GLRenderer::shutdown()
{
	if (!m_initialised && !m_context.isCurrent()) {
		return;
	}

	m_context.makeCurrent();

	m_pendingSprites.clear();
	m_pendingMeshes.clear();

	m_skyBoxTexture.reset();
	m_skyBox = 0;

	destroyShaders();

	m_whiteTextureRef.reset();
	m_meshes.clear();
	m_textures.clear();

	m_context.destroy();
	m_initialised = false;
}

void GLRenderer::createShaders()
{
	std::string error;

	m_meshShader = std::make_unique<MeshShader>();
	const char* meshAttributes[] = {"a_position", "a_normal", "a_uv", "a_color"};
	m_meshShader->program = linkProgram(meshVertexShader, meshFragmentShader, meshAttributes, 4, error);
	if (!m_meshShader->program) {
		StandardOut::singleton()->print(MESSAGE_ERROR, "OpenGL mesh shader: %s", error.c_str());
		return;
	}
	m_meshShader->model = uniform(m_meshShader->program, "u_model");
	m_meshShader->viewProjection = uniform(m_meshShader->program, "u_viewProjection");
	m_meshShader->color = uniform(m_meshShader->program, "u_color");
	m_meshShader->texture = uniform(m_meshShader->program, "u_texture");
	m_meshShader->hasTexture = uniform(m_meshShader->program, "u_hasTexture");
	m_meshShader->unlit = uniform(m_meshShader->program, "u_unlit");
	m_meshShader->useVertexColor = uniform(m_meshShader->program, "u_useVertexColor");
	m_meshShader->alphaTest = uniform(m_meshShader->program, "u_alphaTest");
	m_meshShader->ambientTop = uniform(m_meshShader->program, "u_ambientTop");
	m_meshShader->ambientBottom = uniform(m_meshShader->program, "u_ambientBottom");
	m_meshShader->sunDirection = uniform(m_meshShader->program, "u_sunDirection");
	m_meshShader->sunColor = uniform(m_meshShader->program, "u_sunColor");
	m_meshShader->cascadeViewProjection = uniform(m_meshShader->program, "u_cascadeViewProjection[0]");
	m_meshShader->cascadeOffsetX = uniform(m_meshShader->program, "u_cascadeOffsetX");
	m_meshShader->cascadeOffsetY = uniform(m_meshShader->program, "u_cascadeOffsetY");
	m_meshShader->cascadeSplits = uniform(m_meshShader->program, "u_cascadeSplits");
	m_meshShader->cascadeUvScale = uniform(m_meshShader->program, "u_cascadeUvScale");
	m_meshShader->cascadeCount = uniform(m_meshShader->program, "u_cascadeCount");
	m_meshShader->cameraPosition = uniform(m_meshShader->program, "u_cameraPosition");
	m_meshShader->shadowMap = uniform(m_meshShader->program, "u_shadowMap");
	m_meshShader->shadowsEnabled = uniform(m_meshShader->program, "u_shadowsEnabled");
	m_meshShader->shadowBias = uniform(m_meshShader->program, "u_shadowBias");
	m_meshShader->shadowSlopeBias = uniform(m_meshShader->program, "u_shadowSlopeBias");
	m_meshShader->shadowNormalBias = uniform(m_meshShader->program, "u_shadowNormalBias");
	m_meshShader->shadowTexelSize = uniform(m_meshShader->program, "u_shadowTexelSize");
	m_meshShader->shadowPcf = uniform(m_meshShader->program, "u_shadowPcf");

	createShadows();

	m_skyShader = std::make_unique<SkyShader>();
	const char* skyAttributes[] = {"a_position"};
	m_skyShader->program = linkProgram(skyVertexShader, skyFragmentShader, skyAttributes, 1, error);
	if (!m_skyShader->program) {
		StandardOut::singleton()->print(MESSAGE_ERROR, "OpenGL sky shader: %s", error.c_str());
		return;
	}
	m_skyShader->viewProjection = uniform(m_skyShader->program, "u_viewProjection");
	m_skyShader->cameraPosition = uniform(m_skyShader->program, "u_cameraPosition");
	m_skyShader->scale = uniform(m_skyShader->program, "u_scale");
	m_skyShader->sky = uniform(m_skyShader->program, "u_sky");

	// Unit cube used by the sky box.
	{
		MeshData cube;
		const float positions[8][3] = {
			{-1, -1, -1}, {1, -1, -1}, {1, 1, -1}, {-1, 1, -1},
			{-1, -1, 1},  {1, -1, 1},  {1, 1, 1},  {-1, 1, 1},
		};
		for (const auto& position : positions) {
			Vertex vertex;
			vertex.x = position[0];
			vertex.y = position[1];
			vertex.z = position[2];
			cube.vertices.push_back(vertex);
		}
		const std::uint32_t indices[36] = {
			0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1,
			3, 2, 6, 3, 6, 7, 1, 5, 6, 1, 6, 2, 0, 3, 7, 0, 7, 4,
		};
		cube.indices.assign(indices, indices + 36);

		glGenBuffers(1, &m_skyShader->cubeVertexBuffer);
		glBindBuffer(GL_ARRAY_BUFFER, m_skyShader->cubeVertexBuffer);
		glBufferData(GL_ARRAY_BUFFER, static_cast<std::ptrdiff_t>(cube.vertices.size() * sizeof(Vertex)), cube.vertices.data(), GL_STATIC_DRAW);
		glGenBuffers(1, &m_skyShader->cubeIndexBuffer);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_skyShader->cubeIndexBuffer);
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<std::ptrdiff_t>(cube.indices.size() * sizeof(std::uint32_t)), cube.indices.data(), GL_STATIC_DRAW);
		m_skyShader->cubeIndexCount = static_cast<GLsizei>(cube.indices.size());
	}

	m_spriteShader = std::make_unique<SpriteShader>();
	const char* spriteAttributes[] = {"a_position", "a_uv", "a_color"};
	m_spriteShader->program = linkProgram(spriteVertexShader, spriteFragmentShader, spriteAttributes, 3, error);
	if (!m_spriteShader->program) {
		StandardOut::singleton()->print(MESSAGE_ERROR, "OpenGL sprite shader: %s", error.c_str());
		return;
	}
	m_spriteShader->projection = uniform(m_spriteShader->program, "u_projection");
	m_spriteShader->texture = uniform(m_spriteShader->program, "u_texture");

	glGenBuffers(1, &m_spriteShader->vertexBuffer);
}

void GLRenderer::destroyShaders()
{
	destroyShadows();

	if (m_meshShader) {
		if (m_meshShader->program) {
			glDeleteProgram(m_meshShader->program);
		}
		m_meshShader.reset();
	}
	if (m_skyShader) {
		if (m_skyShader->program) {
			glDeleteProgram(m_skyShader->program);
		}
		if (m_skyShader->cubeVertexBuffer) {
			glDeleteBuffers(1, &m_skyShader->cubeVertexBuffer);
		}
		if (m_skyShader->cubeIndexBuffer) {
			glDeleteBuffers(1, &m_skyShader->cubeIndexBuffer);
		}
		m_skyShader.reset();
	}
	if (m_spriteShader) {
		if (m_spriteShader->program) {
			glDeleteProgram(m_spriteShader->program);
		}
		if (m_spriteShader->vertexBuffer) {
			glDeleteBuffers(1, &m_spriteShader->vertexBuffer);
		}
		m_spriteShader.reset();
	}
}

bool GLRenderer::createShadows()
{
	if (!loadShadowFunctions()) {
		return false;
	}

	std::string error;
	const char* attributes[] = {"a_position"};
	m_shadowShader = std::make_unique<ShadowShader>();
	m_shadowShader->program = linkProgram(shadowVertexShader, shadowFragmentShader, attributes, 1, error);
	if (!m_shadowShader->program) {
		StandardOut::singleton()->print(MESSAGE_WARNING, "OpenGL shadow shader: %s", error.c_str());
		m_shadowShader.reset();
		return false;
	}
	m_shadowShader->model = uniform(m_shadowShader->program, "u_model");
	m_shadowShader->lightViewProjection = uniform(m_shadowShader->program, "u_lightViewProjection");

	const int size = std::clamp(m_light.shadowMapSize, 256, 4096);
	const int cascadeCount = std::clamp(m_light.shadowCascadeCount, 1, 4);
	const int columns = cascadeCount > 1 ? 2 : 1;
	const int rows = cascadeCount > 2 ? 2 : 1;
	glGenTextures(1, &m_shadowMap.texture);
	glBindTexture(GL_TEXTURE_2D, m_shadowMap.texture);
	glTexImage2D(
		GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, size * columns, size * rows, 0, GL_DEPTH_COMPONENT,
		GL_UNSIGNED_INT, nullptr
	);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);

	shadowGenFramebuffers(1, &m_shadowMap.framebuffer);
	shadowBindFramebuffer(GL_FRAMEBUFFER, m_shadowMap.framebuffer);
	shadowFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, m_shadowMap.texture, 0);
	glDrawBuffer(GL_NONE);
	glReadBuffer(GL_NONE);
	bool complete = shadowCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
	shadowBindFramebuffer(GL_FRAMEBUFFER, 0);
	glBindTexture(GL_TEXTURE_2D, 0);

	if (!complete) {
		StandardOut::singleton()->print(MESSAGE_WARNING, "OpenGL shadows unavailable: incomplete depth framebuffer");
		destroyShadows();
		return false;
	}
	m_shadowMap.size = size;
	m_shadowMap.columns = columns;
	m_shadowMap.rows = rows;
	m_shadowMap.cascadeCount = cascadeCount;
	return true;
}

void GLRenderer::destroyShadows()
{
	if (m_shadowShader) {
		if (m_shadowShader->program) {
			glDeleteProgram(m_shadowShader->program);
		}
		m_shadowShader.reset();
	}
	if (m_shadowMap.texture) {
		glDeleteTextures(1, &m_shadowMap.texture);
		m_shadowMap.texture = 0;
	}
	if (m_shadowMap.framebuffer) {
		shadowDeleteFramebuffers(1, &m_shadowMap.framebuffer);
		m_shadowMap.framebuffer = 0;
	}
	m_shadowMap.size = 0;
	m_shadowMap.columns = 1;
	m_shadowMap.rows = 1;
	m_shadowMap.cascadeCount = 1;
	m_shadowsActive = false;
}

void GLRenderer::resize(int width, int height)
{
	if (!m_initialised) {
		return;
	}
	m_context.makeCurrent();
	m_context.resize(width, height);
}

int GLRenderer::width() const
{
	return m_context.width();
}

int GLRenderer::height() const
{
	return m_context.height();
}

TextureRef GLRenderer::createTexture(const TextureDesc& desc)
{
	if (!m_initialised || !validTextureSize(desc)) {
		return nullptr;
	}
	m_context.makeCurrent();

	std::vector<unsigned char> pixels = convertToRGBA(desc);
	auto texture = std::make_shared<GLTexture>();
	texture->m_width = desc.width;
	texture->m_height = desc.height;
	texture->m_hasAlpha = desc.format == TextureFormat::RGBA8 || desc.format == TextureFormat::Alpha8;
	texture->target = GL_TEXTURE_2D;

	glGenTextures(1, &texture->id);
	glBindTexture(GL_TEXTURE_2D, texture->id);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

	if (desc.generateMipmaps) {
		gluBuild2DMipmaps(GL_TEXTURE_2D, GL_RGBA8, desc.width, desc.height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
	}
	else {
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, desc.width, desc.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, desc.nearest ? GL_NEAREST : GL_LINEAR);
	}
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, desc.nearest ? GL_NEAREST : GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, desc.repeat ? GL_REPEAT : GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, desc.repeat ? GL_REPEAT : GL_CLAMP_TO_EDGE);

	m_textures.push_back(texture);
	return texture;
}

TextureRef GLRenderer::createTextureCube(const TextureDesc faces[6])
{
	if (!m_initialised || !faces) {
		return nullptr;
	}
	for (int face = 0; face < 6; ++face) {
		if (!validTextureSize(faces[face])) {
			return nullptr;
		}
	}
	m_context.makeCurrent();

	auto texture = std::make_shared<GLTexture>();
	texture->m_width = faces[0].width;
	texture->m_height = faces[0].height;
	texture->m_hasAlpha = false;
	texture->target = GL_TEXTURE_CUBE_MAP;

	glGenTextures(1, &texture->id);
	glBindTexture(GL_TEXTURE_CUBE_MAP, texture->id);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);

	static const GLenum targets[6] = {
		GL_TEXTURE_CUBE_MAP_NEGATIVE_Z, // front
		GL_TEXTURE_CUBE_MAP_POSITIVE_Z, // back
		GL_TEXTURE_CUBE_MAP_NEGATIVE_X, // left
		GL_TEXTURE_CUBE_MAP_POSITIVE_X, // right
		GL_TEXTURE_CUBE_MAP_POSITIVE_Y, // up
		GL_TEXTURE_CUBE_MAP_NEGATIVE_Y, // down
	};

	for (int face = 0; face < 6; ++face) {
		std::vector<unsigned char> pixels = convertToRGBA(faces[face]);
		glTexImage2D(
			targets[face], 0, GL_RGBA8, faces[face].width, faces[face].height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
			pixels.data()
		);
	}

	m_textures.push_back(texture);
	return texture;
}

TextureRef GLRenderer::loadTexture(const std::string& filename, bool repeat, bool mipmaps)
{
	if (!m_initialised) {
		return nullptr;
	}

	try {
		G3D::GImage image(filename, G3D::GImage::AUTODETECT);
		TextureDesc desc;
		desc.width = image.width;
		desc.height = image.height;
		desc.format = image.channels == 4 ? TextureFormat::RGBA8 : TextureFormat::RGB8;
		desc.pixels = image.byte();
		desc.generateMipmaps = mipmaps;
		desc.repeat = repeat;
		return createTexture(desc);
	}
	catch (const std::exception& e) {
		StandardOut::singleton()->print(MESSAGE_WARNING, "Could not load texture %s: %s", filename.c_str(), e.what());
		return nullptr;
	}
}

MeshRef GLRenderer::createMesh(const MeshData& data)
{
	return createMeshInternal(data, true);
}

MeshRef GLRenderer::createMeshInternal(const MeshData& data, bool persistent)
{
	if (!m_initialised || data.vertices.empty() || data.indices.empty()) {
		return nullptr;
	}
	m_context.makeCurrent();

	auto mesh = std::make_shared<GLMesh>();
	computeBounds(data, mesh->m_bounds);
	mesh->indexCount = static_cast<GLsizei>(data.indices.size());

	glGenBuffers(1, &mesh->vertexBuffer);
	glBindBuffer(GL_ARRAY_BUFFER, mesh->vertexBuffer);
	glBufferData(
		GL_ARRAY_BUFFER, static_cast<std::ptrdiff_t>(data.vertices.size() * sizeof(Vertex)), data.vertices.data(),
		GL_STATIC_DRAW
	);

	glGenBuffers(1, &mesh->indexBuffer);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mesh->indexBuffer);
	glBufferData(
		GL_ELEMENT_ARRAY_BUFFER, static_cast<std::ptrdiff_t>(data.indices.size() * sizeof(std::uint32_t)),
		data.indices.data(), GL_STATIC_DRAW
	);

	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
	if (persistent) {
		m_meshes.push_back(mesh);
	}
	return mesh;
}

void GLRenderer::beginFrame(const Camera& camera, const Light& light)
{
	if (!m_initialised) {
		return;
	}
	m_context.makeCurrent();
	m_camera = camera;
	m_light = light;
	m_viewProjection = camera.viewProjection();
	m_statistics = Statistics();

	// The sky vertex shader offsets the cube by the camera position, so the
	// full view matrix is correct here: its translation cancels that offset.
	m_skyViewProjection = camera.viewProjection();

	glViewport(0, 0, m_context.width(), m_context.height());
	glClearColor(camera.clearColor.r, camera.clearColor.g, camera.clearColor.b, camera.clearColor.a);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LEQUAL);
	glDepthMask(GL_TRUE);
	glDisable(GL_BLEND);
	glEnable(GL_CULL_FACE);
	glCullFace(GL_BACK);
	glFrontFace(GL_CCW);
	glPolygonOffset(0.0f, 0.0f);

	m_inFrame = true;
	drawSky();
}

void GLRenderer::renderShadowPass()
{
	if (!m_shadowShader || !m_shadowShader->program || !m_shadowMap.framebuffer) {
		return;
	}

	const int desiredSize = std::clamp(m_light.shadowMapSize, 256, 4096);
	const int desiredCascades = std::clamp(m_light.shadowCascadeCount, 1, 4);
	if (m_shadowMap.size != desiredSize || m_shadowMap.cascadeCount != desiredCascades) {
		destroyShadows();
		if (!createShadows()) {
			return;
		}
	}

	// Linear comparison filtering gives hardware 2x2 PCF; 0 keeps a hard edge.
	glBindTexture(GL_TEXTURE_2D, m_shadowMap.texture);
	GLint shadowFilter = m_light.shadowPcfQuality > 0 ? GL_LINEAR : GL_NEAREST;
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, shadowFilter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, shadowFilter);

	Vec3 direction = m_light.direction.normalized();
	if (direction.length() < 0.001f) {
		direction = Vec3(0.0f, -1.0f, 0.0f);
	}
	Vec3 lightUp = std::abs(direction.y) > 0.95f ? Vec3(0.0f, 0.0f, 1.0f) : Vec3(0.0f, 1.0f, 0.0f);
	Vec3 lightRight = cross(lightUp, direction).normalized();
	lightUp = cross(direction, lightRight);

	const float* view = m_camera.view.m;
	Vec3 viewRight(view[0], view[4], view[8]);
	Vec3 viewUp(view[1], view[5], view[9]);
	Vec3 forward(-view[2], -view[6], -view[10]);
	float distance = m_light.shadowDistance;
	if (forward.y < -0.01f) {
		distance = std::clamp(-m_camera.position.y / forward.y * 1.25f, 4.0f, distance);
	}
	distance = std::max(distance, m_camera.nearPlane + 1.0f);

	m_activeCascadeCount = desiredCascades;
	m_cascadeSplits = {distance, distance, distance, distance};
	float nearPlane = std::max(m_camera.nearPlane, 0.1f);
	for (int i = 0; i < desiredCascades - 1; ++i) {
		float u = static_cast<float>(i + 1) / static_cast<float>(desiredCascades);
		float logarithmic = nearPlane * std::pow(distance / nearPlane, u);
		float uniform = nearPlane + (distance - nearPlane) * u;
		m_cascadeSplits[i] = 0.5f * (logarithmic + uniform);
	}

	struct Caster
	{
		const PendingMesh* mesh = nullptr;
		GLMesh* glMesh = nullptr;
		float minX = 0.0f, maxX = 0.0f;
		float minY = 0.0f, maxY = 0.0f;
		float minZ = 0.0f, maxZ = 0.0f;
	};
	std::vector<Caster> casters;
	for (const PendingMesh& pending : m_pendingMeshes) {
		if (pending.lines || !pending.mesh || pending.material.blend != BlendMode::None ||
			!pending.material.depthWrite) {
			continue;
		}
		GLMesh* glMesh = static_cast<GLMesh*>(pending.mesh.get());
		AABox worldBox = transformBounds(pending.transform, glMesh->bounds());
		Caster caster;
		caster.mesh = &pending;
		caster.glMesh = glMesh;
		caster.minX = caster.maxX = 1e30f;
		caster.minY = caster.maxY = 1e30f;
		caster.minZ = caster.maxZ = 1e30f;
		for (int i = 0; i < 8; ++i) {
			Vec3 corner(
				(i & 1) ? worldBox.maximum.x : worldBox.minimum.x,
				(i & 2) ? worldBox.maximum.y : worldBox.minimum.y,
				(i & 4) ? worldBox.maximum.z : worldBox.minimum.z
			);
			Vec3 relative = corner - m_camera.position;
			float x = dot(relative, lightRight);
			float y = dot(relative, lightUp);
			float z = dot(relative, direction);
			caster.minX = std::min(caster.minX, x);
			caster.maxX = std::max(caster.maxX, x);
			caster.minY = std::min(caster.minY, y);
			caster.maxY = std::max(caster.maxY, y);
			caster.minZ = std::min(caster.minZ, z);
			caster.maxZ = std::max(caster.maxZ, z);
		}
		casters.push_back(caster);
	}

	std::array<Mat4, 4> viewProjections;
	std::array<float, 4> boundsMinX, boundsMaxX, boundsMinY, boundsMaxY;
	auto buildCascade = [&](int index, float farDistance) {
		float minX = 0.0f, maxX = 0.0f, minY = 0.0f, maxY = 0.0f;
		float minZ = 0.0f, maxZ = 0.0f, padding = 0.0f;
		Mat4 viewProjection;

		if (!m_light.shadowFrustumFit) {
			// Legacy camera-centred square, kept so the fit can be compared directly.
			float extent = std::clamp(
				farDistance * 1.5f / std::min(m_camera.projection.m[0], m_camera.projection.m[5]), 4.0f,
				m_light.shadowDistance
			);
			Vec3 target = m_camera.position;
			if (m_light.shadowTexelSnap) {
				float texel = 2.0f * extent / static_cast<float>(m_shadowMap.size);
				Vec3 lightSpace(dot(target, lightRight), dot(target, lightUp), dot(target, direction));
				lightSpace.x = std::floor(lightSpace.x / texel) * texel;
				lightSpace.y = std::floor(lightSpace.y / texel) * texel;
				target = lightRight * lightSpace.x + lightUp * lightSpace.y + direction * lightSpace.z;
			}
			Vec3 eye = target + direction * (extent * 2.0f);
			Mat4 lightView = Mat4::lookAt(eye, target, lightUp);
			Mat4 lightProjection = Mat4::ortho(-extent, extent, -extent, extent, 0.1f, extent * 4.0f);
			viewProjection = lightProjection * lightView;
			minX = -extent;
			maxX = extent;
			minY = -extent;
			maxY = extent;
			minZ = -extent;
			maxZ = extent;
		}
		else {
			float invScaleX = 1.0f / std::max(m_camera.projection.m[0], 0.0001f);
			float invScaleY = 1.0f / std::max(m_camera.projection.m[5], 0.0001f);
			minX = minY = minZ = 1e30f;
			maxX = maxY = maxZ = -1e30f;
			auto include = [&](const Vec3& point) {
				Vec3 relative = point - m_camera.position;
				float x = dot(relative, lightRight);
				float y = dot(relative, lightUp);
				float z = dot(relative, direction);
				minX = std::min(minX, x);
				maxX = std::max(maxX, x);
				minY = std::min(minY, y);
				maxY = std::max(maxY, y);
				minZ = std::min(minZ, z);
				maxZ = std::max(maxZ, z);
			};

			for (float slice : {0.5f, farDistance}) {
				Vec3 center = m_camera.position + forward * slice;
				for (int sx = -1; sx <= 1; sx += 2) {
					for (int sy = -1; sy <= 1; sy += 2) {
						include(center + viewRight * (sx * slice * invScaleX) + viewUp * (sy * slice * invScaleY));
					}
				}
			}
			if (maxX - minX < 8.0f) {
				float center = (minX + maxX) * 0.5f;
				minX = center - 4.0f;
				maxX = center + 4.0f;
			}
			if (maxY - minY < 8.0f) {
				float center = (minY + maxY) * 0.5f;
				minY = center - 4.0f;
				maxY = center + 4.0f;
			}
			padding = std::max(2.0f, 0.05f * std::max(maxX - minX, maxY - minY));
			minX -= padding;
			maxX += padding;
			minY -= padding;
			maxY += padding;
			float visibleMinZ = minZ;
			float visibleMaxZ = maxZ;

			// Nearby casters can darken the visible region, so include their depth.
			// Clamp it to the shadow distance: a huge baseplate must not push the
			// light so far that the receivers land on the near plane.
			for (const Caster& caster : casters) {
				if (caster.maxX < minX || caster.minX > maxX || caster.maxY < minY || caster.minY > maxY) {
					continue;
				}
				minZ = std::min(minZ, std::max(caster.minZ, visibleMinZ - m_light.shadowDistance));
				maxZ = std::max(maxZ, std::min(caster.maxZ, visibleMaxZ + m_light.shadowDistance));
			}

			assert(minX <= maxX && minY <= maxY && minZ <= maxZ && std::isfinite(minX) &&
				   std::isfinite(maxX) && std::isfinite(minY) && std::isfinite(maxY));
			if (m_light.shadowTexelSnap) {
				float size = static_cast<float>(m_shadowMap.size);
				float texelX = (maxX - minX) / size;
				float texelY = (maxY - minY) / size;
				// Bounds are relative to the camera; anchor the lattice in world space.
				float offsetX = dot(m_camera.position, lightRight);
				float offsetY = dot(m_camera.position, lightUp);
				minX = std::floor((minX + offsetX) / texelX) * texelX - offsetX;
				minY = std::floor((minY + offsetY) / texelY) * texelY - offsetY;
				maxX = minX + texelX * size;
				maxY = minY + texelY * size;
			}
			// Put the eye beyond the nearest included point, not at the midpoint
			// of a caster-inflated range; otherwise receivers clip on the near plane.
			float nearZ = minZ - padding;
			float farZ = maxZ + padding;
			float eyeZ = farZ + std::max(4.0f, 0.1f * std::max(1.0f, farZ - nearZ));
			// Bounds are camera-relative; the ortho left/right already carry the XY
			// centre, so keep the lookAt target on the light axis through the camera.
			Vec3 target = m_camera.position + direction * (eyeZ - 1.0f);
			Vec3 eye = target + direction;
			Mat4 lightView = Mat4::lookAt(eye, target, lightUp);
			Mat4 lightProjection = Mat4::ortho(minX, maxX, minY, maxY, 0.1f, eyeZ - nearZ + padding);
			viewProjection = lightProjection * lightView;
		}

		viewProjections[index] = viewProjection;
		boundsMinX[index] = minX;
		boundsMaxX[index] = maxX;
		boundsMinY[index] = minY;
		boundsMaxY[index] = maxY;
	};

	for (int i = 0; i < desiredCascades; ++i) {
		float farDistance = (i == desiredCascades - 1) ? distance : m_cascadeSplits[i];
		buildCascade(i, farDistance);
	}
	m_cascadeViewProjections = viewProjections;

	// TEMP DEBUG: latest fitted frame is dumped to a file we can read.
	bool debugThisFrame = false;
	if (m_light.shadowFrustumFit) {
		debugThisFrame = true;
		std::ofstream debug("/tmp/opencode/shadow_fit_debug.txt", std::ios::trunc);
		debug << "camera (" << m_camera.position.x << ","
			  << m_camera.position.y << "," << m_camera.position.z << ") dir (" << direction.x
			  << "," << direction.y << "," << direction.z << ") distance " << distance
			  << " casters " << casters.size() << "\n";
		Vec3 probe = m_camera.position + forward * distance;
		for (int i = 0; i < desiredCascades; ++i) {
			Vec3 ndc = transformPoint(m_cascadeViewProjections[i], probe);
			debug << "  cascade " << i << " x[" << boundsMinX[i] << "," << boundsMaxX[i]
				  << "] y[" << boundsMinY[i] << "," << boundsMaxY[i] << "] probe ndc ("
				  << ndc.x << "," << ndc.y << "," << ndc.z << ") vp translate ("
				  << m_cascadeViewProjections[i].m[12] << "," << m_cascadeViewProjections[i].m[13]
				  << "," << m_cascadeViewProjections[i].m[14] << ")\n";
		}
	}

	int viewport[4] = {0, 0, 0, 0};
	glGetIntegerv(GL_VIEWPORT, viewport);
	shadowBindFramebuffer(GL_FRAMEBUFFER, m_shadowMap.framebuffer);
	glEnable(GL_SCISSOR_TEST);
	glDepthMask(GL_TRUE);
	glClearDepth(1.0);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LEQUAL);
	glDisable(GL_BLEND);
	glEnable(GL_CULL_FACE);
	glCullFace(GL_BACK);

	// Bias the casters into the light so coplanar receivers do not self-shadow.
	glEnable(GL_POLYGON_OFFSET_FILL);
	glPolygonOffset(1.0f, 4.0f);
	glUseProgram(m_shadowShader->program);

	int debugDrawn[4] = {0, 0, 0, 0};
	for (int i = 0; i < desiredCascades; ++i) {
		int x = (i % 2) * m_shadowMap.size;
		int y = (i / 2) * m_shadowMap.size;
		glViewport(x, y, m_shadowMap.size, m_shadowMap.size);
		glScissor(x, y, m_shadowMap.size, m_shadowMap.size);
		glClear(GL_DEPTH_BUFFER_BIT);
		glUniformMatrix4fv(m_shadowShader->lightViewProjection, 1, GL_FALSE, m_cascadeViewProjections[i].m);

		for (const Caster& caster : casters) {
			if (caster.maxX < boundsMinX[i] || caster.minX > boundsMaxX[i] ||
				caster.maxY < boundsMinY[i] || caster.minY > boundsMaxY[i]) {
				continue;
			}
			if (debugThisFrame) {
				debugDrawn[i]++;
			}
			glUniformMatrix4fv(m_shadowShader->model, 1, GL_FALSE, caster.mesh->transform.m);
			glBindBuffer(GL_ARRAY_BUFFER, caster.glMesh->vertexBuffer);
			glEnableVertexAttribArray(0);
			glVertexAttribPointer(
				0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, x))
			);
			glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, caster.glMesh->indexBuffer);
			glDrawElements(GL_TRIANGLES, caster.glMesh->indexCount, GL_UNSIGNED_INT, nullptr);
		}
	}

	glDisableVertexAttribArray(0);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
	glDisable(GL_POLYGON_OFFSET_FILL);
	glDisable(GL_SCISSOR_TEST);
	shadowBindFramebuffer(GL_FRAMEBUFFER, 0);
	glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
	glClearColor(m_camera.clearColor.r, m_camera.clearColor.g, m_camera.clearColor.b, m_camera.clearColor.a);
	m_shadowsActive = true;
}
void GLRenderer::endFrame()
{
	if (!m_initialised) {
		return;
	}
	m_context.makeCurrent();

	m_shadowsActive = false;
	if (m_light.shadowsEnabled && m_shadowMap.framebuffer && !m_pendingMeshes.empty()) {
		renderShadowPass();
	}

	for (const PendingMesh& pending : m_pendingMeshes) {
		if (!pending.mesh || pending.shadowOnly) {
			continue;
		}
		GLMesh* glMesh = static_cast<GLMesh*>(pending.mesh.get());
		drawIndexed(
			glMesh->vertexBuffer, glMesh->indexBuffer, static_cast<unsigned int>(glMesh->indexCount),
			pending.transform, pending.material, pending.material.useVertexColor || pending.lines, pending.lines
		);
	}
	m_pendingMeshes.clear();

	flushSprites();
	m_inFrame = false;
	m_shadowsActive = false;

	glDisable(GL_BLEND);
	glEnable(GL_DEPTH_TEST);
	glDepthMask(GL_TRUE);
}

void GLRenderer::swapBuffers()
{
	if (m_initialised) {
		m_context.swapBuffers();
	}
}

void GLRenderer::drawSky()
{
	if (!m_skyBox || !m_skyShader || !m_skyShader->program) {
		return;
	}

	glUseProgram(m_skyShader->program);
	glUniformMatrix4fv(m_skyShader->viewProjection, 1, GL_FALSE, m_skyViewProjection.m);
	glUniform3f(m_skyShader->cameraPosition, m_camera.position.x, m_camera.position.y, m_camera.position.z);
	float scale = std::max(m_camera.farPlane * 0.45f, 100.0f);
	glUniform1f(m_skyShader->scale, scale);
	glUniform1i(m_skyShader->sky, 0);

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_CUBE_MAP, m_skyBox);

	glDisable(GL_DEPTH_TEST);
	glDepthMask(GL_FALSE);
	// The camera is inside the cube: cull the outward-facing triangles so each
	// direction is covered by exactly one face (no overdraw or seams).
	glEnable(GL_CULL_FACE);
	glCullFace(GL_BACK);
	glDisable(GL_BLEND);

	glBindBuffer(GL_ARRAY_BUFFER, m_skyShader->cubeVertexBuffer);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, x)));
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_skyShader->cubeIndexBuffer);
	glDrawElements(GL_TRIANGLES, m_skyShader->cubeIndexCount, GL_UNSIGNED_INT, nullptr);
	glDisableVertexAttribArray(0);

	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

	glDepthMask(GL_TRUE);
	glEnable(GL_DEPTH_TEST);
	glEnable(GL_CULL_FACE);
	glCullFace(GL_BACK);
}

void GLRenderer::setSkyBox(const TextureRef& cubeMap)
{
	if (!m_initialised) {
		return;
	}
	m_context.makeCurrent();
	m_skyBoxTexture = cubeMap;
	m_skyBox = cubeMap ? static_cast<GLTexture*>(cubeMap.get())->id : 0;
}

void GLRenderer::clearSkyBox()
{
	if (!m_initialised) {
		return;
	}
	m_context.makeCurrent();
	m_skyBoxTexture.reset();
	m_skyBox = 0;
}

void GLRenderer::applyBlendMode(BlendMode blend)
{
	switch (blend) {
	case BlendMode::None:
		glDisable(GL_BLEND);
		break;
	case BlendMode::Alpha:
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		break;
	case BlendMode::Additive:
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE);
		break;
	}
}

void GLRenderer::drawIndexed(
	unsigned int vertexBuffer, unsigned int indexBuffer, unsigned int indexCount, const Mat4& transform,
	const Material& material, bool useVertexColor, bool lines
)
{
	if (!indexCount) {
		return;
	}

	if (m_meshShader && m_meshShader->program != 0) {
		glUseProgram(m_meshShader->program);
		glUniformMatrix4fv(m_meshShader->model, 1, GL_FALSE, transform.m);
		glUniformMatrix4fv(m_meshShader->viewProjection, 1, GL_FALSE, m_viewProjection.m);
		glUniform4f(m_meshShader->color, material.color.r, material.color.g, material.color.b, material.color.a);
		glUniform1i(m_meshShader->texture, 0);
		glUniform1i(m_meshShader->hasTexture, material.texture ? 1 : 0);
		glUniform1i(m_meshShader->unlit, material.unlit ? 1 : 0);
		glUniform1i(m_meshShader->useVertexColor, useVertexColor ? 1 : 0);
		glUniform1i(m_meshShader->alphaTest, material.alphaTest ? 1 : 0);
		glUniform3f(m_meshShader->ambientTop, m_light.ambientTop.r, m_light.ambientTop.g, m_light.ambientTop.b);
		glUniform3f(
			m_meshShader->ambientBottom, m_light.ambientBottom.r, m_light.ambientBottom.g,
			m_light.ambientBottom.b
		);
		glUniform3f(m_meshShader->sunDirection, m_light.direction.x, m_light.direction.y, m_light.direction.z);
		glUniform3f(m_meshShader->sunColor, m_light.color.r, m_light.color.g, m_light.color.b);
		glUniformMatrix4fv(
			m_meshShader->cascadeViewProjection, 4, GL_FALSE, m_cascadeViewProjections[0].m
		);
		glUniform4f(
			m_meshShader->cascadeOffsetX, 0.0f, m_shadowMap.columns > 1 ? 1.0f : 0.0f, 0.0f,
			m_shadowMap.columns > 1 ? 1.0f : 0.0f
		);
		glUniform4f(
			m_meshShader->cascadeOffsetY, 0.0f, 0.0f, m_shadowMap.rows > 1 ? 1.0f : 0.0f,
			m_shadowMap.rows > 1 ? 1.0f : 0.0f
		);
		glUniform4f(
			m_meshShader->cascadeSplits, m_cascadeSplits[0], m_cascadeSplits[1], m_cascadeSplits[2],
			m_cascadeSplits[3]
		);
		glUniform2f(
			m_meshShader->cascadeUvScale, 1.0f / static_cast<float>(m_shadowMap.columns),
			1.0f / static_cast<float>(m_shadowMap.rows)
		);
		glUniform1i(m_meshShader->cascadeCount, m_activeCascadeCount);
		glUniform3f(m_meshShader->cameraPosition, m_camera.position.x, m_camera.position.y, m_camera.position.z);
		glUniform1i(m_meshShader->shadowMap, 1);
		glUniform1i(m_meshShader->shadowsEnabled, m_shadowsActive && !material.unlit ? 1 : 0);
		glUniform1f(m_meshShader->shadowBias, m_light.shadowBias);
		glUniform1f(
			m_meshShader->shadowSlopeBias, m_light.shadowBetterBias ? m_light.shadowSlopeBias : 0.0f
		);
		glUniform1f(
			m_meshShader->shadowNormalBias, m_light.shadowBetterBias ? m_light.shadowNormalBias : 0.0f
		);
		float texelX = 1.0f / static_cast<float>(std::max(1, m_shadowMap.size * m_shadowMap.columns));
		float texelY = 1.0f / static_cast<float>(std::max(1, m_shadowMap.size * m_shadowMap.rows));
		glUniform2f(m_meshShader->shadowTexelSize, texelX, texelY);
		glUniform1i(m_meshShader->shadowPcf, std::clamp(m_light.shadowPcfQuality, 0, 3));
		if (material.texture) {
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, static_cast<GLTexture*>(material.texture.get())->id);
			m_statistics.textureSwitches++;
		}
		if (m_shadowsActive) {
			glActiveTexture(GL_TEXTURE1);
			glBindTexture(GL_TEXTURE_2D, m_shadowMap.texture);
			glActiveTexture(GL_TEXTURE0);
		}
	}

	if (material.depthTest) {
		glEnable(GL_DEPTH_TEST);
	}
	else {
		glDisable(GL_DEPTH_TEST);
	}
	glDepthMask(material.depthWrite ? GL_TRUE : GL_FALSE);
	if (material.doubleSided) {
		glDisable(GL_CULL_FACE);
	}
	else {
		glEnable(GL_CULL_FACE);
	}
	applyBlendMode(material.blend);
	if (material.polygonOffset != 0.0f) {
		glEnable(GL_POLYGON_OFFSET_FILL);
		glPolygonOffset(material.polygonOffset, material.polygonOffset);
	}
	else {
		glDisable(GL_POLYGON_OFFSET_FILL);
	}

	glBindBuffer(GL_ARRAY_BUFFER, vertexBuffer);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, x)));
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, nx)));
	glEnableVertexAttribArray(2);
	glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, u)));
	glEnableVertexAttribArray(3);
	glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, color)));

	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indexBuffer);
	if (lines) {
		glDrawElements(GL_LINES, static_cast<GLsizei>(indexCount), GL_UNSIGNED_INT, nullptr);
	}
	else {
		glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(indexCount), GL_UNSIGNED_INT, nullptr);
	}

	glDisableVertexAttribArray(0);
	glDisableVertexAttribArray(1);
	glDisableVertexAttribArray(2);
	glDisableVertexAttribArray(3);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

	// Material state is per-draw; do not leak it into later draws.
	glEnable(GL_DEPTH_TEST);
	glDepthMask(GL_TRUE);
	glEnable(GL_CULL_FACE);

	m_statistics.drawCalls++;
	m_statistics.triangles += lines ? 0 : indexCount / 3;
	m_statistics.stateChanges++;
}

void GLRenderer::drawMesh(
	const MeshRef& mesh, const Material& material, const Mat4& transform, bool shadowOnly
)
{
	if (!m_initialised || !mesh) {
		return;
	}
	m_pendingMeshes.push_back({mesh, material, transform, false, shadowOnly});
}

void GLRenderer::drawTriangles(
	const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices, const Mat4& transform,
	const Color4& color, BlendMode blend
)
{
	if (!m_initialised || vertices.empty() || indices.empty()) {
		return;
	}

	MeshData data;
	data.vertices = vertices;
	data.indices = indices;
	MeshRef mesh = createMeshInternal(data, false);
	if (!mesh) {
		return;
	}
	Material material;
	material.color = color;
	material.unlit = true;
	material.useVertexColor = true;
	material.blend = blend;
	material.depthWrite = blend == BlendMode::None;

	m_pendingMeshes.push_back({mesh, material, transform, false});
}

void GLRenderer::drawLines(
	const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices, const Mat4& transform
)
{
	if (!m_initialised || vertices.empty() || indices.empty()) {
		return;
	}

	MeshData data;
	data.vertices = vertices;
	data.indices = indices;
	MeshRef mesh = createMeshInternal(data, false);
	if (!mesh) {
		return;
	}
	// The mesh shader is used with an unlit material; the caller already
	// supplied per-vertex colors.
	Material material;
	material.unlit = true;
	material.useVertexColor = true;
	material.blend = BlendMode::Alpha;
	material.depthWrite = false;

	m_pendingMeshes.push_back({mesh, material, transform, true});
}

void GLRenderer::begin2D(int width, int height)
{
	if (!m_initialised) {
		return;
	}
	(void) width;
	(void) height;
	m_context.makeCurrent();
	m_pendingSprites.clear();
}

void GLRenderer::drawSprite(
	const TextureRef& texture, const Rect& destination, const Rect& source, const Color4& color, BlendMode blend
)
{
	if (!m_initialised || !texture) {
		return;
	}
	PendingSprite sprite;
	sprite.texture = texture;
	sprite.destination = destination;
	sprite.source = source;
	sprite.color = color;
	sprite.blend = blend;
	m_pendingSprites.push_back(sprite);
}

void GLRenderer::drawRect(const Rect& rect, const Color4& color, BlendMode blend)
{
	if (!m_initialised || !m_whiteTextureRef) {
		return;
	}
	drawSprite(m_whiteTextureRef, rect, Rect::xyxy(0.0f, 0.0f, 1.0f, 1.0f), color, blend);
}

void GLRenderer::end2D()
{
	if (!m_initialised) {
		return;
	}
	flushSprites();
}

void GLRenderer::flushSprites()
{
	if (m_pendingSprites.empty() || !m_spriteShader || !m_spriteShader->program) {
		m_pendingSprites.clear();
		return;
	}

	Mat4 projection = Mat4::ortho(0.0f, static_cast<float>(m_context.width()), 0.0f, static_cast<float>(m_context.height()), -1.0f, 1.0f);
	// Convert to a top-left origin, y-down coordinate system.
	projection.m[5] = -projection.m[5];
	projection.m[13] = 1.0f;

	glUseProgram(m_spriteShader->program);
	glUniformMatrix4fv(m_spriteShader->projection, 1, GL_FALSE, projection.m);
	glUniform1i(m_spriteShader->texture, 0);
	glDisable(GL_DEPTH_TEST);
	glDepthMask(GL_FALSE);
	glDisable(GL_CULL_FACE);

	TextureRef currentTexture;
	BlendMode currentBlend = BlendMode::Alpha;
	std::vector<Vertex> vertices;
	std::vector<std::uint32_t> indices;

	auto flushBatch = [&]() {
		if (!vertices.empty() && currentTexture) {
			flushSpriteBatch(currentTexture, currentBlend, vertices, indices);
		}
		vertices.clear();
		indices.clear();
	};

	for (const PendingSprite& sprite : m_pendingSprites) {
		if (sprite.texture != currentTexture || sprite.blend != currentBlend) {
			flushBatch();
			currentTexture = sprite.texture;
			currentBlend = sprite.blend;
		}
		if (!currentTexture) {
			continue;
		}

		std::uint32_t base = static_cast<std::uint32_t>(vertices.size());
		const Color4& color = sprite.color;
		std::uint32_t packed = packColor(color);
		Vertex v;
		v.color = packed;
		v.nx = 0.0f;
		v.ny = 1.0f;
		v.nz = 0.0f;
		v.z = 0.0f;

		v.x = sprite.destination.x0;
		v.y = sprite.destination.y0;
		v.u = sprite.source.x0;
		v.v = sprite.source.y0;
		vertices.push_back(v);

		v.x = sprite.destination.x1;
		v.y = sprite.destination.y0;
		v.u = sprite.source.x1;
		v.v = sprite.source.y0;
		vertices.push_back(v);

		v.x = sprite.destination.x1;
		v.y = sprite.destination.y1;
		v.u = sprite.source.x1;
		v.v = sprite.source.y1;
		vertices.push_back(v);

		v.x = sprite.destination.x0;
		v.y = sprite.destination.y1;
		v.u = sprite.source.x0;
		v.v = sprite.source.y1;
		vertices.push_back(v);

		indices.push_back(base + 0);
		indices.push_back(base + 1);
		indices.push_back(base + 2);
		indices.push_back(base + 0);
		indices.push_back(base + 2);
		indices.push_back(base + 3);
	}
	flushBatch();

	glEnable(GL_DEPTH_TEST);
	glDepthMask(GL_TRUE);
	glEnable(GL_CULL_FACE);
	glDisable(GL_BLEND);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	m_pendingSprites.clear();
}

void GLRenderer::flushSpriteBatch(
	const TextureRef& texture, BlendMode blend, const std::vector<Vertex>& vertices,
	const std::vector<std::uint32_t>& indices
)
{
	if (vertices.empty() || !texture) {
		return;
	}

	applyBlendMode(blend);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, static_cast<GLTexture*>(texture.get())->id);

	glBindBuffer(GL_ARRAY_BUFFER, m_spriteShader->vertexBuffer);
	glBufferData(
		GL_ARRAY_BUFFER, static_cast<std::ptrdiff_t>(vertices.size() * sizeof(Vertex)), vertices.data(), GL_DYNAMIC_DRAW
	);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, x)));
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, u)));
	glEnableVertexAttribArray(2);
	glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, color)));

	glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(indices.size()), GL_UNSIGNED_INT, indices.data());

	glDisableVertexAttribArray(0);
	glDisableVertexAttribArray(1);
	glDisableVertexAttribArray(2);

	m_statistics.drawCalls++;
	m_statistics.triangles += indices.size() / 3;
	m_statistics.textureSwitches++;
}

std::string GLRenderer::backendName() const
{
	const char* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
	const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
	std::string result = "OpenGL";
	if (version) {
		result += " ";
		result += version;
	}
	if (renderer) {
		result += " (";
		result += renderer;
		result += ")";
	}
	return result;
}

Renderer* createRenderer()
{
	return new GLRenderer();
}

} // namespace RBX::Graphics
