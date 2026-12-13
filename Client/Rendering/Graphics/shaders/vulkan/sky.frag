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

layout(set = 1, binding = 1) uniform samplerCube texCube;

layout(location = 0) in vec3 vDirection;
layout(location = 0) out vec4 outColor;

float hash(vec3 p)
{
    p = fract(p * 0.3183099 + vec3(0.71, 0.113, 0.419));
    p *= 17.0;
    return fract(p.x * p.y * p.z * (p.x + p.y + p.z));
}

void main()
{
    vec3 direction = normalize(vDirection);
    vec3 color = texture(texCube, direction).rgb;

    if (scene.params.y > 0.5) {
        vec3 cell = floor(direction * 220.0);
        float star = hash(cell);
        float glow = star > 0.9975 ? (star - 0.9975) * 400.0 : 0.0;
        color += vec3(glow);
    }

    outColor = vec4(color, 1.0);
}
