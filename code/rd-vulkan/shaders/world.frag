#version 450

layout(location = 0) in vec2 fragUV;
layout(location = 1) in vec2 fragLightmapUV;
layout(location = 2) in float fragFogDist;
layout(location = 3) in vec4 fragColor;
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D diffuseTex;
layout(binding = 1) uniform sampler2D lightmapTex;

layout(push_constant) uniform PushConstants {
    mat4 mvp;
    vec4 camPos;
    vec4 fogColor; // rgb = fog colour, a = opaque distance (0 = no fog)
    // x = distance before which no fog applies (see below); yz = tcMod
    // scroll UV offset, already applied to fragUV in world.vert - not read
    // here
    vec3 fogStart;
    uint lightDirPacked; // entity lighting, world.vert only
    // xyz not read here (tcMod scale/tcGen-environment flag, both fully
    // handled in world.vert already - see vkWorldPushConstants_t's own
    // comment, tr_local.h). w = this batch's real alphaFunc mode (0=none,
    // 1=GT0, 2=LT128, 3=GE128, 4=GE192) - see VK_GetShaderAlphaFunc's own
    // comment (tr_shader.cpp) for what each real mode means.
    vec4 uvScale;
} pc;

void main() {
    // Baked lightmap, plus real per-vertex colour for vertex-lit surfaces
    // (fragColor, see below) - still no dynamic lights, see rd-vulkan/
    // README.md. pc.camPos.w carries a per-draw overbright factor
    // (see vkWorldPushConstants_t's comment, tr_local.h). Every draw passes
    // 1.0 today: rd-vanilla with its default cvars draws a plain
    // texture * lightmap (any r_mapOverBrightBits boost is baked into the
    // lightmap texels at load, VK_ColorShiftLightingBytes in tr_world.cpp).
    // An earlier 2.0 here (Quake 3's "overbright bits") made every
    // lightmapped surface twice as bright as vanilla - see README.md.
    // fragColor (WorldVertex::color) is real baked per-vertex colour for
    // vertex-lit surfaces, and a hardcoded (1,1,1,1) no-op for everything
    // else (real lightmapped world geometry, sky, Ghoul2) - see
    // WorldVertex::color's own comment (tr_local.h) for why that hardcoded
    // default is correct rather than a placeholder, and why no shader-side
    // branch is needed to tell the two cases apart.
    vec4 diffuse = texture(diffuseTex, fragUV);
    // Like GL's fixed-function texture * colour: alpha includes the vertex/
    // stage alpha (rgbGen vertex, alphaGen const/wave/vertex), and the alpha
    // test below sees that combined value.
    diffuse.a *= fragColor.a;

    // Real per-pixel alpha testing (rd-vanilla's qglAlphaFunc, not
    // blending) - a hard discard, applied before any lightmap/fog work so a
    // discarded fragment costs nothing beyond the diffuse sample above.
    // Real threshold values, checked directly against tr_backend.cpp's own
    // GLS_ATEST_* cases (tr_shader.cpp's alphaFunc parsing comment has the
    // full story) - 0 (the common case, no test) never enters any branch
    // below.
    int alphaFuncMode = int(pc.uvScale.w + 0.5);
    if ( alphaFuncMode == 1 && diffuse.a <= 0.0 ) discard;
    else if ( alphaFuncMode == 2 && diffuse.a >= 0.5 ) discard;
    else if ( alphaFuncMode == 3 && diffuse.a < 0.5 ) discard;
    else if ( alphaFuncMode == 4 && diffuse.a < 0.75 ) discard;

    vec4 lightmap = texture(lightmapTex, fragLightmapUV);
    vec3 shaded = diffuse.rgb * lightmap.rgb * fragColor.rgb * pc.camPos.w;

    // World fog (see VK_LoadWorldFog, tr_world.cpp) - a simplified linear
    // distance ramp toward this batch's own assigned fog's colour (global
    // or local, see WorldSurfaceBatch::fogIndex), see world.vert for why
    // this isn't rd-vanilla's exact falloff curve. fogColor.a == 0 means
    // this batch isn't in any fog volume (or this is the sky draw, which
    // always passes 0 - see RE_RenderScene) - skip the mix entirely rather
    // than mixing by a meaningless factor of 0. fogStart.x shifts where the
    // ramp begins away from the camera (0 in the common case - see
    // VK_ComputeRangedFogStart, tr_world.cpp); guard the divide since a
    // pathological fogStart.x >= fogColor.a would otherwise divide by a
    // non-positive span (CPU side already clamps this, this is just
    // defense in depth against a mismatched push).
    if (pc.fogColor.a > 0.0) {
        float span = max(pc.fogColor.a - pc.fogStart.x, 1.0);
        float fogFactor = clamp((fragFogDist - pc.fogStart.x) / span, 0.0, 1.0);
        shaded = mix(shaded, pc.fogColor.rgb, fogFactor);
    }

    outColor = vec4(shaded, diffuse.a);
}
