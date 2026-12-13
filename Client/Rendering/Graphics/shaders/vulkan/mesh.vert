#version 450

struct LocalLight
{
    vec4 posRange;
    vec4 dirAngle;
    vec4 rightHalfWidth;
    vec4 upHalfHeight;
    vec4 colorBrightness;
    vec4 meta;
};

layout(set = 0, binding = 0) uniform Scene
{
    mat4 viewProjection;
    mat4 lightViewProjection;
    vec4 cameraPosition;
    vec4 lightDirection;
    vec4 lightColor;
    vec4 ambientTop;
    vec4 ambientBottom;
    vec4 params;
    vec4 celestialParams;
    LocalLight localLights[8];
    mat4 localShadowVP[4];
    vec4 localShadowMeta[4];
} scene;

layout(set = 0, binding = 1) uniform Object
{
    mat4 model;
} object;

layout(set = 0, binding = 2) uniform sampler2D shadowMap;
layout(set = 1, binding = 0) uniform sampler2D tex2D;
layout(set = 1, binding = 1) uniform samplerCube texCube;

layout(push_constant) uniform Push
{
    vec4 tint;
    vec4 flags;
} push;

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inColor;

layout(location = 0) out vec3 vWorldPos;
layout(location = 1) out vec3 vNormal;
layout(location = 2) out vec2 vUV;
layout(location = 3) out vec4 vColor;

void main()
{
    vec4 world = object.model * vec4(inPosition, 1.0);
    vWorldPos = world.xyz;
    vNormal = mat3(object.model) * inNormal;
    vUV = inUV;
    vColor = inColor * push.tint;
    gl_Position = scene.viewProjection * world;
}
