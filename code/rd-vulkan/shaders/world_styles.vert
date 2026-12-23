#version 450

// A wall with several light styles in one pass (WorldSurfaceBatch::styleSet):
// its texture times the sum of its lightmaps, see world_styles.frag.
// Push constants, texture matrix and fog distance as in world.vert.

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec2 inUV;
layout(location = 2) in vec2 inLightmapUV;
// The same vertex's copies for the further lightmaps (VK_PlaceStyledSurfaces).
layout(location = 5) in vec2 inStyleUV1;
layout(location = 6) in vec2 inStyleUV2;
layout(location = 7) in vec2 inStyleUV3;

layout(location = 0) out vec2 fragUV;
layout(location = 1) out vec4 fragLightmapUV01;
layout(location = 2) out vec4 fragLightmapUV23;
layout(location = 3) out float fragFogDist;

// The depth pre-pass (world.vert) and dlight.vert draw these triangles too.
invariant gl_Position;

layout(push_constant) uniform PushConstants {
    mat4 mvp;
    vec4 camPos;            // w = texture matrix m1
    vec4 fogColor;
    vec3 fogStart;          // yz = m2, m5
    uint flags;
    vec4 uvScale;           // xyz = m0, m4, m3
    uvec3 styleColors;      // world_styles.frag
    uint unused;
} pc;

void main() {
    gl_Position = pc.mvp * vec4(inPos, 1.0);
    fragUV = vec2( pc.uvScale.x * inUV.x + pc.camPos.w * inUV.y + pc.fogStart.y,
                   pc.uvScale.z * inUV.x + pc.uvScale.y * inUV.y + pc.fogStart.z );
    fragLightmapUV01 = vec4( inLightmapUV, inStyleUV1 );
    fragLightmapUV23 = vec4( inStyleUV2, inStyleUV3 );
    fragFogDist = gl_Position.w;
}
