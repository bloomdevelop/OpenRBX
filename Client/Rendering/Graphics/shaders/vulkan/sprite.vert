#version 450

layout(set = 0, binding = 1) uniform Object
{
    mat4 model;
} object;

layout(push_constant) uniform Push
{
    vec4 tint;
    vec4 flags;
} push;

layout(location = 0) in vec2 inPosition;
layout(location = 1) in vec2 inUV;
layout(location = 2) in vec4 inColor;

layout(location = 0) out vec2 vUV;
layout(location = 1) out vec4 vColor;

void main()
{
    vUV = inUV;
    vColor = inColor * push.tint;
    gl_Position = object.model * vec4(inPosition, 0.0, 1.0);
}
