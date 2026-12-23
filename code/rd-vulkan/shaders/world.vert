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
// The per-draw flags below, for world.frag (bits 3 and 6).
layout(location = 4) flat out uint fragFlags;

// Matches dlight.vert, whose depth-equal pass redraws these triangles.
invariant gl_Position;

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
    // rgbGen lightingDiffuse) and, when non-zero, the directed light's scale
    // (alpha * 255 / 64).
    uint ambientPacked;
    uint directedPacked;
} pc;

void main() {
    gl_Position = pc.mvp * vec4(inPos, 1.0);
    // Per-draw flags in lightDirPacked's top byte (models use the low three
    // bytes as their light direction):
    //   bit 0  rgb from the stage colour (directedPacked) instead of the vertex
    //   bit 1  alpha likewise
    //   bit 2  tcGen environment
    //   bit 3  tcGen lightmap (image sampled with the lightmap UVs)
    //   bit 4  alphaGen lightingSpecular
    //   bit 5  ...using the entity light direction (models) instead of
    //          rd-vanilla's fixed world light origin
    //   bit 6  lightmaps white (light amplification goggles), world.frag
    //   bit 7  a fog volume's own surface: only its fog (world.frag)
    uint stageFlags = pc.lightDirPacked >> 24;
    fragFlags = stageFlags;
    vec2 baseUV = ( ( stageFlags & 8u ) != 0u ) ? inLightmapUV : inUV;
    if ( ( stageFlags & 4u ) != 0u )
    {
        // Per-vertex reflection-mapped UVs - rd-vanilla's
        // RB_CalcEnvironmentTexCoords (tr_shade_calc.cpp), including its
        // "only x/y" convention. inPos/inNormal are in the same space as
        // pc.camPos (world for world geometry, entity-local for models).
        vec3 viewer = normalize( pc.camPos.xyz - inPos );
        float d = dot( inNormal, viewer );
        baseUV = vec2( inNormal.x * d - 0.5 * viewer.x, inNormal.y * d - 0.5 * viewer.y );
    }
    // The stage's affine tcMods (scroll/scale/rotate/stretch/transform/
    // entityTranslate) composed CPU-side into one 2x3 matrix per frame
    // (VK_StageTexMatrix): s' = m0 s + m1 t + m2, t' = m3 s + m4 t + m5,
    // with m0 = uvScale.x, m1 = camPos.w, m2 = fogStart.y, m3 = uvScale.z,
    // m4 = uvScale.y, m5 = fogStart.z. Identity for a stage with no tcMod.
    fragUV = vec2( pc.uvScale.x * baseUV.x + pc.camPos.w * baseUV.y + pc.fogStart.y,
                   pc.uvScale.z * baseUV.x + pc.uvScale.y * baseUV.y + pc.fogStart.z );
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
    // Stage colour sources (bits 0/1 above): rgbGen/alphaGen identity,
    // const, wave and entity are evaluated CPU-side into that constant.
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
        if ( ( stageFlags & 16u ) != 0u )
        {
            // rd-vanilla's RB_CalcSpecularAlpha: reflect the light
            // direction about the normal, alpha = (R . V)^4 clamped, 0 when
            // facing away. Models use the entity light direction; world
            // geometry the fixed light origin (-960, 1980, 96). On a scaled
            // model vanilla's direction isn't of length 1; the length is in
            // directedPacked's alpha, times 16.
            vec3 L = ( ( stageFlags & 32u ) != 0u )
                ? unpackSnorm4x8( pc.lightDirPacked ).xyz * ( unpackUnorm4x8( pc.directedPacked ).a * ( 255.0 / 16.0 ) )
                : normalize( vec3( -960.0, 1980.0, 96.0 ) - inPos );
            vec3 R = inNormal * ( 2.0 * dot( inNormal, L ) ) - L;
            float l = dot( R, normalize( pc.camPos.xyz - inPos ) );
            l = max( l, 0.0 );
            l = l * l;
            fragColor.a = min( l * l, 1.0 );
        }
    }
    vec4 ambient = unpackUnorm4x8( pc.ambientPacked );
    if ( ambient.a > 0.0 )
    {
        // rd-vanilla's RB_CalcDiffuseColor (tr_shade_calc.cpp): ambient
        // alone for vertices facing away from the light, else ambient plus
        // the directed light scaled by the incidence, clamped.
        vec3 lightDir = unpackSnorm4x8( pc.lightDirPacked ).xyz;
        float incoming = dot( inNormal, lightDir );
        vec3 lit = ambient.rgb;
        if ( incoming > 0.0 )
        {
            // ambient.a * 255 / 64: the directed light's scale (see
            // VK_SetEntityLightingPush), 1 unless dynamic lights push it
            // past what unorm8 holds.
            vec3 directed = unpackUnorm4x8( pc.directedPacked ).rgb * ( ambient.a * ( 255.0 / 64.0 ) );
            lit = min( ambient.rgb + incoming * directed, vec3( 1.0 ) );
        }
        // Alpha: 1, or the entity's own alpha for rgbGen
        // lightingDiffuseEntity (VK_TintEntityLight, tr_model.cpp), carried
        // in directedPacked's otherwise unused alpha byte.
        // A specular stage has its alpha already.
        fragColor = vec4( lit, ( stageFlags & 16u ) != 0u ? fragColor.a : unpackUnorm4x8( pc.directedPacked ).a );
    }
    else if ( ( pc.ambientPacked & 0xffffffu ) != 0u )
    {
        // Not lit: a tint for the vertex colour (VK_DisintegrateTint).
        fragColor.rgb *= ambient.rgb;
    }
    if ( pc.uvScale.w > 4.5 )
    {
        // RF_VOLUMETRIC (ComputeColors, tr_shade.cpp): the entity's red
        // scaled by 1 - (normal . view axis)^4, in all four channels.
        // camPos.xyz is the view axis here; the normal stays in model space,
        // as in vanilla.
        float facing = dot( inNormal, pc.camPos.xyz );
        facing *= facing;
        facing *= facing;
        if ( facing < 0.2 )
        {
            facing = 0.0;
        }
        fragColor = vec4( floor( float( pc.directedPacked & 255u ) * ( 1.0 - facing ) ) / 255.0 );
    }
    // Eye-plane depth, as rd-vanilla measures fog: GL hardware fog's
    // default distance mode (|z_eye|) for the global fog, and the view-axis
    // dot product of RB_CalcFogTexCoords for fog volumes. Clip w is -z_eye
    // for a perspective projection, in world units even for scaled
    // entities, since mvp includes the model matrix.
    fragFogDist = gl_Position.w;
    if ( pc.fogStart.x < 0.0 )
    {
        // rd-vanilla's adjustColorsForFog (RB_CalcModulate*ByFog), per vertex
        // as there: a stage of a blended surface isn't fogged but fades out,
        // by the fog texture's curve. -1: rgb, -2: alpha, -3: both.
        float keep = 1.0 - sqrt( clamp( gl_Position.w / pc.fogColor.a, 0.0, 1.0 ) );
        if ( pc.fogStart.x != -2.0 )
        {
            fragColor.rgb *= keep;
        }
        if ( pc.fogStart.x < -1.5 )
        {
            fragColor.a *= keep;
        }
    }
}
