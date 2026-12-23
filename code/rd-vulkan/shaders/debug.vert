#version 450

// The debugging lines and polygons of tr_debug.cpp: a position (z 0 in 2D)
// and one colour.

layout(location = 0) in vec3 inPos;

layout(push_constant) uniform PushConstants {
    mat4 mvp;
    vec4 color;
} pc;

void main() {
    gl_Position = pc.mvp * vec4( inPos, 1.0 );
}
