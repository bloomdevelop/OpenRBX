#ifndef RBXGRAPHICS_GRAPHICSTYPES_H
#define RBXGRAPHICS_GRAPHICSTYPES_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace RBX::Graphics {

struct Vec2
{
	float x = 0.0f;
	float y = 0.0f;

	Vec2() = default;
	Vec2(float x, float y) : x(x), y(y) {}
};

struct Vec3
{
	float x = 0.0f;
	float y = 0.0f;
	float z = 0.0f;

	Vec3() = default;
	Vec3(float x, float y, float z) : x(x), y(y), z(z) {}
	explicit Vec3(float v) : x(v), y(v), z(v) {}

	float operator[](int index) const { return (&x)[index]; }
	float& operator[](int index) { return (&x)[index]; }

	Vec3 operator+(const Vec3& other) const { return Vec3(x + other.x, y + other.y, z + other.z); }
	Vec3 operator-(const Vec3& other) const { return Vec3(x - other.x, y - other.y, z - other.z); }
	Vec3 operator*(float scale) const { return Vec3(x * scale, y * scale, z * scale); }
	Vec3 operator/(float scale) const { return Vec3(x / scale, y / scale, z / scale); }
	Vec3& operator+=(const Vec3& other)
	{
		x += other.x;
		y += other.y;
		z += other.z;
		return *this;
	}

	float length() const { return std::sqrt(x * x + y * y + z * z); }
	Vec3 normalized() const
	{
		float len = length();
		return len > 0.0f ? *this / len : Vec3();
	}
};

inline float dot(const Vec3& a, const Vec3& b)
{
	return a.x * b.x + a.y * b.y + a.z * b.z;
}

inline Vec3 cross(const Vec3& a, const Vec3& b)
{
	return Vec3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}

inline Vec3 min(const Vec3& a, const Vec3& b)
{
	return Vec3(std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z));
}

inline Vec3 max(const Vec3& a, const Vec3& b)
{
	return Vec3(std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z));
}

struct Color4
{
	float r = 1.0f;
	float g = 1.0f;
	float b = 1.0f;
	float a = 1.0f;

	Color4() = default;
	Color4(float r, float g, float b, float a = 1.0f) : r(r), g(g), b(b), a(a) {}

	static Color4 white() { return Color4(1.0f, 1.0f, 1.0f, 1.0f); }
	static Color4 black() { return Color4(0.0f, 0.0f, 0.0f, 1.0f); }
	static Color4 clear() { return Color4(0.0f, 0.0f, 0.0f, 0.0f); }

	Color4 operator*(const Color4& other) const
	{
		return Color4(r * other.r, g * other.g, b * other.b, a * other.a);
	}
};

inline std::uint32_t packColor(const Color4& color)
{
	std::uint32_t r = static_cast<std::uint32_t>(std::clamp(color.r, 0.0f, 1.0f) * 255.0f + 0.5f);
	std::uint32_t g = static_cast<std::uint32_t>(std::clamp(color.g, 0.0f, 1.0f) * 255.0f + 0.5f);
	std::uint32_t b = static_cast<std::uint32_t>(std::clamp(color.b, 0.0f, 1.0f) * 255.0f + 0.5f);
	std::uint32_t a = static_cast<std::uint32_t>(std::clamp(color.a, 0.0f, 1.0f) * 255.0f + 0.5f);
	return r | (g << 8) | (b << 16) | (a << 24);
}

/**
 Column-major 4x4 matrix, laid out exactly like the array expected by
 glUniformMatrix4fv(..., GL_FALSE, ...).
 */
struct Mat4
{
	float m[16] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
				   0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};

	static Mat4 identity() { return Mat4(); }

	Mat4 operator*(const Mat4& other) const
	{
		Mat4 result;
		for (int column = 0; column < 4; ++column) {
			for (int row = 0; row < 4; ++row) {
				result.m[column * 4 + row] = m[0 * 4 + row] * other.m[column * 4 + 0] +
											m[1 * 4 + row] * other.m[column * 4 + 1] +
											m[2 * 4 + row] * other.m[column * 4 + 2] +
											m[3 * 4 + row] * other.m[column * 4 + 3];
			}
		}
		return result;
	}

	// Builds a transform from a rotation expressed as three column vectors and a translation.
	static Mat4 fromBasis(const Vec3& x, const Vec3& y, const Vec3& z, const Vec3& translation)
	{
		Mat4 result;
		result.m[0] = x.x;
		result.m[1] = x.y;
		result.m[2] = x.z;
		result.m[3] = 0.0f;
		result.m[4] = y.x;
		result.m[5] = y.y;
		result.m[6] = y.z;
		result.m[7] = 0.0f;
		result.m[8] = z.x;
		result.m[9] = z.y;
		result.m[10] = z.z;
		result.m[11] = 0.0f;
		result.m[12] = translation.x;
		result.m[13] = translation.y;
		result.m[14] = translation.z;
		result.m[15] = 1.0f;
		return result;
	}

	// Right-handed view matrix matching gluLookAt (camera looks down -Z).
	static Mat4 lookAt(const Vec3& eye, const Vec3& target, const Vec3& up)
	{
		Vec3 z = eye - target;
		z = z.length() < 1e-6f ? Vec3(0.0f, 0.0f, 1.0f) : z.normalized();
		Vec3 x = cross(up, z);
		if (x.length() < 1e-6f) {
			// Up (nearly) parallel to the view direction: pick any
			// non-parallel reference instead of normalizing ~zero.
			const Vec3 fallbackUp = std::abs(z.y) > 0.95f ? Vec3(1.0f, 0.0f, 0.0f) : Vec3(0.0f, 1.0f, 0.0f);
			x = cross(fallbackUp, z);
		}
		x = x.normalized();
		Vec3 y = cross(z, x);

		Mat4 result;
		result.m[0] = x.x; result.m[4] = x.y; result.m[8]  = x.z; result.m[12] = -dot(x, eye);
		result.m[1] = y.x; result.m[5] = y.y; result.m[9]  = y.z; result.m[13] = -dot(y, eye);
		result.m[2] = z.x; result.m[6] = z.y; result.m[10] = z.z; result.m[14] = -dot(z, eye);
		return result;
	}

	static Mat4 perspective(float verticalFieldOfView, float aspectRatio, float nearPlane, float farPlane)
	{
		Mat4 result;
		std::fill(result.m, result.m + 16, 0.0f);
		float f = 1.0f / std::tan(verticalFieldOfView * 0.5f);
		result.m[0] = f / std::max(aspectRatio, 0.0001f);
		result.m[5] = f;
		result.m[10] = (farPlane + nearPlane) / (nearPlane - farPlane);
		result.m[11] = -1.0f;
		result.m[14] = (2.0f * farPlane * nearPlane) / (nearPlane - farPlane);
		return result;
	}

	static Mat4 ortho(float left, float right, float bottom, float top, float nearPlane, float farPlane)
	{
		Mat4 result;
		std::fill(result.m, result.m + 16, 0.0f);
		result.m[0] = 2.0f / (right - left);
		result.m[5] = 2.0f / (top - bottom);
		result.m[10] = -2.0f / (farPlane - nearPlane);
		result.m[12] = -(right + left) / (right - left);
		result.m[13] = -(top + bottom) / (top - bottom);
		result.m[14] = -(farPlane + nearPlane) / (farPlane - nearPlane);
		result.m[15] = 1.0f;
		return result;
	}
};

struct AABox
{
	Vec3 minimum;
	Vec3 maximum;

	AABox() = default;
	AABox(const Vec3& minimum, const Vec3& maximum) : minimum(minimum), maximum(maximum) {}

	bool isNull() const
	{
		return minimum.x > maximum.x || minimum.y > maximum.y || minimum.z > maximum.z;
	}

	Vec3 center() const { return (minimum + maximum) * 0.5f; }
	Vec3 size() const { return maximum - minimum; }

	float radius() const
	{
		Vec3 s = size();
		return s.length() * 0.5f;
	}
};

struct Rect
{
	float x0 = 0.0f;
	float y0 = 0.0f;
	float x1 = 0.0f;
	float y1 = 0.0f;

	Rect() = default;
	Rect(float x0, float y0, float x1, float y1) : x0(x0), y0(y0), x1(x1), y1(y1) {}

	static Rect xyxy(float x0, float y0, float x1, float y1) { return Rect(x0, y0, x1, y1); }
	static Rect xywh(float x, float y, float w, float h) { return Rect(x, y, x + w, y + h); }

	float width() const { return x1 - x0; }
	float height() const { return y1 - y0; }
	Vec2 center() const { return Vec2((x0 + x1) * 0.5f, (y0 + y1) * 0.5f); }
};

struct Camera
{
	Mat4 view;
	Mat4 projection;
	Vec3 position;
	float nearPlane = 5.0f;
	float farPlane = 5000.0f;
	Color4 clearColor = Color4(0.0f, 0.0f, 0.0f, 1.0f);

	Mat4 viewProjection() const { return projection * view; }
};

enum class ShadowTechnique
{
	None,
	ShadowMap,
	Stencil,
};

/** Local lights shaded per fragment; backends cap how many they honour. */
inline constexpr int kMaxLocalLights = 8;
/** Shadow-mapped local lights get one of these slots (nearest to the camera). */
inline constexpr int kMaxLocalShadowLights = 4;

enum class LocalLightType
{
	Point,
	Spot,
	Surface,
};

/**
 * A part-local light in world space. Point shines from position in every
 * direction. Spot shines along direction inside a cone of angleDegrees (the
 * full cone angle). Surface shines out of a rectangle centred on position
 * with axes right/up, half extents halfWidth/halfHeight, spread limited by
 * angleDegrees around direction.
 *
 * castShadows is the per-light opt-out: when false the light still
 * illuminates, but no shadow map or shadow volume is built for it in either
 * shadow mode. Range is the distance at which attenuation reaches zero.
 */
struct LocalLight
{
	LocalLightType type = LocalLightType::Point;
	Vec3 position;
	Vec3 direction = Vec3(0.0f, 0.0f, -1.0f); // spot/surface facing
	Vec3 right = Vec3(1.0f, 0.0f, 0.0f);       // surface rectangle axes
	Vec3 up = Vec3(0.0f, 1.0f, 0.0f);
	float halfWidth = 0.0f;   // surface only
	float halfHeight = 0.0f;  // surface only
	Color4 color = Color4::white();
	float brightness = 1.0f;
	float range = 8.0f;
	float angleDegrees = 70.0f; // spot/surface full cone angle
	bool castShadows = true;
};

struct Light
{
	Vec3 direction = Vec3(-0.3f, -0.8f, -0.4f); // direction toward the light
	Color4 color = Color4(1.0f, 1.0f, 1.0f, 1.0f);
	Color4 ambientTop = Color4(0.4f, 0.4f, 0.4f, 1.0f);
	Color4 ambientBottom = Color4(0.2f, 0.2f, 0.2f, 1.0f);

	// Celestial bodies, filled from sky parameters like OGRE's RbxSky.
	Vec3 sunPosition = Vec3(0.0f, 1.0f, 0.0f);
	Color4 sunTint = Color4(1.0f, 1.0f, 1.0f, 1.0f);
	float sunRaysAlpha = 0.0f;
	Vec3 moonPosition = Vec3(0.0f, -1.0f, 0.0f);
	float moonBrightness = 0.0f;
	bool starsVisible = false;
	float sunAngularSize = 21.0f; // degrees

	// ShadowsEnabled comes from the Lighting instance; the tuning below is client
	// RenderSettings, carried through the renderer.
	bool shadowsEnabled = true;
	ShadowTechnique shadowTechnique = ShadowTechnique::ShadowMap;
	int shadowMapSize = 2048;      // square depth texture resolution
	float shadowBias = 0.0005f;    // depth bias in normalized light-space depth
	float shadowDistance = 200.0f; // maximum distance from the camera covered by the shadow map
	bool shadowFrustumFit = true;  // fit the light frustum to the visible region instead of a fixed square
	bool shadowTexelSnap = true;   // align the light grid to whole shadow texels
	int shadowPcfQuality = 2;      // 0 hard, 1 hardware bilinear, 2 3x3 PCF, 3 5x5 PCF
	bool shadowBetterBias = true;  // slope-scaled depth bias + normal-offset bias
	float shadowSlopeBias = 0.001f; // extra normalized depth at grazing angles
	float shadowNormalBias = 0.05f; // receiver offset along its normal, in world units
	int shadowCascadeCount = 4;     // 1 = single map, 2-4 = cascaded maps with blended splits

	// Part-local lights collected for this frame (Point/Spot/Surface). They
	// are shaded in addition to the directional sun above and honour
	// shadowsEnabled/shadowTechnique like the sun does.
	std::vector<LocalLight> localLights;
};

enum class TextureFormat
{
	RGBA8,
	RGB8,
	Alpha8,
};

struct TextureDesc
{
	int width = 0;
	int height = 0;
	TextureFormat format = TextureFormat::RGBA8;
	// Source bytes per pixel when it differs from format (e.g. a 1-channel
	// grayscale image labelled RGB8). 0 = derive from format.
	int channels = 0;
	const void* pixels = nullptr;
	bool generateMipmaps = true;
	bool repeat = true;
	bool nearest = false;
};

enum class TextureFilter
{
	Nearest,
	Linear,
};

enum class TextureAddressMode
{
	Repeat,
	Clamp,
};

struct Vertex
{
	float x = 0.0f;
	float y = 0.0f;
	float z = 0.0f;
	float nx = 0.0f;
	float ny = 1.0f;
	float nz = 0.0f;
	float u = 0.0f;
	float v = 0.0f;
	std::uint32_t color = 0xffffffffu;
};

struct MeshData
{
	std::vector<Vertex> vertices;
	std::vector<std::uint32_t> indices;
	AABox bounds;
	bool hasBounds = false;
	std::string debugName;
};

enum class BlendMode
{
	None,
	Alpha,
	Additive,
};

struct Material
{
	std::shared_ptr<class Texture> texture;
	Color4 color = Color4::white();
	bool unlit = false;
	bool useVertexColor = false;
	bool castShadows = true;
	BlendMode blend = BlendMode::None;
	bool depthWrite = true;
	bool depthTest = true;
	bool doubleSided = false;
	bool alphaTest = false;
	float polygonOffset = 0.0f;
	float specular = 0.0f;
	float shininess = 0.0f;
	float reflect = 0.0f;

	// Light transmitted through this mesh's shadow. rgb is the part colour
	// scaled by its transparency (a tinted, partially lit shadow); a carries
	// the transparency itself so the renderer can tell a tinted caster from
	// an ordinary opaque silhouette (a == 0) without extra state.
	Color4 shadowColor = Color4(0.0f, 0.0f, 0.0f, 0.0f);
};

class Texture
{
public:
	virtual ~Texture() = default;

	virtual int width() const = 0;
	virtual int height() const = 0;
	virtual bool hasAlpha() const = 0;
};

using TextureRef = std::shared_ptr<Texture>;

class Mesh
{
public:
	virtual ~Mesh() = default;

	virtual const AABox& bounds() const = 0;
	virtual std::size_t triangleCount() const = 0;
};

using MeshRef = std::shared_ptr<Mesh>;

struct Statistics
{
	std::uint64_t drawCalls = 0;
	std::uint64_t triangles = 0;
	std::uint64_t stateChanges = 0;
	std::uint64_t textureSwitches = 0;
};

} // namespace RBX::Graphics

#endif // RBXGRAPHICS_GRAPHICSTYPES_H
