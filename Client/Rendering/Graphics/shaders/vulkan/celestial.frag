#version 450

layout(set = 1, binding = 0) uniform sampler2D tex2D;

layout(push_constant) uniform Push
{
    vec4 tint;
    vec4 flags;
} push;

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;

void main()
{
    vec4 texel = texture(tex2D, vUV);
    if (texel.a <= 0.001) {
        discard;
    }
    outColor = texel * push.tint;
}
