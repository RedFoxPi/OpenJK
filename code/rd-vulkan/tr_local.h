/*
===========================================================================
Copyright (C) 2013 - 2015, OpenJK contributors

This file is part of the OpenJK source code.

OpenJK is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License version 2 as
published by the Free Software Foundation.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, see <http://www.gnu.org/licenses/>.
===========================================================================
*/

#pragma once

// Vulkan renderer for the SP engine. See README.md in this directory for
// what is and is not implemented. Ghoul2 animation, bolts, collision,
// ragdoll and the rest of G2API are rd-vanilla's own code (g2core/).

#include <vulkan/vulkan.h>
#include <vector>
#include <unordered_map>
#include <string>

#include "../qcommon/q_shared.h"
#include "../qcommon/qfiles.h"
#include "../rd-common/tr_common.h"
#include "../rd-common/tr_public.h"

struct SDL_Window;

// Referenced (extern) by the reused rd-common/tr_font.cpp.
extern cvar_t *r_verbose;
extern cvar_t *se_language;
extern cvar_t *com_buildScript;
// Real rd-vanilla quality slider (tr_init.cpp) - only referenced here for
// RT_ELECTRICITY's fractal recursion depth (tr_model.cpp), the one thing
// in this renderer that reads it; see that code's comment for why it's
// clamped rather than used as raw as rd-vanilla's own "2 - r_lodbias"
// formula does.
extern cvar_t *r_lodbias;
// Permanent debug tool, not a one-off: prints one line per animated Ghoul2
// bone-track per drawn entity, at a fixed real-time rate, in a format
// identical to rd-vanilla's own "r_ghoul2animdebug" (tr_ghoul2.cpp) so the
// two renderers' logs can be directly diffed/grepped against each other by
// entity position and bone name - see tr_model.cpp's VK_DrawGhoul2Entities
// for the exact fields. Added after repeated one-off temporary
// instrumentation (added, used to find a real bug, then deleted) during
// the character-animation investigation (README.md) turned out to be
// needed more than once - a permanent, symmetrical tool in both renderers
// answers "what is this NPC's animation state doing over time in each
// renderer" directly, without re-deriving throwaway prints each time.
extern cvar_t *r_ghoul2AnimDebug;
extern cvar_t *r_mapOverBrightBits;
extern cvar_t *r_dynamiclight;
extern cvar_t *r_picmip;
extern cvar_t *r_lodCurveError;
extern cvar_t *r_DynamicGlow, *r_DynamicGlowPasses, *r_DynamicGlowDelta, *r_DynamicGlowIntensity,
	*r_DynamicGlowSoft, *r_DynamicGlowWidth, *r_DynamicGlowHeight;

#define MAX_VK_IMAGES 4096
// vk.worldDescriptorPool/vk.ghoul2DescriptorPool's maxSets - deliberately a
// separate, much larger constant from MAX_VK_IMAGES, not a reuse of it: the
// UI descriptor pool allocates one set per unique *image* (bounded by how
// many distinct textures ever get loaded, comfortably under 4096), but the
// world/Ghoul2 pools allocate one set per *surface batch* - a completely
// different scale. A real, complex level's world geometry alone can vastly
// exceed 4096 batches (vjun1: 12833, confirmed via its own "N draw batches"
// load-time log line) - reusing MAX_VK_IMAGES here would silently run out
// of pool capacity partway through the surface list on any map exceeding
// it, and vkAllocateDescriptorSets failing doesn't produce a clean, loud
// error either (VK_Check's ri.Error(ERR_FATAL, ...) would have made this
// obvious immediately) - some Vulkan implementations (Mesa's lavapipe,
// used to develop and test this renderer, among them) don't strictly
// enforce a pool's nominal maxSets/poolSize at allocation time, so an
// exhausted pool can keep "succeeding" while corrupting other descriptor
// sets' already-written image bindings instead. A real, independently
// justified fix per the Vulkan spec regardless of any specific symptom -
// found and fixed while chasing vjun1's missing-cockpit/orange-artifact
// bugs (see README.md), and initially suspected as their cause, but
// re-tested against them directly (rebuilt with only this fix applied) and
// confirmed to make no visible difference to either: both turned out to
// have their own, unrelated root causes (a never-loaded static MD3 model,
// and real background BSP geometry visible through the cockpit's own
// window, respectively - see README.md's "vjun1's missing cockpit and NPC
// torso" section for the actual fixes). Kept anyway on its own merits.
#define MAX_VK_WORLD_DESCRIPTOR_SETS 65536
#define VK_FRAMES_IN_FLIGHT 2
#define UI_VERTEX_BUFFER_CAPACITY 16384u // quads per frame (a full console at 1080p: 16080 characters)
// Fan-expanded triangle-list vertices per frame across every queued
// RE_AddPolyToScene poly (see VK_DrawScenePolys, tr_model.cpp) - not a
// "polys per frame" count like rd-vanilla's MAX_POLYS/MAX_POLYVERTS
// (tr_local.h in rd-vanilla), a generous scratch-buffer size instead:
// room for MAX_REFENTITIES sprites and MAX_POLYS polys, several times over.
#define POLY_VERTEX_BUFFER_CAPACITY 131072u
// Fan-expanded triangle-list vertices per frame across every weather
// particle actually drawn this frame (tr_weather.cpp) - sized generously
// against real preset particle counts (rd-vanilla/tr_WorldEffects.cpp: the
// largest single preset, rain/heavyrain, requests 1000-2000; hoth2's real
// "snow"+"fog" combo is 1000+60=1060), not a hard per-cloud limit - see
// MAX_WEATHER_PARTICLES_PER_CLOUD's own comment. 4096 particles' worth
// (WEATHER_VERTEX_BUFFER_CAPACITY / 6 verts-per-quad).
#define WEATHER_VERTEX_BUFFER_CAPACITY 24576u
// Surface sprites (VK_DrawWorldSurfaceSprites, tr_world.cpp): WorldVertex
// capacity of vk.spriteVertexBuffer, 6 per sprite - room for 32768 sprites
// a frame; beyond that the rest are dropped for the frame.
#define SPRITE_VERTEX_BUFFER_CAPACITY ( 32768u * 6u )
// Per-cloud particle count cap - real presets top out at 2000 (rain/
// heavyrain/acidrain); generous headroom above that for any future preset,
// same spirit as MAX_SCENE_POLYS elsewhere in this
// renderer (a sane bound, not a measured hard engine limit).
#define MAX_WEATHER_PARTICLES_PER_CLOUD 4096
// Fan-expanded triangle-list vertices per frame across every static
// MST_FLARE surface actually drawn this frame (tr_world.cpp's
// VK_DrawWorldFlares) - a per-map load-time-fixed count, not a per-frame
// varying one like weather's, but sized the same way: comfortable headroom
// above the real numbers seen in this checkout's own test maps (hoth2: 98,
// vjun1: 45 - see rd-vulkan/README.md). 512 flares' worth
// (FLARE_VERTEX_BUFFER_CAPACITY / 6 verts-per-quad).
#define FLARE_VERTEX_BUFFER_CAPACITY 12288u

// Blend mode a UI draw needs, taken from the first stage of the image's
// matching .shader script (see tr_shader.cpp). Vulkan bakes blend factors
// into VkPipeline (unlike GL's dynamic glBlendFunc), so each mode here
// corresponds to a distinct VkPipeline variant - keep this list small and
// only add a mode once a pipeline for it actually exists.
enum vkBlendMode_t
{
	// Default for images with no matching .shader script - matches
	// rd-vanilla's implicit LIGHTMAP_2D fallback shader (tr_shader.cpp,
	// R_FindShader's "GUI elements" case) for a bare image reference.
	BLEND_ALPHA,	// blendFunc GL_SRC_ALPHA GL_ONE_MINUS_SRC_ALPHA
	BLEND_ADDITIVE,	// blendFunc GL_ONE GL_ONE / "add"
	// Default for a *defined* shader's first stage when it has no blendFunc
	// keyword at all - rd-vanilla treats a missing blendFunc as disabled
	// blending (tr_shader.cpp ParseStage: blendSrcBits/blendDstBits default
	// to 0, i.e. opaque overwrite), not as alpha blending.
	BLEND_OPAQUE,
};

struct image_t
{
	std::string name;
	int width = 0, height = 0;
	VkImage image = VK_NULL_HANDLE;
	// Its part of a block of image memory (VK_BindImageMemory, tr_image.cpp).
	int memoryBlock = -1;
	VkDeviceSize memoryOffset = 0, memorySize = 0;
	VkImageView view = VK_NULL_HANDLE;
	VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
	// Without mipmaps, linear and nearest - see VK_GetPlainDescriptorSet.
	VkDescriptorSet plainDescriptorSets[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
	vkBlendMode_t blendMode = BLEND_ALPHA;
	// A handle for a script-only shader (no image of its own, e.g. the
	// force-protect shell gfx/misc/forceprotect): shares another image's
	// GPU objects (drawn transparent in 2D, as before) and only exists so
	// the handle keeps the shader's name - see RE_RegisterShaderNoMip.
	// Its GPU objects aren't its own to destroy.
	bool alias = false;
	// 1, or a full chain (VK_UploadImage's mipmap): picks the sampler -
	// rd-vanilla only gives mipmapped textures trilinear+anisotropic
	// filtering.
	uint32_t mipLevels = 1;
	// The image an alias shares its GPU objects with.
	image_t *source = nullptr;
	// The level (RE_RegisterMedia_GetLevel) that last asked for it, as
	// rd-vanilla's iLastLevelUsedOn: see VK_FreeUnusedMedia.
	int lastLevel = 0;
	// Replaced by one of another size (screen copies): freed at the next
	// VK_FreeUnusedMedia.
	bool retired = false;
};

struct vkFrame_t
{
	VkCommandPool commandPool = VK_NULL_HANDLE;
	VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
	// The sky portal scene, and what is drawn after it (VK_BeginScenery).
	VkCommandBuffer sceneryCommandBuffer = VK_NULL_HANDLE;
	VkCommandBuffer restCommandBuffer = VK_NULL_HANDLE;
	VkSemaphore imageAvailable = VK_NULL_HANDLE;
	VkFence inFlight = VK_NULL_HANDLE;
};

// Layout must match ui.vert/ui.frag's `layout(push_constant)` block exactly.
// GLSL requires vec4 members to start on a 16-byte boundary, so - unlike a
// plain C++ struct - `color` cannot immediately follow a vec2 at byte 8; the
// compiler pads it out to byte 16. Getting this wrong doesn't error, it just
// makes the shader silently read the wrong bytes (color ends up reading
// this struct's own tail plus out-of-bounds memory past what was actually
// pushed via vkCmdPushConstants).
struct vkPushConstants_t
{
	float viewportSize[2];
	float _pad[2];
	float color[4];
};

// Static world geometry only (see tr_world.cpp): position, diffuse UV,
// lightmap UV, and a per-vertex colour. Still opaque, single-diffuse-
// texture-per-surface geometry - no normal, no dynamic lights - but lit by
// the map's baked lightmap (VK_LoadLightmaps) and, for vertex-lit surfaces
// specifically, this real baked per-vertex colour too (see `color`'s own
// comment) - together what actually makes it comparable to rd-vanilla's
// default (non-fullbright) output.
struct WorldVertex
{
	float pos[3];
	float uv[2];
	float lightmapUV[2];
	// Real BSP-baked vertex normal (drawVert_t::normal, qcommon/qfiles.h),
	// world-space (world geometry has no per-entity transform, so this needs
	// no further rotation before use). Always populated straight from the
	// BSP at load time (RE_LoadWorldMap) regardless of surface type - the
	// data is already sitting right next to xyz/st/lightmap in every
	// drawVert_t, so there's no reason to special-case which surfaces get
	// it. Only actually read by world.vert's reflection-vector computation
	// though, gated per-batch on WorldSurfaceBatch::envMap - every other
	// surface carries a real normal here that's simply never sampled.
	float normal[3];
	// dsurface_t/drawVert_t's real baked colour (style 0), normalized to
	// 0..1 - but only genuinely populated from BSP data for vertex-lit
	// surfaces (WorldSurfaceBatch::vertexLit, RE_LoadWorldMap); every other
	// vertex - real lightmapped world geometry, sky faces, Ghoul2 meshes -
	// gets a hardcoded (1,1,1,1) here instead of its own BSP-baked value
	// (lightmapped surfaces have one too, but real Quake3 shaders for them
	// use `rgbGen identityLighting`, not `rgbGen vertex`, so rd-vanilla
	// itself never actually applies it - this renderer doesn't parse
	// `rgbGen` at all, so hardcoding white for the surfaces where it
	// wouldn't apply anyway reaches the same visual result without needing
	// to). world.frag always multiplies by this unconditionally - a
	// (1,1,1,1) here is a true no-op, so no shader-side branch is needed to
	// tell vertex-lit and lightmapped/Ghoul2 vertices apart.
	float color[4];
};

// Runtime polys (RE_AddPolyToScene - particles, sparks, decals; see
// tr_model.cpp's VK_DrawScenePolys and shaders/poly.vert/poly.frag). World-
// space position, one UV set, and a per-vertex RGBA colour - matches
// polyVert_t (rd-common/tr_types.h) directly except colour is float 0..1
// here rather than that struct's byte 0..255 (see VK_DrawScenePolys for the
// /255 conversion), the same normalization world.frag's texture sampling
// already assumes.
struct PolyVertex
{
	float pos[3];
	float uv[2];
	float color[4];
};

// Push constants for vk.polyPipelineLayout (poly.vert). Besides the mvp, a
// per-draw texture matrix (s' = tex0.x s + tex0.y t + tex0.z, t' = tex1.x s
// + tex1.y t + tex1.z) and colour source, so an entity surface can be drawn
// once per shader stage from the same vertices (VK_DrawPolyRange,
// tr_model.cpp). tex0.w flags: 1 rgb from `color` instead of the vertex,
// 2 alpha likewise, 8/16 rgb/alpha fade with the fog. fog: see poly.vert.
// VK_PolyPushIdentity: plain textured, vertex-coloured, no fog. 128 bytes,
// the minimum every Vulkan device offers.
struct vkPolyPushConstants_t
{
	float mvp[16];
	float color[4];
	float tex0[4];
	float tex1[4];
	float fog[4];
};
static_assert( sizeof( vkPolyPushConstants_t ) == 128, "must match poly.vert's push_constant block" );
static inline void VK_PolyPushIdentity( vkPolyPushConstants_t &pc, const float *mvp )
{
	memcpy( pc.mvp, mvp, sizeof( pc.mvp ) );
	pc.color[0] = pc.color[1] = pc.color[2] = pc.color[3] = 1.0f;
	pc.tex0[0] = 1.0f; pc.tex0[1] = 0.0f; pc.tex0[2] = 0.0f; pc.tex0[3] = 0.0f;
	pc.tex1[0] = 0.0f; pc.tex1[1] = 1.0f; pc.tex1[2] = 0.0f; pc.tex1[3] = 0.0f;
	pc.fog[0] = pc.fog[1] = pc.fog[2] = pc.fog[3] = 0.0f;
}

// Push constants shared by world.vert/world.frag for every draw on
// vk.worldPipelineLayout (world batches, sky, models). 144 bytes - over the
// spec's guaranteed 128, which every implementation this renderer was tested
// on (and lavapipe) exceeds; the static_assert below keeps the layout in
// step with the shaders. Fields:
//   mvp          model-view-projection
//   camPos.xyz   camera position, in the same space as the vertices (world,
//                or entity-local for models - VK_SetEntityFogPush)
//   fogColor     rgb fog colour (or a pass's black/white override), a =
//                opaque distance; a == 0 means no fog
//   fogStart.x   distance before fog starts (ranged fog)
//   texture matrix, s' = m0 s + m1 t + m2, t' = m3 s + m4 t + m5 (a stage's
//                composed tcMods, VK_StageTexMatrix): m0 = uvScale.x,
//                m1 = camPos.w, m2 = fogStart.y, m3 = uvScale.z,
//                m4 = uvScale.y, m5 = fogStart.z. Every call site must set
//                at least m0/m4 = 1: a zero-initialized push maps all UVs
//                to (0,0).
//   uvScale.w    alphaFunc mode (world.frag discards)
//   turb.xy      tcMod turb amplitude and phase + time * frequency
//   lightDirPacked  low 3 bytes: a model's entity-space light direction
//                (snorm8); top byte: per-draw flags (stage colour sources,
//                tcGen environment/lightmap, specular - see world.vert)
//   ambientPacked/directedPacked  a model's light-grid ambient/directed
//                light (unorm8; ambient alpha = "lit" flag and directed
//                scale A/64, directed alpha = lit alpha,
//                or on a specular stage the light direction's length times
//                16), or for an unlit pass directedPacked is the
//                stage colour.
struct vkWorldPushConstants_t
{
	float mvp[16];
	float camPos[4];
	float fogColor[4];
	float fogStart[3];
	uint32_t lightDirPacked;
	float uvScale[4];
	float turb[2];
	uint32_t ambientPacked;
	uint32_t directedPacked;
};
// (A wall with several light styles in one pass, world_styles.vert/frag, has
// their colours in turb and ambientPacked.)
static_assert( sizeof( vkWorldPushConstants_t ) == 144, "must match world.vert/world.frag's push_constant block" );

typedef struct
{
	qboolean registered = qfalse;
	// The screen size the client and cgame were given (RE_BeginRegistration):
	// their refdef rectangles are in these pixels. A swapchain rebuilt at
	// another size later (a window resize) keeps them until a vid_restart,
	// so VK_SceneRect scales them to the swapchain.
	int gameWidth = 0;
	int gameHeight = 0;

	glconfig_t glConfig = {};

	SDL_Window *window = nullptr;

	VkInstance instance = VK_NULL_HANDLE;
	VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;
	VkSurfaceKHR surface = VK_NULL_HANDLE;
	VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
	VkPhysicalDeviceProperties physicalDeviceProps = {};
	VkDevice device = VK_NULL_HANDLE;
	uint32_t graphicsQueueFamily = 0;
	VkQueue graphicsQueue = VK_NULL_HANDLE;

	VkSwapchainKHR swapchain = VK_NULL_HANDLE;
	VkFormat swapchainFormat = VK_FORMAT_UNDEFINED;
	VkExtent2D swapchainExtent = {};
	std::vector<VkImage> swapchainImages;
	std::vector<VkImageView> swapchainImageViews;
	// Signalled by a frame's submit, waited on by its present: one per
	// swapchain image, not per frame in flight. The presentation engine may
	// hold the semaphore until that image is presented again, so a frame
	// slot's own semaphore could be signalled again while still in use
	// (VUID-vkQueueSubmit-pSignalSemaphores-00067, seen on Intel/anv).
	std::vector<VkSemaphore> swapchainRenderFinished;
	std::vector<VkFramebuffer> swapchainFramebuffers;

	VkRenderPass renderPass = VK_NULL_HANDLE;
	VkRenderPass renderPassResume = VK_NULL_HANDLE;	// after a mid-frame screen copy
	bool depthHasStencil = false;	// the depth format has a stencil part (stencil shadows)
	// The dynamic glow pass (r_DynamicGlow, VK_DrawDynamicGlow): the scene is
	// drawn again with only `glow` stages, over black.
	bool glowPass = false;
	// The scene's own pass records what the glow pass will draw again.
	bool glowRecord = false;

	// 2D (UI/font) draw path - the only path that actually draws anything yet
	VkDescriptorSetLayout uiDescriptorSetLayout = VK_NULL_HANDLE;
	VkDescriptorPool uiDescriptorPool = VK_NULL_HANDLE;
	VkPipelineLayout uiPipelineLayout = VK_NULL_HANDLE;
	VkPipeline uiPipeline = VK_NULL_HANDLE;		// BLEND_ALPHA
	VkPipeline uiPipelineAdditive = VK_NULL_HANDLE;	// BLEND_ADDITIVE
	VkPipeline uiPipelineOpaque = VK_NULL_HANDLE;		// BLEND_OPAQUE
	VkSampler uiSampler = VK_NULL_HANDLE;
	// uiSampler with trilinear+anisotropic filtering, for mipmapped images
	// (effects drawn through an image's own descriptor set).
	VkSampler uiSamplerMip = VK_NULL_HANDLE;
	// Largest level only, linear and nearest (weather).
	VkSampler plainSamplers[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
	// samplerAnisotropy enabled on the device: the max level used (rd-vanilla's
	// r_ext_texture_filter_anisotropic, capped by the device), else 0.
	float maxAnisotropy = 0.0f;
	// Streaming vertex buffers the CPU rewrites every frame (UI quads, scene
	// polys, weather, surface sprites, flares) have one copy per frame in
	// flight: frame N+1 is recorded while the GPU may still read frame N's.
	// RE_BeginFrame points the plain fields below (uiVertexBuffer, ...) at
	// the current frame's copy after waiting for that frame's fence, so the
	// drawing code keeps using vk.uiVertexBuffer etc. unchanged.
	struct vkStreamBuffer { VkBuffer buffer = VK_NULL_HANDLE; VkDeviceMemory memory = VK_NULL_HANDLE; void *mapped = nullptr; };
	vkStreamBuffer uiStream[VK_FRAMES_IN_FLIGHT], polyStream[VK_FRAMES_IN_FLIGHT], weatherStream[VK_FRAMES_IN_FLIGHT],
		spriteStream[VK_FRAMES_IN_FLIGHT], flareStream[VK_FRAMES_IN_FLIGHT];
	VkBuffer uiVertexBuffer = VK_NULL_HANDLE;
	void *uiVertexBufferMapped = nullptr;

	// Depth buffer - one persistent image reused across frames (safe because
	// RE_EndFrame fully serializes frames with vkQueueWaitIdle already, so
	// there's never more than one frame's draws in flight against it).
	VkFormat depthFormat = VK_FORMAT_UNDEFINED;
	VkImage depthImage = VK_NULL_HANDLE;
	VkDeviceMemory depthImageMemory = VK_NULL_HANDLE;
	VkImageView depthImageView = VK_NULL_HANDLE;

	// 3D world geometry draw path (tr_world.cpp) - opaque, lightmapped,
	// unculled static BSP surfaces only, see README.md for exactly what
	// that means. Its own descriptor set layout/pool (distinct from the UI
	// path's) because each draw needs two bound textures (diffuse +
	// lightmap), not the UI path's one.
	VkDescriptorSetLayout worldDescriptorSetLayout = VK_NULL_HANDLE;
	VkDescriptorPool worldDescriptorPool = VK_NULL_HANDLE;
	bool textureCompression = false;	// BC1/BC3 available, r_ext_compress_textures on
	VkPipelineLayout worldPipelineLayout = VK_NULL_HANDLE;
	VkPipeline worldPipeline = VK_NULL_HANDLE;
	// Same layout/vertex format as worldPipeline, but depth tested only, not
	// written - the skybox (tr_world.cpp: VK_LoadSky) is drawn camera-
	// centered at the farthest depth, wherever nothing was drawn before it.
	VkPipeline skyPipeline = VK_NULL_HANDLE;
	// Same layout/vertex format/shaders as worldPipeline - only the blend
	// state and depth-write differ, matching vk.polyPipeline/
	// polyPipelineAdditive's reasoning exactly: Vulkan bakes blend factors
	// into the pipeline, so a per-surface .shader blendFunc (see
	// WorldSurfaceBatch::blendMode, tr_world.cpp) needs a distinct
	// VkPipeline, selected per-batch in RE_RenderScene the same way
	// vertexLit/fogIndex/scroll already are. Depth-tested against opaque
	// geometry (so a translucent surface is still occluded by a wall in
	// front of it) but doesn't write depth itself by default - the common,
	// simple approximation for translucent geometry this renderer already
	// uses for runtime polys (vk.polyPipeline's own comment), not a full
	// back-to-front sort between translucent surfaces themselves. A real
	// per-shader `depthWrite` keyword override *is* implemented now though
	// (see "Real `depthWrite` for world geometry" in README.md) -
	// worldPipelineAlphaDepthWrite below.
	VkPipeline worldPipelineAlpha = VK_NULL_HANDLE;    // BLEND_ALPHA
	VkPipeline worldPipelineAdditive = VK_NULL_HANDLE; // BLEND_ADDITIVE
	// Same blend factors as worldPipelineAlpha, but depth-tests AND writes
	// depth (like the opaque worldPipeline) - real shaders that declare both
	// `blendFunc` and `depthWrite` together (e.g. hoth2's `textures/
	// imperial/grate02`, yavin1's `textures/bounty/flag2` - alpha-tested/
	// blended grates and a hanging flag that still need to occlude geometry
	// behind them) need this, not worldPipelineAlpha's default
	// depth-write-off behavior. No real BLEND_ADDITIVE + depthWrite match
	// exists on this checkout's test maps, so there's no equivalent additive
	// variant - see VK_GetShaderDepthWrite's/s_shaderDepthWrite's own
	// comments (tr_shader.cpp) for the full list of real matches (including
	// one, `T2_Wedge_floorgrate`, that's a documented no-op here for an
	// unrelated reason).
	VkPipeline worldPipelineAlphaDepthWrite = VK_NULL_HANDLE;
	// The same four pipelines with back-face culling, used for world batches
	// whose shader is front-sided (rd-vanilla's default CT_FRONT_SIDED, every
	// shader without `cull none`/`twosided` - WorldSurfaceBatch::twoSided).
	// The originals above, which draw both faces, stay in use for two-sided
	// shaders and for models. Drawing both faces doubled every additive
	// volume seen through its own back side (academy1's `dark_dust` light
	// shafts read ~1.5x too bright) - see README.md.
	VkPipeline worldPipelineCulled = VK_NULL_HANDLE;
	VkPipeline worldPipelineAlphaCulled = VK_NULL_HANDLE;
	VkPipeline worldPipelineAdditiveCulled = VK_NULL_HANDLE;
	VkPipeline worldPipelineAlphaDepthWriteCulled = VK_NULL_HANDLE;
	// Depth only, no colour and no fragment shader: the depth pre-pass
	// (tr_world.cpp), two-sided and culled.
	VkPipeline worldPipelineDepth[2] = {};
	// The eight above, and their versions without alpha test
	// (VK_WorldPipelineFor).
	VkPipeline worldPipelinesTested[8] = {}, worldPipelinesUntested[8] = {};
	// world.vert/world.frag modules, kept alive (unlike the other pipelines'
	// modules) so VK_GetWorldStagePipeline can create per-stage blend
	// variants on demand when a map loads.
	// Incremented by every RE_BeginFrame - lets per-frame work (advancing a
	// shader video, VK_RunShaderVideo) run once per frame.
	uint32_t frameSequence = 0;
	// Per-frame counters for r_frameStats (tr_cmds.cpp): world batches that
	// passed culling, and the vkCmdDrawIndexed calls they took.
	uint32_t statsWorldBatches = 0;
	uint32_t statsWorldDraws = 0;
	// Static (.md3) model entities drawn, their draw calls, and the other
	// commands recorded for them (pipeline/descriptor binds, push constants).
	uint32_t statsModelEntities = 0;
	uint32_t statsModelDraws = 0;
	uint32_t statsModelStateCmds = 0;
	VkShaderModule worldVertModule = VK_NULL_HANDLE;
	VkShaderModule worldFragModule = VK_NULL_HANDLE;
	// dlight.vert/frag, the world's dynamic light pass
	// (VK_GetWorldStagePipeline's dlight variant).
	VkShaderModule dlightVertModule = VK_NULL_HANDLE;
	VkShaderModule dlightFragModule = VK_NULL_HANDLE;
	VkShaderModule stylesVertModule = VK_NULL_HANDLE;
	VkShaderModule stylesFragModule = VK_NULL_HANDLE;
	// worldPipelineLayout's set 1: a wall's lightmaps for its further light
	// styles, read by the world_styles shaders only.
	VkDescriptorSetLayout styleDescriptorSetLayout = VK_NULL_HANDLE;
	VkSampler worldSampler = VK_NULL_HANDLE;
	// Real `clampmap` addressing - see VK_GetShaderClampMap's own comment
	// (tr_shader.cpp) and VK_BuildWorldDescriptorSet (tr_world.cpp), the
	// only place that picks this over worldSampler.
	VkSampler worldSamplerClamp = VK_NULL_HANDLE;
	// Bilinear-only twins for single-level images (lightmaps, nomipmaps
	// shaders): rd-vanilla sets anisotropy only on mipmapped textures.
	VkSampler worldSamplerNoMip = VK_NULL_HANDLE;
	VkSampler worldSamplerClampNoMip = VK_NULL_HANDLE;
	// Separate pool, same vk.worldDescriptorSetLayout/vk.worldSampler -
	// Ghoul2 model descriptor sets (tr_model.cpp) must NOT come from
	// vk.worldDescriptorPool: that pool is reset on every RE_LoadWorldMap
	// (see VK_ShutdownWorld), but a loaded Ghoul2 model - and the
	// descriptor sets its surfaces hold - is cached by filename and expected
	// to survive a world reload (e.g. the player model persisting across a
	// level transition), same as vk.images. This pool is only reset at
	// renderer shutdown (VK_ShutdownGhoul2Models), matching that lifetime.
	VkDescriptorPool ghoul2DescriptorPool = VK_NULL_HANDLE;

	// Runtime polys (RE_AddPolyToScene, tr_model.cpp's VK_DrawScenePolys) -
	// world-space geometry like worldPipeline, but reuses vk.uiDescriptorSetLayout/
	// vk.uiSampler (one plain texture, no lightmap - same shape the UI path
	// already needs) rather than a third descriptor set layout, since every
	// image_t already carries its own descriptorSet built against that exact
	// layout (see VK_UploadImage, tr_image.cpp) - nothing new to allocate
	// per poly draw. Three blend-mode variants, same reasoning and the same
	// three modes as vk.uiPipeline/uiPipelineAdditive/uiPipelineOpaque
	// (vkBlendMode_t) - Vulkan bakes blend factors into the pipeline, so a
	// distinct .shader blendFunc needs a distinct VkPipeline. Depth test
	// against world/Ghoul2 geometry is on (polys should be occluded by a
	// wall, not drawn through it); depth write is off for all three variants
	// uniformly, even the opaque one - not real per-shader depth-write
	// control, just the common case for transient effect geometry.
	VkPipelineLayout polyPipelineLayout = VK_NULL_HANDLE;
	VkPipeline polyPipeline = VK_NULL_HANDLE;         // BLEND_ALPHA
	VkPipeline polyPipelineAdditive = VK_NULL_HANDLE; // BLEND_ADDITIVE
	VkPipeline polyPipelineOpaque = VK_NULL_HANDLE;   // BLEND_OPAQUE
	// Host-visible/coherent, persistently mapped, rewritten fresh every
	// frame (VK_DrawScenePolys starts writing at 0 on each new frame) -
	// same "per-frame CPU scratch buffer" pattern as vk.uiVertexBuffer, not
	// a one-time upload like tr_world.cpp's static geometry.
	VkBuffer polyVertexBuffer = VK_NULL_HANDLE;
	void *polyVertexBufferMapped = nullptr;

	// Weather particles (tr_weather.cpp) - rain/snow/fog/etc world effects.
	// Same PolyVertex layout and per-frame-scratch-buffer pattern as
	// vk.polyVertexBuffer above (and deliberately reuses vk.polyPipeline/
	// vk.polyPipelineAdditive/vk.polyPipelineLayout wholesale rather than
	// creating dedicated ones - identical vertex format, identical depth-
	// test-on/depth-write-off/blend-mode shape already covers exactly what
	// camera-facing particle billboards need), but its own separate buffer
	// so weather's per-frame write cursor can never collide with
	// VK_DrawScenePolys' own (RE_AddPolyToScene decals, sprite/oriented-quad
	// entities, electricity, ...) - two independent systems sharing one
	// pipeline's compiled state, not one buffer's write cursor.
	// Surface sprites (grass, vines - tr_world.cpp's
	// VK_DrawWorldSurfaceSprites): WorldVertex quads rebuilt every frame,
	// drawn with the world pipelines; same host-visible, persistently mapped
	// scratch pattern as polyVertexBuffer.
	VkBuffer spriteVertexBuffer = VK_NULL_HANDLE;
	void *spriteVertexBufferMapped = nullptr;
	VkBuffer weatherVertexBuffer = VK_NULL_HANDLE;
	void *weatherVertexBufferMapped = nullptr;

	// Static-geometry flares (MST_FLARE, tr_world.cpp's VK_DrawWorldFlares) -
	// same PolyVertex layout, per-frame-scratch-buffer pattern, and reused
	// vk.polyPipeline/polyPipelineAdditive/polyPipelineLayout as weather
	// above, own buffer for the same "independent write cursor" reason.
	// Depth-test-on/depth-write-off (already true of polyPipeline) is what
	// gives flares real per-pixel occlusion against whatever world/Ghoul2
	// geometry the depth buffer already holds by the time this draws - no
	// separate depth-readback pass needed, unlike rd-vanilla's real
	// RB_TestZFlare (see VK_DrawWorldFlares' own comment).
	VkBuffer flareVertexBuffer = VK_NULL_HANDLE;
	void *flareVertexBufferMapped = nullptr;

	// Shared across tr_cmds.cpp's and tr_world.cpp's draw calls (both bind
	// pipelines into the same per-frame command buffer) so a pipeline bound
	// by one never gets silently assumed still-bound by the other. Reset to
	// VK_NULL_HANDLE at the start of every frame in RE_BeginFrame.
	VkPipeline lastBoundPipeline = VK_NULL_HANDLE;

	vkFrame_t frames[VK_FRAMES_IN_FLIGHT];
	uint32_t currentFrame = 0;
	// Counts frames ended (RE_EndFrame), for per-frame bookkeeping; kept
	// across VK_Shutdown so it never repeats while the library is loaded.
	uint64_t frameSerial = 0;
	uint32_t currentSwapchainImage = 0;
	VkCommandBuffer activeCommandBuffer = VK_NULL_HANDLE;
	bool frameActive = false;
	enum { SCENERY_NONE, SCENERY_RECORDING, SCENERY_WAITING, SCENERY_DONE } scenery = SCENERY_NONE;
	bool sceneDrawn = false;	// this frame has a 3D scene already
	bool colorClean = false;	// the frame still is vk.clearColor all over
	bool depthClean = false;	// nothing was drawn since the pass cleared the depth
	bool swapchainCopyDst = false;	// its images can be copied to
	bool levelLoading = false; // see VK_LastFrameWanted
	bool videoDrawn = false; // this frame shows a video (RE_DrawStretchRaw)

	float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	float drawColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	// tr.overbrightBits, 0 or 1: r_overBrightBits, in fullscreen only as in
	// rd-vanilla. With 1 the finished frame is doubled (VK_DrawGamma) and
	// the colours that take tr.identityLight are halved (VK_IdentityLight).
	int overbrightBits = 0;
	// Optional device features, for r_showtris and r_shownormals.
	bool fillModeNonSolid = false, geometryShader = false;

	std::vector<image_t *> images;
	std::unordered_map<std::string, qhandle_t> imagesByName;
	image_t *whiteImage = nullptr;
	bool freeUnusedMedia = false;	// a level was loaded: RE_BeginFrame calls VK_FreeUnusedMedia
	// Returned by RegisterShader*() when the real image/shader can't be
	// resolved (e.g. a videoMap or other .shader-script-only reference this
	// renderer doesn't parse yet - see README.md). Deliberately NOT the same
	// as handle 0 ("white", a real API convention many callers rely on
	// intentionally) - falling back to white for a failed lookup previously
	// painted an opaque white square over part of the menu.
	image_t *transparentImage = nullptr;

} vkGlobals_t;

extern vkGlobals_t vk;

// tr_init.cpp
void VK_Shutdown( qboolean destroyWindow, qboolean restarting = qfalse );
// Points vk.uiVertexBuffer etc. at frame `frame`'s streaming copies (tr_init.cpp).
void VK_SelectFrameStreamBuffers( int frame );
// The deform vertex copy for the current frame in flight (tr_world.cpp).
void VK_SelectFrameDeformBuffer( int frame );
VkShaderModule VK_CreateShaderModule( const uint32_t *code, size_t codeSize );
void VK_Check( VkResult r, const char *what );
void VK_CreateBuffer( VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
	VkBuffer *buffer, VkDeviceMemory *memory );
VkCommandBuffer VK_BeginOneShotCommands( void );
void VK_EndOneShotCommands( VkCommandBuffer cmd );

// tr_world.cpp
//
// Static world geometry only - see WorldVertex/README.md for exactly what
// this does and does not draw (no lighting, no BSP culling). Entities (see
// tr_model.cpp) are drawn from RE_RenderScene too, but queued/tracked
// separately.
void RE_LoadWorldMap( const char *name );
void RE_RenderScene( const refdef_t *fd );
// Empties the scene's entity, poly and dlight lists (tr_model.cpp).
void VK_ConsumeSceneLists( void );
void VK_DropSceneEntities( void );	// r_drawentities 0
// A box in the space mvp transforms from, entirely outside the view
// (tr_world.cpp).
bool VK_BoxOutsideView( const float *mvp, const float mins[3], const float maxs[3] );
void VK_ShutdownWorld( void );
// Static MST_FLARE surfaces parsed by RE_LoadWorldMap - see this function's
// own comment (tr_world.cpp) for the full picture; RE_RenderScene is the
// only caller.
void VK_DrawWorldFlares( const float *mvp, const refdef_t *fd );
// Before a frame's render pass: takes in which flares the slot's last frame
// saw, and makes its queries ready again.
void VK_BeginFlareFrame( VkCommandBuffer cmd );
void VK_ShutdownFlareQueries( void );

// Vanilla's CollapseMultitexture merges a shader's first two stages when the
// second multiplies onto the first and their colour sources agree, and keeps
// the first one's: true if b must then be drawn without its colour.
struct vkShaderStage_t;
// The picture of an animMap to show, as vanilla's R_BindAnimatedImage: by the
// time, or given by the entity (RF_SETANIMINDEX: a door's lock light, a switch).
// VK_EntityAnimIndex: that picture, or -1.
int VK_AnimMapFrame( const vkShaderStage_t *stage, int numFrames, float freq, float time, int entityIndex );
inline int VK_EntityAnimIndex( const refEntity_t &ent )
{
	return ( ent.renderfx & RF_SETANIMINDEX ) ? ( ent.skinNum > 0 ? ent.skinNum : 0 ) : -1;
}
bool VK_StagesShareColor( const vkShaderStage_t &a, const vkShaderStage_t &b );
// Small helpers implemented in tr_world.cpp but reused by tr_model.cpp
// (Ghoul2 models are just more indexed triangle batches drawn through the
// same pipeline/descriptor-set shape as world surfaces - see tr_model.cpp's
// file header) rather than duplicated.
void VK_UploadDeviceLocalBuffer( const void *data, VkDeviceSize size, VkBufferUsageFlags usage,
	VkBuffer *outBuffer, VkDeviceMemory *outMemory );
// diffuseClamp: use real clampmap addressing for the diffuse slot instead
// of the default REPEAT (see VK_GetShaderClampMap's own comment, tr_shader.cpp,
// and the world-geometry-only caller in tr_world.cpp that actually passes
// true) - every other caller (sky, Ghoul2, static .md3) passes false, the
// previous unconditional behaviour, since none of them resolve a shader
// script the same way world surfaces do.
VkDescriptorSet VK_BuildWorldDescriptorSet( VkDescriptorPool pool, image_t *diffuse, image_t *lightmap, bool diffuseClamp = false );
// out = b * a when a/b/out are read as column-major matrices - see this
// function's definition in tr_world.cpp for the full explanation of why the
// argument order is backwards from what the name suggests.
void VK_MultiplyMatrix( const float *a, const float *b, float *out );
// Used only by tr_weather.cpp's VK_SetTempGlobalFogColor, to temporarily
// override (and later restore) the world's real global fog colour without
// tr_weather.cpp reaching into tr_world.cpp's own file-static fog state
// directly.
bool VK_HasWorldFog( void );
// Fills camPos.xyz (entity-local) and the global fog for one RT_MODEL draw.
// Fills the packed light-grid lighting for one RT_MODEL draw (tr_world.cpp).
// Returns the length vanilla's entity-space light direction would have (1, or
// the entity's scale). outLocalLightDir: the entity-space light direction (vanilla's ent->lightDir),
// for stencil shadows.
float VK_SetEntityLightingPush( const refdef_t *fd, const refEntity_t &ent, vkWorldPushConstants_t &push,
	float *outLocalLightDir = nullptr );
void VK_GetLightStyle( int style, byte color[4] );
void VK_SetLightStyle( int style, int color );
void VK_DecodeLatLong( int lat, int lng, float out[3] );
// True if a model surface with this shader is lit by the entity's light
// grid sample in rd-vanilla (tr_shader.cpp).
bool VK_ShaderUsesEntityLighting( const char *name );
// fogCenter/fogRadius: the sphere vanilla tests against the fog volumes.
void VK_SetEntityFogPush( const refdef_t *fd, const refEntity_t &ent, const float fogCenter[3], float fogRadius,
	vkWorldPushConstants_t &push );
// The fog a runtime poly or a sprite-like entity with these bounds is in, by
// rd-vanilla's choice (RE_AddPolyToScene, R_SpriteFogNum). False for none.
struct vkPolyFog_t
{
	float color[3];
	float opaque;	// the fog's opaque distance
	float distance, start;	// world.frag's fogColor.a and fogStart.x
	bool goggles;	// the light amplification goggles' fog
};
bool VK_GetPolyFog( const refdef_t *fd, const float mins[3], const float maxs[3], vkPolyFog_t &fog );
void VK_GetWorldFogColor( float outColor[3] );
void VK_SetWorldFogColor( const float color[3] );
// Real implementation of the "ranged fog" API (RE_SetRangedFog, tr_init.cpp)
// - see tr_world.cpp's own comment on s_rangedFog for the full picture
// (a sniper-scope-style widening of the map's single global fog's near/far
// transition, ported from rd-vanilla's real RE_SetRangedFog/
// RB_IterateStagesGeneric) and why it's implemented but unverified against
// any of this renderer's own test maps.
void VK_SetRangedFog( float dist );

// tr_model.cpp
//
// Scene queue and model drawing: Ghoul2 meshes skinned with the vanilla
// core's bone matrices (at its LOD, with skin gore), MD3 models, ref-entity
// effects.
void RE_ClearScene( void );
void RE_AddRefEntityToScene( const refEntity_t *re );
// Queues a copy of numVerts polyVert_t (a triangle fan, vertex 0 is the
// pivot - matches rd-vanilla's RB_SurfacePolychain convention) under hShader
// for drawing this scene. Copies immediately, same reason as rd-vanilla's
// real RE_AddPolyToScene (tr_scene.cpp): callers routinely reuse/free verts
// right after this call returns.
void RE_AddPolyToScene( qhandle_t hShader, int numVerts, const polyVert_t *verts );
void RE_AddLightToScene( const vec3_t org, float intensity, float r, float g, float b );
qboolean RE_GetLighting( const vec3_t origin, vec3_t ambientLight, vec3_t directedLight, vec3_t lightDir );
void VK_DrawGhoul2Entities( const float *mvp, const refdef_t *fd );
// The blended surfaces and fading entities VK_DrawGhoul2Entities left out:
// after the world's blended surfaces.
enum vkLateModels_t { LATE_BLENDED, LATE_FADING, LATE_POST, LATE_COUNT };
void VK_DrawLateModelDraws( vkLateModels_t group, const float *mvp, const refdef_t *fd );
// RF_DISTORTION entities, deferred by VK_DrawGhoul2Entities: last in a scene.
// Disintegrating characters' burning shell, before the distortion entities.
void VK_DrawBurningEntities( void );
void VK_DrawDistortionEntities( const float *mvp, const refdef_t *fd, const VkViewport &viewport, const VkRect2D &scissor );
// Stencil shadows (cg_shadows 2) collected by VK_DrawGhoul2Entities.
void VK_DrawStencilShadows( const float *mvp );
// The cloak refraction's screen fill (tr_model.cpp), after a scene's
// distortion entities.
void VK_DrawDistortionFill( const refdef_t *fd, const VkViewport &viewport, const VkRect2D &scissor );
// Draws every poly queued this scene via RE_AddPolyToScene, plus every
// RT_SPRITE/RT_ORIENTED_QUAD entity queued via RE_AddRefEntityToScene - see
// its own comment in tr_model.cpp for the fan-to-triangle-list expansion,
// the quad-stamp math, and why both share one function/vertex-buffer
// cursor. fd is only used for its viewaxis (camera-facing sprites need the
// camera's own left/up basis vectors) - mvp is still passed separately
// since it's already computed by the caller.
void VK_DrawScenePolys( const float *mvp, const refdef_t *fd );
// restarting (vid_restart): the game keeps its MD3 model handles across the
// restart, so the loaded MD3s are recorded and VK_ReplayModelRegistrations
// reloads them under the same handles once the new renderer is up
// (tr_model.cpp). Ghoul2 handles belong to the vanilla Ghoul2 core.
void VK_ShutdownGhoul2Models( bool restarting = false );
void VK_ReplayModelRegistrations( void );
// Non-Ghoul2 static models (.md3) - map set pieces (misc_model_static),
// weapon world models, gibs/props. Loads (or returns the cached index of)
// the .md3 at fileName; single LOD, single frame (see VulkanStaticModel's
// comment, tr_model.cpp, for exactly why that's enough for the confirmed
// real-world case - vjun1's missing cockpit interior, see README.md). 0 on
// failure, same convention as VK_LoadGhoul2Model. Called from
// RE_RegisterModel (tr_init.cpp), which offsets a successful return by
// VK_STATIC_MODEL_HANDLE_BASE before handing it back as a qhandle_t - see
// that constant's own comment for why.
int VK_LoadMD3Model( const char *fileName );
// Real R_ModelBounds for a static .md3 handle (VK_STATIC_MODEL_HANDLE_BASE-
// offset) - see this function's own comment (tr_model.cpp) and R_ModelBounds
// (tr_init.cpp), the only caller, for what "real" means here and why every
// other handle correctly still gets zero. Returns false (mins/maxs
// untouched) for any handle this doesn't recognize.
bool VK_ModelBounds( qhandle_t handle, float mins[3], float maxs[3] );
// One frame's md3Frame_t::bounds of a static .md3 handle (RE_GetModelBounds).
bool VK_ModelFrameBounds( qhandle_t handle, int frame, float mins[3], float maxs[3] );
// rd-vanilla's R_LerpTag for a static .md3 handle; false = identity tag.
bool VK_LerpModelTag( qhandle_t handle, int startFrame, int endFrame, float frac, const char *tagName, orientation_t *tag );
// RE_RegisterModel's generic qhandle_t space previously meant nothing (every
// call returned the same fake "1", see RE_RegisterModel's own comment) - now
// that a real .md3 model cache index is sometimes returned instead, it needs
// to be distinguishable from that fake handle and from every other qhandle_t
// space (images, Ghoul2 models, skins - each already has its own, per this
// file's existing convention) sharing the same C `int` type. Chosen larger
// than any realistic model count so a real index i>0 is returned as
// VK_STATIC_MODEL_HANDLE_BASE+i, never colliding with the fallback "1" or
// with any other in-range handle. ent.hModel (refEntity_t) is otherwise
// completely unused by this renderer - Ghoul2 entities are matched via
// ent.ghoul2, not ent.hModel - so this is the only reader of it.
#define VK_STATIC_MODEL_HANDLE_BASE 1000000
// BSP inline models ("*1", "*2", ...: doors, movers, func_static, ...) are
// VK_BRUSH_MODEL_HANDLE_BASE + their index in the map's LUMP_MODELS (see
// RE_RegisterModel, tr_init.cpp, and VK_DrawBrushEntities, tr_world.cpp).
#define VK_BRUSH_MODEL_HANDLE_BASE 2000000
// LUMP_MODELS index for a "*N" name, or 0 when it isn't one of the loaded
// map's inline models (tr_world.cpp).
int VK_BrushModelIndex( const char *name );
bool VK_BrushModelBounds( qhandle_t handle, float mins[3], float maxs[3] );
void RE_GetBModelVerts( int bmodelIndex, vec3_t *verts, vec3_t normal );
// tr_marks.cpp: rd-vanilla's R_MarkFragments over the world's surfaces.
void VK_LoadMarkSurfaces( const byte *base, const dheader_t *header );
// tr_world.cpp: the light amplification goggles (RE_LAGoggles).
void VK_SetLAGoggles( void );
void VK_ClearLAGoggles( void );
// tr_world.cpp: rd-vanilla's R_inPVS (re.R_inPVS).
qboolean R_inPVS( vec3_t p1, vec3_t p2 );
void VK_ClearMarkSurfaces( void );
int R_MarkFragments( int numPoints, const vec3_t *points, const vec3_t projection, int maxPoints, vec3_t pointBuffer,
	int maxFragments, markFragment_t *fragmentBuffer );
bool VK_SubdividePatchPositions( int width, int height, const drawVert_t *controlPoints,
	std::vector<float> &xyz, std::vector<float> &normals, int &gridWidth, int &gridHeight );
// Scene entities that draw an inline BSP model (tr_model.cpp).
void VK_GetBrushEntities( std::vector<const refEntity_t *> &out );

// Dynamic lights queued for the current scene by RE_AddLightToScene
// (tr_model.cpp; cleared with the entities by RE_ClearScene) - rd-vanilla's
// dlight_t: world-space origin, radius (the `intensity` argument) and colour
// (0..1). Empty when r_dynamiclight is 0. Read by the entity lighting
// (VK_SetEntityLightingPush) and the world's dlight pass (tr_world.cpp).
struct vkDlight_t
{
	float origin[3];
	float radius;
	float color[3];
};
const std::vector<vkDlight_t> &VK_GetSceneDlights( void );
// Loads (or returns the cached index of, if already loaded with the same
// skinHandle) the .glm at fileName. skinHandle (from VK_RegisterSkin, or 0
// for "no skin") selects per-surface texture overrides for models whose own
// embedded shader names are empty - see VulkanSkin's comment in tr_model.cpp
// for why that's the common case for humanoid models. Returns 0 - never a
// valid index, see the model cache's comment in tr_model.cpp - if the file
// can't be read/parsed or has no drawable surfaces. Called from the draw
// path (VK_DrawGhoul2Entities) with the instance's file and skin.
int VK_LoadGhoul2Model( const char *fileName, int skinHandle );
// Parses a .skin file into a surfacename->shader override map (see
// VulkanSkin in tr_model.cpp), returns a handle usable as VK_LoadGhoul2Model's
// skinHandle. Called from RE_RegisterSkin below.
int VK_RegisterSkin( const char *name );
const std::vector<std::pair<std::string, std::string>> *VK_GetSkinEntries( int skinHandle );

// The vanilla Ghoul2 core (g2core/): rd-vanilla's own G2_*.cpp,
// tr_ghoul2.cpp and tr_model.cpp, and the bridge to it.
#include "g2core/g2core_bridge.h"
// The map's distanceCull, for the core's far-plane cull (G2Core_SetView).
float VK_GetDistanceCull( void );
// The current scene's viewport, for per-entity depth ranges (tr_model.cpp).
void VK_SetSceneViewport( const VkViewport &viewport );

// tr_shader.cpp
//
// Minimal .shader script support: just enough to recover the blend mode a
// shader's first stage wants (so RE_StretchPic, tr_cmds.cpp, can pick the
// matching VkPipeline), its fogparms (world fog volumes), and its first
// stage's tcMod scroll (world-geometry scrolling textures) - see
// README.md. Does NOT implement multi-stage compositing, any other tcMod
// type, rgbGen/alphaGen waves, sky, or anything beyond that.
void VK_LoadShaderScripts( void );
// notFoundDefault only applies when `name` has no `.shader` script block at
// all (a bare texture reference, the common case for ordinary wall/floor
// textures) - see this function's own comment (tr_shader.cpp) for why the
// 2D UI path (RE_StretchPic, its default caller) and 3D world geometry
// (RE_LoadWorldMap, tr_world.cpp) need genuinely different defaults for
// that specific case, not just different callers of the same answer.
vkBlendMode_t VK_GetShaderBlendMode( const char *name, vkBlendMode_t notFoundDefault = BLEND_ALPHA );
bool VK_GetShaderFogParms( const char *name, float color[3], float *opaqueDist );
// See this function's own comment (tr_shader.cpp) for what's actually
// supported (`scroll` and `scale`, and how they compose when a stage has
// both) and the real test cases that motivated each.
bool VK_GetShaderTcModScroll( const char *name, float *sSpeed, float *tSpeed, float *scaleS, float *scaleT );
// A shader's first stage's `tcMod turb` amplitude/phase/frequency - see
// this function's own comment (tr_shader.cpp) and RE_LoadWorldMap/
// RE_RenderScene/world.vert (the real consumers) for the actual fix.
bool VK_GetShaderTcModTurb( const char *name, float *amplitude, float *phase, float *frequency );
// First stage's `map`/`clampmap` file path, or nullptr - see this
// function's own comment (tr_shader.cpp) for why RE_LoadWorldMap
// (tr_world.cpp) needs this as a fallback when a shader's own name isn't
// directly a texture file.
const char *VK_GetShaderMapImage( const char *name );
// Whether a shader's first stage used `clampmap` rather than `map` - see
// this function's own comment (tr_shader.cpp) and RE_LoadWorldMap
// (tr_world.cpp), the only caller, for the real bug this fixes.
bool VK_GetShaderClampMap( const char *name );
// A shader's first stage's `alphaFunc` mode (0=none, 1=GT0, 2=LT128,
// 3=GE128, 4=GE192) - see this function's own comment (tr_shader.cpp) and
// RE_LoadWorldMap/world.frag (the real consumer) for the actual fix.
int VK_GetShaderAlphaFunc( const char *name );
// A shader's first stage's real `depthWrite` override (false=none, the
// common case) - see this function's own comment (tr_shader.cpp) and
// RE_LoadWorldMap/RE_RenderScene (the real consumers) for the actual fix.
bool VK_GetShaderDepthWrite( const char *name );
// Shader-level `cull none`/`twosided`/`disable` (tr_shader.cpp).
bool VK_GetShaderTwoSided( const char *name );
bool VK_GetShaderPolygonOffset( const char *name );
// rd-vanilla's shader.fogPass: the shader sorts no later than see-through
// surfaces, so it's fogged toward the fog colour (later ones only fade).
bool VK_ShaderHasFogPass( const char *name );
// The shader sorts behind the solid surfaces (blended, no depth writes).
bool VK_ShaderSortsLate( const char *name );
// rd-vanilla's shader.sort, which orders the effects (VK_DrawScenePolys).
float VK_ShaderSort( const char *name, vkBlendMode_t blendMode );
const char *VK_GetShaderSkyBox( const char *name );

// One stage of a shader script, parsed in full (VK_GetShaderStages,
// tr_shader.cpp) for multi-stage world rendering - see README.md's
// "Multi-stage shaders for world geometry". The older per-keyword lookups
// above only ever describe a shader's first stage.
enum vkStageMap_t
{
	STAGEMAP_IMAGE,		// `map`/`clampmap`/`animMap` image file(s)
	STAGEMAP_LIGHTMAP,	// `map $lightmap`
	STAGEMAP_WHITE,		// `map $whiteimage` / `*white`
	STAGEMAP_VIDEO		// `videoMap` (images[0] = the video name)
};
enum vkStageColorGen_t
{
	STAGECOLOR_IDENTITY,	// white / alpha 1 (also identityLighting: overbright bits are 0)
	STAGECOLOR_VERTEX,		// vertex / exactVertex
	STAGECOLOR_CONST,
	STAGECOLOR_WAVE,
	STAGECOLOR_ENTITY,		// the entity's shaderRGBA (models)
	STAGECOLOR_SPECULAR		// alphaGen lightingSpecular
};
struct vkStageWave_t
{
	int func = 0;	// 0 sin, 1 square, 2 triangle, 3 sawtooth, 4 inverseSawtooth, 5 noise
	float base = 0.0f, amp = 0.0f, phase = 0.0f, freq = 0.0f;
};
// One `tcMod` (in script order). Everything but turb is an affine UV
// transform, so a stage's list composes into one 2x3 matrix per frame
// (VK_StageTexMatrix); turb is applied per vertex in world.vert.
enum vkTexModType_t
{
	TEXMOD_SCROLL,			// p[0..1] speeds
	TEXMOD_SCALE,			// p[0..1]
	TEXMOD_ROTATE,			// p[0] degrees per second
	TEXMOD_STRETCH,			// wave
	TEXMOD_TRANSFORM,		// p[0..5] = m00 m01 m10 m11 t0 t1
	TEXMOD_ENTITY_TRANSLATE	// entity shaderTexCoord * time
};
struct vkTexMod_t
{
	vkTexModType_t type;
	float p[6];
	vkStageWave_t wave;
};
// A stage's `surfaceSprites` parameters (rd-vanilla's surfaceSprite_t):
// sprites (grass, hanging vines, ...) scattered over a surface's triangles
// instead of drawing the stage over the surface itself - see
// VK_BuildWorldSurfaceSprites (tr_world.cpp).
enum vkSurfaceSpriteType_t
{
	SURFSPRITE_TYPE_NONE,
	SURFSPRITE_TYPE_VERTICAL,
	SURFSPRITE_TYPE_ORIENTED,
	SURFSPRITE_TYPE_EFFECT,
	SURFSPRITE_TYPE_FLATTENED
};
struct vkSurfaceSprite_t
{
	vkSurfaceSpriteType_t type = SURFSPRITE_TYPE_NONE;
	float width = 0.0f, height = 0.0f, density = 0.0f;
	float fadeDist = 0.0f, fadeMax = 0.0f, fadeScale = 0.0f;
	float windIdle = 0.0f;
	float variance[2] = { 0.0f, 0.0f };
	float vertSkew = 0.0f;
	// 0 normal, 1 up (ssFaceup), 2 down (ssHangdown), 3 any (ssAnyangle) -
	// rd-vanilla's SURFSPRITE_FACING_*.
	int facing = 0;
};
// A stage's depth test (`depthFunc`).
enum { STAGEDEPTH_LEQUAL, STAGEDEPTH_EQUAL, STAGEDEPTH_DISABLE };

struct vkShaderStage_t
{
	bool detail = false;	// left out with r_detailtextures 0
	vkStageMap_t mapType = STAGEMAP_IMAGE;
	std::vector<std::string> images;	// one, or animMap's frames
	float animFreq = 0.0f;
	bool oneShotAnim = false;	// oneshotanimMap: hold the last frame, don't loop
	bool clamp = false;
	// blendFunc as Vulkan factors (GL names map 1:1); blend false for no
	// blendFunc or `GL_ONE GL_ZERO`, like rd-vanilla.
	bool blend = false;
	VkBlendFactor srcBlend = VK_BLEND_FACTOR_ONE;
	VkBlendFactor dstBlend = VK_BLEND_FACTOR_ZERO;
	int alphaFunc = 0;		// same modes as VK_GetShaderAlphaFunc
	bool depthWrite = false;	// explicit `depthWrite` keyword
	int depthFunc = STAGEDEPTH_LEQUAL;	// `depthFunc equal` / `disable`
	vkStageColorGen_t rgbGen = STAGECOLOR_IDENTITY;
	float rgbConst[3] = { 1.0f, 1.0f, 1.0f };
	vkStageWave_t rgbWave;
	// rd-vanilla scales this rgbGen by tr.identityLight: identityLighting
	// (also what an added or alpha-blended stage without an rgbGen gets),
	// vertex, oneMinusVertex and wave - not identity, exactVertex, const,
	// entity and lightingDiffuse. See vkGlobals_t::overbrightBits.
	bool identityLight = false;
	// `rgbGen lightingDiffuse(Entity)` - entity light-grid lighting on a
	// model; drawn as identity on world geometry (rgbGen above stays
	// IDENTITY for it).
	bool rgbLightingDiffuse = false;
	// `rgbGen lightingDiffuseEntity`: that lighting times the entity's
	// shaderRGBA (outfit tints), with the entity's alpha.
	bool rgbEntityColor = false;
	vkStageColorGen_t alphaGen = STAGECOLOR_IDENTITY;
	bool alphaGenExplicit = false;	// an alphaGen keyword was given
	float alphaConst = 1.0f;
	vkStageWave_t alphaWave;
	bool tcGenEnvironment = false;
	bool tcGenLightmap = false;	// image sampled with the lightmap UVs
	// Every affine tcMod in order (see vkTexMod_t).
	std::vector<vkTexMod_t> texMods;
	// tcMod scale/scroll (scroll speed pre-multiplied by a later scale, like
	// the first-stage table) and turb; other tcMods are ignored.
	float scaleS = 1.0f, scaleT = 1.0f, scrollS = 0.0f, scrollT = 0.0f;
	float turbAmplitude = 0.0f, turbPhase = 0.0f, turbFrequency = 0.0f;
	// surfaceSprites (type NONE for an ordinary stage). A sprite stage is
	// never drawn over the surface itself, only as sprites.
	vkSurfaceSprite_t ss;
	// Stage can't be drawn here (videoMap, surfaceSprites, tcGen vector/
	// lightmap on an image, alphaGen lightingSpecular/dot, ...) - skipped.
	bool unsupported = false;
	// `glow`: drawn again in the dynamic glow pass (r_DynamicGlow).
	bool glow = false;
};
// One shader-level `deformVertexes` (rd-vanilla's deformStage_t), applied
// in script order to the geometry every stage then draws - see
// VK_DeformWorldGroup (tr_world.cpp).
enum vkDeformType_t
{
	DEFORMV_WAVE,			// along the normal: spread, wave
	DEFORMV_BULGE,			// along the normal by texture s: width, height, speed
	DEFORMV_MOVE,			// whole surface: vector * wave
	DEFORMV_NORMAL,			// wiggle normals: wave.amp, wave.freq
	DEFORMV_AUTOSPRITE,		// each quad faces the camera
	DEFORMV_AUTOSPRITE2		// each quad pivots about its long axis
};
struct vkDeform_t
{
	vkDeformType_t type;
	float spread = 0.0f;
	vkStageWave_t wave;
	float bulgeWidth = 0.0f, bulgeHeight = 0.0f, bulgeSpeed = 0.0f;
	float move[3] = { 0.0f, 0.0f, 0.0f };
};
// A shader's deformVertexes list, or nullptr if it has none.
const std::vector<vkDeform_t> *VK_GetShaderDeforms( const char *name );
// Applies a shader's deforms in order to n vertices (tr_world.cpp). viewAxis
// is the view's axes in the vertices' space (for autosprite); indexes (the
// vertices' triangles, may be null) are only needed by autosprite2.
void VK_ApplyVertexDeforms( const std::vector<vkDeform_t> &deforms, WorldVertex *verts, size_t n,
	const uint32_t *indexes, size_t numIndexes, const float viewAxis[3][3], int timeMs );

// Every stage of a shader's script definition, or nullptr if the shader has
// no script (an implicit default shader).
const std::vector<vkShaderStage_t> *VK_GetShaderStages( const char *name );
bool VK_ShaderHasGlow( const char *name );
// Evaluates a shader wave (rd-vanilla's EvalWaveForm, tr_shade_calc.cpp).
float VK_EvalStageWave( const vkStageWave_t &wave, float timeSeconds );
// A 2D (UI) pipeline for a shader stage's blend factors (tr_init.cpp).
VkPipeline VK_GetUiStagePipeline( bool blend, VkBlendFactor src, VkBlendFactor dst );
// Stencil shadow pipelines (cg_shadows 2), tr_init.cpp.
VkPipeline VK_GetShadowVolumePipeline( void );
// The cloak refraction (tr_init.cpp, VK_DrawDistortionFill).
VkPipeline VK_GetStencilMarkPipeline( void );
VkPipeline VK_GetStencilFillPipeline( bool blend, VkBlendFactor src, VkBlendFactor dst );
#define VK_DISTORTION_SHADER_HANDLE 2
// The stencil is shared: shadow volumes count in its low 7 bits (vanilla
// uses all 8 - an object behind more than 127 volume faces is unlikely),
// cloaked surfaces set the top bit. Vanilla marks both as non-zero, so a
// cloak would also refract into stencil shadows, and shadows would darken a
// cloak drawn before their finish pass; kept apart here.
#define VK_STENCIL_SHADOW_BITS 0x7f
#define VK_STENCIL_DISTORTION_BIT 0x80
extern float vk_distortionAlpha, vk_distortionStretch;
extern qboolean vk_distortionPrePost, vk_distortionNegate;
VkPipeline VK_GetShadowFinishPipeline( void );
VkPipeline VK_GetProjectionShadowPipeline( void );
VkPipeline VK_GetDissolvePipeline( bool imagePass );
VkPipeline VK_GetGlowPipeline( int mode );
VkPipelineLayout VK_GetGlowBlurLayout( void );
// The dynamic glow around a scene's glow pass (tr_model.cpp): Begin copies
// the drawn scene and clears the view to black, End copies the glow, blurs
// it and draws the scene back with the blur added. view: the scene's
// rectangle in pixels, top-down.
bool VK_DynamicGlowBegin( const VkRect2D &view, const VkViewport &viewport );
void VK_DynamicGlowEnd( const VkRect2D &view, const VkViewport &viewport );
// The last frame drawn (tr_cmds.cpp's device-local copy) blitted into dst,
// which must be the swapchain's size. False before any frame, or if the
// swapchain format can't be blitted from.
bool VK_CopyLastFrameToImage( image_t *dst );
qboolean RE_InitDissolve( qboolean bForceCircularExtroWipe );
qboolean RE_ProcessDissolve( void );
VkPipeline VK_GetPolyStagePipeline( bool blend, VkBlendFactor src, VkBlendFactor dst, bool polygonOffset = false, int depthFunc = 0 );
// A stage's affine tcMods composed for this frame, as s' = m[0]s + m[1]t +
// m[2], t' = m[3]s + m[4]t + m[5] (rd-vanilla's ComputeTexCoords order).
// entityTexCoord is the entity's shaderTexCoord (tcMod entityTranslate),
// or nullptr for world geometry.
void VK_StageTexMatrix( const vkShaderStage_t &stage, float timeSeconds, const float *entityTexCoord, float m[6] );
// A world pipeline for one shader stage's blend/depth/cull state, created
// on first use and cached (tr_init.cpp). dlight: dlight.vert/frag with
// depth-equal testing instead (the world dlight pass, tr_world.cpp).
// Takes a fog volume's (or the goggles') fog out of a stage's push constants,
// for a surface that gets it in a pass of its own over all its stages
// (rd-vanilla's RB_FogPass); what's left is the goggles' hardware fog. False,
// and nothing changed, for any other fog. VK_FogPassPipeline: that pass's
// pipeline, for world.vert's flag bit 7.
bool VK_TakeVolumeFog( vkWorldPushConstants_t &push );
// How a stage of a surface whose first stage blends meets fog, when its shader
// has no fog pass: rd-vanilla's adjustColorsForFog, 1 its rgb fades, 2 its
// alpha, 3 both, 0 nothing happens. VK_FadeByFog turns a push's fog into that.
int VK_StageFogFade( const vkShaderStage_t &st );
void VK_FadeByFog( vkWorldPushConstants_t &push, int fade );
VkPipeline VK_FogPassPipeline( bool culled, bool polygonOffset, bool alphaTest );
// Opaque walls with several light styles in one pass (world_styles.vert/frag).
VkPipeline VK_GetWorldStylesPipeline( bool culled, bool polygonOffset );
VkPipeline VK_GetWorldStagePipeline( bool blend, VkBlendFactor src, VkBlendFactor dst, bool depthWrite, bool culled,
	bool polygonOffset = false, bool dlight = false, bool alphaTest = true, int depthFunc = 0 );
// The version of one of the fixed world pipelines (vk.worldPipeline and its
// variants) for a draw with this alphaFunc: 0 gets the one whose shader has
// no discard (world.frag's ALPHA_TEST).
VkPipeline VK_WorldPipelineFor( VkPipeline pipeline, int alphaFunc );
// Cinematics (tr_image.cpp): scratch images, videoMap shaders.
image_t *VK_GetScratchImage( int client );
qhandle_t VK_GetScratchHandle( int client );
void VK_UpdateScratchImage( int client, int cols, int rows, const byte *data );
int VK_StartShaderVideo( const char *videoName );
void VK_RunShaderVideo( int handle );
void VK_RunVideoForShaderHandle( qhandle_t hShader );
// First stage's `alphaGen portal <range>` numeric argument, or rd-vanilla's
// own RB_SurfaceFlare default (30) if absent - see this function's own
// comment (tr_shader.cpp) and RE_LoadWorldMap's MST_FLARE handling
// (tr_world.cpp), the only caller.
float VK_GetShaderPortalRange( const char *name );
// First stage's `rgbGen const ( r g b )` colour - see this function's own
// comment (tr_shader.cpp); two real callers now: RE_LoadWorldMap's
// per-vertex colour overwrite for ordinary world surfaces, and
// VK_DrawWorldFlares for flares (both tr_world.cpp).
bool VK_GetShaderRgbGenConst( const char *name, float color[3] );
// First stage's `rgbGen wave sin <base> <amp> <phase> <freq>` (sin only) -
// see this function's own comment (tr_shader.cpp) and VK_DrawWorldFlares
// (tr_world.cpp), the only caller.
bool VK_GetShaderRgbWave( const char *name, float *base, float *amp, float *phase, float *freq );
// Whether a shader's first stage declares any `tcGen` keyword at all - see
// this function's own comment (tr_shader.cpp) and RE_LoadWorldMap's map-
// image-fallback safety gate (tr_world.cpp), the only caller.
bool VK_ShaderHasTcGen( const char *name );
// Whether a shader's first stage declares `tcGen environment` specifically -
// see this function's own comment (tr_shader.cpp) and RE_LoadWorldMap (the
// only caller), which flags matching world surfaces for real per-vertex
// reflection-mapped UV generation (world.vert) instead of ordinary UVs.
bool VK_GetShaderTcGenEnvironment( const char *name );

// tr_weather.cpp
//
// World weather/particle effects (rain, snow, wind-blown fog/dust/sand) -
// a fresh, scoped port of rd-vanilla's real tr_WorldEffects.cpp
// (CParticleCloud/CWindZone/COutside), not a reuse (that file leans on
// Raven's own Ravl/Ratl container library, not part of this checkout - see
// README.md's "Ghoul2 is not reused from rd-vanilla" for the same reasoning
// applied here). Confirmed real motivation: hoth2's blizzard (`fx_snow` +
// `fx_wind` map entities - g_fx.cpp's SP_CreateSnow/SP_CreateWind - send
// "snow"/"fog"/"constantwind"/"gustingwind" through exactly these entry
// points) and vjun1's exterior acid rain (`fx_rain`, spawnflags 8 ->
// "acidrain") - see README.md's own weather section for what's a faithful
// port vs a deliberate simplification (the outside cells are vanilla's, but
// filled as they are asked for and not read from or written to disk;
// wind-zone retargeting drives off real elapsed time rather than an
// assumed-per-frame tick count).
void VK_InitWorldEffects( void );
void VK_ShutdownWorldEffects( void );
// Parses and applies one weather console/script command - see
// tr_weather.cpp's own comment on VK_WorldEffectCommand for the full
// supported command list (mirrors rd-vanilla's R_WorldEffectCommand
// exactly: clear/freeze/zone/wind/constantwind/gustingwind/windzone/
// lightrain/rain/acidrain/heavyrain/snow/spacedust/sand/fog/heavyrainfog/
// light_fog/outsideshake/outsidepain).
void VK_WorldEffectCommand( const char *command );
// A box of the map to keep inside/outside cells for (rd-vanilla's
// COutside::AddWeatherZone); without one the whole world is used. The cells
// are filled as particles come to them - see VK_WCellOutside.
void VK_AddWeatherZone( vec3_t mins, vec3_t maxs );
// The world's bounds; returns whether the map marks its outside instead of its
// inside (tr_world.cpp).
bool VK_GetWeatherWorld( vec3_t mins, vec3_t maxs );
// Called once per rendered scene from RE_RenderScene (tr_world.cpp), same
// call site as rd-vanilla's real RE_RenderWorldEffects (tr_scene.cpp) -
// updates every active particle cloud/wind zone by real elapsed time since
// the last call, then draws whatever's left rendering after that update.
void VK_DrawWeatherEffects( const float *mvp, const refdef_t *fd );
bool VK_GetWindVector( vec3_t windVector, vec3_t atPoint );
bool VK_GetWindGusting( vec3_t atPoint );
bool VK_IsOutside( vec3_t pos );
float VK_IsOutsideCausingPain( vec3_t pos );
float VK_GetChanceOfSaberFizz( void );
bool VK_IsShaking( vec3_t pos );
// Temporarily overrides the world's real global fog colour (tr_world.cpp -
// e.g. a lightning flash tinting fog red) - color[0..2] all zero restores
// the original. Returns false (no-op) if this map has no global fog at
// all, same convention as rd-vanilla's real function.
bool VK_SetTempGlobalFogColor( vec3_t color );

// tr_image.cpp
image_t *VK_FindImage( const char *name, bool allowMipmap = true, bool allowCompress = true );
// Marks an image (and the one it shares its GPU objects with) as used on
// this level.
void VK_TouchImage( image_t *img );
// Destroys an image, its descriptor sets included; the GPU must be done with it.
void VK_DestroyImage( image_t *img );
// While set, VK_FindImage adds every image it returns: what a model uses.
extern std::vector<image_t *> *vk_imageCollector;
// Takes the images this level didn't use out of vk.images; the caller
// destroys them.
std::vector<image_t *> VK_TakeUnusedImages( void );
void VK_TouchWeatherImages( void );
// r_textureMode and r_ext_texture_filter_anisotropic, if changed.
void VK_UpdateTextureSamplers( void );
void VK_WriteImageDescriptorSet( const image_t *img );
void VK_WriteWorldDescriptorSet( VkDescriptorSet set, const image_t *diffuse, const image_t *lightmap, bool diffuseClamp );
void VK_RewriteWorldDescriptorSets( void );
void VK_RewriteModelDescriptorSets( void );
// r_overBrightBits (vkGlobals_t::overbrightBits): the factor on the colours
// rd-vanilla multiplies by tr.identityLight, and that factor as a colour
// (tr.identityLightByte).
static inline float VK_IdentityLight( void ) { return vk.overbrightBits ? 0.5f : 1.0f; }
static inline float VK_IdentityLightColor( void ) { return vk.overbrightBits ? 127.0f / 255.0f : 1.0f; }
// A stage's rgbGen wave as a colour, not clamped (RB_CalcWaveColor).
float VK_EvalStageRgbWave( const vkStageWave_t &wave, float timeSeconds );
// r_gamma: its value within vanilla's limits, and the finished frame drawn
// through it and the overbright bits (outside a render pass; leaves the image as a pass does).
float VK_Gamma( void );
void VK_DrawGamma( float gamma );
// Frees the images and models the level just loaded doesn't use.
void VK_FreeUnusedMedia( void );
int RE_RegisterMedia_GetLevel( void );
// The image sampled at its largest level whether it has mipmaps or not, as
// rd-vanilla's weather does; made at the first call.
VkDescriptorSet VK_GetPlainDescriptorSet( image_t *img, bool nearest );
// A `nomipmaps` shader uses this image (tr_shader.cpp).
bool VK_IsNoMipImage( const char *name );
bool VK_IsNoPicMipImage( const char *name );
// r_intensity: a mipmapped image's colours, made brighter at upload.
extern cvar_t *r_intensity;
bool VK_IsNoCompressImage( const char *name );
// rd-vanilla's tr.defaultImage, a grey square with a white border.
image_t *VK_DefaultImage( void );
image_t *VK_CreateSolidImage( const char *name, byte r, byte g, byte b, byte a );
// opaqueAlpha: sampled with alpha 1 (a view swizzle) - for screen copies,
// as vanilla's GL framebuffer has no alpha channel (sdl_window.cpp asks for
// none) while the swapchain's alpha holds whatever blending left there.
void VK_UploadImage( image_t *img, const byte *pixels, int width, int height, bool mipmap = false, bool opaqueAlpha = false, bool compress = false );
// A rectangle of the frame drawn so far into dst, mid-frame (tr_cmds.cpp).
// The sky portal scene (RDF_SKYBOXPORTAL) after the main scene's solid
// surfaces: the same picture as drawing it first, without shading what ends
// up hidden. It is recorded when cgame asks for it, into a command buffer of
// its own (Begin/End), and put into the frame when the main scene comes to
// its sky (Insert), or before anything else that is drawn over it.
// Both share the depth buffer: the main scene has its front, 0 to
// SCENERY_DEPTH, the scenery the rest. Scaling a float depth by a power of
// two is exact.
static const float SCENERY_DEPTH = 1.0f / 256.0f;
void VK_BeginScenery( void );
void VK_EndScenery( void );
void VK_InsertScenery( const VkViewport *viewport = nullptr, const VkRect2D *scissor = nullptr );
bool VK_SceneFitsScenery( void );
bool VK_SceneModelsHideSky( void );
bool VK_CaptureScreenRegion( int x, int y, int w, int h, image_t *dst, const VkViewport &viewport, const VkRect2D &scissor );
// The same, with the render pass ended already.
bool VK_CopyScreenAndResume( int x, int y, int w, int h, image_t *dst, const VkViewport &viewport, const VkRect2D &scissor );
void VK_ShutdownImages( void );
// hShader == 0 (RE_RegisterShader's failure return) or an out-of-range
// index both fall back to vk.whiteImage rather than a null dereference -
// shared by every draw path that resolves a qhandle_t to an image_t*
// (RE_StretchPic, VK_DrawScenePolys, ...).
image_t *VK_GetImageByHandle( qhandle_t hShader );
qhandle_t RE_RegisterShaderNoMip( const char *name );
qhandle_t RE_RegisterShader( const char *name );

// tr_cmds.cpp
void RE_StretchPic( float x, float y, float w, float h, float s1, float t1, float s2, float t2, qhandle_t hShader );
// Shared 2D quad submission (arbitrary 4 corners, not just axis-aligned) -
// RE_StretchPic's own real implementation, and RE_DrawRotatePic/
// RE_DrawRotatePic2's real callers (tr_init.cpp), both reduce to this.
void VK_DrawQuad( float x0, float y0, float u0, float v0,
	float x1, float y1, float u1, float v1,
	float x2, float y2, float u2, float v2,
	float x3, float y3, float u3, float v3,
	qhandle_t hShader );
void RE_SetColor( const float *rgba );
void RE_BeginFrame( stereoFrame_t stereoFrame );
void RE_EndFrame( int *frontEndMsec, int *backEndMsec );
void RE_GetScreenShot( byte *buffer, int w, int h );
void R_ScreenShot_f( void );
void R_ScreenShotPNG_f( void );
void R_ScreenShotTGA_f( void );
const char *VK_GetWorldBaseName( void ); // "yavin1"; empty without a map
void VK_DestroyReadbackImage( void );
// Real swapchain recreation - see this function's own comment (tr_init.cpp)
// for the exact frozen-rendering bug it fixes and RE_BeginFrame's own
// comment (tr_cmds.cpp) for both call sites.
void VK_RecreateSwapchain( void );
// The extent the swapchain must have now (tr_init.cpp); false while the
// window has no area (minimized).
bool VK_SwapchainTargetExtent( VkExtent2D &out );

// tr_debug.cpp: rd-vanilla's settings for looking at how a scene is drawn.
extern cvar_t *r_showtris, *r_showtriscolor, *r_shownormals, *r_lightmap, *r_fullbright, *r_singleShader, *r_colorMipLevels;
extern cvar_t *r_drawworld, *r_drawentities, *r_drawfog, *r_nocull, *r_nocurves, *r_novis, *r_lockpvs, *r_showcluster;
extern cvar_t *r_showsky, *r_showImages, *r_norefresh, *r_clear, *r_speeds;
extern cvar_t *r_ambientScale, *r_directedScale, *r_debugLight, *r_surfaceSprites;
void VK_RegisterDebugCvars( void );
void VK_ShutdownDebug( void );
bool VK_DebugClearColor( float color[4] );
// What r_speeds prints, counted anew each frame.
struct vkSceneCounters_t
{
	int draws, indexes, surfaces, surfacesCulled, leafs, viewCluster;
	int models, modelsCulled;
	int dlightSurfaces, dlightSurfacesCulled, dlightIndexes;
	int flareAdds, flareTests, flareRenders;
};
extern vkSceneCounters_t vk_pc;
// Draws are noted (for r_showtris, r_shownormals and r_speeds) this frame.
extern bool vk_debugDraws;
enum vkDebugVertex_t { DEBUG_VERTEX_WORLD, DEBUG_VERTEX_POLY, DEBUG_VERTEX_UI };
void VK_DebugBeginFrame( void );
void VK_NoteBuffers( VkBuffer vertexBuffer, VkDeviceSize offset, VkBuffer indexBuffer );
void VK_NoteDraw( vkDebugVertex_t vertexType, const float *mvp, uint32_t first, uint32_t count, int32_t vertexOffset, bool culled );
// The buffers of the draws that follow, and one of those draws (culled:
// without the triangles that face away).
static inline void VK_DebugBuffers( VkBuffer vertexBuffer, VkDeviceSize offset, VkBuffer indexBuffer )
{
	if ( vk_debugDraws ) VK_NoteBuffers( vertexBuffer, offset, indexBuffer );
}
static inline void VK_DebugDraw( vkDebugVertex_t vertexType, const float *mvp, uint32_t first, uint32_t count,
	int32_t vertexOffset = 0, bool culled = false )
{
	if ( vk_debugDraws ) VK_NoteDraw( vertexType, mvp, first, count, vertexOffset, culled );
}
// The noted draws' lines, at the end of a scene (viewport: its) or, for the
// 2D ones, of the frame (null).
void VK_DrawDebugLines( const VkViewport *sceneViewport );
void VK_DrawShowImages( void );
void VK_DrawImageQuad( const image_t *img, float x, float y, float w, float h );
void VK_PerformanceCounters( void );
void VK_ColorMipLevel( int level, std::vector<byte> &pixels );
// The projection's far plane (VK_BuildProjectionMatrix).
#define VK_Z_FAR 65536.0f
