#version 450

layout(location = 0) in vec2 fragUV;
layout(location = 1) in vec4 fragColor;
layout(location = 2) flat in uint fragFlags;
layout(location = 3) in float fragFogDist;
layout(location = 4) flat in vec4 fragFog;	// rgb, opaque distance (0 = none)
layout(location = 5) flat in float fragFogStart;
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D diffuseTex;

void main() {
    // No lightmap (polys have none): the texture modulated by the per-vertex
    // colour polyVert_t::modulate provides, matching rd-vanilla's
    // RB_SurfacePolychain (tr_surface.cpp).
    vec4 tex = texture(diffuseTex, fragUV);
    // GLS_ATEST_LT_80 (the screen dissolve's edge sprite): texture alpha
    // below 0.5 passes.
    if ( ( fragFlags & 4u ) != 0u && tex.a >= 0.5 ) discard;
    outColor = tex * fragColor;
    if ( fragFog.a != 0.0 )
    {
        // Decals and opaque surfaces: fogged toward the fog colour, by the
        // same curves as world.frag's.
        float opaque = abs( fragFog.a );
        float fogFactor;
        if ( fragFog.a < 0.0 )
        {
            fogFactor = sqrt( clamp( fragFogDist / opaque, 0.0, 1.0 ) );
        }
        else if ( fragFogStart > 0.0 )
        {
            fogFactor = clamp( ( fragFogDist - fragFogStart ) / max( opaque - fragFogStart, 1.0 ), 0.0, 1.0 );
        }
        else
        {
            float k = 2.35393 * fragFogDist / opaque; // sqrt(-ln(1/255))
            fogFactor = 1.0 - exp( -k * k );
        }
        outColor.rgb = mix( outColor.rgb, fragFog.rgb, fogFactor );
    }
}
