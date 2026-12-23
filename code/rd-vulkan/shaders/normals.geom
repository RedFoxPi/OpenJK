#version 450

// A line of 2 units along the normal of each corner (rd-vanilla's
// DrawNormals).

layout(triangles) in;
layout(line_strip, max_vertices = 6) out;

layout(location = 0) in vec3 inPos[];
layout(location = 1) in vec3 inNormal[];

layout(push_constant) uniform PushConstants {
    mat4 mvp;
    vec4 color;
} pc;

void main() {
    for ( int i = 0; i < 3; i++ )
    {
        gl_Position = pc.mvp * vec4( inPos[i], 1.0 );
        EmitVertex();
        gl_Position = pc.mvp * vec4( inPos[i] + 2.0 * inNormal[i], 1.0 );
        EmitVertex();
        EndPrimitive();
    }
}
