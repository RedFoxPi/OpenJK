#version 450

// rd-vanilla's glow blur fragment program (tr_arb.cpp, g_strGlowPShaderARB):
// four taps at the corners of a square around the pixel, each multiplied by
// a weight (r_DynamicGlowIntensity / 4 for colour, 1 for alpha) and added.

layout(location = 0) in vec2 fragUV;
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D glowTex;

layout(push_constant) uniform PushConstants {
    vec4 offset01;	// tap offsets in texture coordinates: xy, zw
    vec4 offset23;
    vec4 weight;
} pc;

void main() {
    vec4 r = texture(glowTex, fragUV + pc.offset01.xy) * pc.weight;
    r += texture(glowTex, fragUV + pc.offset01.zw) * pc.weight;
    r += texture(glowTex, fragUV + pc.offset23.xy) * pc.weight;
    r += texture(glowTex, fragUV + pc.offset23.zw) * pc.weight;
    outColor = r;
}
