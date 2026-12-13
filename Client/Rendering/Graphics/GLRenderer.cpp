#include "GLRenderer.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "GLFunctions.h"
#include "util/standardout.h"

#include <G3D/GImage.h>

// Xlib (pulled in by the vendored G3D headers) defines None as a macro;
// it shadows BlendMode::None below.
#ifdef None
#undef None
#endif

#include <algorithm>
#include <cassert>
#include <cctype>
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
uniform sampler2D u_shadowColorMap;
uniform sampler2D u_tintDepthMap;
uniform float u_tintDepthEnabled;
uniform bool u_shadowsEnabled;
uniform float u_shadowBias;
uniform float u_shadowSlopeBias;
uniform float u_shadowNormalBias;
uniform vec2 u_shadowTexelSize;
uniform float u_shadowPcfQuality;

// Cascades share one atlas texture; each gets a matrix and a quadrant offset.
uniform mat4 u_cascadeViewProjection[4];
uniform vec4 u_cascadeOffsetX;
uniform vec4 u_cascadeOffsetY;
uniform vec4 u_cascadeSplits;  // xyz: split distances, w: far distance
uniform vec2 u_cascadeUvScale; // 1/columns, 1/rows of the atlas
uniform int u_cascadeCount;
uniform vec3 u_cameraPosition;

// Local lights (point/spot/surface), at most kMaxLocalLights. Packing:
//   u_localLightPosition[i]: xyz position, w range
//   u_localLightColor[i]: rgb color*brightness, w type (0 point, 1 spot, 2 surface)
//   u_localLightDirection[i]: xyz facing, w cos(outer half-angle)
//   u_localLightParams[i]: x cos(inner half-angle), y/z surface half extents,
//     w shadow mode: >0.5 shadow-mapped slot+1, ~0 unshadowed, <-0.5 deferred
//     to the stencil additive pass (skipped in the main pass).
uniform int u_localLightCount;
uniform int u_localLightOnlyIndex; // >=0: shade only this light (stencil pass), no sun/ambient
// Stencil splits lighting so the modulate pass can darken only direct light:
// 0 = full, 1 = direct only, 2 = ambient only (additive restore pass).
uniform int u_lightPassMode;
uniform vec4 u_localLightPosition[8];
uniform vec4 u_localLightColor[8];
uniform vec4 u_localLightDirection[8];
uniform vec4 u_localLightParams[8];
uniform vec3 u_localLightRight[8];
uniform vec3 u_localLightUp[8];
// Shadow slots: perspective (spot/surface) and cube (point) maps.
uniform mat4 u_localShadowViewProjection0;
uniform mat4 u_localShadowViewProjection1;
uniform mat4 u_localShadowViewProjection2;
uniform mat4 u_localShadowViewProjection3;
uniform sampler2DShadow u_localShadowMap0;
uniform sampler2DShadow u_localShadowMap1;
uniform sampler2DShadow u_localShadowMap2;
uniform sampler2DShadow u_localShadowMap3;
uniform sampler2D u_localShadowColor0;
uniform sampler2D u_localShadowColor1;
uniform sampler2D u_localShadowColor2;
uniform sampler2D u_localShadowColor3;
uniform sampler2D u_localShadowTintDepth0;
uniform sampler2D u_localShadowTintDepth1;
uniform sampler2D u_localShadowTintDepth2;
uniform sampler2D u_localShadowTintDepth3;
uniform float u_localShadowTintEnabled0;
uniform float u_localShadowTintEnabled1;
uniform float u_localShadowTintEnabled2;
uniform float u_localShadowTintEnabled3;
uniform samplerCube u_localCubeDepth0;
uniform samplerCube u_localCubeDepth1;
uniform samplerCube u_localCubeDepth2;
uniform samplerCube u_localCubeDepth3;
uniform samplerCube u_localCubeColor0;
uniform samplerCube u_localCubeColor1;
uniform samplerCube u_localCubeColor2;
uniform samplerCube u_localCubeColor3;
uniform samplerCube u_localCubeTintDepth0;
uniform samplerCube u_localCubeTintDepth1;
uniform samplerCube u_localCubeTintDepth2;
uniform samplerCube u_localCubeTintDepth3;

varying vec3 v_worldNormal;
varying vec3 v_worldPosition;
varying vec2 v_uv;
varying vec4 v_color;

vec4 cascadeClip(int index, vec3 world)
{
	if (index == 0) { return u_cascadeViewProjection[0] * vec4(world, 1.0); }
	if (index == 1) { return u_cascadeViewProjection[1] * vec4(world, 1.0); }
	if (index == 2) { return u_cascadeViewProjection[2] * vec4(world, 1.0); }
	return u_cascadeViewProjection[3] * vec4(world, 1.0);
}

vec2 cascadeOrigin(int index)
{
	if (index == 0) { return vec2(u_cascadeOffsetX.x, u_cascadeOffsetY.x); }
	if (index == 1) { return vec2(u_cascadeOffsetX.y, u_cascadeOffsetY.y); }
	if (index == 2) { return vec2(u_cascadeOffsetX.z, u_cascadeOffsetY.z); }
	return vec2(u_cascadeOffsetX.w, u_cascadeOffsetY.w);
}

// Depth compare (1 = lit) plus the transmittance written by translucent
// casters into the shadow atlas' colour attachment (white when none).
float sampleCascade(int index, vec3 world, float bias, out vec3 transmission)
{
	vec4 clip = cascadeClip(index, world);
	vec3 coord = clip.xyz / clip.w;
	coord = coord * 0.5 + 0.5;
	transmission = vec3(1.0);
	// coord.z < 0 is behind the light eye; treat it as outside the map
	// like the other bounds instead of sampling with a negative depth.
	if (coord.x < 0.0 || coord.x > 1.0 || coord.y < 0.0 || coord.y > 1.0 || coord.z < 0.0 || coord.z > 1.0) {
		return 1.0;
	}

	vec2 origin = cascadeOrigin(index);
	vec2 uv = coord.xy * u_cascadeUvScale + origin * u_cascadeUvScale;
	vec2 lower = origin * u_cascadeUvScale + u_shadowTexelSize;
	vec2 upper = (origin + vec2(1.0)) * u_cascadeUvScale - u_shadowTexelSize;
	uv = clamp(uv, lower, upper);
	transmission = texture2D(u_shadowColorMap, uv).rgb;
	if (u_tintDepthEnabled > 0.5) {
		// Only tint when the nearest translucent caster is in front of this
		// receiver along the light ray; otherwise the colour would leak
		// through surfaces that sit between the light and the pane.
		if (texture2D(u_tintDepthMap, uv).r > coord.z - bias) {
			transmission = vec3(1.0);
		}
	}
	// Quality 1: one hardware compare tap (GL_LINEAR averages a 2x2 block).
	// Qualities 2/3: explicit NEAREST taps (2x2 / 3x3) around the sample.
	float center = shadow2D(u_shadowMap, vec3(uv, coord.z - bias)).r;
	if (u_shadowPcfQuality > 2.5) {
		float sum = center;
		for (int oy = -1; oy <= 1; ++oy) {
			for (int ox = -1; ox <= 1; ++ox) {
				if (ox == 0 && oy == 0) {
					continue;
				}
				sum += shadow2D(u_shadowMap, vec3(uv + vec2(ox, oy) * u_shadowTexelSize, coord.z - bias)).r;
			}
		}
		return sum / 9.0;
	}
	if (u_shadowPcfQuality > 1.5) {
		vec2 halfTexel = u_shadowTexelSize * 0.5;
		float sum = center;
		sum += shadow2D(u_shadowMap, vec3(uv + vec2(halfTexel.x, 0.0), coord.z - bias)).r;
		sum += shadow2D(u_shadowMap, vec3(uv + vec2(0.0, halfTexel.y), coord.z - bias)).r;
		sum += shadow2D(u_shadowMap, vec3(uv + halfTexel, coord.z - bias)).r;
		return sum / 4.0;
	}
	return center;
}

float cascadeSplit(int index)
{
	if (index == 0) { return u_cascadeSplits.x; }
	if (index == 1) { return u_cascadeSplits.y; }
	if (index == 2) { return u_cascadeSplits.z; }
	return u_cascadeSplits.w;
}

// Perspective local shadow (spot/surface): same depth-compare + tint gating
// as the sun cascades, one tap per light.
float sampleLocalPerspective(
	sampler2DShadow shadowMap, sampler2D shadowColorMap, sampler2D tintDepthMap, float tintEnabled,
	mat4 lightViewProjection, vec3 world, float bias, out vec3 transmission
)
{
	vec4 clip = lightViewProjection * vec4(world, 1.0);
	transmission = vec3(1.0);
	if (clip.w <= 0.0) {
		return 1.0;
	}
	vec3 coord = clip.xyz / clip.w;
	coord = coord * 0.5 + 0.5;
	if (coord.x < 0.0 || coord.x > 1.0 || coord.y < 0.0 || coord.y > 1.0 || coord.z < 0.0 || coord.z > 1.0) {
		return 1.0;
	}
	transmission = texture2D(shadowColorMap, coord.xy).rgb;
	if (tintEnabled > 0.5 && texture2D(tintDepthMap, coord.xy).r > coord.z - bias) {
		transmission = vec3(1.0);
	}
	return shadow2D(shadowMap, vec3(coord.xy, coord.z - bias)).r;
}

// Point-light cube shadow: maps store distance/range, compared against the
// receiver's own normalized distance from the light.
float sampleLocalCube(
	samplerCube depthMap, samplerCube colorMap, samplerCube tintDepthMap, vec3 lightPosition, float range,
	vec3 world, float bias, out vec3 transmission
)
{
	vec3 toReceiver = world - lightPosition;
	float receiverDist = length(toReceiver) / max(range, 0.001);
	transmission = textureCube(colorMap, toReceiver).rgb;
	if (textureCube(tintDepthMap, toReceiver).r > receiverDist - bias) {
		transmission = vec3(1.0);
	}
	return textureCube(depthMap, toReceiver).r >= receiverDist - bias ? 1.0 : 0.0;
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
	if (u_alphaTest && base.a < 0.5) {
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
		vec3 transmission = vec3(1.0);
		// Shadow only modulates the sun, specular and reflection terms.
		if (u_shadowsEnabled && u_localLightOnlyIndex < 0 && (sun > 0.0 || u_specular > 0.0)) {
			float bias = u_shadowBias;
			if (u_shadowSlopeBias > 0.0) {
				float slope = 1.0 - sun;
				bias += u_shadowSlopeBias * slope;
			}
			// At grazing angles the shadow texel footprint stretches along
			// the surface and a fixed normal offset barely moves the
			// sample toward the light (its depth effect scales with
			// dot(normal, sun)), so acne grows into long streaks along
			// the light azimuth. Scale the offset up as the angle grows
			// grazing, capped to keep receivers off nearby casters.
			float normalBiasScale = clamp(1.0 / max(sun, 0.2), 1.0, 4.0);
			vec3 shadowWorld = v_worldPosition + normal * (u_shadowNormalBias * normalBiasScale);
			float viewDistance = length(v_worldPosition - u_cameraPosition);
			int cascade = 0;
			if (viewDistance > u_cascadeSplits.x) { cascade = 1; }
			if (viewDistance > u_cascadeSplits.y) { cascade = 2; }
			if (viewDistance > u_cascadeSplits.z) { cascade = 3; }
			if (cascade >= u_cascadeCount) { cascade = u_cascadeCount - 1; }

			shadow = sampleCascade(cascade, shadowWorld, bias, transmission);
			if (cascade + 1 < u_cascadeCount) {
				float split = cascadeSplit(cascade);
				float blend = smoothstep(split * 0.9, split * 1.1, viewDistance);
				if (blend > 0.0) {
					vec3 nextTransmission = vec3(1.0);
					float nextShadow = sampleCascade(cascade + 1, shadowWorld, bias, nextTransmission);
					shadow = mix(shadow, nextShadow, blend);
					transmission = mix(transmission, nextTransmission, blend);
				}
			}
		}
		// Opaque casters clear the depth compare; translucent ones leave it
		// lit but write their colour into the atlas, tinting transmitted light.
		vec3 directLight = shadow * transmission;

		// Local lights. In the stencil additive pass (onlyIndex >= 0) this
		// loop is the whole output; in the main pass deferred stencil lights
		// (shadow mode -1) are skipped here and added later under their
		// shadow volumes.
		vec3 localDiffuse = vec3(0.0);
		vec3 localSpecular = vec3(0.0);
		if (u_localLightCount > 0) {
			vec3 localViewDir = normalize(u_cameraPosition - v_worldPosition);
			for (int li = 0; li < 8; ++li) {
				if (li >= u_localLightCount) { break; }
				vec4 lightPos4 = u_localLightPosition[li];
				float lightRange = lightPos4.w;
				vec4 lightColor4 = u_localLightColor[li];
				if (lightRange <= 0.0 || dot(lightColor4.rgb, vec3(1.0)) <= 0.0) { continue; }
				int lightType = int(lightColor4.w + 0.5);
				vec4 lightParams = u_localLightParams[li];
				float shadowMode = lightParams.w;
				if (u_localLightOnlyIndex >= 0 && li != u_localLightOnlyIndex) { continue; }
				if (u_localLightOnlyIndex < 0 && shadowMode < -0.5) { continue; }
				vec3 lightDir = u_localLightDirection[li].xyz;
				float cosOuter = u_localLightDirection[li].w;
				float cosInner = lightParams.x;
				vec3 lightPos = lightPos4.xyz;
				vec3 toLightDir;
				float dist;
				float coneFactor = 1.0;
				if (lightType == 2) {
					// Surface: light reaches here from the closest point on
					// the emitting rectangle, spread by the cone around the
					// face normal measured from the rectangle centre.
					vec3 rel = v_worldPosition - lightPos;
					float planeDist = dot(rel, lightDir);
					if (planeDist <= 0.0) { continue; }
					float relLen = length(rel);
					if (relLen < 0.0001) { continue; }
					float centreCos = planeDist / relLen;
					coneFactor = smoothstep(cosOuter, max(cosInner, cosOuter + 0.0001), centreCos) * centreCos;
					if (coneFactor <= 0.0) { continue; }
					vec3 rightAxis = u_localLightRight[li];
					vec3 upAxis = u_localLightUp[li];
					float halfW = max(lightParams.y, 0.0);
					float halfH = max(lightParams.z, 0.0);
					vec3 closest = lightPos
						+ rightAxis * clamp(dot(rel, rightAxis), -halfW, halfW)
						+ upAxis * clamp(dot(rel, upAxis), -halfH, halfH);
					vec3 fromClosest = v_worldPosition - closest;
					dist = length(fromClosest);
					if (dist < 0.0001) { continue; }
					toLightDir = -fromClosest / dist;
				}
				else {
					vec3 fromLight = lightPos - v_worldPosition;
					dist = length(fromLight);
					if (dist < 0.0001) { continue; }
					toLightDir = fromLight / dist;
					if (lightType == 1) {
						float cosAngle = dot(-toLightDir, lightDir);
						coneFactor = smoothstep(cosOuter, max(cosInner, cosOuter + 0.0001), cosAngle);
						if (coneFactor <= 0.0) { continue; }
					}
				}
				if (dist >= lightRange) { continue; }
				float diffuse = max(dot(normal, toLightDir), 0.0);
				if (diffuse <= 0.0) { continue; }
				float rangeT = clamp(1.0 - dist / lightRange, 0.0, 1.0);
				float attenuation = rangeT * rangeT;
				float lightShadow = 1.0;
				vec3 lightTransmission = vec3(1.0);
				if (shadowMode > 0.5) {
					int slot = int(shadowMode - 0.5);
					// Same grazing-angle normal-bias scaling as the sun
					// cascade above, against this light's diffuse term.
					vec3 lightShadowWorld = v_worldPosition
						+ normal * (u_shadowNormalBias * clamp(1.0 / max(diffuse, 0.2), 1.0, 4.0));
					float bias = u_shadowBias;
					if (u_shadowSlopeBias > 0.0) {
						bias += u_shadowSlopeBias * (1.0 - diffuse);
					}
					if (lightType == 0) {
						// Cube distances are 8-bit: widen the bias a little.
						float cubeBias = bias * 4.0 + 0.002;
						if (slot == 0) {
							lightShadow = sampleLocalCube(u_localCubeDepth0, u_localCubeColor0, u_localCubeTintDepth0, lightPos, lightRange, lightShadowWorld, cubeBias, lightTransmission);
						}
						else if (slot == 1) {
							lightShadow = sampleLocalCube(u_localCubeDepth1, u_localCubeColor1, u_localCubeTintDepth1, lightPos, lightRange, lightShadowWorld, cubeBias, lightTransmission);
						}
						else if (slot == 2) {
							lightShadow = sampleLocalCube(u_localCubeDepth2, u_localCubeColor2, u_localCubeTintDepth2, lightPos, lightRange, lightShadowWorld, cubeBias, lightTransmission);
						}
						else {
							lightShadow = sampleLocalCube(u_localCubeDepth3, u_localCubeColor3, u_localCubeTintDepth3, lightPos, lightRange, lightShadowWorld, cubeBias, lightTransmission);
						}
					}
					else if (slot == 0) {
						lightShadow = sampleLocalPerspective(u_localShadowMap0, u_localShadowColor0, u_localShadowTintDepth0, u_localShadowTintEnabled0, u_localShadowViewProjection0, lightShadowWorld, bias, lightTransmission);
					}
					else if (slot == 1) {
						lightShadow = sampleLocalPerspective(u_localShadowMap1, u_localShadowColor1, u_localShadowTintDepth1, u_localShadowTintEnabled1, u_localShadowViewProjection1, lightShadowWorld, bias, lightTransmission);
					}
					else if (slot == 2) {
						lightShadow = sampleLocalPerspective(u_localShadowMap2, u_localShadowColor2, u_localShadowTintDepth2, u_localShadowTintEnabled2, u_localShadowViewProjection2, lightShadowWorld, bias, lightTransmission);
					}
					else {
						lightShadow = sampleLocalPerspective(u_localShadowMap3, u_localShadowColor3, u_localShadowTintDepth3, u_localShadowTintEnabled3, u_localShadowViewProjection3, lightShadowWorld, bias, lightTransmission);
					}
				}
				vec3 radiance = lightColor4.rgb * (attenuation * coneFactor * lightShadow) * lightTransmission;
				localDiffuse += radiance * diffuse;
				if (u_specular > 0.0) {
					vec3 halfDir = normalize(toLightDir + localViewDir);
					localSpecular += radiance * u_specular
						* pow(max(dot(normal, halfDir), 0.0), max(u_shininess, 1.0));
				}
			}
		}

		vec3 specular = vec3(0.0);
		vec3 reflection = vec3(0.0);
		if (u_specular > 0.0 || u_reflect > 0.0) {
			vec3 viewDir = normalize(u_cameraPosition - v_worldPosition);
			if (u_specular > 0.0) {
				vec3 halfDir = normalize(u_sunDirection + viewDir);
				specular = u_sunColor * u_specular * directLight
					* pow(max(dot(normal, halfDir), 0.0), max(u_shininess, 1.0));
			}
			// OGRE's second additive pass uses a spherical env map; the sky cube is
			// the GL equivalent, sampled by reflection direction.
			if (u_reflect > 0.0) {
				reflection = textureCube(u_envMap, reflect(-viewDir, normal)).rgb * u_reflect * 2.0
					* (ambient + u_sunColor * sun * directLight);
			}
		}
		if (u_lightPassMode == 2) {
			// Ambient-only pass: added back after stencil modulation so the
			// shadow colour multiplies sunlight but not ambient light.
			gl_FragColor = vec4(base.rgb * ambient, 1.0);
		}
		else if (u_lightPassMode == 1) {
			// Direct-only main pass for stencil shadows. Shadow volumes
			// modulate this result, then the ambient pass above restores the
			// base illumination the shadow-map path keeps unmodulated.
			gl_FragColor = vec4(
				base.rgb * (u_sunColor * sun * directLight + localDiffuse) + specular + localSpecular + reflection,
				base.a
			);
		}
		else if (u_localLightOnlyIndex >= 0) {
			// Stencil additive pass: emit only this light, alpha 1 so the
			// SRC_ALPHA additive blend adds the full contribution.
			gl_FragColor = vec4(base.rgb * localDiffuse + localSpecular, 1.0);
		}
		else {
			gl_FragColor = vec4(
				base.rgb * (ambient + u_sunColor * sun * directLight + localDiffuse) + specular + localSpecular +
					reflection,
				base.a
			);
		}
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

// Depth-only: opaque casters must not overwrite the colour attachment.
const char* shadowFragmentShader = R"(#version 120
void main()
{
}
)";

// Translucent casters only tint the colour attachment. Their depth is left
// untouched so the receiver's depth compare stays lit underneath them.
const char* tintedShadowFragmentShader = R"(#version 120
uniform vec4 u_shadowTint;

void main()
{
	gl_FragColor = u_shadowTint;
}
)";

// Point-light cube faces: encode distance/range so receivers can compare
// against a textureCube lookup (GLSL 1.20 has no cube depth-compare sampler).
const char* cubeShadowVertexShader = R"(#version 120
attribute vec3 a_position;

uniform mat4 u_model;
uniform mat4 u_lightViewProjection;

varying vec3 v_worldPosition;

void main()
{
	vec4 world = u_model * vec4(a_position, 1.0);
	v_worldPosition = world.xyz;
	gl_Position = u_lightViewProjection * world;
}
)";

const char* cubeDepthFragmentShader = R"(#version 120
uniform vec3 u_lightPosition;
uniform float u_range;

varying vec3 v_worldPosition;

void main()
{
	float dist = length(v_worldPosition - u_lightPosition) / max(u_range, 0.001);
	gl_FragColor = vec4(clamp(dist, 0.0, 1.0), 0.0, 0.0, 1.0);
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

// The modulate quad is already in clip space; it must not go through the
// camera transform used by the volume pass.
const char* stencilQuadVertexShader = R"(#version 120
attribute vec3 a_position;

void main()
{
	gl_Position = vec4(a_position, 1.0);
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
	// Pin to the far plane so distant geometry is never behind the shell.
	gl_Position.z = gl_Position.w;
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
const char* postVertexShader = R"(#version 120
attribute vec2 a_position;

varying vec2 v_uv;

void main()
{
	v_uv = a_position * 0.5 + 0.5;
	gl_Position = vec4(a_position, 0.0, 1.0);
}
)";

// Optional G3D parity: Reinhard-style tone mapping and a depth-aware blur.
// Both are compiled into one program and selected by uniforms so the normal
// (disabled) path is a single texture fetch per pixel.
const char* postFragmentShader = R"(#version 120
uniform sampler2D u_scene;
uniform sampler2D u_depth;
uniform vec2 u_texelSize;
uniform float u_blurAmount;
uniform int u_toneMapEnabled;
uniform int u_blurEnabled;

varying vec2 v_uv;

vec3 toneMap(vec3 color)
{
	vec3 mapped = max(color, vec3(0.0)) / (max(color, vec3(0.0)) + vec3(1.0));
	return pow(mapped, vec3(1.0 / 2.2));
}

vec3 depthBlur(vec2 uv)
{
	float centreDepth = texture2D(u_depth, uv).r;
	vec3 sum = texture2D(u_scene, uv).rgb;
	float total = 1.0;
	for (int i = 0; i < 8; ++i) {
		float angle = float(i) * 0.78539816339;
		vec2 offset = vec2(cos(angle), sin(angle)) * u_texelSize * (u_blurAmount * 2.0 + 1.0);
		float depth = texture2D(u_depth, uv + offset).r;
		float weight = 1.0 / (1.0 + 80.0 * abs(depth - centreDepth));
		sum += texture2D(u_scene, uv + offset).rgb * weight;
		total += weight;
	}
	return sum / total;
}

void main()
{
	vec4 result = texture2D(u_scene, v_uv);
	if (u_blurEnabled == 1) {
		result.rgb = depthBlur(v_uv);
	}
	if (u_toneMapEnabled == 1) {
		result.rgb = toneMap(result.rgb);
	}
	gl_FragColor = result;
}
)";

void replaceAll(std::string& text, const char* from, const char* to)
{
	const std::string needle(from);
	if (needle.empty()) {
		return;
	}
	const std::string replacement(to);
	std::size_t position = 0;
	while ((position = text.find(needle, position)) != std::string::npos) {
		text.replace(position, needle.size(), replacement);
		position += replacement.size();
	}
}

// Rewrites shadow2D(sampler, coord).r into either a GLES3 texture() call
// or a constant lit value for GLES2 (which has no depth-compare sampler).
void replaceShadowCompare(std::string& text, const char* replacement)
{
	const std::string call("shadow2D(");
	std::size_t position = 0;
	while ((position = text.find(call, position)) != std::string::npos) {
		std::size_t cursor = position + call.size();
		int depth = 1;
		while (cursor < text.size() && depth > 0) {
			if (text[cursor] == '(') {
				++depth;
			}
			else if (text[cursor] == ')') {
				--depth;
			}
			++cursor;
		}
		std::string arguments = text.substr(position + call.size(), cursor - position - call.size() - 1);
		// Drop the trailing .r so the result works for both float and vec4.
		if (cursor < text.size() && text[cursor] == '.') {
			std::size_t end = cursor + 1;
			while (end < text.size() && std::isalpha(static_cast<unsigned char>(text[end]))) {
				++end;
			}
			cursor = end;
		}
		std::string result(replacement);
		if (result == "texture") {
			result = "texture(" + arguments + ")";
		}
		text.replace(position, cursor - position, result);
		position += result.size();
	}
}

std::string translateShader(const char* source, bool vertex, ShaderDialect dialect)
{
	std::string result(source);
	if (dialect == ShaderDialect::Desktop) {
		return result;
	}

	// GLSL ES 1.00 cannot resize a mat4 to mat3 in a constructor.
	replaceAll(result, "mat3(u_model)", "mat3(u_model[0].xyz, u_model[1].xyz, u_model[2].xyz)");

	if (dialect == ShaderDialect::GLES3) {
		replaceAll(result, "#version 120", "#version 300 es");
		const char* prefix = vertex ? "precision highp float;\nprecision highp int;\n"
									: "precision highp float;\nprecision highp int;\nout vec4 rbxFragColor;\n#define "
									  "gl_FragColor rbxFragColor\n";
		const std::size_t versionEnd = result.find('\n');
		result.insert(versionEnd == std::string::npos ? result.size() : versionEnd + 1, prefix);
		replaceAll(result, "attribute ", vertex ? "in " : "in ");
		replaceAll(result, "varying ", vertex ? "out " : "in ");
		replaceAll(result, "texture2D(", "texture(");
		replaceAll(result, "textureCube(", "texture(");
		// Sampler function parameters (sampleLocalPerspective/sampleLocalCube)
		// have no default precision in GLSL ES 3.00 fragment shaders, unlike
		// the uniforms below; Mesa rejects the mesh shader outright without
		// an explicit qualifier on sampler2DShadow parameters. This must run
		// before the uniform replacements, which would otherwise double up.
		replaceAll(result, "\tsampler2DShadow ", "\thighp sampler2DShadow ");
		replaceAll(result, "\tsamplerCube ", "\thighp samplerCube ");
		replaceAll(result, "(sampler2DShadow ", "(highp sampler2DShadow ");
		replaceAll(result, ", sampler2DShadow ", ", highp sampler2DShadow ");
		replaceAll(result, "(samplerCube ", "(highp samplerCube ");
		replaceAll(result, ", samplerCube ", ", highp samplerCube ");
		replaceAll(result, "uniform sampler2D", "uniform highp sampler2D");
		replaceAll(result, "uniform samplerCube", "uniform highp samplerCube");
		replaceShadowCompare(result, "texture");
	}
	else {
		replaceAll(result, "#version 120", "#version 100");
		const char* prefix =
			vertex
				? "precision highp float;\nprecision highp int;\n"
				: "#ifdef GL_FRAGMENT_PRECISION_HIGH\nprecision highp float;\n#else\nprecision mediump float;\n#endif\n"
				  "precision mediump int;\n";
		const std::size_t versionEnd = result.find('\n');
		result.insert(versionEnd == std::string::npos ? result.size() : versionEnd + 1, prefix);
		// GLES2 has neither cube depth-compare samplers nor guaranteed depth
		// textures: shadow maps are disabled by createShadows and every
		// sampler is bound to a harmless white texture.
		replaceAll(result, "sampler2DShadow", "sampler2D");
		replaceShadowCompare(result, "1.0");
	}
	return result;
}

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
	const char* vertexSource,
	const char* fragmentSource,
	const char* const attributeNames[],
	int attributeCount,
	std::string& error,
	ShaderDialect dialect
)
{
	std::string vertex = translateShader(vertexSource, true, dialect);
	std::string fragment = translateShader(fragmentSource, false, dialect);
	const char* vertexText = vertex.c_str();
	const char* fragmentText = fragment.c_str();
	GLuint vertexShader = compileShader(GL_VERTEX_SHADER, vertexText, error);
	if (!vertexShader) {
		return 0;
	}
	GLuint fragmentShader = compileShader(GL_FRAGMENT_SHADER, fragmentText, error);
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
	return desc.width > 0 && desc.height > 0 && desc.width <= maxDimension && desc.height <= maxDimension &&
		   static_cast<std::size_t>(desc.width) * static_cast<std::size_t>(desc.height) <= maxPixels;
}

// GL_RGBA8 is a sized ES3/desktop format; GLES2 only accepts GL_RGBA.
GLenum colorTextureInternalFormat(ShaderDialect dialect)
{
	return dialect == ShaderDialect::GLES2 ? GL_RGBA : GL_RGBA8;
}

int queryGLInteger(unsigned int name)
{
	using GetIntegervProc = void (*)(unsigned int, int*);
	auto getIntegerv = reinterpret_cast<GetIntegervProc>(GL::platformGetProcAddress()("glGetIntegerv"));
	if (!getIntegerv) {
		return 0;
	}
	int value = 0;
	getIntegerv(name, &value);
	return value;
}

std::vector<unsigned char> convertToRGBA(const TextureDesc& desc)
{
	const std::size_t pixelCount = static_cast<std::size_t>(desc.width) * static_cast<std::size_t>(desc.height);
	std::vector<unsigned char> result(pixelCount * 4, 255);

	if (!desc.pixels) {
		return result;
	}

	const unsigned char* source = static_cast<const unsigned char*>(desc.pixels);
	if (desc.channels == 1) {
		// Grayscale source mislabelled by format: replicate, opaque.
		for (std::size_t i = 0; i < pixelCount; ++i) {
			result[i * 4 + 0] = source[i];
			result[i * 4 + 1] = source[i];
			result[i * 4 + 2] = source[i];
			result[i * 4 + 3] = 255;
		}
		return result;
	}
	if (desc.channels == 2) {
		// Luminance+alpha source.
		for (std::size_t i = 0; i < pixelCount; ++i) {
			result[i * 4 + 0] = source[i * 2 + 0];
			result[i * 4 + 1] = source[i * 2 + 0];
			result[i * 4 + 2] = source[i * 2 + 0];
			result[i * 4 + 3] = source[i * 2 + 1];
		}
		return result;
	}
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
	shadowDeleteFramebuffers =
		reinterpret_cast<GL::PFNGLDELETEFRAMEBUFFERSPROC>(getProcAddress("glDeleteFramebuffers"));
	shadowBindFramebuffer = reinterpret_cast<GL::PFNGLBINDFRAMEBUFFERPROC>(getProcAddress("glBindFramebuffer"));
	shadowFramebufferTexture2D =
		reinterpret_cast<GL::PFNGLFRAMEBUFFERTEXTURE2DPROC>(getProcAddress("glFramebufferTexture2D"));
	shadowCheckFramebufferStatus =
		reinterpret_cast<GL::PFNGLCHECKFRAMEBUFFERSTATUSPROC>(getProcAddress("glCheckFramebufferStatus"));
	return shadowGenFramebuffers && shadowDeleteFramebuffers && shadowBindFramebuffer && shadowFramebufferTexture2D &&
		   shadowCheckFramebufferStatus;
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
	shadowDrawElementsInstanced =
		reinterpret_cast<GL::PFNGLDRAWELEMENTSINSTANCEDPROC>(getProcAddress("glDrawElementsInstanced"));
	shadowVertexAttribDivisor =
		reinterpret_cast<GL::PFNGLVERTEXATTRIBDIVISORPROC>(getProcAddress("glVertexAttribDivisor"));
	if (!shadowDrawElementsInstanced) {
		shadowDrawElementsInstanced =
			reinterpret_cast<GL::PFNGLDRAWELEMENTSINSTANCEDPROC>(getProcAddress("glDrawElementsInstancedEXT"));
	}
	if (!shadowVertexAttribDivisor) {
		shadowVertexAttribDivisor =
			reinterpret_cast<GL::PFNGLVERTEXATTRIBDIVISORPROC>(getProcAddress("glVertexAttribDivisorEXT"));
	}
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
	return genRenderbuffers && deleteRenderbuffers && bindRenderbuffer && renderbufferStorage &&
		   framebufferRenderbuffer;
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

	// Weld vertices by position first. Brick meshes duplicate every corner
	// per stud tile and per face (same position, different index, different
	// normal/uv), so keying edges by index would leave almost every edge
	// with a single face. The silhouette test would then degenerate to
	// "triangle faces the light" and extrude a prism from every light-facing
	// triangle: internal walls along every tile edge, bevel strip and mesh
	// diagonal, whose intersections with receivers leak through the
	// depth-fail count as dotted/scratch artifacts. Welding by position
	// restores the shared topology OGRE's EdgeListBuilder and the old G3D
	// shadow surface (computeWeld) assume. Exact float bits are enough:
	// duplicated corners carry bit-identical positions.
	struct WeldKey
	{
		std::uint32_t bits[3];

		bool operator==(const WeldKey& other) const
		{
			return bits[0] == other.bits[0] && bits[1] == other.bits[1] && bits[2] == other.bits[2];
		}
	};
	struct WeldKeyHash
	{
		std::size_t operator()(const WeldKey& key) const
		{
			std::uint64_t hash = key.bits[0] + 0x9e3779b97f4a7c15ull;
			hash = (hash ^ key.bits[1]) * 0xc2b2ae3d27d4eb4full;
			hash = (hash ^ key.bits[2]) * 0x165667919e3779f9ull;
			return static_cast<std::size_t>(hash ^ (hash >> 29));
		}
	};

	std::unordered_map<WeldKey, std::uint32_t, WeldKeyHash> weld;
	weld.reserve(data.vertices.size());
	std::vector<std::uint32_t> remap(data.vertices.size());
	geometry->positions.reserve(data.vertices.size());
	for (std::size_t i = 0; i < data.vertices.size(); ++i) {
		const Vertex& vertex = data.vertices[i];
		// Fold -0.0 into +0.0 so mirrored face constructions weld too.
		const float xyz[3] = {
			vertex.x == 0.0f ? 0.0f : vertex.x, vertex.y == 0.0f ? 0.0f : vertex.y, vertex.z == 0.0f ? 0.0f : vertex.z
		};
		WeldKey key;
		for (int axis = 0; axis < 3; ++axis) {
			std::memcpy(&key.bits[axis], &xyz[axis], sizeof(float));
		}
		auto found = weld.find(key);
		if (found == weld.end()) {
			remap[i] = static_cast<std::uint32_t>(geometry->positions.size());
			weld.emplace(key, remap[i]);
			geometry->positions.push_back(Vec3(xyz[0], xyz[1], xyz[2]));
		}
		else {
			remap[i] = found->second;
		}
	}

	// Remap indices onto welded vertices, dropping out-of-range and
	// degenerate triangles (bevel strips contain zero-area triangles whose
	// welded corners coincide).
	geometry->indices.reserve(data.indices.size());
	for (std::size_t t = 0; t + 2 < data.indices.size(); t += 3) {
		const std::uint32_t raw[3] = {data.indices[t], data.indices[t + 1], data.indices[t + 2]};
		if (raw[0] >= remap.size() || raw[1] >= remap.size() || raw[2] >= remap.size()) {
			continue;
		}
		const std::uint32_t welded[3] = {remap[raw[0]], remap[raw[1]], remap[raw[2]]};
		if (welded[0] == welded[1] || welded[1] == welded[2] || welded[0] == welded[2]) {
			continue;
		}
		geometry->indices.push_back(welded[0]);
		geometry->indices.push_back(welded[1]);
		geometry->indices.push_back(welded[2]);
	}

	// OGRE's EdgeListBuilder starts from shared triangle edges; only edges
	// between a light-facing and a dark-facing triangle (or boundary edges of
	// an open mesh) form the silhouette.
	std::unordered_map<std::uint64_t, int> edgeIndices;
	const std::size_t triangleCount = geometry->indices.size() / 3;
	for (std::size_t triangle = 0; triangle < triangleCount; ++triangle) {
		const std::uint32_t a = geometry->indices[triangle * 3 + 0];
		const std::uint32_t b = geometry->indices[triangle * 3 + 1];
		const std::uint32_t c = geometry->indices[triangle * 3 + 2];
		const std::uint32_t corners[3] = {a, b, c};
		for (int corner = 0; corner < 3; ++corner) {
			const std::uint32_t from = corners[corner];
			const std::uint32_t to = corners[(corner + 1) % 3];
			const std::uint64_t key =
				(static_cast<std::uint64_t>(std::min(from, to)) << 32) | static_cast<std::uint64_t>(std::max(from, to));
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
	unsigned int indexType = GL_UNSIGNED_INT;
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
	GLint shadowColorMap = -1;
	GLint tintDepthMap = -1;
	GLint tintDepthEnabled = -1;
	GLint shadowsEnabled = -1;
	GLint shadowBias = -1;
	GLint shadowSlopeBias = -1;
	GLint shadowNormalBias = -1;
	GLint shadowTexelSize = -1;
	GLint shadowPcfQuality = -1;
	// Local lights. Arrays are indexed only by the constant-bounded loop in
	// the fragment shader; shadow slots dispatch by explicit branches
	// because sampler arrays cannot be indexed by a data-driven slot.
	GLint localLightCount = -1;
	GLint localLightOnlyIndex = -1;
	GLint lightPassMode = -1;
	GLint localLightPosition = -1;
	GLint localLightColor = -1;
	GLint localLightDirection = -1;
	GLint localLightParams = -1;
	GLint localLightRight = -1;
	GLint localLightUp = -1;
	GLint localShadowViewProjection[4] = {-1, -1, -1, -1};
	GLint localShadowMap[4] = {-1, -1, -1, -1};
	GLint localShadowColorMap[4] = {-1, -1, -1, -1};
	GLint localShadowTintDepthMap[4] = {-1, -1, -1, -1};
	GLint localShadowTintEnabled[4] = {-1, -1, -1, -1};
	GLint localCubeDepthMap[4] = {-1, -1, -1, -1};
	GLint localCubeColorMap[4] = {-1, -1, -1, -1};
	GLint localCubeTintDepthMap[4] = {-1, -1, -1, -1};
};

struct GLRenderer::ShadowShader
{
	GLuint program = 0;
	GLint model = -1;
	GLint lightViewProjection = -1;
	GLuint programInstanced = 0;
	GLint lightViewProjectionInstanced = -1;

	// Same vertex paths, but writes the caster's transmittance into the
	// shadow atlas colour attachment instead of doing depth-only rendering.
	GLuint programTinted = 0;
	GLint modelTinted = -1;
	GLint lightViewProjectionTinted = -1;
	GLint shadowTint = -1;
	GLuint programTintedInstanced = 0;
	GLint lightViewProjectionTintedInstanced = -1;
	GLint shadowTintInstanced = -1;

	// Point-light cube depth: writes distance/range into a colour attachment
	// per cube face (see LocalShadowMap). Tinted cube faces reuse the
	// tinted programs above, which only need model + view-projection.
	GLuint programCubeDepth = 0;
	GLint modelCubeDepth = -1;
	GLint lightViewProjectionCubeDepth = -1;
	GLint lightPositionCubeDepth = -1;
	GLint rangeCubeDepth = -1;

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
	unsigned int cubeIndexType = GL_UNSIGNED_INT;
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

GLRenderer::GLRenderer(RendererBackend backend, bool offscreen) : m_backend(backend), m_offscreen(offscreen)
{
	m_boundTextureIds.fill(~0u);
	m_boundTextureTargets.fill(0);
}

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
	const GLContextApi requested = m_backend == RendererBackend::GLES ? GLContextApi::GLES3 : GLContextApi::Desktop;
	if (!m_context.create(nativeParent, width, height, samples, error, requested, m_offscreen)) {
		StandardOut::singleton()->print(MESSAGE_ERROR, "OpenGL renderer: %s", error.c_str());
		shutdown();
		return false;
	}
	switch (m_context.api()) {
	case GLContextApi::GLES3:
		m_dialect = ShaderDialect::GLES3;
		break;
	case GLContextApi::GLES2:
		m_dialect = ShaderDialect::GLES2;
		break;
	case GLContextApi::Desktop:
		m_dialect = ShaderDialect::Desktop;
		break;
	}
	if (m_dialect == ShaderDialect::GLES2) {
		m_depthBlur = false;
	}
	if (m_context.surfaceless() && (m_toneMapping || m_depthBlur)) {
		StandardOut::singleton()->print(
			MESSAGE_WARNING, "OpenGL renderer: post effects unavailable on surfaceless context"
		);
		m_toneMapping = false;
		m_depthBlur = false;
	}
	const char* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
	m_uintIndices = m_dialect != ShaderDialect::GLES2 ||
					(extensions && std::strstr(extensions, "OES_element_index_uint") != nullptr);
	if (m_dialect == ShaderDialect::GLES2 && !m_uintIndices) {
		StandardOut::singleton()->print(MESSAGE_INFO, "OpenGL ES 2: 16-bit mesh indices, no shadow maps");
	}

	m_context.makeCurrent();

	GLint stencilBits = 0;
	glGetIntegerv(GL_STENCIL_BITS, &stencilBits);
	m_stencilBits = std::max(0, static_cast<int>(stencilBits));
	if (const int queriedLights = queryGLInteger(0x0D31 /* GL_MAX_LIGHTS */); queriedLights > 0) {
		m_maxHardwareLights = queriedLights;
	}

	createShaders();
	if (!m_meshShader || !m_skyShader || !m_spriteShader || !m_meshShader->program || !m_skyShader->program ||
		!m_spriteShader->program) {
		StandardOut::singleton()->print(MESSAGE_ERROR, "OpenGL renderer: could not create shaders");
		shutdown();
		return false;
	}

	// createTexture refuses to run until initialised; the white texture
	// below is the first texture this renderer creates.
	m_initialised = true;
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

		// Placeholder bound to cube shadow slots that are not point lights:
		// those sampler branches are never taken, but every sampler unit
		// still needs a complete texture.
		TextureDesc faces[6];
		for (int face = 0; face < 6; ++face) {
			faces[face] = desc;
		}
		m_whiteCubeTextureRef = createTextureCube(faces);
	}

	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glEnable(GL_TEXTURE_2D);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

	m_viewportWidth = width;
	m_viewportHeight = height;
	invalidateStateCache();
	if (m_toneMapping || m_depthBlur) {
		ensurePostShader();
	}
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
	destroyPostShader();
	destroySceneFramebuffer();
	if (m_readbackFramebuffer && shadowDeleteFramebuffers) {
		shadowDeleteFramebuffers(1, &m_readbackFramebuffer);
		m_readbackFramebuffer = 0;
	}
	if (m_readbackTexture) {
		glDeleteTextures(1, &m_readbackTexture);
		m_readbackTexture = 0;
	}
	m_readbackWidth = 0;
	m_readbackHeight = 0;

	m_whiteTextureRef.reset();
	m_whiteCubeTextureRef.reset();
	m_meshes.clear();
	m_textures.clear();

	m_context.destroy();
	m_initialised = false;
}

namespace {

// Mesh fragment shader variant for contexts with few texture units. The
// full program uses 29 samplers (5 base + 4 perspective slots x3 + 4 cube
// slots x3); ES 3.0 only guarantees 16. Dropping cube shadows costs 12,
// each perspective slot 3 more. Only applied when the context reports
// fewer than 29 units, so capable drivers compile the original shader.
std::string meshFragmentForTextureUnits(int units)
{
	const std::string source = meshFragmentShader;
	if (units >= 29) {
		return source;
	}
	const bool dropCube = true;
	const bool dropPersp3 = units < 17;
	const bool dropAllPersp = units < 14;

	std::vector<std::string> lines;
	std::size_t start = 0;
	while (start < source.size()) {
		const std::size_t nl = source.find('\n', start);
		if (nl == std::string::npos) {
			lines.push_back(source.substr(start));
			break;
		}
		lines.push_back(source.substr(start, nl - start));
		start = nl + 1;
	}
	const auto contains = [](const std::string& line, const char* needle) {
		return line.find(needle) != std::string::npos;
	};
	const auto droppedSampler = [&](const std::string& line) {
		if (line.find("uniform sampler") == std::string::npos) {
			return false;
		}
		if (dropCube && (contains(line, "u_localCubeDepth") || contains(line, "u_localCubeColor") ||
						 contains(line, "u_localCubeTintDepth"))) {
			return true;
		}
		if (dropPersp3 && (contains(line, "u_localShadowMap3") || contains(line, "u_localShadowColor3") ||
						   contains(line, "u_localShadowTintDepth3"))) {
			return true;
		}
		if (dropAllPersp) {
			for (int slot = 0; slot < 3; ++slot) {
				const std::string suffix = std::to_string(slot);
				if (contains(line, ("u_localShadowMap" + suffix).c_str()) ||
					contains(line, ("u_localShadowColor" + suffix).c_str()) ||
					contains(line, ("u_localShadowTintDepth" + suffix).c_str())) {
					return true;
				}
			}
		}
		return false;
	};
	std::vector<std::string> kept;
	for (const std::string& line : lines) {
		if (!droppedSampler(line)) {
			kept.push_back(line);
		}
	}
	lines = std::move(kept);
	const auto findLine = [&](const char* needle, std::size_t from) {
		for (std::size_t i = from; i < lines.size(); ++i) {
			if (contains(lines[i], needle)) {
				return i;
			}
		}
		return lines.size();
	};

	if (dropCube) {
		const std::size_t cubeBegin = findLine("if (lightType == 0) {", 0);
		const std::size_t perspBegin = findLine("else if (slot == 0) {", cubeBegin);
		if (cubeBegin < lines.size() && perspBegin < lines.size()) {
			lines.erase(lines.begin() + cubeBegin, lines.begin() + perspBegin);
			auto& first = lines[cubeBegin];
			const std::size_t at = first.find("else if (slot == 0)");
			if (at != std::string::npos) {
				first.replace(at, std::string("else if (slot == 0)").size(), "if (lightType != 0 && slot == 0)");
			}
		}
	}
	if (dropPersp3) {
		const std::size_t sample3 = findLine("sampleLocalPerspective(u_localShadowMap3", 0);
		if (sample3 < lines.size() && sample3 > 0 && sample3 + 1 < lines.size()) {
			lines.erase(lines.begin() + sample3 - 1, lines.begin() + sample3 + 2);
		}
	}
	if (dropAllPersp) {
		const std::size_t chainBegin = findLine("if (lightType != 0 && slot == 0) {", 0);
		const std::size_t sample2 = findLine("sampleLocalPerspective(u_localShadowMap2", chainBegin);
		if (chainBegin < lines.size() && sample2 < lines.size() && sample2 + 1 < lines.size()) {
			lines.erase(lines.begin() + chainBegin, lines.begin() + sample2 + 2);
		}
	}

	std::string result;
	for (const std::string& line : lines) {
		result += line;
		result += '\n';
	}
	return result;
}

} // namespace

void GLRenderer::createShaders()
{
	std::string error;

	m_meshShader = std::make_unique<MeshShader>();
	const char* meshAttributes[] = {"a_position", "a_normal", "a_uv", "a_color"};
	const int textureUnits = queryGLInteger(0x8872 /* GL_MAX_TEXTURE_IMAGE_UNITS */);
	const std::string meshFragment = meshFragmentForTextureUnits(textureUnits > 0 ? textureUnits : 29);
	m_meshShader->program = linkProgram(meshVertexShader, meshFragment.c_str(), meshAttributes, 4, error, m_dialect);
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
	m_meshShader->shadowColorMap = uniform(m_meshShader->program, "u_shadowColorMap");
	m_meshShader->tintDepthMap = uniform(m_meshShader->program, "u_tintDepthMap");
	m_meshShader->tintDepthEnabled = uniform(m_meshShader->program, "u_tintDepthEnabled");
	m_meshShader->shadowsEnabled = uniform(m_meshShader->program, "u_shadowsEnabled");
	m_meshShader->shadowBias = uniform(m_meshShader->program, "u_shadowBias");
	m_meshShader->shadowSlopeBias = uniform(m_meshShader->program, "u_shadowSlopeBias");
	m_meshShader->shadowNormalBias = uniform(m_meshShader->program, "u_shadowNormalBias");
	m_meshShader->shadowTexelSize = uniform(m_meshShader->program, "u_shadowTexelSize");
	m_meshShader->shadowPcfQuality = uniform(m_meshShader->program, "u_shadowPcfQuality");
	m_meshShader->localLightCount = uniform(m_meshShader->program, "u_localLightCount");
	m_meshShader->localLightOnlyIndex = uniform(m_meshShader->program, "u_localLightOnlyIndex");
	m_meshShader->lightPassMode = uniform(m_meshShader->program, "u_lightPassMode");
	m_meshShader->localLightPosition = uniform(m_meshShader->program, "u_localLightPosition[0]");
	m_meshShader->localLightColor = uniform(m_meshShader->program, "u_localLightColor[0]");
	m_meshShader->localLightDirection = uniform(m_meshShader->program, "u_localLightDirection[0]");
	m_meshShader->localLightParams = uniform(m_meshShader->program, "u_localLightParams[0]");
	m_meshShader->localLightRight = uniform(m_meshShader->program, "u_localLightRight[0]");
	m_meshShader->localLightUp = uniform(m_meshShader->program, "u_localLightUp[0]");
	for (int slot = 0; slot < kMaxLocalShadowLights; ++slot) {
		const std::string suffix = std::to_string(slot);
		m_meshShader->localShadowViewProjection[slot] =
			uniform(m_meshShader->program, ("u_localShadowViewProjection" + suffix).c_str());
		m_meshShader->localShadowMap[slot] = uniform(m_meshShader->program, ("u_localShadowMap" + suffix).c_str());
		m_meshShader->localShadowColorMap[slot] =
			uniform(m_meshShader->program, ("u_localShadowColor" + suffix).c_str());
		m_meshShader->localShadowTintDepthMap[slot] =
			uniform(m_meshShader->program, ("u_localShadowTintDepth" + suffix).c_str());
		m_meshShader->localShadowTintEnabled[slot] =
			uniform(m_meshShader->program, ("u_localShadowTintEnabled" + suffix).c_str());
		m_meshShader->localCubeDepthMap[slot] = uniform(m_meshShader->program, ("u_localCubeDepth" + suffix).c_str());
		m_meshShader->localCubeColorMap[slot] = uniform(m_meshShader->program, ("u_localCubeColor" + suffix).c_str());
		m_meshShader->localCubeTintDepthMap[slot] =
			uniform(m_meshShader->program, ("u_localCubeTintDepth" + suffix).c_str());
	}
	m_meshShader->specular = uniform(m_meshShader->program, "u_specular");
	m_meshShader->shininess = uniform(m_meshShader->program, "u_shininess");
	m_meshShader->reflect = uniform(m_meshShader->program, "u_reflect");
	m_meshShader->envMap = uniform(m_meshShader->program, "u_envMap");

	// Shadow atlas is created lazily on the first endFrame (see there) so a
	// failed allocation at attach does not disable shadows for the session.

	m_skyShader = std::make_unique<SkyShader>();
	const char* skyAttributes[] = {"a_position"};
	m_skyShader->program = linkProgram(skyVertexShader, skyFragmentShader, skyAttributes, 1, error, m_dialect);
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
			{-1, -1, -1},
			{1, -1, -1},
			{1, 1, -1},
			{-1, 1, -1},
			{-1, -1, 1},
			{1, -1, 1},
			{1, 1, 1},
			{-1, 1, 1},
		};
		for (const auto& position : positions) {
			Vertex vertex;
			vertex.x = position[0];
			vertex.y = position[1];
			vertex.z = position[2];
			cube.vertices.push_back(vertex);
		}
		const std::uint32_t indices[36] = {
			0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1, 3, 2, 6, 3, 6, 7, 1, 5, 6, 1, 6, 2, 0, 3, 7, 0, 7, 4,
		};
		cube.indices.assign(indices, indices + 36);

		glGenBuffers(1, &m_skyShader->cubeVertexBuffer);
		glBindBuffer(GL_ARRAY_BUFFER, m_skyShader->cubeVertexBuffer);
		glBufferData(
			GL_ARRAY_BUFFER,
			static_cast<std::ptrdiff_t>(cube.vertices.size() * sizeof(Vertex)),
			cube.vertices.data(),
			GL_STATIC_DRAW
		);
		glGenBuffers(1, &m_skyShader->cubeIndexBuffer);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_skyShader->cubeIndexBuffer);
		if (!m_uintIndices) {
			std::vector<std::uint16_t> narrow(cube.indices.begin(), cube.indices.end());
			glBufferData(
				GL_ELEMENT_ARRAY_BUFFER,
				static_cast<std::ptrdiff_t>(narrow.size() * sizeof(std::uint16_t)),
				narrow.data(),
				GL_STATIC_DRAW
			);
			m_skyShader->cubeIndexType = GL_UNSIGNED_SHORT;
		}
		else {
			glBufferData(
				GL_ELEMENT_ARRAY_BUFFER,
				static_cast<std::ptrdiff_t>(cube.indices.size() * sizeof(std::uint32_t)),
				cube.indices.data(),
				GL_STATIC_DRAW
			);
		}
		m_skyShader->cubeIndexCount = static_cast<GLsizei>(cube.indices.size());
	}

	m_spriteShader = std::make_unique<SpriteShader>();
	const char* spriteAttributes[] = {"a_position", "a_uv", "a_color"};
	m_spriteShader->program =
		linkProgram(spriteVertexShader, spriteFragmentShader, spriteAttributes, 3, error, m_dialect);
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
		linkProgram(stencilVolumeVertexShader, shadowFragmentShader, stencilAttributes, 1, error, m_dialect);
	if (!m_stencilShader->volumeProgram) {
		StandardOut::singleton()->print(MESSAGE_WARNING, "OpenGL stencil volume shader: %s", error.c_str());
	}
	m_stencilShader->volumeViewProjection =
		m_stencilShader->volumeProgram ? uniform(m_stencilShader->volumeProgram, "u_viewProjection") : -1;
	m_stencilShader->modulateProgram =
		linkProgram(stencilQuadVertexShader, stencilModulateFragmentShader, stencilAttributes, 1, error, m_dialect);
	if (!m_stencilShader->modulateProgram) {
		StandardOut::singleton()->print(MESSAGE_WARNING, "OpenGL stencil modulation shader: %s", error.c_str());
	}
	m_stencilShader->shadowColor =
		m_stencilShader->modulateProgram ? uniform(m_stencilShader->modulateProgram, "u_shadowColor") : -1;
	glGenBuffers(1, &m_stencilShader->volumeBuffer);
	glGenBuffers(1, &m_stencilShader->quadBuffer);
	const Vec3 quad[4] = {
		Vec3(-1.0f, -1.0f, 0.0f), Vec3(1.0f, -1.0f, 0.0f), Vec3(-1.0f, 1.0f, 0.0f), Vec3(1.0f, 1.0f, 0.0f)
	};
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
	if (m_dialect == ShaderDialect::GLES2) {
		// GLES2 has no portable depth-compare sampler or depth texture;
		// stencil shadows still work through their separate programs.
		StandardOut::singleton()->print(MESSAGE_INFO, "OpenGL ES 2: shadow maps unavailable");
		return false;
	}

	std::string error;
	const char* attributes[] = {"a_position"};
	m_shadowShader = std::make_unique<ShadowShader>();
	m_shadowShader->program = linkProgram(shadowVertexShader, shadowFragmentShader, attributes, 1, error, m_dialect);
	if (!m_shadowShader->program) {
		StandardOut::singleton()->print(MESSAGE_WARNING, "OpenGL shadow shader: %s", error.c_str());
		m_shadowShader.reset();
		return false;
	}
	m_shadowShader->model = uniform(m_shadowShader->program, "u_model");
	m_shadowShader->lightViewProjection = uniform(m_shadowShader->program, "u_lightViewProjection");
	m_shadowShader->programTinted =
		linkProgram(shadowVertexShader, tintedShadowFragmentShader, attributes, 1, error, m_dialect);
	if (m_shadowShader->programTinted) {
		m_shadowShader->modelTinted = uniform(m_shadowShader->programTinted, "u_model");
		m_shadowShader->lightViewProjectionTinted = uniform(m_shadowShader->programTinted, "u_lightViewProjection");
		m_shadowShader->shadowTint = uniform(m_shadowShader->programTinted, "u_shadowTint");
	}

	int size = std::clamp(m_light.shadowMapSize, 256, 4096);
	const int cascadeCount = std::clamp(m_light.shadowCascadeCount, 1, 4);
	const int columns = cascadeCount > 1 ? 2 : 1;
	const int rows = cascadeCount > 2 ? 2 : 1;
	if (const int maxTextureSize = queryGLInteger(0x0D33 /* GL_MAX_TEXTURE_SIZE */); maxTextureSize > 0) {
		size = std::min(size, maxTextureSize / std::max(columns, rows));
		size = std::max(size, 1);
	}
	glGenTextures(1, &m_shadowMap.texture);
	glBindTexture(GL_TEXTURE_2D, m_shadowMap.texture);
	glTexImage2D(
		GL_TEXTURE_2D,
		0,
		GL_DEPTH_COMPONENT16,
		size * columns,
		size * rows,
		0,
		GL_DEPTH_COMPONENT,
		GL_UNSIGNED_SHORT,
		nullptr
	);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);

	// Transmittance atlas. Cleared to white each frame; translucent casters
	// multiply their rgb into it so receivers can tint transmitted sunlight.
	glGenTextures(1, &m_shadowMap.colorTexture);
	glBindTexture(GL_TEXTURE_2D, m_shadowMap.colorTexture);
	glTexImage2D(
		GL_TEXTURE_2D,
		0,
		colorTextureInternalFormat(m_dialect),
		size * columns,
		size * rows,
		0,
		GL_RGBA,
		GL_UNSIGNED_BYTE,
		nullptr
	);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	shadowGenFramebuffers(1, &m_shadowMap.framebuffer);
	shadowBindFramebuffer(GL_FRAMEBUFFER, m_shadowMap.framebuffer);
	shadowFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, m_shadowMap.texture, 0);
	shadowFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_shadowMap.colorTexture, 0);
	setDrawBuffer(GL_COLOR_ATTACHMENT0);
	setReadBuffer(GL_NONE);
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

	// Nearest translucent-caster depth, in its own FBO so the opaque depth
	// attachment above stays untouched. Optional: receivers fall back to
	// ungated tints when this framebuffer cannot be created.
	glGenTextures(1, &m_shadowMap.tintDepthTexture);
	glBindTexture(GL_TEXTURE_2D, m_shadowMap.tintDepthTexture);
	glTexImage2D(
		GL_TEXTURE_2D,
		0,
		GL_DEPTH_COMPONENT16,
		size * columns,
		size * rows,
		0,
		GL_DEPTH_COMPONENT,
		GL_UNSIGNED_INT,
		nullptr
	);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	shadowGenFramebuffers(1, &m_shadowMap.tintDepthFramebuffer);
	shadowBindFramebuffer(GL_FRAMEBUFFER, m_shadowMap.tintDepthFramebuffer);
	shadowFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, m_shadowMap.tintDepthTexture, 0);
	setDrawBuffer(GL_NONE);
	setReadBuffer(GL_NONE);
	if (shadowCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		shadowDeleteFramebuffers(1, &m_shadowMap.tintDepthFramebuffer);
		m_shadowMap.tintDepthFramebuffer = 0;
		glDeleteTextures(1, &m_shadowMap.tintDepthTexture);
		m_shadowMap.tintDepthTexture = 0;
	}
	shadowBindFramebuffer(GL_FRAMEBUFFER, 0);
	glBindTexture(GL_TEXTURE_2D, 0);
	invalidateStateCache();

	// Point-light cube depth program. Optional: without it point lights
	// simply cast no shadow maps (spot/surface still can).
	m_shadowShader->programCubeDepth =
		linkProgram(cubeShadowVertexShader, cubeDepthFragmentShader, attributes, 1, error, m_dialect);
	if (m_shadowShader->programCubeDepth) {
		m_shadowShader->modelCubeDepth = uniform(m_shadowShader->programCubeDepth, "u_model");
		m_shadowShader->lightViewProjectionCubeDepth =
			uniform(m_shadowShader->programCubeDepth, "u_lightViewProjection");
		m_shadowShader->lightPositionCubeDepth = uniform(m_shadowShader->programCubeDepth, "u_lightPosition");
		m_shadowShader->rangeCubeDepth = uniform(m_shadowShader->programCubeDepth, "u_range");
	}
	else {
		StandardOut::singleton()->print(
			MESSAGE_WARNING, "OpenGL point-light cube shadow shader unavailable: %s", error.c_str()
		);
	}

	if (loadInstancingFunctions()) {
		const char* instancedAttributes[] = {"a_position", "a_iModel0", "a_iModel1", "a_iModel2", "a_iModel3"};
		m_shadowShader->programInstanced =
			linkProgram(shadowInstancedVertexShader, shadowFragmentShader, instancedAttributes, 5, error, m_dialect);
		if (m_shadowShader->programInstanced) {
			m_shadowShader->lightViewProjectionInstanced =
				uniform(m_shadowShader->programInstanced, "u_lightViewProjection");
			glGenBuffers(1, &m_shadowShader->instanceBuffer);
		}
		m_shadowShader->programTintedInstanced = linkProgram(
			shadowInstancedVertexShader, tintedShadowFragmentShader, instancedAttributes, 5, error, m_dialect
		);
		if (m_shadowShader->programTintedInstanced) {
			m_shadowShader->lightViewProjectionTintedInstanced =
				uniform(m_shadowShader->programTintedInstanced, "u_lightViewProjection");
			m_shadowShader->shadowTintInstanced = uniform(m_shadowShader->programTintedInstanced, "u_shadowTint");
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
		if (m_shadowShader->programTinted) {
			glDeleteProgram(m_shadowShader->programTinted);
		}
		if (m_shadowShader->programTintedInstanced) {
			glDeleteProgram(m_shadowShader->programTintedInstanced);
		}
		if (m_shadowShader->programCubeDepth) {
			glDeleteProgram(m_shadowShader->programCubeDepth);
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
	if (m_shadowMap.colorTexture) {
		glDeleteTextures(1, &m_shadowMap.colorTexture);
		m_shadowMap.colorTexture = 0;
	}
	if (m_shadowMap.tintDepthTexture) {
		glDeleteTextures(1, &m_shadowMap.tintDepthTexture);
		m_shadowMap.tintDepthTexture = 0;
	}
	if (m_shadowMap.tintDepthFramebuffer) {
		shadowDeleteFramebuffers(1, &m_shadowMap.tintDepthFramebuffer);
		m_shadowMap.tintDepthFramebuffer = 0;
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
	for (int slot = 0; slot < kMaxLocalShadowLights; ++slot) {
		destroyLocalShadowMap(slot);
	}
	m_localShadowsRendered = false;
}

void GLRenderer::destroyLocalShadowMap(int slot)
{
	LocalShadowMap& map = m_localShadowMaps[slot];
	const auto deleteTextures = [](unsigned int& id) {
		if (id) {
			glDeleteTextures(1, &id);
			id = 0;
		}
	};
	const auto deleteFramebuffers = [](unsigned int& id) {
		if (id && shadowDeleteFramebuffers) {
			shadowDeleteFramebuffers(1, &id);
		}
		id = 0;
	};
	const auto deleteRenderbuffers = [](unsigned int& id) {
		if (id && ::RBX::Graphics::deleteRenderbuffers) {
			::RBX::Graphics::deleteRenderbuffers(1, &id);
		}
		id = 0;
	};
	deleteFramebuffers(map.framebuffer);
	deleteTextures(map.texture);
	deleteTextures(map.colorTexture);
	deleteTextures(map.tintDepthTexture);
	deleteFramebuffers(map.tintDepthFramebuffer);
	deleteTextures(map.cubeDepthTexture);
	deleteTextures(map.cubeColorTexture);
	deleteTextures(map.cubeTintDepthTexture);
	deleteFramebuffers(map.cubeDepthFramebuffer);
	deleteFramebuffers(map.cubeColorFramebuffer);
	deleteFramebuffers(map.cubeTintDepthFramebuffer);
	deleteRenderbuffers(map.cubeDepthRenderbuffer);
	deleteRenderbuffers(map.cubeColorRenderbuffer);
	deleteRenderbuffers(map.cubeTintDepthRenderbuffer);
	map.size = 0;
	map.cube = false;
}

bool GLRenderer::createLocalShadowMap(int slot, bool cube, int size)
{
	LocalShadowMap& map = m_localShadowMaps[slot];
	size = std::clamp(size, 64, 4096);
	const bool ready =
		map.size == size && map.cube == cube && (cube ? map.cubeDepthFramebuffer != 0 : map.framebuffer != 0);
	if (ready) {
		return true;
	}
	destroyLocalShadowMap(slot);
	if (!loadShadowFunctions() || !loadRenderbufferFunctions()) {
		return false;
	}

	if (cube) {
		const auto makeCubeTexture = [&](unsigned int& texture) {
			glGenTextures(1, &texture);
			glBindTexture(GL_TEXTURE_CUBE_MAP, texture);
			for (int face = 0; face < 6; ++face) {
				glTexImage2D(
					GL_TEXTURE_CUBE_MAP_POSITIVE_X + face,
					0,
					colorTextureInternalFormat(m_dialect),
					size,
					size,
					0,
					GL_RGBA,
					GL_UNSIGNED_BYTE,
					nullptr
				);
			}
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
			glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
		};
		makeCubeTexture(map.cubeDepthTexture);
		makeCubeTexture(map.cubeColorTexture);
		makeCubeTexture(map.cubeTintDepthTexture);

		const auto makeCubeFramebuffer =
			[&](unsigned int& framebuffer, unsigned int& renderbuffer, unsigned int texture) {
				shadowGenFramebuffers(1, &framebuffer);
				genRenderbuffers(1, &renderbuffer);
				shadowBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
				bindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
				renderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, size, size);
				framebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, renderbuffer);
				shadowFramebufferTexture2D(
					GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_CUBE_MAP_POSITIVE_X, texture, 0
				);
				setDrawBuffer(GL_COLOR_ATTACHMENT0);
				setReadBuffer(GL_NONE);
				const bool complete = shadowCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
				shadowBindFramebuffer(GL_FRAMEBUFFER, 0);
				bindRenderbuffer(GL_RENDERBUFFER, 0);
				return complete;
			};
		if (!makeCubeFramebuffer(map.cubeDepthFramebuffer, map.cubeDepthRenderbuffer, map.cubeDepthTexture) ||
			!makeCubeFramebuffer(map.cubeColorFramebuffer, map.cubeColorRenderbuffer, map.cubeColorTexture) ||
			!makeCubeFramebuffer(
				map.cubeTintDepthFramebuffer, map.cubeTintDepthRenderbuffer, map.cubeTintDepthTexture
			)) {
			destroyLocalShadowMap(slot);
			return false;
		}
	}
	else {
		glGenTextures(1, &map.texture);
		glBindTexture(GL_TEXTURE_2D, map.texture);
		glTexImage2D(
			GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT16, size, size, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, nullptr
		);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);

		glGenTextures(1, &map.colorTexture);
		glBindTexture(GL_TEXTURE_2D, map.colorTexture);
		glTexImage2D(
			GL_TEXTURE_2D, 0, colorTextureInternalFormat(m_dialect), size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr
		);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

		shadowGenFramebuffers(1, &map.framebuffer);
		shadowBindFramebuffer(GL_FRAMEBUFFER, map.framebuffer);
		shadowFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, map.texture, 0);
		shadowFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, map.colorTexture, 0);
		setDrawBuffer(GL_COLOR_ATTACHMENT0);
		setReadBuffer(GL_NONE);
		const bool complete = shadowCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
		shadowBindFramebuffer(GL_FRAMEBUFFER, 0);
		glBindTexture(GL_TEXTURE_2D, 0);
		if (!complete) {
			destroyLocalShadowMap(slot);
			return false;
		}

		// Optional nearest-translucent depth, mirroring the sun atlas: when
		// it cannot be created receivers simply use ungated tints.
		glGenTextures(1, &map.tintDepthTexture);
		glBindTexture(GL_TEXTURE_2D, map.tintDepthTexture);
		glTexImage2D(
			GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT16, size, size, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, nullptr
		);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		shadowGenFramebuffers(1, &map.tintDepthFramebuffer);
		shadowBindFramebuffer(GL_FRAMEBUFFER, map.tintDepthFramebuffer);
		shadowFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, map.tintDepthTexture, 0);
		setDrawBuffer(GL_NONE);
		setReadBuffer(GL_NONE);
		if (shadowCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
			shadowDeleteFramebuffers(1, &map.tintDepthFramebuffer);
			map.tintDepthFramebuffer = 0;
			glDeleteTextures(1, &map.tintDepthTexture);
			map.tintDepthTexture = 0;
		}
		shadowBindFramebuffer(GL_FRAMEBUFFER, 0);
		glBindTexture(GL_TEXTURE_2D, 0);
	}

	map.size = size;
	map.cube = cube;
	invalidateStateCache();
	return true;
}

void GLRenderer::renderLocalShadowPass()
{
	m_localShadowsRendered = false;
	m_localLightShadowSlots.fill(-1);
	m_localShadowSlotTypes.fill(0);
	if (!m_shadowShader || !m_shadowShader->program) {
		return;
	}

	const int lightCount = std::min(static_cast<int>(m_light.localLights.size()), kMaxLocalLights);
	const auto finiteVec = [](const Vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
	const auto lightValid = [&](const LocalLight& light) {
		return finiteVec(light.position) && finiteVec(light.direction) && finiteVec(light.right) &&
			   finiteVec(light.up) && std::isfinite(light.color.r) && std::isfinite(light.color.g) &&
			   std::isfinite(light.color.b) && std::isfinite(light.brightness) && std::isfinite(light.range) &&
			   std::isfinite(light.angleDegrees) && light.range > 0.0f && light.brightness > 0.0f &&
			   light.color.r + light.color.g + light.color.b > 0.0f;
	};

	// Nearest shadow-casting lights to the camera win the four slots; any
	// further casters fall back to unshadowed shading this frame.
	std::vector<int> candidates;
	for (int i = 0; i < lightCount; ++i) {
		const LocalLight& light = m_light.localLights[i];
		if (light.castShadows && lightValid(light)) {
			candidates.push_back(i);
		}
	}
	if (candidates.empty()) {
		return;
	}
	std::sort(candidates.begin(), candidates.end(), [&](int a, int b) {
		const Vec3 deltaA = m_light.localLights[a].position - m_camera.position;
		const Vec3 deltaB = m_light.localLights[b].position - m_camera.position;
		return dot(deltaA, deltaA) < dot(deltaB, deltaB);
	});
	if (static_cast<int>(candidates.size()) > kMaxLocalShadowLights) {
		candidates.resize(kMaxLocalShadowLights);
	}

	struct LocalCaster
	{
		const PendingMesh* mesh;
		GLMesh* glMesh;
		AABox worldBox;
		bool colored;
	};
	std::vector<LocalCaster> casters;
	for (const PendingMesh& pending : m_pendingMeshes) {
		if (pending.transient || pending.lines || !pending.mesh || pending.material.unlit ||
			!pending.material.castShadows || pending.material.blend == BlendMode::Additive) {
			continue;
		}
		const Color4& tint = pending.material.shadowColor;
		if (tint.a > 0.0f && tint.r >= 0.999f && tint.g >= 0.999f && tint.b >= 0.999f) {
			continue;
		}
		GLMesh* glMesh = static_cast<GLMesh*>(pending.mesh.get());
		if (!glMesh) {
			continue;
		}
		casters.push_back({&pending, glMesh, transformBounds(pending.transform, glMesh->bounds()), tint.a > 0.0f});
	}
	if (casters.empty()) {
		return;
	}

	const int perspectiveSize = std::clamp(m_light.shadowMapSize / 2, 256, 1024);
	const int cubeSize = std::max(64, perspectiveSize / 2);
	const auto inRange = [](const LocalCaster& caster, const Vec3& position, float range) {
		const Vec3 center = caster.worldBox.center();
		const Vec3 delta = center - position;
		const float reach = range + caster.worldBox.radius();
		return dot(delta, delta) <= reach * reach;
	};

	// Non-instanced caster draws for one value of the light view-projection;
	// local shadow maps are small and capped at four lights, so the sun
	// pass's instancing would not pay off here.
	const auto drawDepthCasters =
		[&](bool colored, const Mat4& viewProjection, bool cube, const Vec3& lightPosition, float range) {
			const GLuint program = cube ? m_shadowShader->programCubeDepth : m_shadowShader->program;
			if (!program) {
				return;
			}
			useProgramCached(program);
			if (cube) {
				glUniformMatrix4fv(m_shadowShader->modelCubeDepth, 1, GL_FALSE, Mat4::identity().m);
				glUniformMatrix4fv(m_shadowShader->lightViewProjectionCubeDepth, 1, GL_FALSE, viewProjection.m);
				glUniform3f(m_shadowShader->lightPositionCubeDepth, lightPosition.x, lightPosition.y, lightPosition.z);
				glUniform1f(m_shadowShader->rangeCubeDepth, range);
			}
			else {
				glUniformMatrix4fv(m_shadowShader->lightViewProjection, 1, GL_FALSE, viewProjection.m);
			}
			for (const LocalCaster& caster : casters) {
				if (caster.colored != colored || !inRange(caster, lightPosition, range)) {
					continue;
				}
				if (!cube) {
					glUniformMatrix4fv(m_shadowShader->model, 1, GL_FALSE, caster.mesh->transform.m);
				}
				else {
					glUniformMatrix4fv(m_shadowShader->modelCubeDepth, 1, GL_FALSE, caster.mesh->transform.m);
				}
				setupAttribs(AttribLayout::Shadow, caster.glMesh->vertexBuffer);
				setElementBuffer(caster.glMesh->indexBuffer);
				glDrawElements(GL_TRIANGLES, caster.glMesh->indexCount, caster.glMesh->indexType, nullptr);
			}
		};
	const auto drawTintCasters = [&](const Mat4& viewProjection, const Vec3& lightPosition, float range) {
		if (!m_shadowShader->programTinted) {
			return;
		}
		useProgramCached(m_shadowShader->programTinted);
		glUniformMatrix4fv(m_shadowShader->lightViewProjectionTinted, 1, GL_FALSE, viewProjection.m);
		for (const LocalCaster& caster : casters) {
			if (!caster.colored || !inRange(caster, lightPosition, range)) {
				continue;
			}
			glUniformMatrix4fv(m_shadowShader->modelTinted, 1, GL_FALSE, caster.mesh->transform.m);
			const Color4& tint = caster.mesh->material.shadowColor;
			glUniform4f(m_shadowShader->shadowTint, tint.r, tint.g, tint.b, 1.0f);
			setupAttribs(AttribLayout::Shadow, caster.glMesh->vertexBuffer);
			setElementBuffer(caster.glMesh->indexBuffer);
			glDrawElements(GL_TRIANGLES, caster.glMesh->indexCount, caster.glMesh->indexType, nullptr);
		}
	};

	const float nearPlane = 0.05f;
	// Cube captures per GL face (+X,-X,+Y,-Y,+Z,-Z). The up vectors follow
	// from the cube-map (sc,tc,ma) table in the spec: side faces sample
	// tc=-ry, so their cameras must look with up=-Y or the captured image
	// comes back rotated 180 degrees; +Y needs up=+Z and -Y up=-Z.
	static const Vec3 cubeForward[6] = {
		Vec3(1, 0, 0), Vec3(-1, 0, 0), Vec3(0, 1, 0), Vec3(0, -1, 0), Vec3(0, 0, 1), Vec3(0, 0, -1)
	};
	static const Vec3 cubeUp[6] = {
		Vec3(0, -1, 0), Vec3(0, -1, 0), Vec3(0, 0, 1), Vec3(0, 0, -1), Vec3(0, -1, 0), Vec3(0, -1, 0)
	};
	const float pi = 3.14159265f;

	for (int slot = 0; slot < static_cast<int>(candidates.size()); ++slot) {
		const int lightIndex = candidates[slot];
		const LocalLight& light = m_light.localLights[lightIndex];
		const bool cube = light.type == LocalLightType::Point;

		if (cube && !m_shadowShader->programCubeDepth) {
			continue;
		}
		if (!createLocalShadowMap(slot, cube, cube ? cubeSize : perspectiveSize)) {
			continue;
		}
		LocalShadowMap& map = m_localShadowMaps[slot];

		setCullEnabled(true);
		glCullFace(GL_BACK);
		applyBlendMode(BlendMode::None);
		setDepthTest(true);

		if (cube) {
			const Mat4 projection = Mat4::perspective(pi * 0.5f, 1.0f, nearPlane, std::max(light.range, 0.1f));
			bool rendered = true;
			for (int face = 0; face < 6 && rendered; ++face) {
				const Mat4 view = Mat4::lookAt(light.position, light.position + cubeForward[face], cubeUp[face]);
				const Mat4 viewProjection = projection * view;
				const GLenum target = GL_TEXTURE_CUBE_MAP_POSITIVE_X + face;

				// Encoded distance.
				shadowBindFramebuffer(GL_FRAMEBUFFER, map.cubeDepthFramebuffer);
				shadowFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, map.cubeDepthTexture, 0);
				glViewport(0, 0, cubeSize, cubeSize);
				glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
				clearDepth(1.0f);
				// Depth clears honour the depth mask, which the previous
				// slot's tint pass left off: enable writes before clearing
				// or the fresh depth buffer stays at 0 and culls everything.
				setDepthWrite(true);
				glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
				glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
				setPolygonOffset(1.0f, 4.0f);
				drawDepthCasters(false, viewProjection, true, light.position, light.range);

				// Nearest translucent caster distance (tint gating).
				shadowBindFramebuffer(GL_FRAMEBUFFER, map.cubeTintDepthFramebuffer);
				shadowFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, map.cubeTintDepthTexture, 0);
				glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
				clearDepth(1.0f);
				setDepthWrite(true);
				glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
				setPolygonOffset(0.0f, 0.0f);
				drawDepthCasters(true, viewProjection, true, light.position, light.range);

				// Transmittance colour.
				shadowBindFramebuffer(GL_FRAMEBUFFER, map.cubeColorFramebuffer);
				shadowFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, map.cubeColorTexture, 0);
				glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
				clearDepth(1.0f);
				setDepthWrite(true);
				glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
				glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
				setDepthWrite(false);
				setPolygonOffset(0.0f, 0.0f);
				glEnable(GL_BLEND);
				glBlendFunc(GL_DST_COLOR, GL_ZERO);
				drawTintCasters(viewProjection, light.position, light.range);
				glDisable(GL_BLEND);
			}
			if (rendered) {
				m_localLightShadowSlots[lightIndex] = slot;
				m_localShadowSlotTypes[slot] = 2;
				m_localShadowsRendered = true;
			}
		}
		else {
			Vec3 direction = light.direction.normalized();
			if (direction.length() < 0.001f) {
				direction = Vec3(0.0f, 0.0f, -1.0f);
			}
			Vec3 up = light.up - direction * dot(direction, light.up);
			if (up.length() < 0.001f) {
				up = std::abs(direction.y) > 0.9f ? Vec3(1.0f, 0.0f, 0.0f) : Vec3(0.0f, 1.0f, 0.0f);
				up = up - direction * dot(direction, up);
			}
			up = up.normalized();

			const float halfAngle = std::clamp(light.angleDegrees * 0.5f, 0.5f, 89.0f);
			float aspect = 1.0f;
			if (light.type == LocalLightType::Surface && light.halfHeight > 0.001f) {
				aspect = std::clamp(light.halfWidth / std::max(light.halfHeight, 0.001f), 0.05f, 20.0f);
			}
			const Mat4 view = Mat4::lookAt(light.position, light.position + direction, up);
			const Mat4 projection =
				Mat4::perspective(halfAngle * 2.0f * pi / 180.0f, aspect, nearPlane, std::max(light.range, 0.1f));
			const Mat4 viewProjection = projection * view;
			m_localShadowViewProjections[slot] = viewProjection;

			const int size = perspectiveSize;
			glViewport(0, 0, size, size);
			shadowBindFramebuffer(GL_FRAMEBUFFER, map.framebuffer);
			glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
			clearDepth(1.0f);
			setDepthWrite(true);
			glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
			glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

			if (map.tintDepthFramebuffer) {
				shadowBindFramebuffer(GL_FRAMEBUFFER, map.tintDepthFramebuffer);
				clearDepth(1.0f);
				setDepthWrite(true);
				glClear(GL_DEPTH_BUFFER_BIT);
				glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
				setDepthWrite(true);
				setPolygonOffset(0.0f, 0.0f);
				drawDepthCasters(true, viewProjection, false, light.position, light.range);
				shadowBindFramebuffer(GL_FRAMEBUFFER, map.framebuffer);
				glViewport(0, 0, size, size);
			}

			glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
			setDepthWrite(true);
			setPolygonOffset(1.0f, 4.0f);
			drawDepthCasters(false, viewProjection, false, light.position, light.range);

			glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
			setDepthWrite(false);
			setPolygonOffset(0.0f, 0.0f);
			glEnable(GL_BLEND);
			glBlendFunc(GL_DST_COLOR, GL_ZERO);
			drawTintCasters(viewProjection, light.position, light.range);
			glDisable(GL_BLEND);

			m_localLightShadowSlots[lightIndex] = slot;
			m_localShadowSlotTypes[slot] = 1;
			m_localShadowsRendered = true;
		}
	}

	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	setPolygonOffset(0.0f, 0.0f);
	if (m_sceneFramebuffer) {
		shadowBindFramebuffer(GL_FRAMEBUFFER, m_sceneFramebuffer);
		glViewport(0, 0, m_renderWidth, m_renderHeight);
	}
	else {
		shadowBindFramebuffer(GL_FRAMEBUFFER, 0);
		glViewport(0, 0, m_viewportWidth, m_viewportHeight);
	}
	glClearColor(m_camera.clearColor.r, m_camera.clearColor.g, m_camera.clearColor.b, m_camera.clearColor.a);
	// Blend was toggled directly; the cache still believes None (restored
	// above), but attribs were repointed at shadow buffers.
	m_attribStateValid = false;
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
	// A requested-but-unavailable post program must not divert rendering
	// into a scene FBO that then has no presentation path.
	const bool postActive = (m_toneMapping || m_depthBlur) && m_postShader && m_postShader->program != 0;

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
	if (!postActive && !m_context.surfaceless() &&
		(scale >= 0.999 || scale <= 0.0 || !shadowGenFramebuffers || !loadBlitFunction())) {
		// Rendering straight to the default framebuffer.
		m_sceneHasStencil = m_stencilBits > 0;
		return;
	}
	if (!shadowGenFramebuffers) {
		m_sceneHasStencil = m_stencilBits > 0;
		return;
	}
	m_renderWidth = std::max(1, static_cast<int>(m_viewportWidth * scale));
	m_renderHeight = std::max(1, static_cast<int>(m_viewportHeight * scale));

	glGenTextures(1, &m_sceneColorTexture);
	glBindTexture(GL_TEXTURE_2D, m_sceneColorTexture);
	glTexImage2D(
		GL_TEXTURE_2D,
		0,
		colorTextureInternalFormat(m_dialect),
		m_renderWidth,
		m_renderHeight,
		0,
		GL_RGBA,
		GL_UNSIGNED_BYTE,
		nullptr
	);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	// The scaled scene needs its own stencil buffer when shadow volumes are
	// selected; the default framebuffer already has one from GLContext.
	bool useDepthStencilTexture = false;
	const bool needDepthTexture = postActive && m_depthBlur && m_dialect != ShaderDialect::GLES2;
	if (m_stencilBits > 0 && m_dialect != ShaderDialect::GLES2 && loadRenderbufferFunctions() && !needDepthTexture) {
		genRenderbuffers(1, &m_sceneDepthStencilBuffer);
		bindRenderbuffer(GL_RENDERBUFFER, m_sceneDepthStencilBuffer);
		renderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, m_renderWidth, m_renderHeight);
		bindRenderbuffer(GL_RENDERBUFFER, 0);
		m_sceneDepthBufferIsStencil = true;
	}
	else if (m_dialect == ShaderDialect::GLES2 && loadRenderbufferFunctions()) {
		// GLES2 has no portable depth textures: a depth renderbuffer keeps
		// the FBO complete and depth blur stays disabled on this dialect.
		genRenderbuffers(1, &m_sceneDepthStencilBuffer);
		bindRenderbuffer(GL_RENDERBUFFER, m_sceneDepthStencilBuffer);
		renderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, m_renderWidth, m_renderHeight);
		bindRenderbuffer(GL_RENDERBUFFER, 0);
		m_sceneDepthBufferIsStencil = false;
	}
	else {
		glGenTextures(1, &m_sceneDepthTexture);
		glBindTexture(GL_TEXTURE_2D, m_sceneDepthTexture);
		if (m_stencilBits > 0) {
			// No renderbuffer entry points: a depth/stencil texture still
			// gives the scaled FBO a stencil buffer for shadow volumes.
			useDepthStencilTexture = true;
			glTexImage2D(
				GL_TEXTURE_2D,
				0,
				GL_DEPTH24_STENCIL8,
				m_renderWidth,
				m_renderHeight,
				0,
				GL_DEPTH_STENCIL,
				GL_UNSIGNED_INT_24_8,
				nullptr
			);
		}
		else {
			glTexImage2D(
				GL_TEXTURE_2D,
				0,
				GL_DEPTH_COMPONENT24,
				m_renderWidth,
				m_renderHeight,
				0,
				GL_DEPTH_COMPONENT,
				GL_UNSIGNED_INT,
				nullptr
			);
		}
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
			GL_FRAMEBUFFER,
			m_sceneDepthBufferIsStencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT,
			GL_RENDERBUFFER,
			m_sceneDepthStencilBuffer
		);
	}
	else if (useDepthStencilTexture) {
		shadowFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, m_sceneDepthTexture, 0);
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
		// Rendering straight to the default framebuffer again.
		m_sceneHasStencil = m_stencilBits > 0;
		return;
	}
	m_sceneHasStencil = m_sceneDepthStencilBuffer != 0 || useDepthStencilTexture;
	invalidateStateCache();
}

void GLRenderer::destroySceneFramebuffer()
{
	m_sceneHasStencil = false;
	m_sceneDepthBufferIsStencil = false;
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

void GLRenderer::ensurePostShader()
{
	if (m_postShader || !shadowGenFramebuffers) {
		return;
	}
	std::string error;
	auto shader = std::make_unique<PostShader>();
	const char* attributes[] = {"a_position"};
	shader->program = linkProgram(postVertexShader, postFragmentShader, attributes, 1, error, m_dialect);
	if (!shader->program) {
		StandardOut::singleton()->print(MESSAGE_WARNING, "OpenGL post shader: %s", error.c_str());
		return;
	}
	shader->scene = uniform(shader->program, "u_scene");
	shader->depth = uniform(shader->program, "u_depth");
	shader->texelSize = uniform(shader->program, "u_texelSize");
	shader->blurAmount = uniform(shader->program, "u_blurAmount");
	shader->toneMapEnabled = uniform(shader->program, "u_toneMapEnabled");
	shader->blurEnabled = uniform(shader->program, "u_blurEnabled");
	const float quad[8] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
	glGenBuffers(1, &shader->quadBuffer);
	glBindBuffer(GL_ARRAY_BUFFER, shader->quadBuffer);
	glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
	m_postShader = std::move(shader);
	invalidateStateCache();
}

void GLRenderer::destroyPostShader()
{
	if (!m_postShader) {
		return;
	}
	if (m_postShader->program) {
		glDeleteProgram(m_postShader->program);
	}
	if (m_postShader->quadBuffer) {
		glDeleteBuffers(1, &m_postShader->quadBuffer);
	}
	m_postShader.reset();
	invalidateStateCache();
}

void GLRenderer::renderPostEffects()
{
	if (!m_postShader || !m_postShader->program || !m_sceneColorTexture) {
		return;
	}
	PostShader& post = *m_postShader;
	shadowBindFramebuffer(GL_FRAMEBUFFER, 0);
	glViewport(0, 0, m_viewportWidth, m_viewportHeight);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_CULL_FACE);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	invalidateStateCache();

	useProgramCached(post.program);
	glUniform1i(post.scene, 0);
	glUniform1i(post.depth, 1);
	glUniform2f(
		post.texelSize,
		1.0f / static_cast<float>(std::max(1, m_renderWidth)),
		1.0f / static_cast<float>(std::max(1, m_renderHeight))
	);
	glUniform1f(post.blurAmount, 1.0f);
	glUniform1i(post.toneMapEnabled, m_toneMapping ? 1 : 0);
	glUniform1i(post.blurEnabled, m_depthBlur && m_sceneDepthTexture ? 1 : 0);
	const unsigned int white = m_whiteTextureRef ? static_cast<GLTexture*>(m_whiteTextureRef.get())->id : 0;
	bindTextureCached(0, GL_TEXTURE_2D, m_sceneColorTexture);
	bindTextureCached(1, GL_TEXTURE_2D, m_sceneDepthTexture ? m_sceneDepthTexture : white);
	setupAttribs(AttribLayout::Post, post.quadBuffer);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	invalidateStateCache();
}

void GLRenderer::setPostEffects(bool toneMapping, bool depthBlur)
{
	// GLES2 cannot sample depth attachments portably; tone mapping still works.
	if (m_dialect == ShaderDialect::GLES2) {
		depthBlur = false;
	}
	if (m_context.surfaceless()) {
		toneMapping = false;
		depthBlur = false;
	}
	if (m_toneMapping == toneMapping && m_depthBlur == depthBlur) {
		return;
	}
	m_toneMapping = toneMapping;
	m_depthBlur = depthBlur;
	if (!m_initialised) {
		return;
	}
	m_context.makeCurrent();
	ensurePostShader();
	createSceneFramebuffer();
}

int GLRenderer::width() const
{
	return m_context.width();
}

int GLRenderer::height() const
{
	return m_context.height();
}

void GLRenderer::releaseMesh(const MeshRef& meshRef)
{
	auto mesh = std::dynamic_pointer_cast<GLMesh>(meshRef);
	if (!mesh || !m_initialised) {
		return;
	}
	m_context.makeCurrent();
	if (m_attribBuffer == mesh->vertexBuffer) {
		m_attribStateValid = false;
	}
	if (m_boundArrayBuffer == mesh->vertexBuffer) {
		m_boundArrayBuffer = ~0u;
	}
	if (m_boundElementBuffer == mesh->indexBuffer) {
		m_boundElementBuffer = ~0u;
	}
	// Dropping the renderer's strong ref runs ~GLMesh, which deletes the
	// GL buffers. Callers must drop their own refs before calling this.
	std::erase(m_meshes, mesh);
}

void GLRenderer::releaseTexture(const TextureRef& textureRef)
{
	auto texture = std::dynamic_pointer_cast<GLTexture>(textureRef);
	if (!texture || !m_initialised) {
		return;
	}
	if (texture == m_whiteTextureRef || texture == m_whiteCubeTextureRef) {
		return;
	}
	m_context.makeCurrent();
	std::erase(m_textures, texture);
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
		glTexImage2D(
			GL_TEXTURE_2D,
			0,
			colorTextureInternalFormat(m_dialect),
			desc.width,
			desc.height,
			0,
			GL_RGBA,
			GL_UNSIGNED_BYTE,
			pixels.data()
		);
		if (GL::GenerateMipmap) {
			GL::GenerateMipmap(GL_TEXTURE_2D);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		}
		else {
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		}
	}
	else {
		glTexImage2D(
			GL_TEXTURE_2D,
			0,
			colorTextureInternalFormat(m_dialect),
			desc.width,
			desc.height,
			0,
			GL_RGBA,
			GL_UNSIGNED_BYTE,
			pixels.data()
		);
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
		// GL cube maps require identical face dimensions for completeness.
		if (faces[face].width != faces[0].width || faces[face].height != faces[0].height) {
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
			targets[face],
			0,
			colorTextureInternalFormat(m_dialect),
			faces[face].width,
			faces[face].height,
			0,
			GL_RGBA,
			GL_UNSIGNED_BYTE,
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
		desc.channels = image.channels;
		desc.generateMipmaps = mipmaps;
		desc.repeat = repeat;
		return createTexture(desc);
	}
	catch (const std::exception& e) {
		StandardOut::singleton()->print(MESSAGE_WARNING, "Could not load texture %s: %s", filename.c_str(), e.what());
		return nullptr;
	}
	catch (...) {
		// GImage::Error is not a std::exception.
		StandardOut::singleton()->print(MESSAGE_WARNING, "Could not load texture %s", filename.c_str());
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
	// Stencil volumes are the only consumer; building this per mesh is
	// wasted work for the (default) shadow-map path.
	mesh->shadowGeometry = m_light.shadowTechnique == ShadowTechnique::Stencil ? buildShadowGeometry(data) : nullptr;

	glGenBuffers(1, &mesh->vertexBuffer);
	glBindBuffer(GL_ARRAY_BUFFER, mesh->vertexBuffer);
	glBufferData(
		GL_ARRAY_BUFFER,
		static_cast<std::ptrdiff_t>(data.vertices.size() * sizeof(Vertex)),
		data.vertices.data(),
		GL_STATIC_DRAW
	);

	glGenBuffers(1, &mesh->indexBuffer);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mesh->indexBuffer);
	if (!m_uintIndices) {
		std::vector<std::uint16_t> narrow;
		narrow.reserve(data.indices.size());
		bool fits = true;
		for (std::uint32_t index : data.indices) {
			if (index > 65535) {
				fits = false;
				break;
			}
			narrow.push_back(static_cast<std::uint16_t>(index));
		}
		if (!fits) {
			StandardOut::singleton()->print(
				MESSAGE_WARNING, "OpenGL ES 2: mesh needs 32-bit indices (extension unavailable)"
			);
			glDeleteBuffers(1, &mesh->vertexBuffer);
			glDeleteBuffers(1, &mesh->indexBuffer);
			return nullptr;
		}
		glBufferData(
			GL_ELEMENT_ARRAY_BUFFER,
			static_cast<std::ptrdiff_t>(narrow.size() * sizeof(std::uint16_t)),
			narrow.data(),
			GL_STATIC_DRAW
		);
		mesh->indexType = GL_UNSIGNED_SHORT;
	}
	else {
		glBufferData(
			GL_ELEMENT_ARRAY_BUFFER,
			static_cast<std::ptrdiff_t>(data.indices.size() * sizeof(std::uint32_t)),
			data.indices.data(),
			GL_STATIC_DRAW
		);
	}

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
	m_localLightShadowSlots.fill(-1);
	m_localShadowSlotTypes.fill(0);
	m_localShadowsRendered = false;
	m_localStencilDeferred = false;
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
	GLint shadowFilter = m_light.shadowPcfQuality == 1 ? GL_LINEAR : GL_NEAREST;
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
		distance = std::clamp(-m_camera.position.y / forward.y * 1.25f, std::min(4.0f, distance), distance);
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
		// Translucent casters are kept too: their colour is written into the
		// atlas instead of their depth. They neither unlit nor additive
		// adornments cast shadows.
		if (pending.transient || pending.lines || !pending.mesh || pending.material.unlit ||
			!pending.material.castShadows || pending.material.blend == BlendMode::Additive) {
			continue;
		}
		const Color4& tint = pending.material.shadowColor;
		if (tint.a > 0.0f && tint.r >= 0.999f && tint.g >= 0.999f && tint.b >= 0.999f) {
			// Effectively invisible: no depth or colour work for this caster.
			continue;
		}
		GLMesh* glMesh = static_cast<GLMesh*>(pending.mesh.get());
		AABox worldBox = transformBounds(pending.transform, glMesh->bounds());
		ShadowCaster caster;
		caster.mesh = &pending;
		caster.glMesh = glMesh;
		caster.shadowColor = pending.material.shadowColor;
		caster.tintKey = packColor(caster.shadowColor);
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
	// Batch opaque and tinted casters separately: the two paths need different
	// programs and depth/blend state. Within a path, group by mesh (and tint,
	// for translucent casters) so one instanced draw covers the whole run.
	std::stable_sort(casters.begin(), casters.end(), [](const ShadowCaster& a, const ShadowCaster& b) {
		if (a.colored() != b.colored()) {
			return !a.colored(); // opaque first
		}
		if (a.colored() && a.tintKey != b.tintKey) {
			return a.tintKey < b.tintKey;
		}
		return a.glMesh < b.glMesh;
	});
	// The sort puts every opaque caster before the tinted ones, so each pass
	// walks only its own range instead of filtering the whole list again.
	const auto tintedBegin =
		std::find_if(casters.begin(), casters.end(), [](const ShadowCaster& c) { return c.colored(); });
	std::array<Mat4, 4> viewProjections;
	std::array<float, 4> boundsMinX, boundsMaxX, boundsMinY, boundsMaxY;
	auto buildCascade = [&](int index, float farDistance) {
		float minX = 0.0f, maxX = 0.0f, minY = 0.0f, maxY = 0.0f;
		float minZ = 0.0f, maxZ = 0.0f, padding = 0.0f;
		Mat4 viewProjection;

		if (!m_light.shadowFrustumFit) {
			// Legacy camera-centred square, kept so the fit can be compared directly.
			float extent = std::clamp(
				farDistance * 1.5f / std::min(m_camera.projection.m[0], m_camera.projection.m[5]),
				4.0f,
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

			assert(
				minX <= maxX && minY <= maxY && minZ <= maxZ && std::isfinite(minX) && std::isfinite(maxX) &&
				std::isfinite(minY) && std::isfinite(maxY)
			);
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
	clearDepth(1.0f);
	setDepthTest(true);
	glDepthFunc(GL_LEQUAL);
	applyBlendMode(BlendMode::None);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	setCullEnabled(true);

	// Bias the casters into the light so coplanar receivers do not self-shadow.
	setPolygonOffset(1.0f, 4.0f);
	const bool instanced = m_shadowShader->programInstanced != 0;
	const bool tintedInstanced = m_shadowShader->programTintedInstanced != 0;
	// Skip tints entirely if the driver cannot run either tinted program.
	const bool canDrawTinted =
		instanced ? (tintedInstanced || m_shadowShader->programTinted != 0) : m_shadowShader->programTinted != 0;
	const bool hasTinted = tintedBegin != casters.end() && canDrawTinted;
	// Draws one contiguous run of casters for a cascade. Opaque runs write
	// depth only; tinted runs multiply their rgb into the colour attachment
	// with depth writes off, so overlapping glass tints compose. With
	// depthOnly set, tinted casters instead write just their nearest depth
	// into the tint-depth FBO using the opaque depth programs.
	auto drawRuns = [&](bool tinted, int cascadeIndex, bool depthOnly) {
		const auto begin = tinted ? tintedBegin : casters.begin();
		const auto end = tinted ? casters.end() : tintedBegin;
		const GLuint program =
			depthOnly ? (instanced ? m_shadowShader->programInstanced : m_shadowShader->program)
			: tinted  ? (tintedInstanced ? m_shadowShader->programTintedInstanced : m_shadowShader->programTinted)
					  : (instanced ? m_shadowShader->programInstanced : m_shadowShader->program);
		const GLint lightVP =
			depthOnly ? (instanced ? m_shadowShader->lightViewProjectionInstanced : m_shadowShader->lightViewProjection)
			: tinted ? (tintedInstanced ? m_shadowShader->lightViewProjectionTintedInstanced
										: m_shadowShader->lightViewProjectionTinted)
					 : (instanced ? m_shadowShader->lightViewProjectionInstanced : m_shadowShader->lightViewProjection);
		useProgramCached(program);
		glUniformMatrix4fv(lightVP, 1, GL_FALSE, m_cascadeViewProjections[cascadeIndex].m);

		auto culled = [&](const ShadowCaster& caster) {
			return caster.maxX < boundsMinX[cascadeIndex] || caster.minX > boundsMaxX[cascadeIndex] ||
				   caster.maxY < boundsMinY[cascadeIndex] || caster.minY > boundsMaxY[cascadeIndex];
		};

		const bool useInstanced = depthOnly ? instanced : (instanced && (!tinted || tintedInstanced));
		if (useInstanced) {
			// One instanced draw per run of casters sharing mesh and tint.
			GLMesh* runMesh = nullptr;
			Color4 runTint;
			std::uint32_t runKey = 0;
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
					m_shadowInstanceModels.data(),
					GL_DYNAMIC_DRAW
				);
				for (int k = 0; k < 4; ++k) {
					glEnableVertexAttribArray(1 + k);
					glVertexAttribPointer(
						1 + k,
						4,
						GL_FLOAT,
						GL_FALSE,
						static_cast<GLsizei>(sizeof(Mat4)),
						reinterpret_cast<void*>(static_cast<std::intptr_t>(k * 4 * sizeof(float)))
					);
					shadowVertexAttribDivisor(1 + k, 1);
				}
				if (tinted && !depthOnly) {
					glUniform4f(m_shadowShader->shadowTintInstanced, runTint.r, runTint.g, runTint.b, 1.0f);
				}
				setElementBuffer(runMesh->indexBuffer);
				shadowDrawElementsInstanced(
					GL_TRIANGLES,
					runMesh->indexCount,
					runMesh->indexType,
					nullptr,
					static_cast<GLsizei>(m_shadowInstanceModels.size())
				);
				m_shadowInstanceModels.clear();
				runMesh = nullptr;
			};
			for (auto it = begin; it != end; ++it) {
				const ShadowCaster& caster = *it;
				if (culled(caster)) {
					continue;
				}
				if (runMesh && (runMesh != caster.glMesh || (tinted && !depthOnly && runKey != caster.tintKey))) {
					flushRun();
				}
				runMesh = caster.glMesh;
				runTint = caster.shadowColor;
				runKey = caster.tintKey;
				m_shadowInstanceModels.push_back(caster.mesh->transform);
			}
			flushRun();
		}
		else {
			for (auto it = begin; it != end; ++it) {
				const ShadowCaster& caster = *it;
				if (culled(caster)) {
					continue;
				}
				if (tinted && !depthOnly) {
					glUniformMatrix4fv(m_shadowShader->modelTinted, 1, GL_FALSE, caster.mesh->transform.m);
					glUniform4f(
						m_shadowShader->shadowTint,
						caster.shadowColor.r,
						caster.shadowColor.g,
						caster.shadowColor.b,
						1.0f
					);
				}
				else {
					glUniformMatrix4fv(m_shadowShader->model, 1, GL_FALSE, caster.mesh->transform.m);
				}
				setupAttribs(AttribLayout::Shadow, caster.glMesh->vertexBuffer);
				setElementBuffer(caster.glMesh->indexBuffer);
				glDrawElements(GL_TRIANGLES, caster.glMesh->indexCount, caster.glMesh->indexType, nullptr);
			}
		}
	};

	// One clear for the whole atlas instead of one per cascade. White means
	// full transmission until a translucent caster multiplies into it.
	glViewport(0, 0, m_shadowMap.size * m_shadowMap.columns, m_shadowMap.size * m_shadowMap.rows);
	glScissor(0, 0, m_shadowMap.size * m_shadowMap.columns, m_shadowMap.size * m_shadowMap.rows);
	glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

	const bool tintDepth = hasTinted && m_shadowMap.tintDepthFramebuffer != 0;
	if (tintDepth) {
		shadowBindFramebuffer(GL_FRAMEBUFFER, m_shadowMap.tintDepthFramebuffer);
		glViewport(0, 0, m_shadowMap.size * m_shadowMap.columns, m_shadowMap.size * m_shadowMap.rows);
		glScissor(0, 0, m_shadowMap.size * m_shadowMap.columns, m_shadowMap.size * m_shadowMap.rows);
		clearDepth(1.0f);
		glClear(GL_DEPTH_BUFFER_BIT);
		shadowBindFramebuffer(GL_FRAMEBUFFER, m_shadowMap.framebuffer);
	}

	for (int i = 0; i < desiredCascades; ++i) {
		int x = (i % 2) * m_shadowMap.size;
		int y = (i / 2) * m_shadowMap.size;
		glViewport(x, y, m_shadowMap.size, m_shadowMap.size);
		glScissor(x, y, m_shadowMap.size, m_shadowMap.size);

		if (tintDepth) {
			shadowBindFramebuffer(GL_FRAMEBUFFER, m_shadowMap.tintDepthFramebuffer);
			glViewport(x, y, m_shadowMap.size, m_shadowMap.size);
			glScissor(x, y, m_shadowMap.size, m_shadowMap.size);
			glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
			setDepthWrite(true);
			setDepthTest(true);
			glDepthFunc(GL_LEQUAL);
			setPolygonOffset(0.0f, 0.0f);
			drawRuns(true, i, true);
			shadowBindFramebuffer(GL_FRAMEBUFFER, m_shadowMap.framebuffer);
			glViewport(x, y, m_shadowMap.size, m_shadowMap.size);
			glScissor(x, y, m_shadowMap.size, m_shadowMap.size);
			setPolygonOffset(1.0f, 4.0f);
		}

		glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
		setDepthWrite(true);
		drawRuns(false, i, false);

		if (hasTinted) {
			glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
			setDepthWrite(false);
			glEnable(GL_BLEND);
			glBlendFunc(GL_DST_COLOR, GL_ZERO);
			drawRuns(true, i, false);
			// GL_BLEND is back where applyBlendMode(None) left the cache, so
			// no state-cache invalidation is needed between cascades.
			glDisable(GL_BLEND);
		}
	}
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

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

void GLRenderer::buildStencilShadowVolume(
	std::size_t begin,
	std::size_t end,
	const std::vector<StencilCaster>& casters,
	bool directional,
	const Vec3& direction,
	const Vec3& lightPosition,
	float range,
	float extrusion
)
{
	std::vector<Vec3>& volume = m_stencilVolumeVertices;
	std::vector<Vec3>& worldPositions = m_shadowWorldPositions;
	std::vector<unsigned char>& facing = m_shadowFacing;
	constexpr std::size_t maxVolumeVertices = 1000000;

	volume.clear();
	for (std::size_t ci = begin; ci < end; ++ci) {
		if (volume.size() >= maxVolumeVertices) {
			break;
		}
		const PendingMesh& pending = *casters[ci].mesh;
		GLMesh* glMesh = static_cast<GLMesh*>(pending.mesh.get());
		const ShadowGeometry* geometry = glMesh ? glMesh->shadowGeometry.get() : nullptr;
		if (!geometry || geometry->indices.empty()) {
			continue;
		}

		worldPositions.resize(geometry->positions.size());
		for (std::size_t i = 0; i < geometry->positions.size(); ++i) {
			worldPositions[i] = transformPoint(pending.transform, geometry->positions[i]);
		}
		// The cap of a flat caster (the baseplate) is coplanar with the
		// surface receiving its shadow. A polygon offset alone is not
		// reliable at grazing angles, so sink the cap slightly into the
		// caster along the light. It then always fails the depth test and
		// cancels the increment from the volume's back faces.
		Vec3 casterMin(1e30f, 1e30f, 1e30f);
		Vec3 casterMax(-1e30f, -1e30f, -1e30f);
		for (const Vec3& position : worldPositions) {
			casterMin = min(casterMin, position);
			casterMax = max(casterMax, position);
		}
		const float capBias = std::max(0.01f, (casterMax - casterMin).length() * 0.0005f);
		const Vec3 capOffset = direction * -capBias;
		const auto capVertex = [&](const Vec3& point) {
			if (directional) {
				return point + capOffset;
			}
			const Vec3 relative = point - lightPosition;
			const float length = relative.length();
			return length > 0.0001f ? point + relative * (capBias / length) : point;
		};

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
			if (directional) {
				facing[triangle] = dot(normal, direction) > 0.0f ? 1 : 0;
			}
			else {
				const Vec3 centroid = (worldPositions[i0] + worldPositions[i1] + worldPositions[i2]) * (1.0f / 3.0f);
				facing[triangle] = dot(normal, lightPosition - centroid) > 0.0f ? 1 : 0;
			}
		}

		const auto extrudePoint = [&](const Vec3& point) {
			if (directional) {
				return point - direction * extrusion;
			}
			const Vec3 relative = point - lightPosition;
			const float length = relative.length();
			if (length < 0.0001f) {
				return point;
			}
			const float target = std::max(range * 1.5f, length * 1.05f + 1.0f);
			return lightPosition + relative * (target / length);
		};

		for (const ShadowGeometry::Edge& edge : geometry->edges) {
			if (volume.size() + 6 > maxVolumeVertices || edge.face[0] >= static_cast<int>(triangleCount)) {
				break;
			}
			const bool front = facing[edge.face[0]] != 0;
			const bool silhouette = edge.face[1] < 0 ? front : front != (facing[edge.face[1]] != 0);
			if (!silhouette || edge.vertex[0] >= worldPositions.size() || edge.vertex[1] >= worldPositions.size()) {
				continue;
			}
			const Vec3& a = worldPositions[edge.vertex[0]];
			const Vec3& b = worldPositions[edge.vertex[1]];
			const Vec3 aExtruded = extrudePoint(a);
			const Vec3 bExtruded = extrudePoint(b);
			// Keep the side wall wound outwards, as OGRE's generateShadowVolume
			// does: swap the edge when its first triangle faces away from the light.
			if (front) {
				volume.push_back(b);
				volume.push_back(a);
				volume.push_back(aExtruded);
				volume.push_back(b);
				volume.push_back(aExtruded);
				volume.push_back(bExtruded);
			}
			else {
				volume.push_back(a);
				volume.push_back(b);
				volume.push_back(bExtruded);
				volume.push_back(a);
				volume.push_back(bExtruded);
				volume.push_back(aExtruded);
			}
		}

		// Z-fail needs the light-facing cap so volumes stay closed when the
		// light (or the near clip plane) cuts through the caster.
		for (std::size_t triangle = 0; triangle < triangleCount && volume.size() + 3 <= maxVolumeVertices; ++triangle) {
			if (!facing[triangle]) {
				continue;
			}
			const std::uint32_t i0 = geometry->indices[triangle * 3 + 0];
			const std::uint32_t i1 = geometry->indices[triangle * 3 + 1];
			const std::uint32_t i2 = geometry->indices[triangle * 3 + 2];
			if (i0 >= worldPositions.size() || i1 >= worldPositions.size() || i2 >= worldPositions.size()) {
				continue;
			}
			volume.push_back(capVertex(worldPositions[i0]));
			volume.push_back(capVertex(worldPositions[i1]));
			volume.push_back(capVertex(worldPositions[i2]));
		}
		// Finite (point) volumes also need the far cap: the faces turned
		// away from the light, extruded, close the volume at the far end
		// instead of relying on far-plane clipping like the sun's.
		if (!directional) {
			for (std::size_t triangle = 0; triangle < triangleCount && volume.size() + 3 <= maxVolumeVertices;
				 ++triangle) {
				if (facing[triangle]) {
					continue;
				}
				const std::uint32_t i0 = geometry->indices[triangle * 3 + 0];
				const std::uint32_t i1 = geometry->indices[triangle * 3 + 1];
				const std::uint32_t i2 = geometry->indices[triangle * 3 + 2];
				if (i0 >= worldPositions.size() || i1 >= worldPositions.size() || i2 >= worldPositions.size()) {
					continue;
				}
				volume.push_back(extrudePoint(worldPositions[i0]));
				volume.push_back(extrudePoint(worldPositions[i1]));
				volume.push_back(extrudePoint(worldPositions[i2]));
			}
		}
	}
}

void GLRenderer::countStencilVolume(const std::vector<Vec3>& volume, bool twoSided)
{
	// Depth-fail counting: back faces increment and front faces decrement
	// the stencil wherever the volume is behind already-rendered geometry.
	glStencilMask(0xFF);
	glClear(GL_STENCIL_BUFFER_BIT);
	glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
	setDepthTest(true);
	setDepthWrite(false);
	applyBlendMode(BlendMode::None);
	// Push volume fragments behind receivers by more than the depth
	// interpolation jitter: where a wall plane actually intersects a
	// receiver, a 1-unit offset leaves the comparison to rounding and
	// the count leaks in a dotted line along the intersection (the
	// slope factor dominates at grazing angles, so this only shifts
	// true shadow boundaries by a fraction of a pixel).
	setPolygonOffset(1.0f, 4.0f);
	glDepthFunc(GL_LESS);

	useProgramCached(m_stencilShader->volumeProgram);
	glUniformMatrix4fv(m_stencilShader->volumeViewProjection, 1, GL_FALSE, m_viewProjection.m);
	setArrayBuffer(m_stencilShader->volumeBuffer);
	glBufferData(
		GL_ARRAY_BUFFER, static_cast<std::ptrdiff_t>(volume.size() * sizeof(Vec3)), volume.data(), GL_DYNAMIC_DRAW
	);
	setupAttribs(AttribLayout::Position, m_stencilShader->volumeBuffer);
	setElementBuffer(0);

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
}

void GLRenderer::renderStencilShadows()
{
	const bool hasStencilTarget = m_sceneFramebuffer ? m_sceneHasStencil : m_stencilBits > 0;
	if (!m_stencilShader || !m_stencilShader->volumeProgram || !m_stencilShader->modulateProgram || !hasStencilTarget) {
		return;
	}

	Vec3 direction = m_light.direction.normalized();
	if (direction.length() < 0.001f) {
		direction = Vec3(0.0f, -1.0f, 0.0f);
	}
	// OGRE extrudes shadow volumes to infinity for directional lights:
	// each silhouette vertex travels along the light direction. Extrude
	// per vertex (well beyond the far plane, where clipping closes the
	// volume) instead of fanning every wall to one shared far point: the
	// fan turns each prism wall into a cone plane rotated toward the
	// camera-relative apex, which shifts shadow boundaries and can drag
	// a wall plane through receivers the true prism wall would miss.
	const float extrusion = std::max(10000.0f, m_camera.farPlane * 4.0f);

	// Stencil can only modulate the whole volume with one colour, so casters
	// are split into tint groups. Each group gets its own silhouette pass and
	// fullscreen modulate; overlapping groups multiply their tints together.
	// Casters beyond the shadow distance are dropped: unlike shadow maps the
	// stencil pass has no cascade bounds, so geometry out in the void could
	// otherwise keep casting onto the baseplate.
	const float shadowDistanceSq = m_light.shadowDistance * m_light.shadowDistance;
	const Vec3& cameraPosition = m_camera.position;
	const auto eligible = [&](const PendingMesh& pending) {
		if (pending.lines || pending.transient || !pending.mesh || pending.material.unlit ||
			!pending.material.castShadows || pending.material.blend == BlendMode::Additive) {
			return false;
		}
		GLMesh* glMesh = static_cast<GLMesh*>(pending.mesh.get());
		if (!glMesh) {
			return false;
		}
		const AABox bounds = transformBounds(pending.transform, glMesh->bounds());
		const Vec3 nearest(
			std::clamp(cameraPosition.x, bounds.minimum.x, bounds.maximum.x),
			std::clamp(cameraPosition.y, bounds.minimum.y, bounds.maximum.y),
			std::clamp(cameraPosition.z, bounds.minimum.z, bounds.maximum.z)
		);
		const Vec3 delta = nearest - cameraPosition;
		if (dot(delta, delta) > shadowDistanceSq) {
			return false;
		}
		const Color4& tint = pending.material.shadowColor;
		// A fully transmitting tint casts no visible shadow.
		return tint.a <= 0.0f || tint.r < 0.999f || tint.g < 0.999f || tint.b < 0.999f;
	};
	// Collect casters once and sort by tint (opaque key 0 first). Groups are
	// then contiguous ranges, instead of rescanning and re-testing every mesh
	// for every distinct tint.
	std::vector<StencilCaster>& casters = m_stencilCasters;
	casters.clear();
	for (const PendingMesh& pending : m_pendingMeshes) {
		if (!eligible(pending)) {
			continue;
		}
		const Color4& tint = pending.material.shadowColor;
		casters.push_back({&pending, tint.a > 0.0f ? packColor(tint) : 0});
	}
	std::stable_sort(casters.begin(), casters.end(), [](const StencilCaster& a, const StencilCaster& b) {
		return a.tintKey < b.tintKey;
	});
	std::vector<Color4>& groups = m_stencilShadowGroups;
	std::vector<std::uint32_t>& groupKeys = m_stencilShadowGroupKeys;
	groups.clear();
	groupKeys.clear();
	for (const StencilCaster& caster : casters) {
		if (!groups.empty() && groupKeys.back() == caster.tintKey) {
			continue;
		}
		// Key 0 is the ordinary grey group; it keeps its original look.
		groups.push_back(caster.tintKey == 0 ? Color4(0.0f, 0.0f, 0.0f, 0.0f) : caster.mesh->material.shadowColor);
		groupKeys.push_back(caster.tintKey);
	}
	if (groups.empty()) {
		return;
	}
	std::vector<Vec3>& volume = m_stencilVolumeVertices;
	std::vector<Vec3>& worldPositions = m_shadowWorldPositions;
	std::vector<unsigned char>& facing = m_shadowFacing;
	constexpr std::size_t maxVolumeVertices = 1000000;
	const bool twoSided = loadStencilFunctions();

	auto buildVolume = [&](std::size_t begin, std::size_t end) {
		buildStencilShadowVolume(begin, end, casters, true, direction, Vec3(), 0.0f, extrusion);
	};

	glEnable(GL_STENCIL_TEST);
	glStencilFunc(GL_ALWAYS, 0, 0xFF);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	applyBlendMode(BlendMode::None);
	setDepthWrite(false);
	glDepthFunc(GL_LESS);

	std::size_t casterPos = 0;
	for (std::size_t gi = 0; gi < groups.size(); ++gi) {
		const Color4& group = groups[gi];
		const std::size_t begin = casterPos;
		while (casterPos < casters.size() && casters[casterPos].tintKey == groupKeys[gi]) {
			++casterPos;
		}
		buildVolume(begin, casterPos);
		if (volume.empty()) {
			continue;
		}

		countStencilVolume(volume, twoSided);

		// OGRE's modulative stencil pass: darken exactly the shadowed pixels,
		// without depth testing, after the opaque scene and before transparents.
		glStencilFunc(GL_NOTEQUAL, 0, 0xFF);
		glStencilMask(0);
		glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		setDepthTest(false);
		setCullEnabled(false);
		setPolygonOffset(0.0f, 0.0f);
		glEnable(GL_BLEND);
		glBlendFunc(GL_DST_COLOR, GL_ZERO);

		useProgramCached(m_stencilShader->modulateProgram);
		if (group.a <= 0.0f) {
			glUniform4f(m_stencilShader->shadowColor, 0.5f, 0.5f, 0.5f, 1.0f);
		}
		else {
			glUniform4f(m_stencilShader->shadowColor, group.r, group.g, group.b, 1.0f);
		}
		setArrayBuffer(m_stencilShader->quadBuffer);
		setupAttribs(AttribLayout::Position, m_stencilShader->quadBuffer);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		m_statistics.drawCalls++;

		glDisable(GL_BLEND);
		glStencilMask(0xFF);
		glStencilFunc(GL_ALWAYS, 0, 0xFF);
	}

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

void GLRenderer::renderStencilAmbient(std::vector<PendingMesh>::iterator opaqueEnd)
{
	// Shadow-map shading is ambient + sun * transmittance. The stencil
	// modulate pass multiplies the whole framebuffer, so the main pass emits
	// direct light only and this additive pass puts ambient back untouched.
	if (!m_meshShader || !m_meshShader->program || opaqueEnd == m_pendingMeshes.begin()) {
		m_lightPassMode = 0;
		return;
	}
	m_lightPassMode = 2;
	glDisable(GL_STENCIL_TEST);
	glStencilMask(0xFF);
	glStencilFunc(GL_ALWAYS, 0, 0xFF);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	setDepthTest(true);
	glDepthFunc(GL_LEQUAL);
	setDepthWrite(false);
	setPolygonOffset(0.0f, 0.0f);

	for (auto it = m_pendingMeshes.begin(); it != opaqueEnd; ++it) {
		const PendingMesh& pending = *it;
		if (pending.shadowOnly || pending.lines || pending.transient || !pending.mesh || pending.material.unlit) {
			continue;
		}
		GLMesh* glMesh = static_cast<GLMesh*>(pending.mesh.get());
		if (!glMesh) {
			continue;
		}
		Material material = pending.material;
		material.blend = BlendMode::Additive;
		material.depthWrite = false;
		drawIndexed(
			glMesh->vertexBuffer,
			glMesh->indexBuffer,
			glMesh->indexCount,
			glMesh->indexType,
			pending.transform,
			material,
			pending.material.useVertexColor,
			false
		);
	}

	applyBlendMode(BlendMode::None);
	setPolygonOffset(0.0f, 0.0f);
	setDepthWrite(true);
	glDepthFunc(GL_LEQUAL);
	m_lightPassMode = 0;
}

void GLRenderer::renderStencilLocalLights()
{
	m_lightPassMode = 0;
	if (!m_localStencilDeferred || !m_stencilShader || !m_stencilShader->volumeProgram || !m_meshShader ||
		!m_meshShader->program) {
		return;
	}
	const bool hasStencilTarget = m_sceneFramebuffer ? m_sceneHasStencil : m_stencilBits > 0;
	if (!hasStencilTarget) {
		return;
	}

	const int lightCount = std::min(static_cast<int>(m_light.localLights.size()), kMaxLocalLights);
	const bool twoSided = loadStencilFunctions();

	for (int index = 0; index < lightCount; ++index) {
		const LocalLight& light = m_light.localLights[index];
		if (!light.castShadows || !std::isfinite(light.range) || light.range <= 0.0f ||
			!std::isfinite(light.brightness) || light.brightness <= 0.0f || !std::isfinite(light.position.x) ||
			!std::isfinite(light.position.y) || !std::isfinite(light.position.z)) {
			continue;
		}
		if (light.color.r + light.color.g + light.color.b <= 0.0f) {
			continue;
		}

		// Casters are culled to the light's range sphere. Translucent casters
		// are treated as blockers here: stencil volumes have no per-pixel
		// transmittance, unlike the shadow-map colour attachment.
		std::vector<StencilCaster>& casters = m_stencilCasters;
		casters.clear();
		const float rangeSq = light.range * light.range;
		for (const PendingMesh& pending : m_pendingMeshes) {
			if (pending.lines || pending.transient || pending.shadowOnly || !pending.mesh || pending.material.unlit ||
				!pending.material.castShadows || pending.material.blend == BlendMode::Additive) {
				continue;
			}
			GLMesh* glMesh = static_cast<GLMesh*>(pending.mesh.get());
			if (!glMesh) {
				continue;
			}
			const AABox bounds = transformBounds(pending.transform, glMesh->bounds());
			const Vec3 nearest(
				std::clamp(light.position.x, bounds.minimum.x, bounds.maximum.x),
				std::clamp(light.position.y, bounds.minimum.y, bounds.maximum.y),
				std::clamp(light.position.z, bounds.minimum.z, bounds.maximum.z)
			);
			const Vec3 delta = nearest - light.position;
			if (dot(delta, delta) > rangeSq) {
				continue;
			}
			// A light parented to a part sits inside that part's bounds.
			// Its closed radial volume would shadow the entire scene
			// (the shadow-map path avoids this because the part's faces
			// are back-facing from inside and culled), so the containing
			// caster must not block its own light.
			if (dot(delta, delta) == 0.0f) {
				continue;
			}
			casters.push_back({&pending, 0});
		}

		glEnable(GL_STENCIL_TEST);
		glStencilFunc(GL_ALWAYS, 0, 0xFF);
		glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
		glStencilMask(0xFF);
		applyBlendMode(BlendMode::None);
		setDepthWrite(false);
		glDepthFunc(GL_LESS);

		bool shadowed = false;
		if (!casters.empty()) {
			buildStencilShadowVolume(0, casters.size(), casters, false, Vec3(), light.position, light.range, 0.0f);
			if (!m_stencilVolumeVertices.empty()) {
				countStencilVolume(m_stencilVolumeVertices, twoSided);
				shadowed = true;
			}
		}

		// Additive redraw of the opaque scene with only this light enabled.
		// Counting left shadowed pixels non-zero, so lit pixels are exactly
		// the stencil==0 ones (GL_EQUAL). When nothing cast there is no
		// volume to gate against and the pass runs everywhere (GL_ALWAYS).
		useProgramCached(m_meshShader->program);
		uploadLocalLightUniforms(index);
		glStencilFunc(shadowed ? GL_EQUAL : GL_ALWAYS, 0, 0xFF);
		glStencilMask(0);
		glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		setDepthTest(true);
		glDepthFunc(GL_LEQUAL);
		setPolygonOffset(0.0f, 0.0f);

		for (const PendingMesh& pending : m_pendingMeshes) {
			if (pending.shadowOnly || pending.transient || pending.lines || !pending.mesh || pending.material.unlit ||
				pending.material.blend != BlendMode::None) {
				continue;
			}
			GLMesh* glMesh = static_cast<GLMesh*>(pending.mesh.get());
			if (!glMesh) {
				continue;
			}
			Material material = pending.material;
			material.blend = BlendMode::Additive;
			material.depthWrite = false;
			material.depthTest = true;
			drawIndexed(
				glMesh->vertexBuffer,
				glMesh->indexBuffer,
				glMesh->indexCount,
				glMesh->indexType,
				pending.transform,
				material,
				pending.material.useVertexColor,
				false
			);
		}

		glStencilMask(0xFF);
		glStencilFunc(GL_ALWAYS, 0, 0xFF);
		glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
		setPolygonOffset(0.0f, 0.0f);
	}

	glDisable(GL_STENCIL_TEST);
	glStencilMask(0xFF);
	glStencilFunc(GL_ALWAYS, 0, 0xFF);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	glDepthFunc(GL_LEQUAL);
	glCullFace(GL_BACK);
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
	// Stencil volumes are retained for experimentation but are not used:
	// depth-fail counting leaks along every volume wall that intersects a
	// receiver, which on studded brick geometry (thousands of small
	// silhouette prisms) turns into long scratch/streak artifacts across
	// floors and walls, and local lights inside their own part are
	// over-shadowed by that part's volume. Shadow maps handle all of
	// these cases, so the Stencil technique falls back to them here.
	const bool wantStencil = false;
	if (wantShadows && m_light.shadowTechnique == ShadowTechnique::Stencil && !m_stencilWarningShown) {
		StandardOut::singleton()->print(
			MESSAGE_WARNING, "OpenGL renderer: stencil shadows are unavailable, using shadow maps"
		);
		m_stencilWarningShown = true;
	}
	const bool hasStencilTarget = m_sceneFramebuffer ? m_sceneHasStencil : m_stencilBits > 0;
	const bool stencilShadows = wantStencil && hasStencilTarget && m_stencilShader && m_stencilShader->volumeProgram &&
								m_stencilShader->modulateProgram;
	if (wantStencil && !stencilShadows && !m_stencilWarningShown) {
		StandardOut::singleton()->print(
			MESSAGE_WARNING, "OpenGL renderer: stencil shadows unavailable, using shadow maps"
		);
		m_stencilWarningShown = true;
	}
	m_localStencilDeferred = stencilShadows;
	if (!stencilShadows && wantShadows && !m_pendingMeshes.empty()) {
		if (!m_shadowMap.framebuffer) {
			// Lazy creation with throttled retry: a transient allocation
			// failure must not lose shadows until restart.
			if (m_shadowRetryCountdown-- <= 0) {
				m_shadowRetryCountdown = 120;
				createShadows();
			}
		}
		if (m_shadowMap.framebuffer) {
			renderShadowPass();
			renderLocalShadowPass();
		}
	}
	// Frame-constant uniforms (view/projection, light, cascade atlas) are
	// uploaded once here; per-draw state lives in drawIndexed.
	if (!m_pendingMeshes.empty()) {
		uploadFrameUniforms();
	}

	m_lightPassMode = stencilShadows ? 1 : 0;
	// Adornments are submitted before the scene, so submission order is not
	// draw order: opaque draws first (depth resolves either way), then
	// transparent draws back-to-front so parts cannot paint over a nearer
	// forcefield/waypoint and nearer transparents blend over farther ones.
	// Keys are computed once (O(n)) instead of per comparison (O(n log n)).
	const Vec3& cameraPosition = m_camera.position;
	for (PendingMesh& pending : m_pendingMeshes) {
		if (pending.sortDistanceProvided) {
			continue;
		}
		float dx = pending.transform.m[12] - cameraPosition.x;
		float dy = pending.transform.m[13] - cameraPosition.y;
		float dz = pending.transform.m[14] - cameraPosition.z;
		pending.sortDistanceSq = dx * dx + dy * dy + dz * dz;
	}
	auto opaqueFirst = m_pendingMeshes.end();
	if (!m_pendingMeshes.empty()) {
		opaqueFirst =
			std::stable_partition(m_pendingMeshes.begin(), m_pendingMeshes.end(), [](const PendingMesh& pending) {
				return pending.material.blend == BlendMode::None && !pending.lines;
			});
		std::stable_sort(opaqueFirst, m_pendingMeshes.end(), [](const PendingMesh& a, const PendingMesh& b) {
			return a.sortDistanceSq > b.sortDistanceSq;
		});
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
			std::stable_sort(m_pendingMeshes.begin(), opaqueFirst, [](const PendingMesh& a, const PendingMesh& b) {
				if (a.mesh.get() != b.mesh.get()) {
					return std::less<const Mesh*>()(a.mesh.get(), b.mesh.get());
				}
				if (a.material.texture.get() != b.material.texture.get()) {
					return std::less<const Texture*>()(a.material.texture.get(), b.material.texture.get());
				}
				// Front-to-back within the group so early-z culls overdraw.
				return a.sortDistanceSq < b.sortDistanceSq;
			});
		}
	}

	// Stencil modulation must run after every opaque draw, whether or not the
	// frame has any transparent meshes (opaqueFirst == end in the common case).
	bool postOpaquePass = false;
	for (auto it = m_pendingMeshes.begin(); it != m_pendingMeshes.end(); ++it) {
		if (!postOpaquePass && it == opaqueFirst) {
			postOpaquePass = true;
			if (stencilShadows) {
				renderStencilShadows();
				renderStencilAmbient(opaqueFirst);
				renderStencilLocalLights();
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
		unsigned int indexType = GL_UNSIGNED_INT;
		if (pending.transient) {
			if (pending.cpuVertices.empty() || pending.cpuIndices.empty() || !m_streamVertexBuffer) {
				continue;
			}
			// Orphan per draw: the previous contents may still be in flight.
			setArrayBuffer(m_streamVertexBuffer);
			glBufferData(
				GL_ARRAY_BUFFER,
				static_cast<std::ptrdiff_t>(pending.cpuVertices.size() * sizeof(Vertex)),
				pending.cpuVertices.data(),
				GL_DYNAMIC_DRAW
			);
			setElementBuffer(m_streamIndexBuffer);
			if (!m_uintIndices) {
				if (pending.cpuVertices.size() > 65535) {
					continue;
				}
				m_streamIndices16.resize(pending.cpuIndices.size());
				for (std::size_t i = 0; i < pending.cpuIndices.size(); ++i) {
					m_streamIndices16[i] = static_cast<std::uint16_t>(pending.cpuIndices[i]);
				}
				glBufferData(
					GL_ELEMENT_ARRAY_BUFFER,
					static_cast<std::ptrdiff_t>(m_streamIndices16.size() * sizeof(std::uint16_t)),
					m_streamIndices16.data(),
					GL_DYNAMIC_DRAW
				);
				indexType = GL_UNSIGNED_SHORT;
			}
			else {
				glBufferData(
					GL_ELEMENT_ARRAY_BUFFER,
					static_cast<std::ptrdiff_t>(pending.cpuIndices.size() * sizeof(std::uint32_t)),
					pending.cpuIndices.data(),
					GL_DYNAMIC_DRAW
				);
			}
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
			vertexBuffer,
			indexBuffer,
			indexCount,
			indexType,
			pending.transform,
			pending.material,
			pending.material.useVertexColor || pending.lines,
			pending.lines
		);
	}
	// Sky goes after opaque geometry (depth-tested, see drawSky) and before
	// transparents compositing over it; this covers the no-transparent case.
	if (!postOpaquePass) {
		if (stencilShadows) {
			renderStencilShadows();
			renderStencilAmbient(opaqueFirst);
			renderStencilLocalLights();
		}
		drawSky();
	}
	m_pendingMeshes.clear();

	// Present the internally scaled scene, then draw 2D at native resolution.
	if (m_sceneFramebuffer && !m_context.surfaceless()) {
		if ((m_toneMapping || m_depthBlur) && m_postShader && m_postShader->program) {
			renderPostEffects();
		}
		else if (blitFramebuffer) {
			shadowBindFramebuffer(GL_READ_FRAMEBUFFER, m_sceneFramebuffer);
			shadowBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
			blitFramebuffer(
				0,
				0,
				m_renderWidth,
				m_renderHeight,
				0,
				0,
				m_viewportWidth,
				m_viewportHeight,
				GL_COLOR_BUFFER_BIT,
				GL_LINEAR
			);
		}
		shadowBindFramebuffer(GL_FRAMEBUFFER, 0);
		invalidateStateCache();
	}

	if (!m_context.surfaceless()) {
		flushSprites();
	}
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
			std::fprintf(
				stderr,
				"[RBX_PROFILE_RENDER] %.2f ms/frame (endFrame CPU, %llu draws, %llu tris)\n",
				totalMs / frames,
				m_statistics.drawCalls,
				m_statistics.triangles
			);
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
					if (intervalMs < 15.0) {
						++fast;
					}
					else if (intervalMs < 18.5) {
						++normal;
					}
					else if (intervalMs < 30.0) {
						++slow;
					}
					else {
						++verySlow;
					}
				}
				if (++frames >= 120) {
					double frameMs = totalMs / frames;
					std::fprintf(stderr, "[RBX_PROFILE_FPS] %.1f fps (%.2f ms/frame)\n", 1000.0 / frameMs, frameMs);
					if (profileHist) {
						std::fprintf(
							stderr,
							"[RBX_PROFILE_HIST] <15ms:%d 15-18.5ms:%d 18.5-30ms:%d >30ms:%d\n",
							fast,
							normal,
							slow,
							verySlow
						);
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
	glDrawElements(GL_TRIANGLES, m_skyShader->cubeIndexCount, m_skyShader->cubeIndexType, nullptr);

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
	TextureRef previous = m_skyBoxTexture;
	m_skyBoxTexture = cubeMap;
	m_skyBox = cubeMap ? static_cast<GLTexture*>(cubeMap.get())->id : 0;
	if (previous && previous != cubeMap) {
		releaseTexture(previous);
	}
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
	const auto replace = [this](TextureRef& slot, const TextureRef& next) {
		TextureRef previous = slot;
		slot = next;
		if (previous && previous != next) {
			releaseTexture(previous);
		}
	};
	replace(m_sunTexture, sun);
	replace(m_moonTexture, moon);
	replace(m_sunRaysTexture, sunRays);
}

void GLRenderer::ensureCelestialMeshes()
{
	if (!m_billboardMesh) {
		MeshData quad;
		const float positions[4][3] = {
			{-0.5f, -0.5f, 0.0f}, {0.5f, -0.5f, 0.0f}, {0.5f, 0.5f, 0.0f}, {-0.5f, 0.5f, 0.0f}
		};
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
			const Vec3 corners[4] = {
				position - tangent1 * half - tangent2 * half,
				position + tangent1 * half - tangent2 * half,
				position + tangent1 * half + tangent2 * half,
				position - tangent1 * half + tangent2 * half
			};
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

	auto queueBillboard = [&](const TextureRef& texture,
							  const Vec3& direction,
							  float size,
							  const Color4& color,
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
			m_sunRaysTexture, m_light.sunPosition, sunSize, Color4(alpha, alpha, alpha, alpha), BlendMode::Additive
		);
	}
	const float moonBrightness = m_light.moonBrightness;
	queueBillboard(
		m_moonTexture,
		m_light.moonPosition,
		skyScale * (500.0f / 2700.0f),
		Color4(moonBrightness, moonBrightness, moonBrightness, 1.0f),
		BlendMode::Additive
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
			m_starsMesh,
			material,
			Mat4::fromBasis(
				Vec3(starScale, 0.0f, 0.0f), Vec3(0.0f, starScale, 0.0f), Vec3(0.0f, 0.0f, starScale), m_camera.position
			),
			false,
			// Origin coincides with the camera (sort distance 0 would draw
			// stars last, over transparents); force them behind everything.
			m_camera.farPlane * m_camera.farPlane * 4.0f
		);
	}
}

void GLRenderer::invalidateStateCache()
{
	m_currentProgram = 0;
	m_boundTextureIds.fill(~0u);
	m_boundTextureTargets.fill(0);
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
	if (unit < 0 || unit >= static_cast<int>(m_boundTextureIds.size())) {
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
	// The post quad buffer is packed vec2[4], not Vertex records.
	const GLsizei stride = layout == AttribLayout::Position ? static_cast<GLsizei>(sizeof(Vec3))
						   : layout == AttribLayout::Post   ? static_cast<GLsizei>(2 * sizeof(float))
															: static_cast<GLsizei>(sizeof(Vertex));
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
	case AttribLayout::Post:
		attrib(0, 2, GL_FLOAT, GL_FALSE, 0);
		glDisableVertexAttribArray(1);
		glDisableVertexAttribArray(2);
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

void GLRenderer::setDrawBuffer(unsigned int mode)
{
	// GLES2 has no glDrawBuffer; the default colour attachment is already it.
	if (GL::DrawBuffer) {
		GL::DrawBuffer(mode);
	}
}

void GLRenderer::setReadBuffer(unsigned int mode)
{
	if (GL::ReadBuffer) {
		GL::ReadBuffer(mode);
	}
}

void GLRenderer::clearDepth(float value)
{
	// All callers clear to 1.0f, which is the GL default; GLES2 has no
	// glClearDepth entry point, so skipping is safe there.
	if (GL::ClearDepthf) {
		GL::ClearDepthf(value);
	}
	else if (GL::ClearDepth) {
		GL::ClearDepth(static_cast<double>(value));
	}
}

void GLRenderer::uploadLocalLightUniforms(int onlyIndex)
{
	MeshShader& shader = *m_meshShader;
	const int count = std::min(static_cast<int>(m_light.localLights.size()), kMaxLocalLights);

	std::array<float, kMaxLocalLights * 4> positions = {};
	std::array<float, kMaxLocalLights * 4> colors = {};
	std::array<float, kMaxLocalLights * 4> directions = {};
	std::array<float, kMaxLocalLights * 4> params = {};
	std::array<float, kMaxLocalLights * 3> rights = {};
	std::array<float, kMaxLocalLights * 3> ups = {};
	const float pi = 3.14159265f;

	for (int i = 0; i < count; ++i) {
		const LocalLight& light = m_light.localLights[i];
		const auto finite = [](float v) { return std::isfinite(v); };
		const bool valid = finite(light.position.x) && finite(light.position.y) && finite(light.position.z) &&
						   finite(light.direction.x) && finite(light.direction.y) && finite(light.direction.z) &&
						   finite(light.right.x) && finite(light.right.y) && finite(light.right.z) &&
						   finite(light.up.x) && finite(light.up.y) && finite(light.up.z) && finite(light.color.r) &&
						   finite(light.color.g) && finite(light.color.b) && finite(light.brightness) &&
						   finite(light.range) && finite(light.angleDegrees) && light.brightness > 0.0f &&
						   light.range > 0.0f && light.color.r + light.color.g + light.color.b > 0.0f;

		Vec3 direction = light.direction.normalized();
		if (direction.length() < 0.001f) {
			direction = Vec3(0.0f, 0.0f, -1.0f);
		}
		Vec3 right = light.right.normalized();
		if (right.length() < 0.001f) {
			right = std::abs(direction.y) > 0.9f ? Vec3(1.0f, 0.0f, 0.0f) : Vec3(0.0f, 1.0f, 0.0f);
			right = (right - direction * dot(direction, right)).normalized();
		}
		Vec3 up = light.up.normalized();
		if (up.length() < 0.001f) {
			up = cross(direction, right);
		}

		// Full cone angle from the light, soft edge inside it.
		const float halfAngle =
			std::clamp(finite(light.angleDegrees) ? light.angleDegrees * 0.5f : 0.0f, 0.0f, 90.0f) * pi / 180.0f;
		const float cosOuter = std::cos(halfAngle);
		const float cosInner = std::cos(halfAngle * 0.8f);

		// Shadow mode for the shader: a mapped slot, unshadowed, or deferred
		// to the stencil additive pass (skipped in the main pass).
		float shadowMode = 0.0f;
		if (valid && light.castShadows && m_localStencilDeferred) {
			shadowMode = -1.0f;
		}
		else if (valid && light.castShadows && m_localShadowsRendered && m_localLightShadowSlots[i] >= 0) {
			shadowMode = static_cast<float>(m_localLightShadowSlots[i]) + 1.0f;
		}

		positions[i * 4 + 0] = light.position.x;
		positions[i * 4 + 1] = light.position.y;
		positions[i * 4 + 2] = light.position.z;
		positions[i * 4 + 3] = valid ? light.range : 0.0f;
		colors[i * 4 + 0] = valid ? std::max(light.color.r, 0.0f) * light.brightness : 0.0f;
		colors[i * 4 + 1] = valid ? std::max(light.color.g, 0.0f) * light.brightness : 0.0f;
		colors[i * 4 + 2] = valid ? std::max(light.color.b, 0.0f) * light.brightness : 0.0f;
		colors[i * 4 + 3] = static_cast<float>(light.type);
		directions[i * 4 + 0] = direction.x;
		directions[i * 4 + 1] = direction.y;
		directions[i * 4 + 2] = direction.z;
		directions[i * 4 + 3] = cosOuter;
		params[i * 4 + 0] = cosInner;
		params[i * 4 + 1] = std::max(light.halfWidth, 0.0f);
		params[i * 4 + 2] = std::max(light.halfHeight, 0.0f);
		params[i * 4 + 3] = shadowMode;
		rights[i * 3 + 0] = right.x;
		rights[i * 3 + 1] = right.y;
		rights[i * 3 + 2] = right.z;
		ups[i * 3 + 0] = up.x;
		ups[i * 3 + 1] = up.y;
		ups[i * 3 + 2] = up.z;
	}

	glUniform1i(shader.localLightCount, count);
	glUniform1i(shader.localLightOnlyIndex, onlyIndex);
	glUniform4fv(shader.localLightPosition, count, positions.data());
	glUniform4fv(shader.localLightColor, count, colors.data());
	glUniform4fv(shader.localLightDirection, count, directions.data());
	glUniform4fv(shader.localLightParams, count, params.data());
	glUniform3fv(shader.localLightRight, count, rights.data());
	glUniform3fv(shader.localLightUp, count, ups.data());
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
	glUniform1i(shader.shadowColorMap, 3);
	glUniform1i(shader.tintDepthMap, 4);
	glUniform1f(shader.tintDepthEnabled, m_shadowMap.tintDepthFramebuffer != 0 ? 1.0f : 0.0f);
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
	glUniform1f(shader.shadowPcfQuality, static_cast<float>(m_light.shadowPcfQuality));
	glUniform1i(shader.cascadeCount, m_activeCascadeCount);
	if (m_shadowsActive) {
		glUniformMatrix4fv(shader.cascadeViewProjection, 4, GL_FALSE, m_cascadeViewProjections[0].m);
		glUniform4f(
			shader.cascadeOffsetX,
			0.0f,
			m_shadowMap.columns > 1 ? 1.0f : 0.0f,
			0.0f,
			m_shadowMap.columns > 1 ? 1.0f : 0.0f
		);
		glUniform4f(
			shader.cascadeOffsetY, 0.0f, 0.0f, m_shadowMap.rows > 1 ? 1.0f : 0.0f, m_shadowMap.rows > 1 ? 1.0f : 0.0f
		);
		glUniform4f(
			shader.cascadeSplits, m_cascadeSplits[0], m_cascadeSplits[1], m_cascadeSplits[2], m_cascadeSplits[3]
		);
		glUniform2f(
			shader.cascadeUvScale,
			1.0f / static_cast<float>(m_shadowMap.columns),
			1.0f / static_cast<float>(m_shadowMap.rows)
		);
		bindTextureCached(1, GL_TEXTURE_2D, m_shadowMap.texture);
		bindTextureCached(3, GL_TEXTURE_2D, m_shadowMap.colorTexture);
		if (m_shadowMap.tintDepthFramebuffer != 0) {
			bindTextureCached(4, GL_TEXTURE_2D, m_shadowMap.tintDepthTexture);
		}
	}

	uploadLocalLightUniforms(-1);

	// Local shadow slots: perspective maps on units 5..16, cube maps on
	// 17..28 (three textures per slot). Inactive slots bind harmless
	// fallbacks so every declared sampler has a complete texture.
	const unsigned int fallback2D =
		m_shadowMap.texture ? m_shadowMap.texture
							: (m_whiteTextureRef ? static_cast<GLTexture*>(m_whiteTextureRef.get())->id : 0);
	const unsigned int fallbackCube =
		m_whiteCubeTextureRef ? static_cast<GLTexture*>(m_whiteCubeTextureRef.get())->id : 0;
	for (int slot = 0; slot < kMaxLocalShadowLights; ++slot) {
		const LocalShadowMap& map = m_localShadowMaps[slot];
		const bool perspectiveActive =
			m_localShadowsRendered && m_localShadowSlotTypes[slot] == 1 && map.framebuffer != 0;
		glUniform1i(shader.localShadowMap[slot], 5 + slot * 3);
		glUniform1i(shader.localShadowColorMap[slot], 6 + slot * 3);
		glUniform1i(shader.localShadowTintDepthMap[slot], 7 + slot * 3);
		glUniform1f(
			shader.localShadowTintEnabled[slot], perspectiveActive && map.tintDepthFramebuffer != 0 ? 1.0f : 0.0f
		);
		bindTextureCached(5 + slot * 3, GL_TEXTURE_2D, perspectiveActive ? map.texture : fallback2D);
		bindTextureCached(6 + slot * 3, GL_TEXTURE_2D, perspectiveActive ? map.colorTexture : fallback2D);
		bindTextureCached(
			7 + slot * 3, GL_TEXTURE_2D, perspectiveActive && map.tintDepthTexture ? map.tintDepthTexture : fallback2D
		);
		glUniformMatrix4fv(shader.localShadowViewProjection[slot], 1, GL_FALSE, m_localShadowViewProjections[slot].m);

		const bool cubeActive =
			m_localShadowsRendered && m_localShadowSlotTypes[slot] == 2 && map.cubeDepthFramebuffer != 0;
		glUniform1i(shader.localCubeDepthMap[slot], 17 + slot * 3);
		glUniform1i(shader.localCubeColorMap[slot], 18 + slot * 3);
		glUniform1i(shader.localCubeTintDepthMap[slot], 19 + slot * 3);
		bindTextureCached(17 + slot * 3, GL_TEXTURE_CUBE_MAP, cubeActive ? map.cubeDepthTexture : fallbackCube);
		bindTextureCached(18 + slot * 3, GL_TEXTURE_CUBE_MAP, cubeActive ? map.cubeColorTexture : fallbackCube);
		bindTextureCached(19 + slot * 3, GL_TEXTURE_CUBE_MAP, cubeActive ? map.cubeTintDepthTexture : fallbackCube);
	}
}

void GLRenderer::drawIndexed(
	unsigned int vertexBuffer,
	unsigned int indexBuffer,
	unsigned int indexCount,
	unsigned int indexType,
	const Mat4& transform,
	const Material& material,
	bool useVertexColor,
	bool lines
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
		glUniform1i(shader.lightPassMode, m_lightPassMode);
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
		glDrawElements(GL_LINES, static_cast<GLsizei>(indexCount), indexType, nullptr);
	}
	else {
		glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(indexCount), indexType, nullptr);
	}

	m_statistics.drawCalls++;
	m_statistics.triangles += lines ? 0 : indexCount / 3;
	m_statistics.stateChanges++;
}

void GLRenderer::drawMesh(
	const MeshRef& mesh, const Material& material, const Mat4& transform, bool shadowOnly, float sortDistanceSq
)
{
	if (!m_initialised || !mesh) {
		return;
	}
	PendingMesh pending;
	pending.mesh = mesh;
	pending.material = material;
	pending.transform = transform;
	pending.shadowOnly = shadowOnly;
	pending.sortDistanceSq = sortDistanceSq;
	pending.sortDistanceProvided = sortDistanceSq >= 0.0f;
	m_pendingMeshes.push_back(std::move(pending));
}

void GLRenderer::drawTriangles(
	const std::vector<Vertex>& vertices,
	const std::vector<std::uint32_t>& indices,
	const Mat4& transform,
	const Color4& color,
	BlendMode blend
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
	m_2dWidth = width > 0 ? width : m_context.width();
	m_2dHeight = height > 0 ? height : m_context.height();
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

	Mat4 projection = Mat4::ortho(
		0.0f,
		static_cast<float>(m_2dWidth > 0 ? m_2dWidth : m_context.width()),
		0.0f,
		static_cast<float>(m_2dHeight > 0 ? m_2dHeight : m_context.height()),
		-1.0f,
		1.0f
	);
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
	vertices.clear();

	auto flushBatch = [&]() {
		if (!vertices.empty() && currentTexture) {
			flushSpriteBatch(currentTexture, currentBlend, vertices);
		}
		vertices.clear();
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

		const Color4& color = sprite.color;
		std::uint32_t packed = packColor(color);
		Vertex v;
		v.color = packed;
		v.nx = 0.0f;
		v.ny = 1.0f;
		v.nz = 0.0f;
		v.z = 0.0f;

		// Six vertices in triangle order for glDrawArrays: (TL, TR, BR)
		// and (TL, BR, BL). Corner order alone would make every second
		// triangle span into the neighbouring quad.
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
		v.y = sprite.destination.y0;
		v.u = sprite.source.x0;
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
	}
	flushBatch();

	setDepthTest(true);
	setDepthWrite(true);
	setCullEnabled(true);
	applyBlendMode(BlendMode::None);
	m_pendingSprites.clear();
}

void GLRenderer::flushSpriteBatch(const TextureRef& texture, BlendMode blend, const std::vector<Vertex>& vertices)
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

	glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(vertices.size()));

	m_statistics.drawCalls++;
	m_statistics.triangles += vertices.size() / 3;
}

bool GLRenderer::readPixels(int x, int y, int width, int height, std::vector<std::uint8_t>& rgba)
{
	if (!m_initialised || width <= 0 || height <= 0 || !GL::ReadPixels) {
		return false;
	}
	m_context.makeCurrent();
	rgba.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4, 0);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);

	const bool useSceneFbo = m_offscreen && m_sceneFramebuffer != 0 && m_renderWidth > 0 && m_renderHeight > 0;
	if (!useSceneFbo) {
		// Without FBO support the read framebuffer is necessarily the default one.
		if (loadShadowFunctions() && shadowBindFramebuffer) {
			shadowBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
		}
		GL::ReadPixels(x, y, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
		invalidateStateCache();
		return true;
	}

	// Offscreen presents the scaled scene FBO at the requested (unscaled)
	// size, so map the request into FBO space and blit-scale the region
	// into a staging FBO of exactly the requested size when it differs.
	const int fullWidth = std::max(1, m_context.width());
	const int fullHeight = std::max(1, m_context.height());
	const int fx = std::clamp(x * m_renderWidth / fullWidth, 0, m_renderWidth);
	const int fy = std::clamp(y * m_renderHeight / fullHeight, 0, m_renderHeight);
	if (fx >= m_renderWidth || fy >= m_renderHeight) {
		return false;
	}
	const int fw = std::clamp(width * m_renderWidth / fullWidth, 1, m_renderWidth - fx);
	const int fh = std::clamp(height * m_renderHeight / fullHeight, 1, m_renderHeight - fy);

	if (!loadShadowFunctions() || !shadowBindFramebuffer) {
		return false;
	}
	if (fx == x && fy == y && fw == width && fh == height) {
		shadowBindFramebuffer(GL_READ_FRAMEBUFFER, m_sceneFramebuffer);
		GL::ReadPixels(x, y, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
		shadowBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
		invalidateStateCache();
		return true;
	}
	if (!loadBlitFunction() || !blitFramebuffer || !shadowGenFramebuffers || !shadowFramebufferTexture2D) {
		return false;
	}
	if (m_readbackWidth != width || m_readbackHeight != height) {
		if (m_readbackFramebuffer) {
			shadowDeleteFramebuffers(1, &m_readbackFramebuffer);
			m_readbackFramebuffer = 0;
		}
		if (m_readbackTexture) {
			glDeleteTextures(1, &m_readbackTexture);
			m_readbackTexture = 0;
		}
		glGenTextures(1, &m_readbackTexture);
		glBindTexture(GL_TEXTURE_2D, m_readbackTexture);
		glTexImage2D(
			GL_TEXTURE_2D,
			0,
			colorTextureInternalFormat(m_dialect),
			width,
			height,
			0,
			GL_RGBA,
			GL_UNSIGNED_BYTE,
			nullptr
		);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		shadowGenFramebuffers(1, &m_readbackFramebuffer);
		shadowBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_readbackFramebuffer);
		shadowFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_readbackTexture, 0);
		shadowBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
		m_readbackWidth = width;
		m_readbackHeight = height;
	}
	shadowBindFramebuffer(GL_READ_FRAMEBUFFER, m_sceneFramebuffer);
	shadowBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_readbackFramebuffer);
	blitFramebuffer(fx, fy, fx + fw, fy + fh, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_LINEAR);
	shadowBindFramebuffer(GL_READ_FRAMEBUFFER, m_readbackFramebuffer);
	GL::ReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
	shadowBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
	shadowBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
	invalidateStateCache();
	return true;
}

std::string GLRenderer::backendName() const
{
	const char* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
	const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
	std::string result = m_dialect == ShaderDialect::Desktop ? "OpenGL" : "OpenGL ES";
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

Renderer* createGLRenderer(RendererBackend backend)
{
	if (backend == RendererBackend::Vulkan) {
		return nullptr;
	}
	return new GLRenderer(backend);
}

Renderer* createGLOffscreenRenderer(int width, int height, RendererBackend backend)
{
	if (backend == RendererBackend::Vulkan || width <= 0 || height <= 0) {
		return nullptr;
	}
	auto renderer = std::make_unique<GLRenderer>(backend, true);
	if (!renderer->attach(nullptr, width, height)) {
		if (backend != RendererBackend::OpenGL) {
			return nullptr;
		}
		// Windows EGL implementations commonly expose GLES only; thumbnails
		// still work with the ES3/ES2 shader dialects.
		renderer = std::make_unique<GLRenderer>(RendererBackend::GLES, true);
		if (!renderer->attach(nullptr, width, height)) {
			return nullptr;
		}
	}

	return renderer.release();
}

} // namespace RBX::Graphics
