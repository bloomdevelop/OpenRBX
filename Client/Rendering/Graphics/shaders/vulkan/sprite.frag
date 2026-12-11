#version 450

layout(set = 1, binding = 0) uniform sampler2D tex2D;

layout(location = 0) in vec2 vUV;
layout(location = 1) in vec4 vColor;
layout(location = 0) out vec4 outColor;

void main()
{
    vec4 texel = texture(tex2D, vUV);
    if (texel.a <= 0.001) {
        discard;
    }
    outColor = texel * vColor;
}
