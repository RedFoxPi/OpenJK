#version 450

// Dynamic light pass over opaque world surfaces (drawDlights in
// tr_world.cpp's RE_RenderScene), rd-vanilla's ProjectDlightTexture2
// (tr_shade.cpp).
// Same vertex layout and transform as world.vert; gl_Position is invariant
// in both so this pass's depth-equal test meets the depth world.vert wrote.

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec2 inUV;
layout(location = 2) in vec2 inLightmapUV;
layout(location = 3) in vec4 inColor;
layout(location = 4) in vec3 inNormal;

layout(location = 0) out vec2 fragUV;
layout(location = 1) out vec3 fragPos;
layout(location = 2) out vec3 fragNormal;

invariant gl_Position;

layout(push_constant) uniform PushConstants {
    mat4 mvp;
    vec4 lightOrigin;   // xyz in the surface's own space, w = radius
    vec4 lightColor;    // rgb 0..1, a = 1 when diffuseTex is the surface texture
    vec4 camPos;        // xyz in the surface's own space, w: dlight.frag
} pc;

void main() {
    gl_Position = pc.mvp * vec4( inPos, 1.0 );
    // The surface texture's own coordinates: rd-vanilla only uses a stage
    // without tcMods / tcGen for this.
    fragUV = inUV;
    fragPos = inPos;
    fragNormal = inNormal;
}
