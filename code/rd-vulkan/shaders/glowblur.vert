#version 450

// The dynamic glow's blur passes (VK_DrawDynamicGlow, tr_model.cpp): a quad
// already in clip space, in the poly vertex format (colour unused).

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec2 inUV;
layout(location = 2) in vec4 inColor;

layout(location = 0) out vec2 fragUV;

void main() {
    gl_Position = vec4(inPos, 1.0);
    fragUV = inUV;
}
