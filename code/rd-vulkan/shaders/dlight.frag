#version 450

// rd-vanilla's ProjectDlightTexture2 (tr_shade.cpp), per fragment instead of
// per triangle. For each triangle vanilla takes the plane distance `fac` of
// the light (skipping triangles that face away from it or are out of
// range), scales the light colour by 1 - fac^2/r^2, and projects
// gfx/2d/dlight onto the plane so that it covers the circle where the
// light's sphere cuts the plane (texture coordinate 0.5 + offset * 0.5 /
// sqrt(r^2 - fac^2)). Everything there is linear across a triangle, so the
// same values computed here per fragment from the triangle's plane are the
// same.

layout(location = 0) in vec2 fragUV;
layout(location = 1) in vec3 fragPos;
layout(location = 2) in vec3 fragNormal;
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D diffuseTex;
layout(binding = 1) uniform sampler2D dlightTex;

layout(push_constant) uniform PushConstants {
    mat4 mvp;
    vec4 lightOrigin;   // xyz in the surface's own space, w = radius
    vec4 lightColor;    // rgb 0..1, a = 1 when diffuseTex is the surface texture
    vec4 camPos;        // xyz in the surface's own space, w = fog volume's
                        // opaque distance (0: none)
} pc;

void main() {
    // The triangle's plane normal, pointed the way the surface faces (its
    // vertex normal), like vanilla's winding-order normal; the camera side
    // when the vertex normal lies in the plane.
    vec3 n = cross( dFdx( fragPos ), dFdy( fragPos ) );
    float len = length( n );
    if ( len <= 0.0 )
    {
        discard;
    }
    n /= len;
    float side = dot( n, fragNormal );
    if ( abs( side ) > 1e-3 )
    {
        n *= sign( side );
    }
    else if ( dot( n, pc.camPos.xyz - fragPos ) < 0.0 )
    {
        n = -n;
    }

    vec3 toLight = pc.lightOrigin.xyz - fragPos;
    float radius = pc.lightOrigin.w;
    float fac = dot( n, toLight );
    if ( fac <= 0.0 || fac >= radius )
    {
        discard;    // behind the surface, or the sphere misses the plane
    }
    float modulate = 1.0 - ( fac * fac ) / ( radius * radius );
    float scale = 0.5 / sqrt( radius * radius - fac * fac );

    // Offset from the light's foot point within the plane, in any
    // orthonormal in-plane basis (the image is radially symmetric).
    vec3 offset = -toLight + n * fac;
    vec3 e1 = normalize( cross( n, abs( n.z ) < 0.9 ? vec3( 0.0, 0.0, 1.0 ) : vec3( 1.0, 0.0, 0.0 ) ) );
    vec3 e2 = cross( n, e1 );
    vec2 st = vec2( dot( offset, e1 ), dot( offset, e2 ) ) * scale + 0.5;
    // Clamp addressing, as vanilla creates the dlight image with GL_CLAMP.
    vec2 halfTexel = 0.5 / vec2( textureSize( dlightTex, 0 ) );
    st = clamp( st, halfTexel, 1.0 - halfTexel );

    // Quantized like vanilla's byte vertex colour.
    vec3 light = floor( pc.lightColor.rgb * 255.0 * modulate ) / 255.0;
    light *= textureLod( dlightTex, st, 0.0 ).rgb;
    // With a surface texture: texture * light, added (blend ONE, ONE).
    // Without: the light alone, blended DST_COLOR, ONE (framebuffer * (1 +
    // light)). Alpha 0 leaves the framebuffer's alpha as it was.
    vec3 base = ( pc.lightColor.a > 0.5 ) ? texture( diffuseTex, fragUV ).rgb : vec3( 1.0 );
    // A fog volume: vanilla draws its fog pass over the lit surface,
    // mix( surface + light, fog, f ), and world.frag already fogged the
    // surface, so the light is scaled by 1 - f (exact for the textured
    // ONE, ONE blend; for DST_COLOR, ONE the framebuffer it multiplies is
    // the fogged surface already). Global fog: vanilla turns its hardware
    // fog off for this pass, so nothing.
    if ( pc.camPos.w > 0.0 )
    {
        float depth = 1.0 / gl_FragCoord.w;	// world.vert's fragFogDist
        light *= 1.0 - sqrt( clamp( depth / pc.camPos.w, 0.0, 1.0 ) );
    }
    outColor = vec4( base * light, 0.0 );
}
