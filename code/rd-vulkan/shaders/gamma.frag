#version 450

// r_gamma (VK_DrawGamma, tr_model.cpp): rd-vanilla's table for the display's
// gamma ramp (R_SetColorMappings), worked out per pixel of the finished frame:
// 255 * pow( i / 255, 1 / r_gamma ) + 0.5, cut to a whole number, doubled for
// an overbright bit.

layout(location = 0) in vec2 fragUV;
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D frame;

layout(push_constant) uniform PushConstants {
    float exponent;	// 1 / r_gamma
    float scale;	// 1 << overbright bits
} pc;

void main() {
    vec3 c = texture(frame, fragUV).rgb;
    outColor = vec4(min(floor(255.0 * pow(c, vec3(pc.exponent)) + 0.5) * pc.scale / 255.0, vec3(1.0)), 1.0);
}
