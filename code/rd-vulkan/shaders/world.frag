#version 450

layout(location = 0) in vec2 fragUV;
layout(location = 1) in vec2 fragLightmapUV;
layout(location = 2) in float fragFogDist;
layout(location = 3) in vec4 fragColor;
layout(location = 4) flat in uint fragFlags;	// world.vert's per-draw flags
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

// False in the pipelines for draws without an alphaFunc (tr_init.cpp). A
// shader that contains a discard keeps the GPU from settling depth before
// shading, whether or not it is reached: hidden pixels get shaded too.
layout(constant_id = 0) const bool ALPHA_TEST = true;

void main() {
    // texture * lightmap * colour - rd-vanilla with its default cvars
    // draws a plain texture * lightmap (no "overbright bits" doubling; any
    // r_mapOverBrightBits boost is baked into the lightmap texels at load,
    // VK_ColorShiftLightingBytes in tr_world.cpp). fragColor is the vertex
    // colour, a multi-stage pass's stage colour, or a model's light-grid
    // lighting (world.vert). A multi-stage image pass binds a white
    // lightmap and a $lightmap pass a white image, so one formula serves
    // every stage. No dynamic lights - see README.md.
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
    if ( ALPHA_TEST ) {
        int alphaFuncMode = int(pc.uvScale.w + 0.5);
        if ( alphaFuncMode == 1 && diffuse.a <= 0.0 ) discard;
        else if ( alphaFuncMode == 2 && diffuse.a >= 0.5 ) discard;
        else if ( alphaFuncMode == 3 && diffuse.a < 0.5 ) discard;
        else if ( alphaFuncMode == 4 && diffuse.a < 0.75 ) discard;
    }

    vec4 lightmap = texture(lightmapTex, fragLightmapUV);
    if ((fragFlags & 64u) != 0u) {
        // Light amplification goggles: rd-vanilla binds the white image
        // for every lightmap bundle - the lightmap here, and a $lightmap
        // stage's image (tcGen lightmap, bit 3).
        lightmap = vec4(1.0);
        if ((fragFlags & 8u) != 0u) {
            diffuse.rgb = vec3(1.0);
        }
    }
    // (camPos.w is a texture-matrix term now - see world.vert.)
    vec3 shaded = diffuse.rgb * lightmap.rgb * fragColor.rgb;

    // Fog (VK_FogPushDistance, tr_world.cpp), rd-vanilla's curves by
    // fragFogDist = eye-plane depth. fogColor.a = 0: no fog.
    //  > 0, the global fog with rd-vanilla's default r_drawfog 2: GL_EXP2
    //    hardware fog, density sqrt(-ln(1/255)) / depthForOpaque
    //    (RB_IterateStagesGeneric), or GL_LINEAR from fogStart.x when the
    //    ranged (sniper scope) fog is on.
    //  < 0, a fog volume (opaque distance -fogColor.a): the fog pass's
    //    texture curve, R_FogFactor's fogTable = sqrt( depth / opaque )
    //    with the eye inside the volume. fogStart.x > 0 adds GL_EXP2
    //    hardware fog with that opaque distance under it: the light
    //    amplification goggles' fog gets both in vanilla.
    // fogStart.x < 0: the stage fades instead, done in world.vert.
    if (pc.fogColor.a != 0.0 && pc.fogStart.x >= 0.0) {
        float opaque = abs(pc.fogColor.a);
        float fogFactor;
        if (pc.fogColor.a < 0.0) {
            fogFactor = sqrt(clamp(fragFogDist / opaque, 0.0, 1.0));
            if (pc.fogStart.x > 0.0) {
                float k = 2.35393 * fragFogDist / pc.fogStart.x;
                fogFactor = 1.0 - (1.0 - fogFactor) * exp(-k * k);
            }
        } else if (pc.fogStart.x > 0.0) {
            float span = max(opaque - pc.fogStart.x, 1.0);
            fogFactor = clamp((fragFogDist - pc.fogStart.x) / span, 0.0, 1.0);
        } else {
            float k = 2.35393 * fragFogDist / opaque; // sqrt(-ln(1/255))
            fogFactor = 1.0 - exp(-k * k);
        }
        shaded = mix(shaded, pc.fogColor.rgb, fogFactor);
        if ((fragFlags & 128u) != 0u) {
            // A fog volume's own surface (WorldSurfaceBatch::fogOnly): only
            // its fog, blended over what's behind it.
            outColor = vec4(pc.fogColor.rgb, fogFactor);
            return;
        }
    }
    if ((fragFlags & 128u) != 0u) {
        outColor = vec4(0.0);
        return;
    }

    outColor = vec4(shaded, diffuse.a);
}
