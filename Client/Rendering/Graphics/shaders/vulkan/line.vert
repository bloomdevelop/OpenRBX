#version 450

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
    mat4 localShadowVP[4];
    vec4 localShadowMeta[4];
} scene;

layout(set = 0, binding = 1) uniform Object
{
    mat4 model;
} object;

layout(push_constant) uniform Push
{
    vec4 tint;
    vec4 flags;
} push;

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inColor;

layout(location = 0) out vec4 vColor;

void main()
{
    vColor = inColor * push.tint;
    gl_Position = scene.viewProjection * object.model * vec4(inPosition, 1.0);
}
