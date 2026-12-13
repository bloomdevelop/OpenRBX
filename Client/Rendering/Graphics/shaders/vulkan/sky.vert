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

layout(location = 0) in vec3 inPosition;
layout(location = 0) out vec3 vDirection;

void main()
{
    vec3 world = inPosition * scene.cameraPosition.w + scene.cameraPosition.xyz;
    vDirection = normalize(inPosition);
    gl_Position = scene.viewProjection * vec4(world, 1.0);
    gl_Position.z = gl_Position.w;
}
