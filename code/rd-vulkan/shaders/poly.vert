#version 450

// Runtime polys (RE_AddPolyToScene) - particles, sparks, decals, and other
// per-frame dynamic effect geometry. Unlike world.vert's WorldVertex (which
// carries a second, lightmap UV set and no per-vertex color), a polyVert_t
// (rd-common/tr_types.h) is just a world-space position, one UV set, and a
// per-vertex RGBA modulate colour - closer to ui.vert's UiVertex than to
// world.vert, except in world space (a real mvp, not a 2D ortho transform)
// and with real depth testing against world/Ghoul2 geometry - see
// tr_init.cpp's VK_CreatePolyPipeline for why this needs its own small
// pipeline rather than reusing either existing one directly.

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec2 inUV;
layout(location = 2) in vec4 inColor;

layout(location = 0) out vec2 fragUV;
layout(location = 1) out vec4 fragColor;
layout(location = 2) flat out uint fragFlags;
layout(location = 3) out float fragFogDist;
layout(location = 4) flat out vec4 fragFog;	// rgb, opaque distance (0 = none)
layout(location = 5) flat out float fragFogStart;

layout(push_constant) uniform PushConstants {
    mat4 mvp;
    // Per-draw stage state (vkPolyPushConstants_t, tr_local.h): a constant
    // colour, and a 2x3 texture matrix in tex0.xyz / tex1.xyz; tex0.w
    // flags: 1 = rgb from `color`, 2 = alpha from `color` (else the vertex),
    // 4 = alpha test GLS_ATEST_LT_80 (poly.frag), 8 = rgb fades with fog,
    // 16 = alpha fades with fog, 32 = rgb halved (overbright bits).
    vec4 color;
    vec4 tex0;
    vec4 tex1;
    // x: fog colour, packUnorm4x8 bits; y, z: world.frag's fogColor.a and
    // fogStart.x (y = 0: not fogged toward the colour); w: the fog's opaque
    // distance for flags 8/16.
    vec4 fog;
} pc;

void main() {
    gl_Position = pc.mvp * vec4(inPos, 1.0);
    fragUV = vec2( dot( pc.tex0.xyz, vec3( inUV, 1.0 ) ), dot( pc.tex1.xyz, vec3( inUV, 1.0 ) ) );
    uint flags = uint( pc.tex0.w );
    fragFlags = flags;
    fragColor = vec4( ( flags & 1u ) != 0u ? pc.color.rgb : inColor.rgb,
                      ( flags & 2u ) != 0u ? pc.color.a : inColor.a );
    if ( ( flags & 32u ) != 0u ) fragColor.rgb *= 127.0 / 255.0;
    fragFogDist = gl_Position.w;
    fragFog = vec4( unpackUnorm4x8( floatBitsToUint( pc.fog.x ) ).rgb, pc.fog.y );
    fragFogStart = pc.fog.z;
    if ( ( flags & 24u ) != 0u )
    {
        // rd-vanilla's adjustColorsForFog (RB_CalcModulate*ByFog), per vertex
        // as there: a blended stage fades out by the fog texture's curve.
        float keep = 1.0 - sqrt( clamp( gl_Position.w / pc.fog.w, 0.0, 1.0 ) );
        if ( ( flags & 8u ) != 0u ) fragColor.rgb *= keep;
        if ( ( flags & 16u ) != 0u ) fragColor.a *= keep;
    }
}
