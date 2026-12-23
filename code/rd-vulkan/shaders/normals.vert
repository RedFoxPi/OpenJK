#version 450

// r_shownormals (tr_debug.cpp), with normals.geom.

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;

layout(location = 0) out vec3 outPos;
layout(location = 1) out vec3 outNormal;

void main() {
    outPos = inPos;
    outNormal = inNormal;
}
