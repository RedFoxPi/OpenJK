#version 450

// rd-vanilla draws a wall with several light styles in one stage per
// lightmap, added up, and the texture multiplied onto the sum. This is the
// same in one pass. Each lightmap's share is rounded to 8 bits and the sum
// clamped, as the framebuffer does between the stages.

layout(location = 0) in vec2 fragUV;
layout(location = 1) in vec4 fragLightmapUV01;
layout(location = 2) in vec4 fragLightmapUV23;
layout(location = 3) in float fragFogDist;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D diffuseTex;
layout(set = 0, binding = 1) uniform sampler2D lightmapTex;
layout(set = 1, binding = 0) uniform sampler2D styleTex1;
layout(set = 1, binding = 1) uniform sampler2D styleTex2;
layout(set = 1, binding = 2) uniform sampler2D styleTex3;

layout(push_constant) uniform PushConstants {
    mat4 mvp;
    vec4 camPos;
    vec4 fogColor;          // a = opaque distance (0 = no fog), see world.frag
    vec3 fogStart;
    uint flags;             // top byte: world.vert's flags
    vec4 uvScale;
    uvec3 styleColors;      // the further styles' current colours, unorm8 rgb; 0 = off
    uint unused;
} pc;

vec3 quantize( vec3 c ) {
    return round( c * 255.0 ) / 255.0;
}

void main() {
    vec4 diffuse = texture( diffuseTex, fragUV );

    // world.frag's fog, in its two kinds: hardware fog fades each of
    // vanilla's stages, a fog volume's (or the goggles') is laid over the
    // finished surface.
    float hardwareFog = 0.0, volumeFog = 0.0;
    if ( pc.fogColor.a < 0.0 ) {
        volumeFog = sqrt( clamp( fragFogDist / -pc.fogColor.a, 0.0, 1.0 ) );
        if ( pc.fogStart.x > 0.0 ) {
            float k = 2.35393 * fragFogDist / pc.fogStart.x;
            hardwareFog = 1.0 - exp( -k * k );
        }
    } else if ( pc.fogColor.a > 0.0 ) {
        if ( pc.fogStart.x > 0.0 ) {
            float span = max( pc.fogColor.a - pc.fogStart.x, 1.0 );
            hardwareFog = clamp( ( fragFogDist - pc.fogStart.x ) / span, 0.0, 1.0 );
        } else {
            float k = 2.35393 * fragFogDist / pc.fogColor.a;
            hardwareFog = 1.0 - exp( -k * k );
        }
    }
    float clear = 1.0 - hardwareFog;

    vec3 light;
    if ( ( pc.flags & ( 64u << 24 ) ) != 0u ) {
        light = vec3( 1.0 );    // light amplification goggles: white lightmaps
    } else {
        // Vanilla fogs the first lightmap's stage toward white, the added
        // ones and the texture's toward black (VK_StageFogOverride).
        light = quantize( mix( texture( lightmapTex, fragLightmapUV01.xy ).rgb, vec3( 1.0 ), hardwareFog ) );
        if ( pc.styleColors.x != 0u ) {
            light += quantize( texture( styleTex1, fragLightmapUV01.zw ).rgb * unpackUnorm4x8( pc.styleColors.x ).rgb * clear );
        }
        if ( pc.styleColors.y != 0u ) {
            light += quantize( texture( styleTex2, fragLightmapUV23.xy ).rgb * unpackUnorm4x8( pc.styleColors.y ).rgb * clear );
        }
        if ( pc.styleColors.z != 0u ) {
            light += quantize( texture( styleTex3, fragLightmapUV23.zw ).rgb * unpackUnorm4x8( pc.styleColors.z ).rgb * clear );
        }
        light = min( light, vec3( 1.0 ) );
    }
    outColor = vec4( mix( diffuse.rgb * clear * light, pc.fogColor.rgb, volumeFog ), diffuse.a );
}
