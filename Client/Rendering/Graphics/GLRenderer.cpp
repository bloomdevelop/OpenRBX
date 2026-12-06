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
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <unordered_map>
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
uniform float u_specular;
uniform float u_shininess;
uniform float u_reflect;
uniform samplerCube u_envMap;
uniform sampler2DShadow u_shadowMap;
uniform bool u_shadowsEnabled;
uniform float u_shadowBias;
uniform float u_shadowSlopeBias;
uniform float u_shadowNormalBias;
uniform vec2 u_shadowTexelSize;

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
	// One hardware compare tap: GL_LINEAR filtering averages a 2x2 block.
	return shadow2D(u_shadowMap, vec3(uv, coord.z - bias)).r;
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
		// u_sunDirection arrives normalized from the CPU.
		float sun = max(dot(normal, u_sunDirection), 0.0);
		float shadow = 1.0;
		// Shadow only modulates the sun, specular and reflection terms.
		if (u_shadowsEnabled && (sun > 0.0 || u_specular > 0.0)) {
			float bias = u_shadowBias;
			if (u_shadowSlopeBias > 0.0) {
				float slope = 1.0 - sun;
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
		}
		vec3 specular = vec3(0.0);
		vec3 reflection = vec3(0.0);
		if (u_specular > 0.0 || u_reflect > 0.0) {
			vec3 viewDir = normalize(u_cameraPosition - v_worldPosition);
			if (u_specular > 0.0) {
				vec3 halfDir = normalize(u_sunDirection + viewDir);
				specular = u_sunColor * u_specular * shadow
					* pow(max(dot(normal, halfDir), 0.0), max(u_shininess, 1.0));
			}
			// OGRE's second additive pass uses a spherical env map; the sky cube is
			// the GL equivalent, sampled by reflection direction.
			if (u_reflect > 0.0) {
				reflection = textureCube(u_envMap, reflect(-viewDir, normal)).rgb * u_reflect * 2.0
					* (ambient + u_sunColor * sun * shadow);
			}
		}
		gl_FragColor = vec4(base.rgb * (ambient + u_sunColor * sun * shadow) + specular + reflection, base.a);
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

// One draw per mesh per cascade: the model matrix arrives per instance.
const char* shadowInstancedVertexShader = R"(#version 120
attribute vec3 a_position;
attribute vec4 a_iModel0;
attribute vec4 a_iModel1;
attribute vec4 a_iModel2;
attribute vec4 a_iModel3;

uniform mat4 u_lightViewProjection;

void main()
{
	vec4 world = a_iModel0 * a_position.x + a_iModel1 * a_position.y + a_iModel2 * a_position.z + a_iModel3;
	gl_Position = u_lightViewProjection * world;
}
)";

// Depth-only: there is no colour attachment on the shadow framebuffer.
const char* shadowFragmentShader = R"(#version 120
void main()
{
}
)";

const char* stencilVolumeVertexShader = R"(#version 120
attribute vec3 a_position;

uniform mat4 u_viewProjection;

void main()
{
	gl_Position = u_viewProjection * vec4(a_position, 1.0);
}
)";

const char* stencilModulateFragmentShader = R"(#version 120
uniform vec4 u_shadowColor;

void main()
{
	gl_FragColor = u_shadowColor;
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

// Instancing is optional for the same reason: without it the shadow pass
// falls back to one draw per caster.
GL::PFNGLDRAWELEMENTSINSTANCEDPROC shadowDrawElementsInstanced = nullptr;
GL::PFNGLVERTEXATTRIBDIVISORPROC shadowVertexAttribDivisor = nullptr;

bool loadInstancingFunctions()
{
	if (shadowDrawElementsInstanced) {
		return true;
	}
	void* (*getProcAddress)(const char*) = GL::platformGetProcAddress();
	if (!getProcAddress) {
		return false;
	}
	shadowDrawElementsInstanced = reinterpret_cast<GL::PFNGLDRAWELEMENTSINSTANCEDPROC>(getProcAddress("glDrawElementsInstanced"));
	shadowVertexAttribDivisor = reinterpret_cast<GL::PFNGLVERTEXATTRIBDIVISORPROC>(getProcAddress("glVertexAttribDivisor"));
	return shadowDrawElementsInstanced && shadowVertexAttribDivisor;
}

GL::PFNGLBLITFRAMEBUFFERPROC blitFramebuffer = nullptr;

bool loadBlitFunction()
{
	if (blitFramebuffer) {
		return true;
	}
	void* (*getProcAddress)(const char*) = GL::platformGetProcAddress();
	if (!getProcAddress) {
		return false;
	}
	blitFramebuffer = reinterpret_cast<GL::PFNGLBLITFRAMEBUFFERPROC>(getProcAddress("glBlitFramebuffer"));
	return blitFramebuffer != nullptr;
}

// Used only for the scene FBO's depth/stencil attachment; stencil shadows on
// the default framebuffer need none of these entry points.
GL::PFNGLGENRENDERBUFFERSPROC genRenderbuffers = nullptr;
GL::PFNGLDELETERENDERBUFFERSPROC deleteRenderbuffers = nullptr;
GL::PFNGLBINDRENDERBUFFERPROC bindRenderbuffer = nullptr;
GL::PFNGLRENDERBUFFERSTORAGEPROC renderbufferStorage = nullptr;
GL::PFNGLFRAMEBUFFERRENDERBUFFERPROC framebufferRenderbuffer = nullptr;

bool loadRenderbufferFunctions()
{
	if (genRenderbuffers) {
		return true;
	}
	void* (*getProcAddress)(const char*) = GL::platformGetProcAddress();
	if (!getProcAddress) {
		return false;
	}
	genRenderbuffers = reinterpret_cast<GL::PFNGLGENRENDERBUFFERSPROC>(getProcAddress("glGenRenderbuffers"));
	deleteRenderbuffers = reinterpret_cast<GL::PFNGLDELETERENDERBUFFERSPROC>(getProcAddress("glDeleteRenderbuffers"));
	bindRenderbuffer = reinterpret_cast<GL::PFNGLBINDRENDERBUFFERPROC>(getProcAddress("glBindRenderbuffer"));
	renderbufferStorage = reinterpret_cast<GL::PFNGLRENDERBUFFERSTORAGEPROC>(getProcAddress("glRenderbufferStorage"));
	framebufferRenderbuffer =
		reinterpret_cast<GL::PFNGLFRAMEBUFFERRENDERBUFFERPROC>(getProcAddress("glFramebufferRenderbuffer"));
	return genRenderbuffers && deleteRenderbuffers && bindRenderbuffer && renderbufferStorage && framebufferRenderbuffer;
}

GL::PFNGLSTENCILOPSEPARATEPROC stencilOpSeparate = nullptr;

bool loadStencilFunctions()
{
	if (!stencilOpSeparate) {
		void* (*getProcAddress)(const char*) = GL::platformGetProcAddress();
		if (getProcAddress) {
			stencilOpSeparate = reinterpret_cast<GL::PFNGLSTENCILOPSEPARATEPROC>(getProcAddress("glStencilOpSeparate"));
		}
	}
	return stencilOpSeparate != nullptr;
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

std::shared_ptr<ShadowGeometry> buildShadowGeometry(const MeshData& data)
{
	auto geometry = std::make_shared<ShadowGeometry>();
	geometry->positions.reserve(data.vertices.size());
	for (const Vertex& vertex : data.vertices) {
		geometry->positions.push_back(Vec3(vertex.x, vertex.y, vertex.z));
	}
	geometry->indices = data.indices;

	// OGRE's EdgeListBuilder starts from shared triangle edges; only edges
	// between a light-facing and a dark-facing triangle (or boundary edges of
	// an open mesh) form the silhouette.
	std::unordered_map<std::uint64_t, int> edgeIndices;
	const std::size_t triangleCount = data.indices.size() / 3;
	for (std::size_t triangle = 0; triangle < triangleCount; ++triangle) {
		const std::uint32_t a = data.indices[triangle * 3 + 0];
		const std::uint32_t b = data.indices[triangle * 3 + 1];
		const std::uint32_t c = data.indices[triangle * 3 + 2];
		if (a == b || b == c || a == c || a >= data.vertices.size() || b >= data.vertices.size() ||
			c >= data.vertices.size()) {
			continue;
		}
		const std::uint32_t corners[3] = {a, b, c};
		for (int corner = 0; corner < 3; ++corner) {
			const std::uint32_t from = corners[corner];
			const std::uint32_t to = corners[(corner + 1) % 3];
			const std::uint64_t key = (static_cast<std::uint64_t>(std::min(from, to)) << 32) |
				static_cast<std::uint64_t>(std::max(from, to));
			auto found = edgeIndices.find(key);
			if (found == edgeIndices.end()) {
				ShadowGeometry::Edge edge;
				edge.vertex[0] = from;
				edge.vertex[1] = to;
				edge.face[0] = static_cast<int>(triangle);
				edgeIndices.emplace(key, static_cast<int>(geometry->edges.size()));
				geometry->edges.push_back(edge);
			}
			else if (geometry->edges[found->second].face[1] < 0) {
				geometry->edges[found->second].face[1] = static_cast<int>(triangle);
			}
		}
	}
	return geometry;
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
	std::shared_ptr<ShadowGeometry> shadowGeometry;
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
	GLint specular = -1;
	GLint shininess = -1;
	GLint reflect = -1;
	GLint envMap = -1;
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
};

struct GLRenderer::ShadowShader
{
	GLuint program = 0;
	GLint model = -1;
	GLint lightViewProjection = -1;
	GLuint programInstanced = 0;
	GLint lightViewProjectionInstanced = -1;
	GLuint instanceBuffer = 0;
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

struct GLRenderer::StencilShader
{
	GLuint volumeProgram = 0;
	GLint volumeViewProjection = -1;
	GLuint modulateProgram = 0;
	GLint shadowColor = -1;
	GLuint volumeBuffer = 0;
	GLuint quadBuffer = 0;
};

GLRenderer::GLRenderer() = default;

GLRenderer::~GLRenderer()
{
	shutdown();
}

bool GLRenderer::attach(void* nativeParent, int width, int height, int samples)
{
	shutdown();

	// 3D renders into a single-sample scene FBO and 2D needs no AA at 1080p,
	// so MSAA on the default framebuffer only wastes bandwidth and makes the
	// scaled blit into it invalid when sample counts differ.
	samples = 0;
	std::string error;
	if (!m_context.create(nativeParent, width, height, samples, error)) {
		StandardOut::singleton()->print(MESSAGE_ERROR, "OpenGL renderer: %s", error.c_str());
		return false;
	}

	m_context.makeCurrent();

	GLint stencilBits = 0;
	glGetIntegerv(GL_STENCIL_BITS, &stencilBits);
	m_stencilBits = std::max(0, static_cast<int>(stencilBits));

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

	m_viewportWidth = width;
	m_viewportHeight = height;
	invalidateStateCache();
	m_initialised = true;
	createSceneFramebuffer();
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
	m_sunTexture.reset();
	m_moonTexture.reset();
	m_sunRaysTexture.reset();
	m_billboardMesh.reset();
	m_starsMesh.reset();

	destroyShaders();
	destroySceneFramebuffer();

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
	m_meshShader->specular = uniform(m_meshShader->program, "u_specular");
	m_meshShader->shininess = uniform(m_meshShader->program, "u_shininess");
	m_meshShader->reflect = uniform(m_meshShader->program, "u_reflect");
	m_meshShader->envMap = uniform(m_meshShader->program, "u_envMap");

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

	// Stencil shadows: one pass builds the shadow volumes in the stencil
	// buffer, a second multiplies the framebuffer outside those volumes.
	m_stencilShader = std::make_unique<StencilShader>();
	const char* stencilAttributes[] = {"a_position"};
	m_stencilShader->volumeProgram =
		linkProgram(stencilVolumeVertexShader, shadowFragmentShader, stencilAttributes, 1, error);
	if (!m_stencilShader->volumeProgram) {
		StandardOut::singleton()->print(MESSAGE_WARNING, "OpenGL stencil volume shader: %s", error.c_str());
	}
	m_stencilShader->volumeViewProjection =
		m_stencilShader->volumeProgram ? uniform(m_stencilShader->volumeProgram, "u_viewProjection") : -1;
	m_stencilShader->modulateProgram =
		linkProgram(stencilVolumeVertexShader, stencilModulateFragmentShader, stencilAttributes, 1, error);
	if (!m_stencilShader->modulateProgram) {
		StandardOut::singleton()->print(MESSAGE_WARNING, "OpenGL stencil modulation shader: %s", error.c_str());
	}
	m_stencilShader->shadowColor =
		m_stencilShader->modulateProgram ? uniform(m_stencilShader->modulateProgram, "u_shadowColor") : -1;
	glGenBuffers(1, &m_stencilShader->volumeBuffer);
	glGenBuffers(1, &m_stencilShader->quadBuffer);
	const Vec3 quad[4] = {Vec3(-1.0f, -1.0f, 0.0f), Vec3(1.0f, -1.0f, 0.0f),
						  Vec3(-1.0f, 1.0f, 0.0f), Vec3(1.0f, 1.0f, 0.0f)};
	glBindBuffer(GL_ARRAY_BUFFER, m_stencilShader->quadBuffer);
	glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);

	glGenBuffers(1, &m_spriteShader->vertexBuffer);
	glGenBuffers(1, &m_streamVertexBuffer);
	glGenBuffers(1, &m_streamIndexBuffer);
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
	if (m_stencilShader) {
		if (m_stencilShader->volumeProgram) {
			glDeleteProgram(m_stencilShader->volumeProgram);
		}
		if (m_stencilShader->modulateProgram) {
			glDeleteProgram(m_stencilShader->modulateProgram);
		}
		if (m_stencilShader->volumeBuffer) {
			glDeleteBuffers(1, &m_stencilShader->volumeBuffer);
		}
		if (m_stencilShader->quadBuffer) {
			glDeleteBuffers(1, &m_stencilShader->quadBuffer);
		}
		m_stencilShader.reset();
	}
	if (m_streamVertexBuffer) {
		glDeleteBuffers(1, &m_streamVertexBuffer);
		m_streamVertexBuffer = 0;
	}
	if (m_streamIndexBuffer) {
		glDeleteBuffers(1, &m_streamIndexBuffer);
		m_streamIndexBuffer = 0;
	}
	invalidateStateCache();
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
		GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT16, size * columns, size * rows, 0, GL_DEPTH_COMPONENT,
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
	m_shadowFilterApplied = GL_NEAREST;
	invalidateStateCache();

	if (loadInstancingFunctions()) {
		const char* instancedAttributes[] = {"a_position", "a_iModel0", "a_iModel1", "a_iModel2", "a_iModel3"};
		m_shadowShader->programInstanced = linkProgram(shadowInstancedVertexShader, shadowFragmentShader, instancedAttributes, 5, error);
		if (m_shadowShader->programInstanced) {
			m_shadowShader->lightViewProjectionInstanced = uniform(m_shadowShader->programInstanced, "u_lightViewProjection");
			glGenBuffers(1, &m_shadowShader->instanceBuffer);
		}
	}
	return true;
}

void GLRenderer::destroyShadows()
{
	if (m_shadowShader) {
		if (m_shadowShader->program) {
			glDeleteProgram(m_shadowShader->program);
		}
		if (m_shadowShader->programInstanced) {
			glDeleteProgram(m_shadowShader->programInstanced);
		}
		if (m_shadowShader->instanceBuffer) {
			glDeleteBuffers(1, &m_shadowShader->instanceBuffer);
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
	m_shadowFilterApplied = -1;
	m_shadowsActive = false;
}

void GLRenderer::resize(int width, int height)
{
	if (!m_initialised) {
		return;
	}
	m_context.makeCurrent();
	m_context.resize(width, height);
	m_viewportWidth = width;
	m_viewportHeight = height;
	createSceneFramebuffer();
}

void GLRenderer::createSceneFramebuffer()
{
	destroySceneFramebuffer();
	m_renderWidth = m_viewportWidth;
	m_renderHeight = m_viewportHeight;

	// Cap internal scene pixels: fragment cost scales with window area and
	// integrated GPUs cannot hold 60fps at large windows. The 2D pass still
	// draws at native resolution. RBX_RENDER_SCALE overrides the cap scale.
	const double windowPixels = static_cast<double>(std::max(1, m_viewportWidth)) * std::max(1, m_viewportHeight);
	const double maxPixels = 1280.0 * 720.0;
	double scale = 1.0;
	if (const char* env = std::getenv("RBX_RENDER_SCALE")) {
		scale = std::atof(env);
	}
	else if (windowPixels > maxPixels) {
		scale = std::sqrt(maxPixels / windowPixels);
	}
	if (scale >= 0.999 || scale <= 0.0 || !shadowGenFramebuffers || !loadBlitFunction()) {
		return;
	}
	m_renderWidth = std::max(1, static_cast<int>(m_viewportWidth * scale));
	m_renderHeight = std::max(1, static_cast<int>(m_viewportHeight * scale));

	glGenTextures(1, &m_sceneColorTexture);
	glBindTexture(GL_TEXTURE_2D, m_sceneColorTexture);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, m_renderWidth, m_renderHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	// The scaled scene needs its own stencil buffer when shadow volumes are
	// selected; the default framebuffer already has one from GLContext.
	if (m_stencilBits > 0 && loadRenderbufferFunctions()) {
		genRenderbuffers(1, &m_sceneDepthStencilBuffer);
		bindRenderbuffer(GL_RENDERBUFFER, m_sceneDepthStencilBuffer);
		renderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, m_renderWidth, m_renderHeight);
		bindRenderbuffer(GL_RENDERBUFFER, 0);
	}
	else {
		glGenTextures(1, &m_sceneDepthTexture);
		glBindTexture(GL_TEXTURE_2D, m_sceneDepthTexture);
		glTexImage2D(
			GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, m_renderWidth, m_renderHeight, 0, GL_DEPTH_COMPONENT,
			GL_UNSIGNED_INT, nullptr
		);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	}

	shadowGenFramebuffers(1, &m_sceneFramebuffer);
	shadowBindFramebuffer(GL_FRAMEBUFFER, m_sceneFramebuffer);
	shadowFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_sceneColorTexture, 0);
	if (m_sceneDepthStencilBuffer) {
		framebufferRenderbuffer(
			GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, m_sceneDepthStencilBuffer
		);
	}
	else {
		shadowFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, m_sceneDepthTexture, 0);
	}
	bool complete = shadowCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
	shadowBindFramebuffer(GL_FRAMEBUFFER, 0);
	glBindTexture(GL_TEXTURE_2D, 0);
	if (!complete) {
		destroySceneFramebuffer();
		m_renderWidth = m_viewportWidth;
		m_renderHeight = m_viewportHeight;
		return;
	}
	invalidateStateCache();
}

void GLRenderer::destroySceneFramebuffer()
{
	if (m_sceneFramebuffer) {
		shadowDeleteFramebuffers(1, &m_sceneFramebuffer);
		m_sceneFramebuffer = 0;
	}
	if (m_sceneColorTexture) {
		glDeleteTextures(1, &m_sceneColorTexture);
		m_sceneColorTexture = 0;
	}
	if (m_sceneDepthStencilBuffer) {
		deleteRenderbuffers(1, &m_sceneDepthStencilBuffer);
		m_sceneDepthStencilBuffer = 0;
	}
	if (m_sceneDepthTexture) {
		glDeleteTextures(1, &m_sceneDepthTexture);
		m_sceneDepthTexture = 0;
	}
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
	invalidateStateCache();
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
	invalidateStateCache();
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
	mesh->shadowGeometry = buildShadowGeometry(data);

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
	invalidateStateCache();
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
	m_viewportWidth = m_context.width();
	m_viewportHeight = m_context.height();

	// The sky vertex shader offsets the cube by the camera position, so the
	// full view matrix is correct here: its translation cancels that offset.
	m_skyViewProjection = camera.viewProjection();

	// Anything outside this renderer may have touched GL state since the
	// last frame; start from a clean cache and re-apply the baseline.
	invalidateStateCache();

	if (m_sceneFramebuffer) {
		shadowBindFramebuffer(GL_FRAMEBUFFER, m_sceneFramebuffer);
		glViewport(0, 0, m_renderWidth, m_renderHeight);
	}
	else {
		glViewport(0, 0, m_viewportWidth, m_viewportHeight);
	}
	glClearColor(camera.clearColor.r, camera.clearColor.g, camera.clearColor.b, camera.clearColor.a);
	glClearStencil(0);
	glStencilMask(0xFF);
	glDisable(GL_STENCIL_TEST);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
	glDepthFunc(GL_LEQUAL);
	glCullFace(GL_BACK);
	glFrontFace(GL_CCW);
	setDepthTest(true);
	setDepthWrite(true);
	applyBlendMode(BlendMode::None);
	setCullEnabled(true);
	setPolygonOffset(0.0f, 0.0f);

	m_inFrame = true;
	// Sky is drawn in endFrame after the opaque pass (see there).
	drawCelestials();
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

	// Only quality 1 uses hardware 2x2 PCF. Explicit multi-tap kernels sample
	// with NEAREST: LINEAR would turn each tap into four depth compares.
	bindTextureCached(0, GL_TEXTURE_2D, m_shadowMap.texture);
	GLint shadowFilter = m_light.shadowPcfQuality > 0 ? GL_LINEAR : GL_NEAREST;
	if (m_shadowFilterApplied != shadowFilter) {
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, shadowFilter);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, shadowFilter);
		m_shadowFilterApplied = shadowFilter;
	}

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

	std::vector<ShadowCaster>& casters = m_shadowCasters;
	casters.clear();
	for (const PendingMesh& pending : m_pendingMeshes) {
		if (pending.transient || pending.lines || !pending.mesh || pending.material.unlit ||
			!pending.material.castShadows || pending.material.blend != BlendMode::None ||
			!pending.material.depthWrite) {
			continue;
		}
		GLMesh* glMesh = static_cast<GLMesh*>(pending.mesh.get());
		AABox worldBox = transformBounds(pending.transform, glMesh->bounds());
		ShadowCaster caster;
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
	// The instanced shadow path batches only contiguous casters of the same
	// mesh; group them once so each cascade issues one draw per mesh instead
	// of one per caster.
	std::stable_sort(casters.begin(), casters.end(), [](const ShadowCaster& a, const ShadowCaster& b) {
		return a.glMesh < b.glMesh;
	});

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
			for (const ShadowCaster& caster : casters) {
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

	shadowBindFramebuffer(GL_FRAMEBUFFER, m_shadowMap.framebuffer);
	glEnable(GL_SCISSOR_TEST);
	setDepthWrite(true);
	glClearDepth(1.0);
	setDepthTest(true);
	glDepthFunc(GL_LEQUAL);
	applyBlendMode(BlendMode::None);
	setCullEnabled(true);

	// Bias the casters into the light so coplanar receivers do not self-shadow.
	setPolygonOffset(1.0f, 4.0f);
	const bool instanced = m_shadowShader->programInstanced != 0;
	useProgramCached(instanced ? m_shadowShader->programInstanced : m_shadowShader->program);

	// One depth clear for the whole atlas instead of one per cascade.
	glViewport(0, 0, m_shadowMap.size * m_shadowMap.columns, m_shadowMap.size * m_shadowMap.rows);
	glScissor(0, 0, m_shadowMap.size * m_shadowMap.columns, m_shadowMap.size * m_shadowMap.rows);
	glClear(GL_DEPTH_BUFFER_BIT);

	for (int i = 0; i < desiredCascades; ++i) {
		int x = (i % 2) * m_shadowMap.size;
		int y = (i / 2) * m_shadowMap.size;
		glViewport(x, y, m_shadowMap.size, m_shadowMap.size);
		glScissor(x, y, m_shadowMap.size, m_shadowMap.size);
		glUniformMatrix4fv(
			instanced ? m_shadowShader->lightViewProjectionInstanced : m_shadowShader->lightViewProjection, 1,
			GL_FALSE, m_cascadeViewProjections[i].m
		);

		if (instanced) {
			// One instanced draw per contiguous run of casters sharing a mesh.
			GLMesh* runMesh = nullptr;
			auto flushRun = [&]() {
				if (!runMesh || m_shadowInstanceModels.empty()) {
					m_shadowInstanceModels.clear();
					runMesh = nullptr;
					return;
				}
				setupAttribs(AttribLayout::Shadow, runMesh->vertexBuffer);
				setArrayBuffer(m_shadowShader->instanceBuffer);
				glBufferData(
					GL_ARRAY_BUFFER,
					static_cast<std::ptrdiff_t>(m_shadowInstanceModels.size() * sizeof(Mat4)),
					m_shadowInstanceModels.data(), GL_DYNAMIC_DRAW
				);
				for (int k = 0; k < 4; ++k) {
					glEnableVertexAttribArray(1 + k);
					glVertexAttribPointer(
						1 + k, 4, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(sizeof(Mat4)),
						reinterpret_cast<void*>(static_cast<std::intptr_t>(k * 4 * sizeof(float)))
					);
					shadowVertexAttribDivisor(1 + k, 1);
				}
				setElementBuffer(runMesh->indexBuffer);
				shadowDrawElementsInstanced(
					GL_TRIANGLES, runMesh->indexCount, GL_UNSIGNED_INT, nullptr,
					static_cast<GLsizei>(m_shadowInstanceModels.size())
				);
				m_shadowInstanceModels.clear();
				runMesh = nullptr;
			};
			for (const ShadowCaster& caster : casters) {
				if (caster.maxX < boundsMinX[i] || caster.minX > boundsMaxX[i] ||
					caster.maxY < boundsMinY[i] || caster.minY > boundsMaxY[i]) {
					continue;
				}
				if (runMesh && runMesh != caster.glMesh) {
					flushRun();
				}
				runMesh = caster.glMesh;
				m_shadowInstanceModels.push_back(caster.mesh->transform);
			}
			flushRun();
		}
		else {
			for (const ShadowCaster& caster : casters) {
				if (caster.maxX < boundsMinX[i] || caster.minX > boundsMaxX[i] ||
					caster.maxY < boundsMinY[i] || caster.minY > boundsMaxY[i]) {
					continue;
				}
				glUniformMatrix4fv(m_shadowShader->model, 1, GL_FALSE, caster.mesh->transform.m);
				setupAttribs(AttribLayout::Shadow, caster.glMesh->vertexBuffer);
				setElementBuffer(caster.glMesh->indexBuffer);
				glDrawElements(GL_TRIANGLES, caster.glMesh->indexCount, GL_UNSIGNED_INT, nullptr);
			}
		}
	}

	if (instanced) {
		for (int k = 1; k <= 4; ++k) {
			shadowVertexAttribDivisor(k, 0);
			glDisableVertexAttribArray(k);
		}
		m_attribStateValid = false;
	}

	setPolygonOffset(0.0f, 0.0f);
	glDisable(GL_SCISSOR_TEST);
	if (m_sceneFramebuffer) {
		shadowBindFramebuffer(GL_FRAMEBUFFER, m_sceneFramebuffer);
		glViewport(0, 0, m_renderWidth, m_renderHeight);
	}
	else {
		shadowBindFramebuffer(GL_FRAMEBUFFER, 0);
		glViewport(0, 0, m_viewportWidth, m_viewportHeight);
	}
	glClearColor(m_camera.clearColor.r, m_camera.clearColor.g, m_camera.clearColor.b, m_camera.clearColor.a);
	m_shadowsActive = true;
}

void GLRenderer::renderStencilShadows()
{
	if (!m_stencilShader || !m_stencilShader->volumeProgram || !m_stencilShader->modulateProgram ||
		m_stencilBits <= 0) {
		return;
	}

	Vec3 direction = m_light.direction.normalized();
	if (direction.length() < 0.001f) {
		direction = Vec3(0.0f, -1.0f, 0.0f);
	}
	// OGRE extrudes shadow volumes to infinity for directional lights. A
	// single far point well beyond the far plane gives the same result and
	// avoids duplicated far vertices and dark caps.
	const float extrusion = std::max(10000.0f, m_camera.farPlane * 4.0f);
	const Vec3 farPoint = m_camera.position - direction * extrusion;

	std::vector<Vec3>& volume = m_stencilVolumeVertices;
	volume.clear();
	constexpr std::size_t maxVolumeVertices = 1000000;
	std::vector<Vec3>& worldPositions = m_shadowWorldPositions;
	std::vector<unsigned char>& facing = m_shadowFacing;

	for (const PendingMesh& pending : m_pendingMeshes) {
		if (volume.size() >= maxVolumeVertices || pending.lines || pending.transient || !pending.mesh ||
			pending.material.unlit || !pending.material.castShadows || !pending.material.depthWrite ||
			pending.material.blend != BlendMode::None) {
			continue;
		}
		GLMesh* glMesh = static_cast<GLMesh*>(pending.mesh.get());
		const ShadowGeometry* geometry = glMesh ? glMesh->shadowGeometry.get() : nullptr;
		if (!geometry || geometry->indices.empty()) {
			continue;
		}

		worldPositions.resize(geometry->positions.size());
		for (std::size_t i = 0; i < geometry->positions.size(); ++i) {
			worldPositions[i] = transformPoint(pending.transform, geometry->positions[i]);
		}

		const std::size_t triangleCount = geometry->indices.size() / 3;
		facing.assign(triangleCount, 0);
		for (std::size_t triangle = 0; triangle < triangleCount; ++triangle) {
			const std::uint32_t i0 = geometry->indices[triangle * 3 + 0];
			const std::uint32_t i1 = geometry->indices[triangle * 3 + 1];
			const std::uint32_t i2 = geometry->indices[triangle * 3 + 2];
			if (i0 >= worldPositions.size() || i1 >= worldPositions.size() || i2 >= worldPositions.size()) {
				continue;
			}
			const Vec3 normal = cross(worldPositions[i1] - worldPositions[i0], worldPositions[i2] - worldPositions[i0]);
			facing[triangle] = dot(normal, direction) > 0.0f ? 1 : 0;
		}

		for (const ShadowGeometry::Edge& edge : geometry->edges) {
			if (volume.size() + 3 > maxVolumeVertices || edge.face[0] >= static_cast<int>(triangleCount)) {
				break;
			}
			const bool front = facing[edge.face[0]] != 0;
			const bool silhouette = edge.face[1] < 0 ? front : front != (facing[edge.face[1]] != 0);
			if (!silhouette || edge.vertex[0] >= worldPositions.size() || edge.vertex[1] >= worldPositions.size()) {
				continue;
			}
			const Vec3& a = worldPositions[edge.vertex[0]];
			const Vec3& b = worldPositions[edge.vertex[1]];
			// Keep the side wall wound outwards, as OGRE's generateShadowVolume
			// does: swap the edge when its first triangle faces away from the light.
			if (front) {
				volume.push_back(b);
				volume.push_back(a);
			}
			else {
				volume.push_back(a);
				volume.push_back(b);
			}
			volume.push_back(farPoint);
		}

		// Z-fail needs the light-facing cap so volumes stay closed when the
		// light (or the near clip plane) cuts through the caster.
		for (std::size_t triangle = 0; triangle < triangleCount && volume.size() + 3 <= maxVolumeVertices;
			 ++triangle) {
			if (!facing[triangle]) {
				continue;
			}
			const std::uint32_t i0 = geometry->indices[triangle * 3 + 0];
			const std::uint32_t i1 = geometry->indices[triangle * 3 + 1];
			const std::uint32_t i2 = geometry->indices[triangle * 3 + 2];
			if (i0 >= worldPositions.size() || i1 >= worldPositions.size() || i2 >= worldPositions.size()) {
				continue;
			}
			volume.push_back(worldPositions[i0]);
			volume.push_back(worldPositions[i1]);
			volume.push_back(worldPositions[i2]);
		}
	}

	if (volume.empty()) {
		return;
	}

	// Depth-fail counting: back faces increment and front faces decrement the
	// stencil wherever the volume is behind already-rendered geometry.
	glEnable(GL_STENCIL_TEST);
	glStencilFunc(GL_ALWAYS, 0, 0xFF);
	glStencilMask(0xFF);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
	setDepthTest(true);
	setDepthWrite(false);
	applyBlendMode(BlendMode::None);
	setPolygonOffset(1.0f, 1.0f);
	glDepthFunc(GL_LESS);

	useProgramCached(m_stencilShader->volumeProgram);
	glUniformMatrix4fv(m_stencilShader->volumeViewProjection, 1, GL_FALSE, m_viewProjection.m);
	setArrayBuffer(m_stencilShader->volumeBuffer);
	glBufferData(
		GL_ARRAY_BUFFER, static_cast<std::ptrdiff_t>(volume.size() * sizeof(Vec3)), volume.data(), GL_DYNAMIC_DRAW
	);
	setupAttribs(AttribLayout::Position, m_stencilShader->volumeBuffer);
	setElementBuffer(0);

	const bool twoSided = loadStencilFunctions();
	if (twoSided) {
		setCullEnabled(false);
		stencilOpSeparate(GL_FRONT, GL_KEEP, GL_DECR_WRAP, GL_KEEP);
		stencilOpSeparate(GL_BACK, GL_KEEP, GL_INCR_WRAP, GL_KEEP);
		glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(volume.size()));
		m_statistics.drawCalls++;
	}
	else {
		// Same result as the two-sided op on drivers without glStencilOpSeparate:
		// draw back faces, then front faces with opposite depth-fail ops.
		setCullEnabled(true);
		glCullFace(GL_FRONT);
		glStencilOp(GL_KEEP, GL_INCR_WRAP, GL_KEEP);
		glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(volume.size()));
		glCullFace(GL_BACK);
		glStencilOp(GL_KEEP, GL_DECR_WRAP, GL_KEEP);
		glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(volume.size()));
		m_statistics.drawCalls += 2;
	}
	m_statistics.triangles += static_cast<std::uint64_t>(volume.size() / 3) * (twoSided ? 1 : 2);
	m_statistics.stateChanges++;

	// OGRE's modulative stencil pass: darken exactly the shadowed pixels,
	// without depth testing, after the opaque scene and before transparents.
	glStencilFunc(GL_NOTEQUAL, 0, 0xFF);
	glStencilMask(0);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	setDepthTest(false);
	setDepthWrite(false);
	setCullEnabled(false);
	setPolygonOffset(0.0f, 0.0f);
	glEnable(GL_BLEND);
	glBlendFunc(GL_DST_COLOR, GL_ZERO);

	useProgramCached(m_stencilShader->modulateProgram);
	glUniform4f(m_stencilShader->shadowColor, 0.5f, 0.5f, 0.5f, 1.0f);
	setArrayBuffer(m_stencilShader->quadBuffer);
	setupAttribs(AttribLayout::Position, m_stencilShader->quadBuffer);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	m_statistics.drawCalls++;

	glDisable(GL_BLEND);
	glDisable(GL_STENCIL_TEST);
	glStencilMask(0xFF);
	glStencilFunc(GL_ALWAYS, 0, 0xFF);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	glDepthFunc(GL_LEQUAL);
	glCullFace(GL_BACK);
	// The blend state was changed behind the renderer's state cache.
	invalidateStateCache();
	setDepthTest(true);
	setDepthWrite(true);
	setCullEnabled(true);
}

void GLRenderer::endFrame()
{
	if (!m_initialised) {
		return;
	}
	const bool profileRender = std::getenv("RBX_PROFILE_RENDER") != nullptr;
	const auto renderStart = std::chrono::steady_clock::now();
	m_context.makeCurrent();

	m_shadowsActive = false;
	const bool wantShadows = m_light.shadowsEnabled && m_light.shadowTechnique != ShadowTechnique::None;
	const bool wantStencil = wantShadows && m_light.shadowTechnique == ShadowTechnique::Stencil;
	const bool stencilShadows = wantStencil && m_stencilBits > 0 && m_stencilShader &&
		m_stencilShader->volumeProgram && m_stencilShader->modulateProgram;
	if (wantStencil && !stencilShadows && !m_stencilWarningShown) {
		StandardOut::singleton()->print(
			MESSAGE_WARNING, "OpenGL renderer: stencil shadows unavailable, using shadow maps"
		);
		m_stencilWarningShown = true;
	}
	if (!stencilShadows && wantShadows && m_shadowMap.framebuffer && !m_pendingMeshes.empty()) {
		renderShadowPass();
	}
	// Frame-constant uniforms (view/projection, light, cascade atlas) are
	// uploaded once here; per-draw state lives in drawIndexed.
	if (!m_pendingMeshes.empty()) {
		uploadFrameUniforms();
	}

	// Adornments are submitted before the scene, so submission order is not
	// draw order: opaque draws first (depth resolves either way), then
	// transparent draws back-to-front so parts cannot paint over a nearer
	// forcefield/waypoint and nearer transparents blend over farther ones.
	// Keys are computed once (O(n)) instead of per comparison (O(n log n)).
	const Vec3& cameraPosition = m_camera.position;
	for (PendingMesh& pending : m_pendingMeshes) {
		float dx = pending.transform.m[12] - cameraPosition.x;
		float dy = pending.transform.m[13] - cameraPosition.y;
		float dz = pending.transform.m[14] - cameraPosition.z;
		pending.sortDistanceSq = dx * dx + dy * dy + dz * dz;
	}
	auto opaqueFirst = m_pendingMeshes.end();
	if (!m_pendingMeshes.empty()) {
		opaqueFirst = std::stable_partition(
			m_pendingMeshes.begin(), m_pendingMeshes.end(),
			[](const PendingMesh& pending) { return pending.material.blend == BlendMode::None && !pending.lines; }
		);
		std::stable_sort(
			opaqueFirst, m_pendingMeshes.end(),
			[](const PendingMesh& a, const PendingMesh& b) { return a.sortDistanceSq > b.sortDistanceSq; }
		);
		// Reordering opaque draws is only safe when every opaque material
		// writes and tests depth; then grouping by mesh+texture collapses
		// buffer and texture binds without changing the image.
		bool depthOrdered = true;
		for (auto it = m_pendingMeshes.begin(); it != opaqueFirst; ++it) {
			if (!it->material.depthWrite || !it->material.depthTest) {
				depthOrdered = false;
				break;
			}
		}
		if (depthOrdered) {
			std::stable_sort(
				m_pendingMeshes.begin(), opaqueFirst,
				[](const PendingMesh& a, const PendingMesh& b) {
					if (a.mesh.get() != b.mesh.get()) {
						return std::less<const Mesh*>()(a.mesh.get(), b.mesh.get());
					}
					if (a.material.texture.get() != b.material.texture.get()) {
						return std::less<const Texture*>()(a.material.texture.get(), b.material.texture.get());
					}
					// Front-to-back within the group so early-z culls overdraw.
					return a.sortDistanceSq < b.sortDistanceSq;
				}
			);
		}
	}

	for (auto it = m_pendingMeshes.begin(); it != m_pendingMeshes.end(); ++it) {
		if (it == opaqueFirst) {
			if (stencilShadows) {
				renderStencilShadows();
			}
			drawSky();
		}
		const PendingMesh& pending = *it;
		if (pending.shadowOnly) {
			continue;
		}
		unsigned int vertexBuffer = 0;
		unsigned int indexBuffer = 0;
		unsigned int indexCount = 0;
		if (pending.transient) {
			if (pending.cpuVertices.empty() || pending.cpuIndices.empty() || !m_streamVertexBuffer) {
				continue;
			}
			// Orphan per draw: the previous contents may still be in flight.
			setArrayBuffer(m_streamVertexBuffer);
			glBufferData(
				GL_ARRAY_BUFFER,
				static_cast<std::ptrdiff_t>(pending.cpuVertices.size() * sizeof(Vertex)), pending.cpuVertices.data(),
				GL_DYNAMIC_DRAW
			);
			setElementBuffer(m_streamIndexBuffer);
			glBufferData(
				GL_ELEMENT_ARRAY_BUFFER,
				static_cast<std::ptrdiff_t>(pending.cpuIndices.size() * sizeof(std::uint32_t)),
				pending.cpuIndices.data(), GL_DYNAMIC_DRAW
			);
			// Attrib pointers captured here reference the streamed buffer;
			// the pointer state is per-buffer, not per-upload, so the cached
			// layout stays valid for the next persistent mesh only when its
			// buffer differs (setupAttribs re-points on buffer change).
			vertexBuffer = m_streamVertexBuffer;
			indexBuffer = m_streamIndexBuffer;
			indexCount = static_cast<unsigned int>(pending.cpuIndices.size());
		}
		else {
			if (!pending.mesh) {
				continue;
			}
			GLMesh* glMesh = static_cast<GLMesh*>(pending.mesh.get());
			vertexBuffer = glMesh->vertexBuffer;
			indexBuffer = glMesh->indexBuffer;
			indexCount = static_cast<unsigned int>(glMesh->indexCount);
		}
		drawIndexed(
			vertexBuffer, indexBuffer, indexCount, pending.transform, pending.material,
			pending.material.useVertexColor || pending.lines, pending.lines
		);
	}
	// Sky goes after opaque geometry (depth-tested, see drawSky) and before
	// transparents compositing over it; this covers the no-transparent case.
	if (opaqueFirst == m_pendingMeshes.end()) {
		drawSky();
	}
	m_pendingMeshes.clear();

	// Present the internally scaled scene, then draw 2D at native resolution.
	if (m_sceneFramebuffer) {
		shadowBindFramebuffer(GL_READ_FRAMEBUFFER, m_sceneFramebuffer);
		shadowBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
		blitFramebuffer(
			0, 0, m_renderWidth, m_renderHeight, 0, 0, m_viewportWidth, m_viewportHeight, GL_COLOR_BUFFER_BIT,
			GL_LINEAR
		);
		shadowBindFramebuffer(GL_FRAMEBUFFER, 0);
	}

	flushSprites();
	m_inFrame = false;
	m_shadowsActive = false;

	applyBlendMode(BlendMode::None);
	setDepthTest(true);
	setDepthWrite(true);

	if (profileRender) {
		static double totalMs = 0.0;
		static int frames = 0;
		totalMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - renderStart).count();
		if (++frames >= 120) {
			std::fprintf(stderr, "[RBX_PROFILE_RENDER] %.2f ms/frame (endFrame CPU, %d draws, %d tris)\n",
				totalMs / frames, m_statistics.drawCalls, m_statistics.triangles);
			totalMs = 0.0;
			frames = 0;
		}
	}
}

void GLRenderer::swapBuffers()
{
	if (m_initialised) {
		const bool profileSwap = std::getenv("RBX_PROFILE_SWAP") != nullptr;
		const auto swapStart = std::chrono::steady_clock::now();
		m_context.swapBuffers();
		if (profileSwap) {
			static double totalMs = 0.0;
			static int frames = 0;
			totalMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - swapStart).count();
			if (++frames >= 120) {
				std::fprintf(stderr, "[RBX_PROFILE_SWAP] %.2f ms/frame (swap CPU)\n", totalMs / frames);
				totalMs = 0.0;
				frames = 0;
			}
		}
		if (std::getenv("RBX_PROFILE_FPS")) {
			static std::chrono::steady_clock::time_point last;
			static double totalMs = 0.0;
			static int frames = 0;
			const auto now = std::chrono::steady_clock::now();
			if (last.time_since_epoch().count() != 0) {
				const double intervalMs = std::chrono::duration<double, std::milli>(now - last).count();
				totalMs += intervalMs;
				const bool profileHist = std::getenv("RBX_PROFILE_HIST") != nullptr;
				static int fast = 0, normal = 0, slow = 0, verySlow = 0;
				if (profileHist) {
					if (intervalMs < 15.0) ++fast;
					else if (intervalMs < 18.5) ++normal;
					else if (intervalMs < 30.0) ++slow;
					else ++verySlow;
				}
				if (++frames >= 120) {
					double frameMs = totalMs / frames;
					std::fprintf(stderr, "[RBX_PROFILE_FPS] %.1f fps (%.2f ms/frame)\n", 1000.0 / frameMs, frameMs);
					if (profileHist) {
						std::fprintf(stderr, "[RBX_PROFILE_HIST] <15ms:%d 15-18.5ms:%d 18.5-30ms:%d >30ms:%d\n", fast, normal, slow, verySlow);
						fast = normal = slow = verySlow = 0;
					}
					totalMs = 0.0;
					frames = 0;
				}
			}
			last = now;
		}
	}
}

void GLRenderer::drawSky()
{
	if (!m_skyBox || !m_skyShader || !m_skyShader->program) {
		return;
	}

	useProgramCached(m_skyShader->program);
	glUniformMatrix4fv(m_skyShader->viewProjection, 1, GL_FALSE, m_skyViewProjection.m);
	glUniform3f(m_skyShader->cameraPosition, m_camera.position.x, m_camera.position.y, m_camera.position.z);
	float scale = std::max(m_camera.farPlane * 0.45f, 100.0f);
	glUniform1f(m_skyShader->scale, scale);
	glUniform1i(m_skyShader->sky, 0);

	bindTextureCached(0, GL_TEXTURE_CUBE_MAP, m_skyBox);

	// Drawn after opaque geometry: depth testing culls sky fragments behind
	// the scene before shading. The cube sits inside the far plane, so the
	// LEQUAL test from beginFrame passes only where nothing opaque wrote.
	glDepthFunc(GL_LEQUAL);
	setDepthTest(true);
	setDepthWrite(false);
	// The camera is inside the cube: cull the outward-facing triangles so each
	// direction is covered by exactly one face (no overdraw or seams).
	setCullEnabled(true);
	applyBlendMode(BlendMode::None);

	setupAttribs(AttribLayout::Sky, m_skyShader->cubeVertexBuffer);
	setElementBuffer(m_skyShader->cubeIndexBuffer);
	glDrawElements(GL_TRIANGLES, m_skyShader->cubeIndexCount, GL_UNSIGNED_INT, nullptr);

	setDepthWrite(true);
	setDepthTest(true);
	setCullEnabled(true);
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

void GLRenderer::setCelestialTextures(const TextureRef& sun, const TextureRef& moon, const TextureRef& sunRays)
{
	// Textures arrive already uploaded by loadTexture; only the refs are kept.
	m_sunTexture = sun;
	m_moonTexture = moon;
	m_sunRaysTexture = sunRays;
}

void GLRenderer::ensureCelestialMeshes()
{
	if (!m_billboardMesh) {
		MeshData quad;
		const float positions[4][3] = {{-0.5f, -0.5f, 0.0f}, {0.5f, -0.5f, 0.0f}, {0.5f, 0.5f, 0.0f}, {-0.5f, 0.5f, 0.0f}};
		const float uvs[4][2] = {{0.0f, 1.0f}, {1.0f, 1.0f}, {1.0f, 0.0f}, {0.0f, 0.0f}};
		for (int i = 0; i < 4; ++i) {
			Vertex vertex;
			vertex.x = positions[i][0];
			vertex.y = positions[i][1];
			vertex.z = positions[i][2];
			vertex.nz = 1.0f;
			vertex.u = uvs[i][0];
			vertex.v = uvs[i][1];
			quad.vertices.push_back(vertex);
		}
		quad.indices = {0, 1, 2, 0, 2, 3};
		m_billboardMesh = createMesh(quad);
	}

	if (!m_starsMesh) {
		// 3000 tangent-plane quads on a unit sphere, mirroring RbxSky's starfield
		// distribution (brightness = uniform^2 + 0.3) without its real.str file.
		MeshData stars;
		std::mt19937 rng(1234);
		std::uniform_real_distribution<float> unit(0.0f, 1.0f);
		std::uniform_real_distribution<float> angleDist(0.0f, 2.0f * 3.14159265f);
		for (int i = 0; i < 3000; ++i) {
			const float z = 2.0f * unit(rng) - 1.0f;
			const float theta = angleDist(rng);
			const float r = std::sqrt(std::max(0.0f, 1.0f - z * z));
			const Vec3 position(r * std::cos(theta), z, r * std::sin(theta));
			const float brightness = unit(rng) * unit(rng) + 0.3f;
			const float gray = std::min(brightness / 1.3f, 1.0f);
			const float half = 0.0008f * (0.7f + brightness);
			const Vec3 reference = std::abs(position.y) < 0.9f ? Vec3(0.0f, 1.0f, 0.0f) : Vec3(1.0f, 0.0f, 0.0f);
			const Vec3 tangent1 = cross(position, reference).normalized();
			const Vec3 tangent2 = cross(position, tangent1);
			const std::uint32_t base = static_cast<std::uint32_t>(stars.vertices.size());
			const Vec3 corners[4] = {position - tangent1 * half - tangent2 * half,
				position + tangent1 * half - tangent2 * half, position + tangent1 * half + tangent2 * half,
				position - tangent1 * half + tangent2 * half};
			for (const Vec3& corner : corners) {
				Vertex vertex;
				vertex.x = corner.x;
				vertex.y = corner.y;
				vertex.z = corner.z;
				vertex.nx = position.x;
				vertex.ny = position.y;
				vertex.nz = position.z;
				vertex.color = packColor(Color4(gray, gray, gray, 1.0f));
				stars.vertices.push_back(vertex);
			}
			stars.indices.insert(stars.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
		}
		m_starsMesh = createMesh(stars);
	}
}

void GLRenderer::drawCelestials()
{
	if (!m_initialised || (!m_sunTexture && !m_moonTexture && !m_sunRaysTexture && !m_light.starsVisible)) {
		return;
	}
	ensureCelestialMeshes();
	if (!m_billboardMesh) {
		return;
	}

	// Same centre distance as the sky cube; OGRE ratios are against its 2700.
	const float skyScale = std::max(m_camera.farPlane * 0.45f, 100.0f);
	const float* view = m_camera.view.m;
	const Vec3 right(view[0], view[4], view[8]);
	const Vec3 up(view[1], view[5], view[9]);
	const Vec3 forward(-view[2], -view[6], -view[10]);

	auto queueBillboard = [&](const TextureRef& texture, const Vec3& direction, float size, const Color4& color,
							  BlendMode blend) {
		if (!texture || direction.length() < 0.001f || size <= 0.0f) {
			return;
		}
		const Vec3 center = m_camera.position + direction.normalized() * skyScale;
		Material material;
		material.texture = texture;
		material.color = color;
		material.unlit = true;
		material.blend = blend;
		material.depthWrite = false;
		material.doubleSided = true;
		drawMesh(m_billboardMesh, material, Mat4::fromBasis(right * size, up * size, forward * size, center), false);
	};

	const float clampedDegrees = std::clamp(m_light.sunAngularSize, 0.0f, 179.0f);
	const float sunSize = 2.0f * skyScale * std::tan(clampedDegrees * 3.14159265f / 360.0f);
	queueBillboard(m_sunTexture, m_light.sunPosition, sunSize, m_light.sunTint, BlendMode::Additive);
	if (m_light.sunRaysAlpha > 0.0f) {
		const float alpha = m_light.sunRaysAlpha;
		queueBillboard(
			m_sunRaysTexture, m_light.sunPosition, sunSize, Color4(alpha, alpha, alpha, alpha),
			BlendMode::Additive
		);
	}
	const float moonBrightness = m_light.moonBrightness;
	queueBillboard(
		m_moonTexture, m_light.moonPosition, skyScale * (500.0f / 2700.0f),
		Color4(moonBrightness, moonBrightness, moonBrightness, 1.0f), BlendMode::Additive
	);

	if (m_light.starsVisible && m_starsMesh) {
		const float starScale = skyScale * (1000.0f / 2700.0f);
		Material material;
		material.color = Color4::white();
		material.unlit = true;
		material.useVertexColor = true;
		material.blend = BlendMode::Alpha;
		material.depthWrite = false;
		material.doubleSided = true;
		drawMesh(
			m_starsMesh, material,
			Mat4::fromBasis(
				Vec3(starScale, 0.0f, 0.0f), Vec3(0.0f, starScale, 0.0f), Vec3(0.0f, 0.0f, starScale),
				m_camera.position
			),
			false
		);
	}
}

void GLRenderer::invalidateStateCache()
{
	m_currentProgram = 0;
	m_boundTextureIds = {~0u, ~0u, ~0u};
	m_boundTextureTargets = {0, 0, 0};
	m_activeTextureUnit = -1;
	m_boundArrayBuffer = ~0u;
	m_boundElementBuffer = ~0u;
	m_attribStateValid = false;
	m_depthTestValid = false;
	m_depthWriteValid = false;
	m_cullValid = false;
	m_polygonOffsetValid = false;
	m_blendValid = false;
}

void GLRenderer::useProgramCached(unsigned int program)
{
	if (program != m_currentProgram) {
		glUseProgram(program);
		m_currentProgram = program;
	}
}

void GLRenderer::bindTextureCached(int unit, unsigned int target, unsigned int id)
{
	if (unit < 0 || unit > 2) {
		return;
	}
	if (m_boundTextureIds[unit] == id && m_boundTextureTargets[unit] == target) {
		return;
	}
	if (m_activeTextureUnit != unit) {
		glActiveTexture(GL_TEXTURE0 + unit);
		m_activeTextureUnit = unit;
	}
	glBindTexture(target, id);
	m_boundTextureIds[unit] = id;
	m_boundTextureTargets[unit] = target;
	m_statistics.textureSwitches++;
}

void GLRenderer::setArrayBuffer(unsigned int buffer)
{
	if (buffer != m_boundArrayBuffer) {
		glBindBuffer(GL_ARRAY_BUFFER, buffer);
		m_boundArrayBuffer = buffer;
	}
}

void GLRenderer::setElementBuffer(unsigned int buffer)
{
	if (buffer != m_boundElementBuffer) {
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffer);
		m_boundElementBuffer = buffer;
	}
}

void GLRenderer::setupAttribs(AttribLayout layout, unsigned int vertexBuffer)
{
	setArrayBuffer(vertexBuffer);
	if (m_attribStateValid && m_attribLayout == layout && m_attribBuffer == vertexBuffer) {
		return;
	}
	const GLsizei stride =
		layout == AttribLayout::Position ? static_cast<GLsizei>(sizeof(Vec3)) : static_cast<GLsizei>(sizeof(Vertex));
	auto attrib = [stride](int index, GLint size, GLenum type, GLboolean normalized, std::size_t offset) {
		glEnableVertexAttribArray(index);
		glVertexAttribPointer(index, size, type, normalized, stride, reinterpret_cast<void*>(offset));
	};
	switch (layout) {
	case AttribLayout::Mesh:
		attrib(0, 3, GL_FLOAT, GL_FALSE, offsetof(Vertex, x));
		attrib(1, 3, GL_FLOAT, GL_FALSE, offsetof(Vertex, nx));
		attrib(2, 2, GL_FLOAT, GL_FALSE, offsetof(Vertex, u));
		attrib(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(Vertex, color));
		break;
	case AttribLayout::Shadow:
	case AttribLayout::Sky:
		attrib(0, 3, GL_FLOAT, GL_FALSE, offsetof(Vertex, x));
		glDisableVertexAttribArray(1);
		glDisableVertexAttribArray(2);
		glDisableVertexAttribArray(3);
		break;
	case AttribLayout::Position:
		attrib(0, 3, GL_FLOAT, GL_FALSE, 0);
		glDisableVertexAttribArray(1);
		glDisableVertexAttribArray(2);
		glDisableVertexAttribArray(3);
		break;
	case AttribLayout::Sprite:
		attrib(0, 2, GL_FLOAT, GL_FALSE, offsetof(Vertex, x));
		attrib(1, 2, GL_FLOAT, GL_FALSE, offsetof(Vertex, u));
		attrib(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(Vertex, color));
		glDisableVertexAttribArray(3);
		break;
	}
	m_attribLayout = layout;
	m_attribBuffer = vertexBuffer;
	m_attribStateValid = true;
}

void GLRenderer::setDepthTest(bool enabled)
{
	if (!m_depthTestValid || m_depthTest != enabled) {
		if (enabled) {
			glEnable(GL_DEPTH_TEST);
		}
		else {
			glDisable(GL_DEPTH_TEST);
		}
		m_depthTest = enabled;
		m_depthTestValid = true;
	}
}

void GLRenderer::setDepthWrite(bool enabled)
{
	if (!m_depthWriteValid || m_depthWrite != enabled) {
		glDepthMask(enabled ? GL_TRUE : GL_FALSE);
		m_depthWrite = enabled;
		m_depthWriteValid = true;
	}
}

void GLRenderer::setCullEnabled(bool enabled)
{
	if (!m_cullValid || m_cullEnabled != enabled) {
		if (enabled) {
			glEnable(GL_CULL_FACE);
		}
		else {
			glDisable(GL_CULL_FACE);
		}
		m_cullEnabled = enabled;
		m_cullValid = true;
	}
}

void GLRenderer::setPolygonOffset(float factor, float units)
{
	if (m_polygonOffsetValid && m_polygonOffsetFactor == factor && m_polygonOffsetUnits == units) {
		return;
	}
	if (factor == 0.0f && units == 0.0f) {
		glDisable(GL_POLYGON_OFFSET_FILL);
	}
	else {
		glEnable(GL_POLYGON_OFFSET_FILL);
		glPolygonOffset(factor, units);
	}
	m_polygonOffsetFactor = factor;
	m_polygonOffsetUnits = units;
	m_polygonOffsetValid = true;
}

void GLRenderer::applyBlendMode(BlendMode blend)
{
	if (m_blendValid && m_blendMode == blend) {
		return;
	}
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
	m_blendMode = blend;
	m_blendValid = true;
}

void GLRenderer::uploadFrameUniforms()
{
	if (!m_meshShader || !m_meshShader->program) {
		return;
	}
	useProgramCached(m_meshShader->program);
	MeshShader& shader = *m_meshShader;
	glUniformMatrix4fv(shader.viewProjection, 1, GL_FALSE, m_viewProjection.m);
	glUniform1i(shader.texture, 0);
	glUniform1i(shader.shadowMap, 1);
	glUniform1i(shader.envMap, 2);
	glUniform3f(shader.ambientTop, m_light.ambientTop.r, m_light.ambientTop.g, m_light.ambientTop.b);
	glUniform3f(shader.ambientBottom, m_light.ambientBottom.r, m_light.ambientBottom.g, m_light.ambientBottom.b);
	Vec3 sunDirection = m_light.direction.normalized();
	glUniform3f(shader.sunDirection, sunDirection.x, sunDirection.y, sunDirection.z);
	glUniform3f(shader.sunColor, m_light.color.r, m_light.color.g, m_light.color.b);
	glUniform3f(shader.cameraPosition, m_camera.position.x, m_camera.position.y, m_camera.position.z);
	glUniform1f(shader.shadowBias, m_light.shadowBias);
	glUniform1f(shader.shadowSlopeBias, m_light.shadowBetterBias ? m_light.shadowSlopeBias : 0.0f);
	glUniform1f(shader.shadowNormalBias, m_light.shadowBetterBias ? m_light.shadowNormalBias : 0.0f);
	float texelX = 1.0f / static_cast<float>(std::max(1, m_shadowMap.size * m_shadowMap.columns));
	float texelY = 1.0f / static_cast<float>(std::max(1, m_shadowMap.size * m_shadowMap.rows));
	glUniform2f(shader.shadowTexelSize, texelX, texelY);
	glUniform1i(shader.cascadeCount, m_activeCascadeCount);
	if (m_shadowsActive) {
		glUniformMatrix4fv(shader.cascadeViewProjection, 4, GL_FALSE, m_cascadeViewProjections[0].m);
		glUniform4f(
			shader.cascadeOffsetX, 0.0f, m_shadowMap.columns > 1 ? 1.0f : 0.0f, 0.0f,
			m_shadowMap.columns > 1 ? 1.0f : 0.0f
		);
		glUniform4f(
			shader.cascadeOffsetY, 0.0f, 0.0f, m_shadowMap.rows > 1 ? 1.0f : 0.0f,
			m_shadowMap.rows > 1 ? 1.0f : 0.0f
		);
		glUniform4f(
			shader.cascadeSplits, m_cascadeSplits[0], m_cascadeSplits[1], m_cascadeSplits[2],
			m_cascadeSplits[3]
		);
		glUniform2f(
			shader.cascadeUvScale, 1.0f / static_cast<float>(m_shadowMap.columns),
			1.0f / static_cast<float>(m_shadowMap.rows)
		);
		bindTextureCached(1, GL_TEXTURE_2D, m_shadowMap.texture);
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
		useProgramCached(m_meshShader->program);
		MeshShader& shader = *m_meshShader;
		glUniformMatrix4fv(shader.model, 1, GL_FALSE, transform.m);
		glUniform4f(shader.color, material.color.r, material.color.g, material.color.b, material.color.a);
		glUniform1i(shader.hasTexture, material.texture ? 1 : 0);
		glUniform1i(shader.unlit, material.unlit ? 1 : 0);
		glUniform1i(shader.useVertexColor, useVertexColor ? 1 : 0);
		glUniform1i(shader.alphaTest, material.alphaTest ? 1 : 0);
		glUniform1i(shader.shadowsEnabled, m_shadowsActive && !material.unlit ? 1 : 0);
		glUniform1f(shader.specular, material.specular);
		glUniform1f(shader.shininess, material.shininess);
		glUniform1f(shader.reflect, m_skyBox ? material.reflect : 0.0f);
		if (material.texture) {
			bindTextureCached(0, GL_TEXTURE_2D, static_cast<GLTexture*>(material.texture.get())->id);
		}
		if (material.reflect > 0.0f && m_skyBox) {
			bindTextureCached(2, GL_TEXTURE_CUBE_MAP, m_skyBox);
		}
	}

	setDepthTest(material.depthTest);
	setDepthWrite(material.depthWrite);
	setCullEnabled(!material.doubleSided);
	applyBlendMode(material.blend);
	setPolygonOffset(material.polygonOffset, material.polygonOffset);

	setupAttribs(AttribLayout::Mesh, vertexBuffer);
	setElementBuffer(indexBuffer);
	if (lines) {
		glDrawElements(GL_LINES, static_cast<GLsizei>(indexCount), GL_UNSIGNED_INT, nullptr);
	}
	else {
		glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(indexCount), GL_UNSIGNED_INT, nullptr);
	}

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

	Material material;
	material.color = color;
	material.unlit = true;
	material.useVertexColor = true;
	material.blend = blend;
	material.depthWrite = blend == BlendMode::None;

	PendingMesh pending;
	pending.transient = true;
	pending.cpuVertices = vertices;
	pending.cpuIndices = indices;
	pending.material = material;
	pending.transform = transform;
	m_pendingMeshes.push_back(std::move(pending));
}

void GLRenderer::drawLines(
	const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices, const Mat4& transform
)
{
	if (!m_initialised || vertices.empty() || indices.empty()) {
		return;
	}

	// The mesh shader is used with an unlit material; the caller already
	// supplied per-vertex colors.
	Material material;
	material.unlit = true;
	material.useVertexColor = true;
	material.blend = BlendMode::Alpha;
	material.depthWrite = false;

	PendingMesh pending;
	pending.transient = true;
	pending.lines = true;
	pending.cpuVertices = vertices;
	pending.cpuIndices = indices;
	pending.material = material;
	pending.transform = transform;
	m_pendingMeshes.push_back(std::move(pending));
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

	// 2D draws at native window resolution even when the 3D scene above
	// rendered into the scaled internal framebuffer.
	glViewport(0, 0, m_viewportWidth, m_viewportHeight);
	useProgramCached(m_spriteShader->program);
	glUniformMatrix4fv(m_spriteShader->projection, 1, GL_FALSE, projection.m);
	glUniform1i(m_spriteShader->texture, 0);
	setDepthTest(false);
	setDepthWrite(false);
	setCullEnabled(false);

	TextureRef currentTexture;
	BlendMode currentBlend = BlendMode::Alpha;
	std::vector<Vertex>& vertices = m_spriteVertices;
	std::vector<std::uint32_t>& indices = m_spriteIndices;
	vertices.clear();
	indices.clear();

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

	setDepthTest(true);
	setDepthWrite(true);
	setCullEnabled(true);
	applyBlendMode(BlendMode::None);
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
	bindTextureCached(0, GL_TEXTURE_2D, static_cast<GLTexture*>(texture.get())->id);

	setArrayBuffer(m_spriteShader->vertexBuffer);
	glBufferData(
		GL_ARRAY_BUFFER, static_cast<std::ptrdiff_t>(vertices.size() * sizeof(Vertex)), vertices.data(), GL_DYNAMIC_DRAW
	);
	setElementBuffer(0);

	setupAttribs(AttribLayout::Sprite, m_spriteShader->vertexBuffer);

	glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(indices.size()), GL_UNSIGNED_INT, indices.data());

	m_statistics.drawCalls++;
	m_statistics.triangles += indices.size() / 3;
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
