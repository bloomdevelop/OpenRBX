#include "v8datamodel/ProceduralSky.h"

#include <G3D/Color3.h>
#include <GLG3D/Sky.h>
#include <GLG3D/TextureFormat.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <thread>
#include <vector>

namespace RBX {

char sProceduralSky[] = "ProceduralSky";

using namespace Reflection;

BoundProp<G3D::Color3, 1> ProceduralSky::prop_SkyTint("SkyTint", "Appearance", &ProceduralSky::skyTint);

BoundProp<G3D::Color3, 1> ProceduralSky::prop_HorizonColor("HorizonColor", "Appearance", &ProceduralSky::horizonColor);

BoundProp<G3D::Color3, 1> ProceduralSky::prop_GroundColor("GroundColor", "Appearance", &ProceduralSky::groundColor);

BoundProp<float, 1> ProceduralSky::prop_SunSize("SunSize", "Appearance", &ProceduralSky::sunSize);

BoundProp<float, 1> ProceduralSky::prop_Exposure("Exposure", "Appearance", &ProceduralSky::exposure);

BoundProp<float, 1> ProceduralSky::prop_Turbidity("Turbidity", "Appearance", &ProceduralSky::turbidity);

namespace {

// ---------------------------------------------------------------------------
// Physical atmosphere constants. Keep in sync with the sky fragment shader
// in Client/Rendering/Graphics/GLRenderer.cpp, which evaluates the same
// integral per pixel. Units: kilometers, per-kilometer coefficients.
// ---------------------------------------------------------------------------
constexpr float kEarthRadius = 6371.0f;
constexpr float kAtmosphereTop = 100.0f;
constexpr float kRayleighScaleHeight = 8.0f;
constexpr float kAerosolScaleHeight = 1.2f;
constexpr float kOzoneScaleHeight = 25.0f;                                   // exponential approximation
constexpr std::array<float, 3> kRayleighBeta = {0.0058f, 0.0135f, 0.0331f};  // 680/550/440 nm
constexpr std::array<float, 3> kOzoneBeta = {0.00065f, 0.00181f, 0.000085f}; // Chappuis band
constexpr float kMieG = 0.76f;                                               // Henyey-Greenstein asymmetry
constexpr float kSolarIrradiance = 6.0f; // calibrated so noon zenith lands mid-blue after ACES
constexpr std::array<float, 3> kMultiScatter = {2.0f, 1.9f, 1.8f}; // spectral multiple-scattering approx
constexpr std::array<float, 3> kAmbientSpectrum = {0.030f, 0.055f, 0.105f};
constexpr std::array<float, 3> kGroundAlbedo = {0.25f, 0.20f, 0.15f};

constexpr int kViewSteps = 32;
constexpr int kSunSteps = 12;

// Pre-rework property defaults; tint scales are ratios against these.
constexpr std::array<float, 3> kDefaultSkyTint = {0.385f, 0.454f, 0.55f};
constexpr std::array<float, 3> kDefaultHorizonColor = {0.6463f, 0.6558f, 0.6708f};
constexpr std::array<float, 3> kDefaultGroundColor = {0.2f, 0.169f, 0.133f};

struct Vec3f
{
	float x = 0.0f;
	float y = 0.0f;
	float z = 0.0f;

	Vec3f operator+(const Vec3f& other) const { return {x + other.x, y + other.y, z + other.z}; }
	Vec3f operator*(float scale) const { return {x * scale, y * scale, z * scale}; }
};

float dot(const Vec3f& a, const Vec3f& b)
{
	return a.x * b.x + a.y * b.y + a.z * b.z;
}

float length(const Vec3f& v)
{
	return std::sqrt(dot(v, v));
}

Vec3f normalized(const Vec3f& v, const Vec3f& fallback)
{
	const float len = length(v);
	if (len < 1e-6f || !std::isfinite(len)) {
		return fallback;
	}
	return v * (1.0f / len);
}

float clampFloat(float v, float lo, float hi)
{
	return std::clamp(v, lo, hi);
}

float density(float heightKm, float scaleHeight)
{
	if (heightKm < 0.0f) {
		return 0.0f;
	}
	const float exponent = heightKm / scaleHeight;
	return exponent > 60.0f ? 0.0f : std::exp(-exponent);
}

float aerosolBeta(float turbidity)
{
	// Turbidity 2 (clear rural) -> 0.0038/km, 10 (hazy) -> 0.047/km.
	return 0.0012f * turbidity + 0.00035f * turbidity * turbidity;
}

// Nearest positive intersection of ray ro + t*rd with a sphere, or -1.
float raySphere(const Vec3f& ro, const Vec3f& rd, float radius)
{
	const float b = dot(ro, rd);
	const float c = dot(ro, ro) - radius * radius;
	const float disc = b * b - c;
	if (disc < 0.0f) {
		return -1.0f;
	}
	const float root = std::sqrt(disc);
	const float nearT = -b - root;
	if (nearT > 0.0f) {
		return nearT;
	}
	const float farT = -b + root;
	return farT > 0.0f ? farT : -1.0f;
}

// Sun transmittance depends on the local solar angle at the scattering
// point, not just altitude, so the CPU path precomputes a 2D table over
// (altitude, local mu) once per bake. The shader marches per sample
// instead. Earth shadow: the sun ray passes within one Earth radius of
// the centre ahead of the point.
constexpr int kSunTableHeights = 128;
constexpr int kSunTableMus = 48;
constexpr float kSunTableMuMin = -0.35f;

struct SunTable
{
	std::array<std::array<std::array<float, 3>, kSunTableMus>, kSunTableHeights> data{};
};

bool sunInShadow(const Vec3f& point, const Vec3f& sunDir)
{
	const float b = dot(point, sunDir);
	const float closestT = -b;
	if (closestT <= 0.0f) {
		return false;
	}
	const float closestDistSq = dot(point, point) - b * b;
	return closestDistSq < kEarthRadius * kEarthRadius;
}

SunTable buildSunTable(float turbidity)
{
	const float betaM = aerosolBeta(turbidity);
	SunTable table;

	for (int i = 0; i < kSunTableHeights; ++i) {
		const float frac = static_cast<float>(i) / (kSunTableHeights - 1);
		// Quadratic spacing (dense near the ground); the inverse in
		// sunTransmittance is then a sqrt instead of a pow.
		const float height = kAtmosphereTop * frac * frac;
		const Vec3f point{0.0f, kEarthRadius + height, 0.0f};

		for (int k = 0; k < kSunTableMus; ++k) {
			const float mu = kSunTableMuMin + (1.0f - kSunTableMuMin) * static_cast<float>(k) / (kSunTableMus - 1);
			const Vec3f sunDir{std::sqrt(std::max(0.0f, 1.0f - mu * mu)), mu, 0.0f};

			std::array<float, 3> transmittance = {0.0f, 0.0f, 0.0f};
			if (!sunInShadow(point, sunDir)) {
				const float path = raySphere(point, sunDir, kEarthRadius + kAtmosphereTop);
				if (path > 0.0f) {
					float odRayleigh = 0.0f;
					float odAerosol = 0.0f;
					float odOzone = 0.0f;
					for (int step = 0; step < kSunSteps; ++step) {
						const float t0 = path * std::pow(static_cast<float>(step) / kSunSteps, 2.0f);
						const float t1 = path * std::pow(static_cast<float>(step + 1) / kSunSteps, 2.0f);
						const Vec3f sample = point + sunDir * (0.5f * (t0 + t1));
						const float h = std::max(0.0f, length(sample) - kEarthRadius);
						const float ds = t1 - t0;
						odRayleigh += density(h, kRayleighScaleHeight) * ds;
						odAerosol += density(h, kAerosolScaleHeight) * ds;
						odOzone += density(h, kOzoneScaleHeight) * ds;
					}
					for (int c = 0; c < 3; ++c) {
						transmittance[c] =
							std::exp(-(kRayleighBeta[c] * odRayleigh + betaM * odAerosol + kOzoneBeta[c] * odOzone));
					}
				}
			}
			table.data[i][k] = transmittance;
		}
	}

	return table;
}

// The table depends only on turbidity; cache the last build so repeated
// sampleDirection calls and same-turbidity bakes do not rebuild it.
const SunTable& cachedSunTable(float turbidity)
{
	thread_local SunTable cache;
	thread_local float cachedTurbidity = -1.0f;
	if (cachedTurbidity != turbidity) {
		cache = buildSunTable(turbidity);
		cachedTurbidity = turbidity;
	}
	return cache;
}

std::array<float, 3> sunTransmittance(const SunTable& table, float heightKm, float localMu)
{
	const float h = clampFloat(heightKm, 0.0f, kAtmosphereTop);
	const float fh = std::sqrt(h / kAtmosphereTop) * (kSunTableHeights - 1);
	const int i0 = std::min(kSunTableHeights - 2, std::max(0, static_cast<int>(fh)));
	const float th = clampFloat(fh - i0, 0.0f, 1.0f);

	const float mu = clampFloat(localMu, kSunTableMuMin, 1.0f);
	const float fm = (mu - kSunTableMuMin) / (1.0f - kSunTableMuMin) * (kSunTableMus - 1);
	const int k0 = std::min(kSunTableMus - 2, std::max(0, static_cast<int>(fm)));
	const float tm = clampFloat(fm - k0, 0.0f, 1.0f);

	std::array<float, 3> result;
	for (int c = 0; c < 3; ++c) {
		const float low = table.data[i0][k0][c] * (1.0f - tm) + table.data[i0][k0 + 1][c] * tm;
		const float high = table.data[i0 + 1][k0][c] * (1.0f - tm) + table.data[i0 + 1][k0 + 1][c] * tm;
		result[c] = low * (1.0f - th) + high * th;
	}
	return result;
}

float daylightFactor(float sunY)
{
	// 1 above +2 degrees sun elevation, 0 below -12 degrees.
	return clampFloat((sunY + 0.21f) / 0.19f, 0.0f, 1.0f);
}

float ambientScale(float sunY)
{
	const float twilight = daylightFactor(sunY);
	return 0.015f + 0.985f * std::pow(twilight, 1.5f);
}

// Integrates single scattering along dir for the given path length from the
// surface. Both directions must be unit length. When addGroundTerm is set,
// the ground-bounce contribution is added and also reported via
// groundOut so callers can tint it separately.
std::array<float, 3> sampleAlongPath(
	const Vec3f& dir,
	const Vec3f& sunDir,
	const SunTable& table,
	float turbidity,
	float path,
	bool addGroundTerm,
	float ambientScaleValue,
	float diffuseGroundFactor,
	std::array<float, 3>& groundOut
)
{
	groundOut = {0.0f, 0.0f, 0.0f};
	const float betaM = aerosolBeta(turbidity);
	const Vec3f origin{0.0f, kEarthRadius, 0.0f};

	const float mu = dot(dir, sunDir);
	const float pi = 3.14159265358979323846f;
	const float phaseRayleigh = 3.0f / (16.0f * pi) * (1.0f + mu * mu);
	const float mieDenom = 1.0f + kMieG * kMieG - 2.0f * kMieG * mu;
	const float phaseMie = (1.0f - kMieG * kMieG) / (4.0f * pi * mieDenom * std::sqrt(mieDenom));

	if (path <= 0.0f) {
		return {0.0f, 0.0f, 0.0f};
	}

	float odRayleigh = 0.0f;
	float odAerosol = 0.0f;
	float odOzone = 0.0f;
	std::array<float, 3> radiance = {0.0f, 0.0f, 0.0f};

	// Short (near-vertical) paths need far fewer steps than horizon paths;
	// validated against the full 32-step integral (max ~2/255 display error).
	const int steps = std::clamp(static_cast<int>(32.0f * std::sqrt(path / 900.0f)), 12, kViewSteps);
	for (int step = 0; step < steps; ++step) {
		const float f0 = static_cast<float>(step) / steps;
		const float f1 = static_cast<float>(step + 1) / steps;
		const float t0 = path * f0 * f0;
		const float t1 = path * f1 * f1;
		const Vec3f point = origin + dir * (0.5f * (t0 + t1));
		const float pointLen = length(point);
		const float height = std::max(0.0f, pointLen - kEarthRadius);
		const float ds = t1 - t0;

		const float densR = density(height, kRayleighScaleHeight);
		const float densM = density(height, kAerosolScaleHeight);
		const float densO = density(height, kOzoneScaleHeight);
		odRayleigh += densR * ds;
		odAerosol += densM * ds;
		odOzone += densO * ds;

		const float localMu = pointLen > 0.0f ? dot(point, sunDir) / pointLen : 0.0f;
		const std::array<float, 3> sunT = sunTransmittance(table, height, localMu);
		if (sunT[0] <= 0.0f && sunT[1] <= 0.0f && sunT[2] <= 0.0f) {
			continue; // in Earth's shadow (night side): no direct scattering here
		}

		for (int c = 0; c < 3; ++c) {
			const float viewT =
				std::exp(-(kRayleighBeta[c] * odRayleigh + betaM * odAerosol + kOzoneBeta[c] * odOzone));
			radiance[c] += (kRayleighBeta[c] * densR * phaseRayleigh + betaM * densM * phaseMie) * viewT * sunT[c] * ds;
		}
	}

	for (int c = 0; c < 3; ++c) {
		radiance[c] *= kSolarIrradiance * kMultiScatter[c];
	}

	// Multiple-scattering ambient: dominates through twilight, where true
	// multiple scattering (not modelled here) keeps the sky luminous.
	{
		const float scale = ambientScaleValue;
		const float dirHoriz = std::sqrt(dir.x * dir.x + dir.z * dir.z);
		const float sunHoriz = std::sqrt(sunDir.x * sunDir.x + sunDir.z * sunDir.z);
		float azimuth = 0.0f;
		if (dirHoriz > 1e-4f && sunHoriz > 1e-4f) {
			azimuth = (dir.x * sunDir.x + dir.z * sunDir.z) / (dirHoriz * sunHoriz);
		}
		const float azimuthHalf = azimuth * 0.5f + 0.5f;
		const float azimuthFactor = 0.45f + 0.55f * azimuthHalf * azimuthHalf;
		const float elevationFactor = dir.y >= 0.0f ? 0.35f + 0.65f * std::sqrt(dir.y) : 0.35f;
		for (int c = 0; c < 3; ++c) {
			radiance[c] += kAmbientSpectrum[c] * kSolarIrradiance * 0.35f * scale * azimuthFactor * elevationFactor;
		}
	}

	if (addGroundTerm) {
		const std::array<float, 3> surfaceSunT = sunTransmittance(table, 0.0f, sunDir.y);
		const float scale = ambientScaleValue;
		const float muSurface = std::max(sunDir.y, 0.0f);
		for (int c = 0; c < 3; ++c) {
			const float viewT =
				std::exp(-(kRayleighBeta[c] * odRayleigh + betaM * odAerosol + kOzoneBeta[c] * odOzone));
			const float groundIrradiance = kSolarIrradiance * (muSurface * surfaceSunT[c] + diffuseGroundFactor);
			const float ambientIrradiance = kAmbientSpectrum[c] * kSolarIrradiance * scale * 2.0f;
			const float groundRadiance = kGroundAlbedo[c] * (groundIrradiance + ambientIrradiance) / pi * 0.55f;
			groundOut[c] = viewT * groundRadiance;
			radiance[c] += groundOut[c];
		}
	}

	for (float& value : radiance) {
		if (!std::isfinite(value) || value < 0.0f) {
			value = 0.0f;
		}
	}
	return radiance;
}

float smoothstep01(float t)
{
	t = std::clamp(t, 0.0f, 1.0f);
	return t * t * (3.0f - 2.0f * t);
}

// Full sky sample for a view direction. Below-horizon rays terminate at the
// ground, which would leave a hard seam at the horizon line (the first
// below-horizon texels would lose the long atmospheric path entirely).
// Within a narrow band under the horizon the result is blended toward the
// mirrored above-horizon sky, approximating the finite pixel footprint /
// observer height continuation of the glow. Band: dir.y in [-0.025, 0].
std::array<float, 3> sampleAtmosphere(
	const Vec3f& dir,
	const Vec3f& sunDir,
	const SunTable& table,
	float turbidity,
	std::array<float, 3>& groundContribution
)
{
	groundContribution = {0.0f, 0.0f, 0.0f};
	const Vec3f origin{0.0f, kEarthRadius, 0.0f};
	// Sun-only terms, hoisted out of the per-pixel path evaluations.
	const float ambientScaleValue = ambientScale(sunDir.y);
	const float diffuseGroundFactor = 0.22f * std::pow(std::max(sunDir.y, 0.0f), 0.7f);

	if (dir.y >= 0.0f) {
		const float topPath = raySphere(origin, dir, kEarthRadius + kAtmosphereTop);
		return sampleAlongPath(
			dir, sunDir, table, turbidity, topPath, false, ambientScaleValue, diffuseGroundFactor, groundContribution
		);
	}

	// Slightly smaller sphere: the camera sits exactly on the ground sphere,
	// where the near root degenerates to zero.
	const float groundPath = raySphere(origin, dir, kEarthRadius - 0.01f);
	std::array<float, 3> groundPart;
	const std::array<float, 3> groundRadiance = sampleAlongPath(
		dir, sunDir, table, turbidity, groundPath, true, ambientScaleValue, diffuseGroundFactor, groundPart
	);

	constexpr float kHorizonBlend = 0.025f;
	if (dir.y < -kHorizonBlend) {
		groundContribution = groundPart;
		return groundRadiance;
	}

	const Vec3f mirrored{dir.x, -dir.y, dir.z};
	const float topPath = raySphere(origin, mirrored, kEarthRadius + kAtmosphereTop);
	std::array<float, 3> unusedGround;
	const std::array<float, 3> skyRadiance = sampleAlongPath(
		mirrored, sunDir, table, turbidity, topPath, false, ambientScaleValue, diffuseGroundFactor, unusedGround
	);

	const float skyWeight = smoothstep01((dir.y + kHorizonBlend) / kHorizonBlend);
	std::array<float, 3> radiance;
	for (int c = 0; c < 3; ++c) {
		radiance[c] = groundRadiance[c] * (1.0f - skyWeight) + skyRadiance[c] * skyWeight;
		groundContribution[c] = groundPart[c] * (1.0f - skyWeight);
	}
	return radiance;
}

// --- Oklab helpers for blending the legacy tint scales ---------------------
std::array<float, 3> linearToOklab(const std::array<float, 3>& rgb)
{
	const float l = 0.4122214708f * rgb[0] + 0.5363325363f * rgb[1] + 0.0514459929f * rgb[2];
	const float m = 0.2119034982f * rgb[0] + 0.6806995451f * rgb[1] + 0.1073969566f * rgb[2];
	const float s = 0.0883024619f * rgb[0] + 0.2817188376f * rgb[1] + 0.6299787005f * rgb[2];
	const float lRoot = std::cbrt(l);
	const float mRoot = std::cbrt(m);
	const float sRoot = std::cbrt(s);
	return {
		0.2104542553f * lRoot + 0.7936177850f * mRoot - 0.0040720468f * sRoot,
		1.9779984951f * lRoot - 2.4285922050f * mRoot + 0.4505937099f * sRoot,
		0.0259040371f * lRoot + 0.7827717662f * mRoot - 0.8086757660f * sRoot,
	};
}

std::array<float, 3> oklabToLinear(const std::array<float, 3>& lab)
{
	const float lRoot = lab[0] + 0.3963377774f * lab[1] + 0.2158037573f * lab[2];
	const float mRoot = lab[0] - 0.1055613458f * lab[1] - 0.0638541728f * lab[2];
	const float sRoot = lab[0] - 0.0894841775f * lab[1] - 1.2914855480f * lab[2];
	const float l = lRoot * lRoot * lRoot;
	const float m = mRoot * mRoot * mRoot;
	const float s = sRoot * sRoot * sRoot;
	return {
		std::max(0.0f, 4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s),
		std::max(0.0f, -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s),
		std::max(0.0f, -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s),
	};
}

std::array<float, 3> tintAtElevation(const ProceduralSky::TintScales& scales, float dirY)
{
	const float t = std::pow(clampFloat(dirY, 0.0f, 1.0f), 0.6f);
	const std::array<float, 3> horizonLab = linearToOklab({scales.horizon.r, scales.horizon.g, scales.horizon.b});
	const std::array<float, 3> zenithLab = linearToOklab({scales.zenith.r, scales.zenith.g, scales.zenith.b});
	std::array<float, 3> lab;
	for (int c = 0; c < 3; ++c) {
		lab[c] = horizonLab[c] * (1.0f - t) + zenithLab[c] * t;
	}
	return oklabToLinear(lab);
}

float acesFit(float x)
{
	// Narkowicz ACES approximation.
	x = std::max(0.0f, x);
	return clampFloat(x * (2.51f * x + 0.03f) / (x * (2.43f * x + 0.59f) + 0.14f), 0.0f, 1.0f);
}

float linearToSrgb(float x)
{
	x = clampFloat(x, 0.0f, 1.0f);
	return x <= 0.0031308f ? 12.92f * x : 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
}

G3D::uint8 colorByte(float value)
{
	if (!std::isfinite(value)) {
		return 0;
	}
	return static_cast<G3D::uint8>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
}

// Bring HDR sky radiance into the display-referred space used by the
// Lighting service's color properties.
G3D::Color3 tonemapColor(const G3D::Color3& hdr, float exposure)
{
	return G3D::Color3(
		linearToSrgb(acesFit(hdr.r * exposure)),
		linearToSrgb(acesFit(hdr.g * exposure)),
		linearToSrgb(acesFit(hdr.b * exposure))
	);
}

G3D::Color3 transmittanceColor(const std::array<float, 3>& linear)
{
	return G3D::Color3(linearToSrgb(linear[0]), linearToSrgb(linear[1]), linearToSrgb(linear[2]));
}

Vec3f defaultSunDir()
{
	return normalized({0.383f, 0.643f, 0.663f}, {0.0f, 1.0f, 0.0f});
}

Vec3f sanitizeSunDir(const G3D::Vector3& sunDirection)
{
	const Vec3f sun{sunDirection.x, sunDirection.y, sunDirection.z};
	if (!std::isfinite(sun.x) || !std::isfinite(sun.y) || !std::isfinite(sun.z)) {
		return defaultSunDir();
	}
	return normalized(sun, defaultSunDir());
}

float tintRatio(float value, float legacyDefault)
{
	if (!std::isfinite(value)) {
		return 1.0f;
	}
	return std::clamp(value / legacyDefault, 0.0f, 4.0f);
}

} // namespace

ProceduralSky::ProceduralSky()
	: skyTint(kDefaultSkyTint[0], kDefaultSkyTint[1], kDefaultSkyTint[2]),
	  horizonColor(kDefaultHorizonColor[0], kDefaultHorizonColor[1], kDefaultHorizonColor[2]),
	  groundColor(kDefaultGroundColor[0], kDefaultGroundColor[1], kDefaultGroundColor[2]), sunSize(0.04f),
	  exposure(1.0f), turbidity(2.0f)
{
	setName("ProceduralSky");
}

ProceduralSky::TintScales ProceduralSky::tintScales() const
{
	TintScales scales;
	scales.zenith = G3D::Color3(
		tintRatio(skyTint.r, kDefaultSkyTint[0]),
		tintRatio(skyTint.g, kDefaultSkyTint[1]),
		tintRatio(skyTint.b, kDefaultSkyTint[2])
	);
	scales.horizon = G3D::Color3(
		tintRatio(horizonColor.r, kDefaultHorizonColor[0]),
		tintRatio(horizonColor.g, kDefaultHorizonColor[1]),
		tintRatio(horizonColor.b, kDefaultHorizonColor[2])
	);
	scales.ground = G3D::Color3(
		tintRatio(groundColor.r, kDefaultGroundColor[0]),
		tintRatio(groundColor.g, kDefaultGroundColor[1]),
		tintRatio(groundColor.b, kDefaultGroundColor[2])
	);
	return scales;
}

G3D::Color3 ProceduralSky::sampleDirection(const G3D::Vector3& direction, const G3D::Vector3& sunDirection) const
{
	const Vec3f flat{direction.x, direction.y, direction.z};
	if (!std::isfinite(flat.x) || !std::isfinite(flat.y) || !std::isfinite(flat.z)) {
		return G3D::Color3(0.0f, 0.0f, 0.0f);
	}
	const Vec3f dir = normalized(flat, {0.0f, 1.0f, 0.0f});
	const Vec3f sun = sanitizeSunDir(sunDirection);
	const float turbidityValue = sanitizedTurbidity();

	const SunTable& table = cachedSunTable(turbidityValue);
	std::array<float, 3> groundContribution;
	const std::array<float, 3> radiance = sampleAtmosphere(dir, sun, table, turbidityValue, groundContribution);

	const TintScales scales = tintScales();
	std::array<float, 3> tinted;
	if (dir.y >= 0.0f) {
		const std::array<float, 3> scale = tintAtElevation(scales, dir.y);
		for (int c = 0; c < 3; ++c) {
			tinted[c] = radiance[c] * scale[c];
		}
	}
	else {
		const std::array<float, 3> groundScale = {scales.ground.r, scales.ground.g, scales.ground.b};
		for (int c = 0; c < 3; ++c) {
			tinted[c] = (radiance[c] - groundContribution[c]) *
							(c == 0 ? scales.horizon.r : (c == 1 ? scales.horizon.g : scales.horizon.b)) +
						groundContribution[c] * groundScale[c];
		}
	}

	return G3D::Color3(tinted[0], tinted[1], tinted[2]);
}

G3D::Color3 ProceduralSky::sampleDirection(const G3D::Vector3& direction) const
{
	const G3D::Vector3 sun = G3D::Vector3(0.383f, 0.643f, 0.663f).direction();
	return sampleDirection(direction, sun);
}

ProceduralSky::LightingContribution ProceduralSky::lightingForSun(const G3D::Vector3& sunDirection) const
{
	const Vec3f sun = sanitizeSunDir(sunDirection);
	const G3D::Vector3 sunVector(sun.x, sun.y, sun.z);
	const float turbidityValue = sanitizedTurbidity();
	const float exposureValue = sanitizedExposure();

	// Average the visible hemisphere without baking a cubemap: zenith and
	// equal weight toward/away from the sun capture both the blue sky and
	// the forward-scattered horizon glow.
	G3D::Vector3 sunHorizontal(sun.x, 0.0f, sun.z);
	if (sun.x * sun.x + sun.z * sun.z < 1e-6f) {
		sunHorizontal = G3D::Vector3::unitX();
	}
	else {
		sunHorizontal = sunHorizontal.direction();
	}

	const G3D::Color3 zenith = sampleDirection(G3D::Vector3::unitY(), sunVector);
	const G3D::Color3 towardSun = sampleDirection(sunHorizontal, sunVector);
	const G3D::Color3 awayFromSun = sampleDirection(-sunHorizontal, sunVector);
	const G3D::Color3 groundBounce = sampleDirection(-G3D::Vector3::unitY(), sunVector);
	const G3D::Color3 hemisphere = zenith * 0.5f + towardSun * 0.25f + awayFromSun * 0.25f;

	LightingContribution contribution;
	contribution.ambientTop = tonemapColor(hemisphere, exposureValue);
	contribution.ambientBottom = tonemapColor(groundBounce * 0.85f + hemisphere * 0.15f, exposureValue);

	const SunTable& table = cachedSunTable(turbidityValue);
	contribution.lightColor = transmittanceColor(sunTransmittance(table, 0.0f, sun.y));
	return contribution;
}

ProceduralSky::LightingContribution ProceduralSky::lightingForSun() const
{
	return lightingForSun(G3D::Vector3(0.383f, 0.643f, 0.663f).direction());
}

G3D::Vector3 ProceduralSky::directionForFacePixel(Face face, float u, float v)
{
	const float x = 2.0f * u - 1.0f;
	const float y = 1.0f - 2.0f * v;

	G3D::Vector3 direction;

	switch (face) {
	case FACE_FRONT:
		direction = G3D::Vector3(x, y, -1.0f);
		break;
	case FACE_BACK:
		direction = G3D::Vector3(-x, y, 1.0f);
		break;
	case FACE_LEFT:
		direction = G3D::Vector3(-1.0f, y, -x);
		break;
	case FACE_RIGHT:
		direction = G3D::Vector3(1.0f, y, x);
		break;
	case FACE_UP:
		direction = G3D::Vector3(x, 1.0f, y);
		break;
	case FACE_DOWN:
		direction = G3D::Vector3(x, -1.0f, -y);
		break;
	default:
		direction = G3D::Vector3(x, y, -1.0f);
		break;
	}

	return direction.direction();
}

namespace {

bool faceUvFromDir(ProceduralSky::Face face, const G3D::Vector3& d, float& u, float& v)
{
	float x = 0.0f;
	float y = 0.0f;
	float s = 0.0f;
	switch (face) {
	case ProceduralSky::FACE_FRONT:
		s = -d.z;
		if (s <= 1e-6f) {
			return false;
		}
		x = d.x / s;
		y = d.y / s;
		break;
	case ProceduralSky::FACE_BACK:
		s = d.z;
		if (s <= 1e-6f) {
			return false;
		}
		x = -d.x / s;
		y = d.y / s;
		break;
	case ProceduralSky::FACE_LEFT:
		s = -d.x;
		if (s <= 1e-6f) {
			return false;
		}
		x = -d.z / s;
		y = d.y / s;
		break;
	case ProceduralSky::FACE_RIGHT:
		s = d.x;
		if (s <= 1e-6f) {
			return false;
		}
		x = d.z / s;
		y = d.y / s;
		break;
	case ProceduralSky::FACE_UP:
		s = d.y;
		if (s <= 1e-6f) {
			return false;
		}
		x = d.x / s;
		y = d.z / s;
		break;
	case ProceduralSky::FACE_DOWN:
		s = -d.y;
		if (s <= 1e-6f) {
			return false;
		}
		x = d.x / s;
		y = -d.z / s;
		break;
	default:
		return false;
	}
	if (x < -1.01f || x > 1.01f || y < -1.01f || y > 1.01f) {
		return false;
	}
	u = x * 0.5f + 0.5f;
	v = (1.0f - y) * 0.5f;
	return true;
}

// Averages border texels with the matching texels on adjacent faces.
// Without this, the half-texel offset between faces leaves a brightness
// step at every face edge, which filtering smears into visible streaks
// (worst near the up-face pole and along the sun azimuth).
void blendCubemapSeams(G3D::uint8* out, int faceSize)
{
	const int pixelCount = faceSize * faceSize;
	const size_t totalBytes = static_cast<size_t>(pixelCount) * 3 * ProceduralSky::FACE_COUNT;
	const std::vector<G3D::uint8> source(out, out + totalBytes);

	const auto texelAt = [&](auto* buffer, int face, int x, int y) {
		return buffer + (static_cast<size_t>(face) * pixelCount + y * faceSize + x) * 3;
	};

	for (int face = 0; face < ProceduralSky::FACE_COUNT; ++face) {
		for (int y = 0; y < faceSize; ++y) {
			for (int x = 0; x < faceSize; ++x) {
				const bool border = x == 0 || y == 0 || x == faceSize - 1 || y == faceSize - 1;
				if (!border) {
					continue;
				}
				const float u = (x + 0.5f) / faceSize;
				const float v = (y + 0.5f) / faceSize;
				const G3D::Vector3 dir =
					ProceduralSky::directionForFacePixel(static_cast<ProceduralSky::Face>(face), u, v);

				float sum[3] = {0.0f, 0.0f, 0.0f};
				int count = 0;
				const G3D::uint8* self = texelAt(source.data(), face, x, y);
				for (int c = 0; c < 3; ++c) {
					sum[c] += self[c];
				}
				count = 1;

				for (int other = 0; other < ProceduralSky::FACE_COUNT; ++other) {
					if (other == face) {
						continue;
					}
					float otherU = 0.0f;
					float otherV = 0.0f;
					if (!faceUvFromDir(static_cast<ProceduralSky::Face>(other), dir, otherU, otherV)) {
						continue;
					}
					const int gx = static_cast<int>(std::lround(otherU * faceSize - 0.5f));
					const int gy = static_cast<int>(std::lround(otherV * faceSize - 0.5f));
					if (gx < 0 || gy < 0 || gx >= faceSize || gy >= faceSize) {
						continue;
					}
					const bool otherBorder = gx == 0 || gy == 0 || gx == faceSize - 1 || gy == faceSize - 1;
					if (!otherBorder) {
						continue;
					}
					const float centerU = (gx + 0.5f) / faceSize;
					const float centerV = (gy + 0.5f) / faceSize;
					if (std::abs(centerU - otherU) > 1.0f / faceSize || std::abs(centerV - otherV) > 1.0f / faceSize) {
						continue;
					}
					const G3D::uint8* neighbor = texelAt(source.data(), other, gx, gy);
					for (int c = 0; c < 3; ++c) {
						sum[c] += neighbor[c];
					}
					++count;
				}

				if (count > 1) {
					G3D::uint8* target = texelAt(out, face, x, y);
					for (int c = 0; c < 3; ++c) {
						target[c] = static_cast<G3D::uint8>(std::lround(sum[c] / count));
					}
				}
			}
		}
	}
}

} // namespace

void ProceduralSky::renderFaces(G3D::uint8* out, int faceSize, const G3D::Vector3& sunDirection) const
{
	if (!out || faceSize <= 0) {
		return;
	}

	const Vec3f sun = sanitizeSunDir(sunDirection);
	const float turbidityValue = sanitizedTurbidity();
	const float exposureValue = sanitizedExposure();
	const SunTable& table = cachedSunTable(turbidityValue);
	const TintScales scales = tintScales();

	// tintAtElevation depends only on dir.y; quantize it into a LUT instead
	// of running the Oklab blend (with cube roots) per pixel.
	std::array<std::array<float, 3>, 256> tintLut;
	for (int i = 0; i < 256; ++i) {
		tintLut[i] = tintAtElevation(scales, static_cast<float>(i) / 255.0f);
	}

	const int pixelCount = faceSize * faceSize;
	const int totalRows = FACE_COUNT * faceSize;
	const std::array<float, 3> horizonScale = {scales.horizon.r, scales.horizon.g, scales.horizon.b};
	const std::array<float, 3> groundScale = {scales.ground.r, scales.ground.g, scales.ground.b};

	const auto renderRows = [&](int rowBegin, int rowEnd) {
		for (int row = rowBegin; row < rowEnd; ++row) {
			const int face = row / faceSize;
			const int y = row % faceSize;
			G3D::uint8* faceBytes = out + face * pixelCount * 3;
			const float v = (y + 0.5f) / faceSize;

			for (int x = 0; x < faceSize; ++x) {
				const float u = (x + 0.5f) / faceSize;
				const G3D::Vector3 direction = directionForFacePixel(static_cast<Face>(face), u, v);
				const Vec3f dir{direction.x, direction.y, direction.z};

				std::array<float, 3> groundContribution;
				std::array<float, 3> radiance = sampleAtmosphere(dir, sun, table, turbidityValue, groundContribution);

				std::array<float, 3> tinted;
				if (dir.y >= 0.0f) {
					const int lutIndex = static_cast<int>(std::lround(std::clamp(dir.y, 0.0f, 1.0f) * 255.0f));
					const std::array<float, 3>& scale = tintLut[lutIndex];
					for (int c = 0; c < 3; ++c) {
						tinted[c] = radiance[c] * scale[c];
					}
				}
				else {
					for (int c = 0; c < 3; ++c) {
						tinted[c] = (radiance[c] - groundContribution[c]) * horizonScale[c] +
									groundContribution[c] * groundScale[c];
					}
				}

				G3D::uint8* pixel = faceBytes + (y * faceSize + x) * 3;
				for (int c = 0; c < 3; ++c) {
					pixel[c] = colorByte(linearToSrgb(acesFit(tinted[c] * exposureValue)));
				}
			}
		}
	};

	// The integral dominates bake time; rows are independent, so fan out.
	unsigned threadCount = 1;
	if (faceSize >= 64) {
		threadCount = std::thread::hardware_concurrency();
		if (threadCount == 0) {
			threadCount = 1;
		}
		if (threadCount > 8) {
			threadCount = 8;
		}
	}
	if (threadCount <= 1) {
		renderRows(0, totalRows);
	}
	else {
		const int rowsPerWorker = (totalRows + static_cast<int>(threadCount) - 1) / static_cast<int>(threadCount);
		std::vector<std::thread> workers;
		workers.reserve(threadCount - 1);
		for (unsigned t = 1; t < threadCount; ++t) {
			const int begin = static_cast<int>(t) * rowsPerWorker;
			if (begin >= totalRows) {
				break;
			}
			workers.emplace_back(renderRows, begin, std::min(totalRows, begin + rowsPerWorker));
		}
		renderRows(0, std::min(totalRows, rowsPerWorker));
		for (std::thread& worker : workers) {
			worker.join();
		}
	}

	blendCubemapSeams(out, faceSize);
}

void ProceduralSky::renderFaces(G3D::uint8* out, int faceSize) const
{
	const G3D::Vector3 sun = G3D::Vector3(0.383f, 0.643f, 0.663f).direction();
	renderFaces(out, faceSize, sun);
}

G3D::SkyRef ProceduralSky::getG3DSky(const G3D::Vector3& sunDirection) const
{
	constexpr int faceSize = DEFAULT_FACE_SIZE;
	const int faceBytes = facePixelCount(faceSize);

	std::vector<G3D::uint8> pixels(static_cast<size_t>(faceBytes) * FACE_COUNT);
	renderFaces(pixels.data(), faceSize, sunDirection);

	// G3D's cube map storage order (FT, BK, UP, DN, RT, LF) maps to the
	// OpenGL faces +X, -X, +Y, -Y, +Z, -Z.
	const G3D::uint8* faces[6] = {
		pixels.data() + faceBytes * FACE_RIGHT,
		pixels.data() + faceBytes * FACE_LEFT,
		pixels.data() + faceBytes * FACE_UP,
		pixels.data() + faceBytes * FACE_DOWN,
		pixels.data() + faceBytes * FACE_BACK,
		pixels.data() + faceBytes * FACE_FRONT,
	};

	G3D::TextureRef cubeMap = G3D::Texture::fromMemory(
		"proceduralSkyCube",
		faces,
		G3D::TextureFormat::RGB8,
		faceSize,
		faceSize,
		1,
		G3D::TextureFormat::RGB8,
		G3D::Texture::CLAMP,
		G3D::Texture::BILINEAR_NO_MIPMAP,
		G3D::Texture::DIM_CUBE_MAP
	);

	G3D::SkyRef g3dSky = G3D::Sky::fromCubeMap(nullptr, cubeMap, assetFolder(), drawCelestialBodies, 1.0);

	if (g3dSky.notNull()) {
		g3dSky->setNumStars(numStars);
	}

	return g3dSky;
}

G3D::SkyRef ProceduralSky::getG3DSky() const
{
	const G3D::Vector3 sun = G3D::Vector3(0.383f, 0.643f, 0.663f).direction();
	return getG3DSky(sun);
}

} // namespace RBX

template class RBX::FactoryProduct<RBX::ProceduralSky, RBX::Sky, RBX::sProceduralSky>;
template class RBX::Reflection::Described<
	RBX::ProceduralSky,
	RBX::sProceduralSky,
	RBX::FactoryProduct<RBX::ProceduralSky, RBX::Sky, RBX::sProceduralSky>>;
template class RBX::DescribedCreatable<RBX::ProceduralSky, RBX::Sky, RBX::sProceduralSky>;
