#version 450

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec2 inUV;
layout(location = 2) in vec2 inLightmapUV;
layout(location = 3) in vec4 inColor;
layout(location = 4) in vec3 inNormal;

layout(location = 0) out vec2 fragUV;
layout(location = 1) out vec2 fragLightmapUV;
layout(location = 2) out float fragFogDist;
layout(location = 3) out vec4 fragColor;

layout(push_constant) uniform PushConstants {
    mat4 mvp;
    vec4 camPos;   // xyz = camera world position, w = overbright factor (world.frag)
    vec4 fogColor; // rgb = fog colour, a = opaque distance (0 = no fog)
    // x = fog ramp start distance (world.frag); yz = this batch's tcMod
    // scroll UV offset (scrollSpeed * currentTimeSeconds, already computed
    // CPU-side - see tr_world.cpp's RE_RenderScene), 0,0 for the common
    // no-scroll case
    vec3 fogStart;
    // RT_MODEL entity lighting (see ambientPacked below): entity-space
    // light direction, snorm8 xyz.
    uint lightDirPacked;
    // xy = this batch's tcMod scale multiplier, 1,1 for the common
    // no-scale case (see vkWorldPushConstants_t's own comment, tr_local.h,
    // for why scale multiplies first and the scroll offset above is
    // already pre-scaled at parse time when a shader's tcMod order needs
    // that). z = tcGen-environment flag (1.0 = generate reflection UVs
    // below instead of using inUV at all, 0.0 = the common ordinary-UV
    // case). w = this batch's real alphaFunc mode (world.frag reads it,
    // not read here).
    vec4 uvScale;
    // x = this batch's tcMod-turb amplitude (0 = a true no-op, the common
    // case); y = precomputed `phase + time*frequency` (see
    // vkWorldPushConstants_t's own comment, tr_local.h).
    vec2 turb;
    // RT_MODEL entity lighting from the BSP light grid
    // (VK_SetEntityLightingPush, tr_world.cpp): ambient and directed colour,
    // unorm8 rgb. ambientPacked's alpha byte is the on/off flag (0 for world
    // geometry, sky, effects, and model surfaces whose shader isn't
    // rgbGen lightingDiffuse).
    uint ambientPacked;
    uint directedPacked;
} pc;

void main() {
    gl_Position = pc.mvp * vec4(inPos, 1.0);
    if ( pc.uvScale.z > 0.5 )
    {
        // Real per-vertex reflection-mapped UV generation - ports
        // rd-vanilla's RB_CalcEnvironmentTexCoords (tr_shade_calc.cpp)
        // exactly, including its curious "only x/y, z never touched"
        // convention (real Quake3 code, not a simplification here). World
        // geometry has no per-entity transform, so inPos/inNormal are
        // already in the same world space as pc.camPos - matches real
        // rd-vanilla's own backEnd.ori-identity case for non-viewmodel
        // entities exactly (the RF_FIRST_PERSON branch of the real
        // function, which uses a light direction instead of the viewer
        // vector, has no real per-map world-surface user and is not
        // ported). No remap to 0..1 is applied - real Quake3 doesn't
        // either, relying on the texture sampler's wrap addressing to
        // tile the roughly [-1,1]-ish range this produces.
        vec3 viewer = normalize( pc.camPos.xyz - inPos );
        float d = dot( inNormal, viewer );
        fragUV = vec2( inNormal.x * d - 0.5 * viewer.x, inNormal.y * d - 0.5 * viewer.y );
    }
    else
    {
        // tcMod scroll/scale only ever apply to the diffuse UV, never the
        // lightmap UV - real Quake3's lightmap coordinates are baked
        // per-vertex from the BSP compile and never move or rescale
        // independently of the surface itself.
        fragUV = inUV * pc.uvScale.xy + pc.fogStart.yz;
    }
    // Real per-vertex `tcMod turb` UV wobble - ports rd-vanilla's own
    // RB_CalcTurbulentTexCoords (tr_shade_calc.cpp) exactly, including its
    // real "(x+z) drives s, y alone drives t" axis convention (not a
    // simplification - the real function does exactly this). Declared last
    // in every real shader that combines it with scroll/scale (checked
    // directly, not assumed), so applying it as an additive offset on top
    // of whatever fragUV the branch above already produced matches real
    // Quake3's own "each tcMod transforms the previous stage's output"
    // composition. amplitude 0 (the common no-turb case) makes this an
    // exact no-op - real GLSL sin() replaces rd-vanilla's quantized
    // tr.sinTable lookup, a strictly more precise equivalent, not an
    // approximation of it.
    float turbNow = pc.turb.y;
    fragUV.x += sin( 6.283185307 * ( ( inPos.x + inPos.z ) * ( 1.0 / 128.0 ) * 0.125 + turbNow ) ) * pc.turb.x;
    fragUV.y += sin( 6.283185307 * ( inPos.y * ( 1.0 / 128.0 ) * 0.125 + turbNow ) ) * pc.turb.x;
    fragLightmapUV = inLightmapUV;
    fragColor = inColor;
    // Multi-stage world shaders (one draw per stage, RE_RenderScene): the
    // top byte of lightDirPacked holds that stage's colour sources (bit 0:
    // rgb from the stage constant in directedPacked instead of the vertex
    // colour, bit 1: alpha likewise) - rgbGen/alphaGen identity, const and
    // wave are evaluated CPU-side into that constant. 0 for every other
    // draw (models only use the low three bytes, as a direction).
    uint stageFlags = pc.lightDirPacked >> 24;
    if ( stageFlags != 0u )
    {
        vec4 stageColor = unpackUnorm4x8( pc.directedPacked );
        if ( ( stageFlags & 1u ) != 0u )
        {
            fragColor.rgb = stageColor.rgb;
        }
        if ( ( stageFlags & 2u ) != 0u )
        {
            fragColor.a = stageColor.a;
        }
    }
    vec4 ambient = unpackUnorm4x8( pc.ambientPacked );
    if ( ambient.a > 0.5 )
    {
        // rd-vanilla's RB_CalcDiffuseColor (tr_shade_calc.cpp): ambient
        // alone for vertices facing away from the light, else ambient plus
        // the directed light scaled by the incidence, clamped.
        vec3 lightDir = unpackSnorm4x8( pc.lightDirPacked ).xyz;
        float incoming = dot( inNormal, lightDir );
        vec3 lit = ambient.rgb;
        if ( incoming > 0.0 )
        {
            lit = min( ambient.rgb + incoming * unpackUnorm4x8( pc.directedPacked ).rgb, vec3( 1.0 ) );
        }
        // Alpha: 1, or the entity's own alpha for rgbGen
        // lightingDiffuseEntity (VK_TintEntityLight, tr_model.cpp), carried
        // in directedPacked's otherwise unused alpha byte.
        fragColor = vec4( lit, unpackUnorm4x8( pc.directedPacked ).a );
    }
    // World-space Euclidean camera distance - a simplified stand-in for
    // rd-vanilla's real fog (tr_shade_calc.cpp RB_CalcFogTexCoords, a
    // dot-product "depth along the fog plane's normal" measure fed through
    // a precomputed gradient texture, not a plain distance ramp). Same
    // "simplify the algorithm, keep the visual intent" tradeoff as the flat
    // skybox box and fixed-subdivision patches elsewhere in this renderer -
    // near is clear, saturating to fully fog-coloured at fogColor.a units,
    // just via a linear ramp instead of Quake3's actual falloff curve.
    fragFogDist = distance(inPos, pc.camPos.xyz);
}
