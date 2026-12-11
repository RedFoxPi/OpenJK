#version 450

layout(location = 0) in vec2 inPos;
layout(location = 1) in vec2 inUV;

layout(location = 0) out vec2 fragUV;

// x,y = size of the 2D coordinate space the engine's draw calls use (SP's
// fixed 640x480 virtual screen - see VK_DrawQuad, tr_cmds.cpp); converts
// those vertices to Vulkan NDC, stretched across the real viewport.
layout(push_constant) uniform PushConstants {
	vec2 viewportSize;
	vec4 color;
} pc;

void main() {
	vec2 ndc = (inPos / pc.viewportSize) * 2.0 - 1.0;
	gl_Position = vec4(ndc, 0.0, 1.0);
	fragUV = inUV;
}
