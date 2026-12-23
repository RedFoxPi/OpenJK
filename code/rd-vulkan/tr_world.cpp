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

// Static world geometry - the first slice of 3D rendering in this renderer.
// Loads a .bsp's opaque surfaces, including tessellated curved patches (see
// VK_SubdividePatchToGrid) - diffuse texture * baked lightmap (see
// VK_LoadLightmaps) - and draws them frustum-culled, with a real camera. See
// README.md for exactly what that does and does not cover: no dynamic
// lights, no BSP visibility culling, first-.shader-stage texturing only
// (same scope as the 2D UI path, see tr_shader.cpp).
//
// The BSP lump structs (dheader_t/dshader_t/drawVert_t/dsurface_t) are
// shared, GL-agnostic definitions from qcommon/qfiles.h - unlike Ghoul2
// (see the "Ghoul2 is not reused from rd-vanilla" README section), there's
// no quote-include trap here to avoid, so they're used directly rather than
// redefined. The camera matrix math below, however, IS a fresh
// reimplementation, not a reuse of rd-vanilla/tr_main.cpp's R_RotateForViewer/
// R_SetupProjection: Vulkan's clip-space convention differs from GL's (see
// VK_BuildProjectionMatrix), so reusing that code would need reworking
// regardless of the include problem. The actual numeric formulas and matrix
// index convention are copied from that file, since they're well-understood
// and proven; only the parts that must differ for Vulkan do.

#include "../server/exe_headers.h"

#include "tr_local.h"
#include <array>
#include <algorithm>
#include <map>
#include <tuple>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

struct WorldSurfaceBatch
{
	// Combines a surface's diffuse image and its lightmap image (see
	// VK_BuildWorldDescriptorSet) - one set per batch, not per texture,
	// since Vulkan descriptor sets are fixed-shape (both bindings must be
	// filled at once) and a diffuse image can pair with different lightmaps
	// on different surfaces.
	VkDescriptorSet descriptorSet;
	uint32_t firstIndex;
	uint32_t indexCount;
	// World-space AABB, used for view-frustum culling in RE_RenderScene
	// (see VK_AABBOutsideFrustum). Unused/left zeroed for sky faces - the
	// sky is always camera-centered and drawn unconditionally, see
	// RE_RenderScene.
	float mins[3];
	float maxs[3];
	// True if this surface's dsurface_t.lightmapNum was < 0 (LIGHTMAP_BY_
	// VERTEX/no lightmap at all - see s_whiteLightmap's comment) - hoth2's
	// snow/terrain shaders are the confirmed real case (shaders/hoth.shader:
	// `q3map_nolightmap` + `rgbGen vertex`, dsurface_t.lightmapNum == -3 in
	// the actual BSP). RE_RenderScene needs this per-batch, not just at load
	// time, to pick the right overbright factor (world.frag's comment):
	// real baked lightmaps are compensated for Quake3's overbright-bits
	// doubling and need camPos.w=2.0, but a surface bound to s_whiteLightmap
	// has no such compensation baked in anywhere - multiplying by 2.0 on top
	// of that white "no-op" lightmap doubled the raw diffuse texture instead
	// of leaving it alone, blowing every vertex-lit surface out to solid
	// white and erasing its own texture detail. A real, confirmed bug (a
	// user directly compared hoth2's terrain against rd-vanilla's textured,
	// non-blown-out version of the same ground). Real per-vertex `rgbGen
	// vertex` colour (drawVert_t::color) is applied now too, for these same
	// vertex-lit surfaces specifically - see "Real per-vertex colour for
	// vertex-lit surfaces" in README.md and WorldVertex::color's own
	// comment (tr_local.h).
	bool vertexLit;
	// This surface's own dsurface_t.fogNum (see VK_LoadWorldFog), or -1 for
	// "not in any fog volume" - an index into s_worldFogs, not a bool/single
	// shared flag, since a map can carry more than one fog (a global one
	// plus any number of local per-brush ones, e.g. vjun1's ship-interior
	// `fog_black`) and different surfaces can each be in a different one,
	// or none at all. Matches rd-vanilla's own per-surface fogIndex exactly
	// - see VK_LoadWorldFog's comment for why trusting the BSP compiler's
	// own assignment here (rather than re-deriving "which fog volume is
	// this surface in" at runtime) is both simpler and more correct than
	// this renderer's previous behaviour of blanket-applying one global fog
	// to literally every surface regardless of what it was actually
	// compiled to be in.
	int fogIndex;
	// This surface's shader's first-stage `tcMod scroll` speed (UV units per
	// second), or 0,0 for the common no-scroll case - see
	// VK_GetShaderTcModScroll's comment (tr_shader.cpp) for the real test
	// case (vjun1's `textures/impdetention/deathcon1a` containment field,
	// 51 surfaces) that motivated this. RE_RenderScene multiplies this by
	// the current simulated time to get the actual per-frame UV offset -
	// storing the raw speed here, not a precomputed offset, is what lets
	// batches sharing the same speed still share one push-constant update
	// per frame (same pattern as vertexLit/fogIndex above).
	float scrollS, scrollT;
	// This surface's shader's first-stage blend mode (VK_GetShaderBlendMode,
	// tr_shader.cpp) - determines which of vk.worldPipeline/
	// worldPipelineAlpha/worldPipelineAdditive draws this batch (see
	// RE_RenderScene). Confirmed against real map data, not assumed: many
	// real, currently-visible surfaces across all four test maps declare a
	// non-opaque first stage (hoth2's `textures/flares/solid_blue`, 283
	// surfaces; yavin1's `textures/yavin/tree1` foliage, 24 surfaces; and
	// others) but were previously drawn through the single opaque pipeline
	// regardless, since this field didn't exist to tell RE_RenderScene
	// otherwise. s_worldSurfaces is sorted by this field after loading
	// (opaque batches first, so translucent ones draw depth-tested against
	// them) - see RE_LoadWorldMap's own sort call.
	vkBlendMode_t blendMode;
	// This surface's shader's first-stage `tcMod scale` multiplier, or
	// 1.0,1.0 (a true no-op) for the common no-scale case - see
	// VK_GetShaderTcModScroll's comment (tr_shader.cpp) for the real test
	// cases that motivated this and how it composes with scrollS/scrollT
	// above when a shader declares both. Deliberately the LAST field, with
	// default member initializers (not 0.0f) rather than inserted earlier
	// alongside scrollS/scrollT: every existing WorldSurfaceBatch
	// constructor call is positional aggregate init (sky faces, real BSP
	// surfaces) supplying exactly the old field count, so appending new
	// fields at the end - not in the middle - is what lets those call
	// sites keep compiling unchanged while correctly picking up the
	// default. 1.0f (not scrollS/scrollT's own correct-by-coincidence
	// 0.0f zero-init default) is required here specifically: 0.0f would
	// multiply every UV to (0,0), not leave it alone.
	float scaleS = 1.0f, scaleT = 1.0f;
	// This surface's shader's first-stage `tcGen environment` (real per-
	// vertex reflection-mapped UV generation, VK_GetShaderTcGenEnvironment,
	// tr_shader.cpp) - false (ordinary UVs) for the common case. Confirmed
	// real, substantial usage: 22 hoth2 surfaces (shiny metal walls, blast
	// panels, doors, the exit beam) and 6 vjun1 surfaces (security glass,
	// env_glass, the imperial square trim). When true, world.vert ignores
	// inUV/pc.uvScale entirely for this batch's vertices and instead
	// computes UVs from the vertex normal and camera position each frame
	// (RB_CalcEnvironmentTexCoords, rd-vanilla's tr_shade_calc.cpp) - see
	// WorldVertex::normal's own comment for where the normal comes from.
	// Deliberately appended last, same positional-aggregate-init reason as
	// scaleS/scaleT above.
	bool envMap = false;
	// This surface's shader's first-stage `alphaFunc` mode
	// (VK_GetShaderAlphaFunc, tr_shader.cpp) - 0 (no test, the common case)
	// for most surfaces. Confirmed real, substantial usage: 7 real yavin1
	// surfaces with NO `blendFunc` at all (grass/vines/tree foliage -
	// previously drawn fully opaque, solid rectangular sprites instead of
	// alpha-tested cutout shapes) plus several hoth2/vjun1 grate shaders.
	// See world.frag's real discard logic. Deliberately appended last, same
	// positional-aggregate-init reason as scaleS/scaleT/envMap above.
	int alphaFunc = 0;
	// This surface's shader's first-stage `tcMod turb` amplitude/phase/
	// frequency (VK_GetShaderTcModTurb, tr_shader.cpp) - amplitude 0.0 (a
	// true no-op, see vkWorldPushConstants_t's own comment) for the common
	// no-turb case. Confirmed real usage: vjun1's electric containment
	// field (`textures/impdetention/deathcon1a`/`deathcon1`, already real
	// for scroll/scale - this closes the remaining per-vertex wobble) and
	// a real water surface, plus yavin1's `cloudlayer_yavin`. Deliberately
	// appended last, same positional-aggregate-init reason as scaleS/
	// scaleT/envMap/alphaFunc above.
	float turbAmplitude = 0.0f, turbPhase = 0.0f, turbFrequency = 0.0f;
	// This surface's shader's first-stage real `depthWrite` override
	// (VK_GetShaderDepthWrite, tr_shader.cpp) - false (the default
	// depth-write-off-while-blended behaviour, see vk.worldPipelineAlpha's
	// own comment) for the common case. Confirmed real, if narrow, usage -
	// see s_shaderDepthWrite's own comment (tr_shader.cpp) for the exact
	// shaders and how each was confirmed. Only ever true for a BLEND_ALPHA
	// batch on this checkout's test maps (see
	// vk.worldPipelineAlphaDepthWrite's own comment for why there's no
	// additive equivalent) - RE_RenderScene's pipeline selection reflects
	// that. Deliberately appended last, same positional-aggregate-init
	// reason as scaleS/scaleT/envMap/alphaFunc/turb above.
	bool depthWrite = false;
	// This surface's shader draws both faces (shader-level `cull none`/
	// `twosided`/`disable`, VK_GetShaderTwoSided) - false, the common case,
	// means front-sided like rd-vanilla's default, drawn with the culled
	// pipelines (vk.worldPipelineCulled and friends).
	bool twoSided = false;

	// --- Multi-stage shader passes (README.md's "Multi-stage shaders for
	// world geometry"). A surface whose shader has a script definition is
	// drawn as one batch per stage, in order; the fields above then hold
	// that stage's own tcMod/tcGen/alphaFunc, while blendMode/depthWrite/
	// twoSided hold the *shader's* sort keys (from its first stage) so every
	// pass of one surface sorts together.
	// Non-null: draw with exactly this pipeline (VK_GetWorldStagePipeline,
	// the stage's own blendFunc/depth write/cull) instead of picking one
	// from blendMode.
	VkPipeline pipeline = VK_NULL_HANDLE;
	// The stage this pass draws (tcMods, tcGen lightmap, specular alpha) -
	// points into tr_shader.cpp's stage table, which never changes after
	// the scripts load. nullptr for a single-pass batch.
	const vkShaderStage_t *stage = nullptr;
	// Sort keys keeping a surface's passes together and in stage order -
	// groupId is the BSP surface index (unique per surface).
	int groupId = 0;
	// A patch's draw-time LOD (s_patchLods), -1 for other surfaces.
	int patchLod = -1;
	int stageIndex = 0;
	// world.vert's stage colour bits (see the shader): bit 0 rgb from
	// stageColor, bit 1 alpha from stageColor. 0 = vertex colour and alpha.
	uint32_t stageFlags = 0;
	float stageColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	// rgbGen/alphaGen wave, evaluated per frame into stageColor's rgb/a.
	bool rgbWave = false, alphaWave = false;
	vkStageWave_t rgbWaveParams, alphaWaveParams;
	// Colour this pass fogs toward: 0 the fog's own, 1 black, 2 white -
	// rd-vanilla's per-stage mGLFogColorOverride for its default hardware
	// fog (r_drawfog 2), see VK_StageFogOverride.
	int fogOverride = 0;
	// Index into s_deformGroups when this surface's vertices are deformed
	// each frame (drawn from s_deformVertexBuffer), else -1.
	int deformGroup = -1;
	// A light style's lightmap stage (VK_AddLightStylePasses): its style,
	// whose current colour it is drawn in, and which of the surface's
	// lightmaps it is (1-3; its vertices are that many s_styleLayerSize
	// further on). -1 and 0 for everything else.
	int lightStyle = -1;
	int styleLayer = 0;
	// Several light styles summed in one pass (VK_SumsLightStyles): the
	// lightmaps of the further styles, and those styles (-1: none).
	VkDescriptorSet styleSet = VK_NULL_HANDLE;
	int sumStyles[MAXLIGHTMAPS - 1] = { -1, -1, -1 };
	// LUMP_MODELS index of the surface's inline model; 0 = the world.
	// Inline model batches aren't drawn by the world pass but per entity
	// (VK_DrawBrushEntities), in the entity's frame.
	int bmodel = 0;
	// Surfaces whose batches all draw with identical state share a state
	// group, laid out contiguously in the index buffer so their draws merge
	// (RE_LoadWorldMap, drawBatch in RE_RenderScene).
	int stateGroup = 0;
	// The shader has `surfaceparm forcesight`: drawn only while the view
	// has force sight on (rd-vanilla's R_AddDrawSurf check), e.g. t3_rift's
	// glowing wall symbols.
	bool forceSight = false;
	// A fog volume's own surface (a `fogparms` shader, no stages): drawn
	// only as its fog, and only while the eye is inside that fog - vanilla's
	// fog-only surfaces (RB_FogPass with FP_LE). What lies behind it is
	// fogged through it.
	bool fogOnly = false;
	// The stage's colour is halved for the overbright bits
	// (vkShaderStage_t::identityLight; waves are when evaluated).
	bool identityLight = false;
	image_t *lightmap = nullptr;	// its lightmap, if this draws one (r_lightmap)
	bool curve = false;	// r_nocurves
	// A surface whose later stages multiply (VK_MultipliesOnto) can't be
	// fogged stage by stage in a fog volume: its stages (foggedLast) leave
	// that out, and a last batch (fogPass) draws it over them.
	bool foggedLast = false, fogPass = false;
	int fogFade = -1;	// VK_StageFogFade, -1 for a surface that is fogged
	// This pass blends with what is behind its surface, not only with an
	// opaque earlier pass of its own: the sky must be drawn before it
	// (VK_FindBackdropBatches).
	bool needsBackdrop = false;
	// Its depth can go down before anything is shaded (the depth pre-pass):
	// the first pass of a solid surface without alpha test, deform or
	// polygon offset.
	bool depthPrepass = false;
	// animMap frames (descriptorSet is frame 0); empty for a single image.
	std::vector<VkDescriptorSet> animFrames;
	float animFreq = 0.0f;
};

static std::vector<WorldSurfaceBatch> s_worldSurfaces;
// What one PVS cluster (and set of closed doors) sees: its surfaces, and
// their batches (not the inline models') in s_worldSurfaces' order with
// their bounds - the draw loop walks these instead of every batch of the
// map. A few are kept, because a map with a sky portal draws two scenes from
// different clusters every frame.
struct VisibleBatch
{
	float mins[3], maxs[3];
	uint32_t index;
	bool depthPrepass;
};
struct PvsView
{
	int cluster = -2;	// -2: not computed
	byte areamask[MAX_MAP_AREA_BYTES] = {};
	std::vector<char> surfaces;	// per BSP surface; empty: no visibility data
	std::vector<VisibleBatch> batches;
	bool batchesDirty = true;
	int leafs = 0;	// for r_speeds
};
static const int NUM_PVS_VIEWS = 4;
static PvsView s_pvsViews[NUM_PVS_VIEWS];
static int s_pvsView = 0;	// the scene's
static int s_pvsNextView = 0;	// replaced next

static void VK_ResetPvsViews( int numSurfaces )
{
	for ( PvsView &view : s_pvsViews )
	{
		view = PvsView();
		view.surfaces.assign( numSurfaces, 1 );
	}
	s_pvsView = s_pvsNextView = 0;
}

// One per LUMP_MODELS entry ([0] = the world, left empty): its bounds in
// its own (compile-time) coordinates and its batches, as indices into the
// sorted s_worldSurfaces.
// One planar face of an inline model, for RE_GetBModelVerts: its first
// four points and its plane normal, as rd-vanilla's srfSurfaceFace_t has
// them (ParseFace: the drawVerts in order, the normal from lightmapVecs[2]).
struct BrushFace
{
	float points[4][3];
	float normal[3];
};
struct BrushSubmodel
{
	float mins[3], maxs[3];
	std::vector<uint32_t> batches;
	std::vector<BrushFace> faces;	// planar faces with 4+ points, in surface order
};
static std::vector<BrushSubmodel> s_brushModels;
// The last scene's view direction (rd-vanilla's tr.refdef.viewaxis[0]),
// which RE_GetBModelVerts picks the face against.
static float s_lastViewForward[3] = { 1.0f, 0.0f, 0.0f };

// Opaque surfaces that dynamic lights can light (RE_RenderScene's drawDlights):
// rd-vanilla projects dlights onto surfaces whose shader sorts opaque and
// isn't SURF_NODLIGHT / SURF_SKY (RB_StageIteratorGeneric). One per BSP
// surface, built at load once the index buffer is in its final order.
struct WorldDlightSurface
{
	uint32_t firstIndex, indexCount;
	float mins[3], maxs[3];
	// Blend ONE,ONE with the surface's texture (vanilla's "dStage": the
	// first opaque image stage without tcMods/tcGen), or DST_COLOR,ONE with
	// white when it has none; depth-equal, culled like the surface.
	VkPipeline pipeline;
	VkDescriptorSet descriptorSet;	// texture (or white) + gfx/2d/dlight
	bool textured;
	bool forceSight;
	int deformGroup;
	int patchLod;	// WorldSurfaceBatch::patchLod
	int fogIndex;	// WorldSurfaceBatch::fogIndex
};
static std::vector<WorldDlightSurface> s_dlightSurfaces;
// s_dlightSurfaces indexes per inline model (0 = the world itself).
static std::vector<std::vector<uint32_t>> s_dlightSurfacesByModel;

// See VK_BuildPatchLodLevels.
struct PatchLodLevel
{
	bool full;	// every row and column: the batch's own index range
	uint32_t firstIndex, indexCount;
};
struct PatchLod
{
	float origin[3];	// vanilla's lodOrigin/lodRadius: the grid's bounds
	float radius;
	std::vector<float> thresholds;		// distinct errors > 0, ascending
	std::vector<PatchLodLevel> levels;	// thresholds.size() + 1
	// For building the levels.
	uint32_t vertBase;
	int width, height;
	std::vector<float> widthLodError, heightLodError;
};
static std::vector<PatchLod> s_patchLods;
static image_t *s_dlightImage = nullptr;

// The last scene's refdef flags, for RE_GetLighting's light-amp goggles
// case (rd-vanilla reads tr.refdef there, i.e. the last scene rendered).
static int s_lastSceneRdflags = 0;

// `videoMap` cinematics started for this map's surfaces (video name ->
// cinematic handle), advanced every frame before the world draws and
// stopped when the map unloads (VK_ShutdownWorld).
static std::unordered_map<std::string, int> s_worldVideos;

// Surfaces whose shader has `deformVertexes` (water waves, cobwebs, chains,
// autosprite quads): their vertices are rebuilt every frame into
// s_deformVertexBuffer and their batches drawn from there - rd-vanilla also
// deforms on the CPU (RB_DeformTessGeometry). See VK_DeformWorldGroup.
struct WorldDeformGroup
{
	const std::vector<vkDeform_t> *deforms;
	uint32_t firstVertex;				// the surface's range in the world vertex buffer
	std::vector<WorldVertex> base;		// its undeformed vertices
	std::vector<uint32_t> indexes;		// its triangles, relative to firstVertex
	uint32_t bufferBase;				// where its deformed copy goes in s_deformVertexBuffer
	float mins[3], maxs[3];				// enlarged by the largest displacement
	int bmodel = 0;						// inline model (its bounds are in model space)
	bool styled = false;				// not deformed but relit, see s_styledVertices
};
static std::vector<WorldDeformGroup> s_deformGroups;

// Light style colours (RE_SetLightStyle, which cgame calls for every style
// every frame - CG_RunLightStyles), for the light grid, light style
// stages and vertex colours.
// rd-vanilla's styleColors (tr_shade.cpp).
static byte s_styleColors[MAX_LIGHT_STYLES][4];

// Vertex-lit surfaces with several light styles: their colours are the sum of
// a baked colour per style times the style's current colour, as vanilla's
// ComputeFinalVertexColor makes them every frame. One WorldDeformGroup holds
// the vertices of all of them; they are only rewritten when a style changed.
struct StyledVertex
{
	byte color[MAXLIGHTMAPS][4];
	byte styles[MAXLIGHTMAPS];
};
static std::vector<StyledVertex> s_styledVertices;
// The style colours each frame's copy was last made with.
static byte s_styledWith[VK_FRAMES_IN_FLIGHT][MAX_LIGHT_STYLES][4];
static bool s_styledValid[VK_FRAMES_IN_FLIGHT];
// Vertices from one lightmap's copy of the multi-style lightmapped surfaces
// to the next one's in the world vertex buffer (VK_PlaceStyledSurfaces).
static uint32_t s_styleLayerSize = 0;
// Stages for shaders without a script, where light styles need them.
static std::unordered_map<std::string, std::vector<vkShaderStage_t>> s_implicitStages;
// One copy per frame in flight (VK_SelectFrameDeformBuffer); the plain
// variables name the current frame's.
static VkBuffer s_deformVertexBuffers[VK_FRAMES_IN_FLIGHT];
static VkDeviceMemory s_deformVertexBufferMemories[VK_FRAMES_IN_FLIGHT];
static WorldVertex *s_deformVertexBufferMappeds[VK_FRAMES_IN_FLIGHT];
static VkBuffer s_deformVertexBuffer = VK_NULL_HANDLE;
static VkDeviceMemory s_deformVertexBufferMemory = VK_NULL_HANDLE;
static WorldVertex *s_deformVertexBufferMapped = nullptr;

void VK_SelectFrameDeformBuffer( int frame )
{
	s_deformVertexBuffer = s_deformVertexBuffers[frame];
	s_deformVertexBufferMemory = s_deformVertexBufferMemories[frame];
	s_deformVertexBufferMapped = s_deformVertexBufferMappeds[frame];
}
extern void VK_CreateBuffer( VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
	VkBuffer *buffer, VkDeviceMemory *memory );

// Surface sprite placements (see VK_BuildWorldSurfaceSprites).
struct WorldSprite
{
	float pos[3];
	float width, height;	// width negative = mirrored (vanilla's flip)
	float light;			// vertex colour blue channel, 0..1
	float fadeRand;			// per-sprite fade threshold randomness
	float skew[2];
	uint8_t rightIndex;		// which of the 4 view-right variants
	uint16_t v[3];			// group-local triangle vertices
	float w[3];				// barycentric weights
};

struct WorldSpriteGroup
{
	const vkShaderStage_t *stage;
	VkDescriptorSet descriptorSet;
	VkPipeline pipeline;
	int fogIndex;
	float mins[3], maxs[3];
	std::vector<float> vertPos;		// 3 floats per group-local vertex
	std::vector<WorldSprite> sprites;
};
static std::vector<WorldSpriteGroup> s_spriteGroups;
// Descriptor sets for stage passes, shared by every pass using the same
// (image, lightmap, clamp) - most surfaces of a map share a handful of
// combinations, and one set per pass would multiply vk.worldDescriptorPool
// usage by each shader's stage count. Cleared with the pool
// (VK_ShutdownWorld).
static std::map<std::tuple<image_t *, image_t *, bool>, VkDescriptorSet> s_stageDescriptorSets;
// The same for WorldSurfaceBatch::styleSet, by its lightmaps.
static std::map<std::array<image_t *, MAXLIGHTMAPS - 1>, VkDescriptorSet> s_styleDescriptorSets;

static VkBuffer s_worldVertexBuffer = VK_NULL_HANDLE;
static VkDeviceMemory s_worldVertexBufferMemory = VK_NULL_HANDLE;
static VkBuffer s_worldIndexBuffer = VK_NULL_HANDLE;
static VkDeviceMemory s_worldIndexBufferMemory = VK_NULL_HANDLE;
static bool s_worldLoaded = false;
static void VK_ClearVis( void );
// A frame's sky portal: cgame first renders the scene of a map's
// misc_skyportal camera (RDF_SKYBOXPORTAL - the mapper's distant scenery),
// then the real scene. As rd-vanilla (tr_scene.cpp, tr_shade.cpp,
// tr_sky.cpp): once a map has rendered one, every later real scene draws
// no sky at all, so the portal scene shows wherever the real one has sky;
// the portal scene itself draws its own sky and no weather. Reset on map
// load, like vanilla's skyboxportal.
static bool s_skyboxPortal = false;

// Lightmaps (see VK_LoadLightmaps) - owned separately from the regular
// named-image cache in tr_image.cpp since they're anonymous (indexed by
// position in the BSP's LUMP_LIGHTMAPS, not by name) and per-map, not
// per-name-cached across map loads.
static std::vector<image_t *> s_lightmapImages;
// Bound for any surface with no lightmap of its own (dsurface_t.lightmapNum
// < 0 - vertex-lit or fullbright surfaces) so the shader's diffuse*lightmap
// multiply is a no-op rather than requiring a separate unlit code path.
static image_t *s_whiteLightmap = nullptr;
// The flat-colour sky face for a sky shader without real faces; owned by
// the world like the lightmaps (VK_CreateSolidImage doesn't register it).
static image_t *s_skyFallbackImage = nullptr;

// Skybox (see VK_LoadSky) - 6 faces, reuses WorldSurfaceBatch's shape (one
// combined descriptor set + index range per face) even though it's not a
// BSP surface, since the draw call shape (bind descriptor set, draw indexed)
// is identical.
static std::vector<WorldSurfaceBatch> s_skyFaces;
static VkBuffer s_skyVertexBuffer = VK_NULL_HANDLE;
static VkDeviceMemory s_skyVertexBufferMemory = VK_NULL_HANDLE;
static VkBuffer s_skyIndexBuffer = VK_NULL_HANDLE;
static VkDeviceMemory s_skyIndexBufferMemory = VK_NULL_HANDLE;
static bool s_skyLoaded = false;
static int s_numSkies = 0;	// s_skyFaces has six per sky shader of the map
// The skies without a box whose colour is the global fog's, which the frame
// is cleared to: s_skyClearColor, as long as that is vk.clearColor.
static std::vector<bool> s_skyIsClearColor;
static float s_skyClearColor[3];
// The map's sky surfaces (SURF_SKY): the sky shows through these only, see
// VK_ProjectSky.
static const int SKY_SUBDIVISIONS = 8;	// vanilla's, per box side
static const int HALF_SKY_SUBDIVISIONS = SKY_SUBDIVISIONS / 2;
static const uint32_t SKY_FACE_INDEXES = SKY_SUBDIVISIONS * SKY_SUBDIVISIONS * 6;
struct SkySurface
{
	int surface;	// BSP surface index, for the PVS
	int sky;	// its sky shader's box: index * 6 into s_skyFaces
	bool planar;	// culled by its plane like vanilla's faces
	vec3_t normal;
	float dist;
	vec3_t mins, maxs;
	std::vector<float> triangles;	// 9 floats each
};
static std::vector<SkySurface> s_skySurfaces;

// World fog (see VK_LoadWorldFog) - one entry per BSP LUMP_FOGS record,
// indexed directly by dsurface_t.fogNum (WorldSurfaceBatch::fogIndex),
// covering both the map's single global fog (a brushNum == -1 entry,
// rd-vanilla's own R_LoadFogs/worldData.globalFog convention - see
// tr_bsp.cpp) and any number of per-brush local fog volumes. opaqueDist of
// 0 means this entry's shader had no real `fogparms` (or wasn't found) -
// treated as "no fog" for any surface that references it, same as an
// unassigned (-1) fogIndex.
struct WorldFogEntry
{
	float color[3];
	float opaqueDist;
	// rd-vanilla's fog_t bounds: the fog brush's axial planes, the whole
	// world for the global fog. For the entity and view fog choices.
	float bounds[2][3];
};
static std::vector<WorldFogEntry> s_worldFogs;
// rd-vanilla's tr.refdef.fogIndex (R_SetViewFogIndex) for the scene being
// drawn, as a BSP fog index: the fog volume the eye is in, else -1.
static int s_viewFogIndex = -1;
// The light amplification goggles (cgame's zoomMode 3): RE_LAGoggles before
// the scene, cleared by RE_ClearScene, as rd-vanilla's tr.refdef.doLAGoggles.
// While on, every world surface and entity is in one fog of its own (vanilla
// puts all draw surfaces in the extra fog slot after the map's fogs, a
// non-surface fog with the eye inside: the fog volume curve) and lightmaps
// are white (RB_SetMaterialBasedProperties' fullbright lightmap bundles).
static bool s_laGoggles = false;
static WorldFogEntry s_laGogglesFog = {};
static int s_lastSceneTime = 0;	// refdef time (ms) of the last scene
// Index into s_worldFogs for this map's single global fog, or -1 if it has
// none - kept separately since VK_HasWorldFog/GetWorldFogColor/
// SetWorldFogColor (tr_weather.cpp's fog-colour-override API) and "ranged
// fog" (VK_SetRangedFog below) both only ever apply to the map's own single
// global fog specifically, never a local one, matching rd-vanilla's real
// tr.world->globalFog-scoped behaviour exactly.
static int s_globalFogIndex = -1;

// Static flares (MST_FLARE surfaces - light-source glow sprites like
// hoth2's landing-beacon lights or vjun1's console/warning lights, not a
// dynamic light system) - see RE_LoadWorldMap's MST_FLARE branch for how
// this is populated from real BSP dsurface_t data (origin/normal - the
// third field ParseFlare reads, a precomputed colour tint, is deliberately
// not carried here; see the parsing site's own comment for why) and
// VK_DrawWorldFlares for how it's drawn every frame. image is never null in
// a stored entry - VK_FindImage failing is a reason not to store one, not
// something the draw loop needs to re-check.
struct WorldFlare
{
	float origin[3];
	float normal[3];
	image_t *image;
	float radius;
	const vkShaderStage_t *stage;	// blend, colour and depth test; null: no script
	int fogIndex;	// dsurface_t.fogNum
	bool fogFades;	// additive: fades out with the fog (adjustColorsForFog)
};
static std::vector<WorldFlare> s_worldFlares;

// Vanilla draws a flare whole or not at all (RB_TestZFlare): it reads back
// the depth at the light's place in the picture, and the light may be up to 24
// units behind it. Here that is an occlusion query over one pixel, whose
// answer is there when the frame slot comes round again, two frames later.
// Each scene of a frame (sky portal, main view) has its own answers.
static const int FLARE_SCENES = 4;
static const uint32_t FLARE_QUERIES = 1024;	// per frame
struct FlareSeen
{
	uint64_t serial = 0;	// vk.frameSerial of the frame asked
	bool visible = false;
};
struct FlareQueryFrame
{
	VkQueryPool pool = VK_NULL_HANDLE;
	uint64_t serial = 0;
	std::vector<std::pair<int, uint32_t>> asked;	// scene, flare
};
static std::vector<FlareSeen> s_flareSeen[FLARE_SCENES];
static FlareQueryFrame s_flareQueries[VK_FRAMES_IN_FLIGHT];
static int s_flareScene = 0;
static uint32_t s_flareCursor = 0;	// into the frame's flare vertices

// "Ranged fog" - a sniper-scope-style widening of the global fog's near/far
// transition distance, ported from rd-vanilla's real RE_SetRangedFog
// (tr_init.cpp) and the fStart/fEnd computation inside
// RB_IterateStagesGeneric (tr_shade.cpp) that consumes it. Real Quake3 fogs
// with an EXP2 (exponential-squared) curve by default and only switches to
// this LINEAR fStart/fEnd model while ranged fog is active - this renderer
// already uses a simplified linear ramp unconditionally (see world.vert's
// own comment), so "ranged fog" here just means shifting that ramp's start
// point away from 0 rather than switching curve shape. Two ways this gets
// set, both ported faithfully: a worldspawn `linFogStart` key (parsed once
// at map load, VK_LoadWorldspawnFogKeys - stored negated, matching
// rd-vanilla's own sign convention for "this specific value is a mapper
// override" vs. a positive value from the API call below) and
// VK_SetRangedFog itself (a real caller: cgame's zoom/scope code via
// RE_SetRangedFog, tr_init.cpp). Confirmed by direct BSP entity-string
// parsing that none of this renderer's four test maps declare a
// `linFogStart` key, and none of the static spawn-point screenshots this
// renderer is verified against would exercise a live call to
// VK_SetRangedFog either - implemented by reading rd-vanilla's real source
// faithfully, but genuinely unverified against real map/gameplay data. See
// README.md.
static float s_rangedFog = 0.0f;
static float s_oldRangedFog = 0.0f; // exact port of rd-vanilla's g_oldRangedFog save/restore quirk
// rd-vanilla's own real default (tr_bsp.cpp) before any worldspawn
// `distanceCull` key is read - used here only by the ranged-fog formula
// above, NOT to also change this renderer's own fixed projection zFar or
// view-frustum culling distance the way rd-vanilla's real tr.distanceCull
// does elsewhere (VK_BuildProjectionMatrix's zFar is a separate, already-
// documented constant - see that function's own comment) - a narrower
// scope than the real field, deliberately: this pass only implements
// distanceCull's effect on ranged fog, not the (much larger, unrelated)
// change to expand it into this renderer's culling/projection code too.
static float s_distanceCull = 12000.0f;
// The map's distanceCull, for the vanilla Ghoul2 core's far-plane cull
// (G2Core_SetView).
float VK_GetDistanceCull( void ) { return s_distanceCull; }

// BSP light grid (LUMP_LIGHTGRID + LUMP_LIGHTARRAY), the per-cell ambient/
// directed light that real rd-vanilla lights every RT_MODEL entity with
// (R_SetupEntityLightingGrid, tr_light.cpp) - see VK_SetupEntityLighting
// below. Same layout as rd-vanilla's mgrid_t (tr_local.h): all bytes, so the
// lump is read as-is. lightGridSize comes from worldspawn "gridsize"
// (default 64 64 128, like R_LoadEntities); origin/bounds are derived from
// the world model's bounds exactly like R_LoadLightGrid.
struct VkLightGridCell
{
	byte ambientLight[MAXLIGHTMAPS][3];
	byte directLight[MAXLIGHTMAPS][3];
	byte styles[MAXLIGHTMAPS];
	byte latLong[2];
};
static_assert( sizeof( VkLightGridCell ) == 30, "must match rd-vanilla's mgrid_t / the BSP lump" );
static std::vector<VkLightGridCell> s_lightGridData;
static std::vector<unsigned short> s_lightGridArray;
static float s_lightGridSize[3] = { 64.0f, 64.0f, 128.0f };
static float s_lightGridOrigin[3];
static int s_lightGridBounds[3];

void VK_ShutdownWorld( void )
{
	// Frames overlap (no per-frame queue idle): the last submitted frame may
	// still be reading everything destroyed below.
	if ( vk.device )
	{
		vkDeviceWaitIdle( vk.device );
	}
	if ( s_worldVertexBuffer ) { vkDestroyBuffer( vk.device, s_worldVertexBuffer, nullptr ); s_worldVertexBuffer = VK_NULL_HANDLE; }
	if ( s_worldVertexBufferMemory ) { vkFreeMemory( vk.device, s_worldVertexBufferMemory, nullptr ); s_worldVertexBufferMemory = VK_NULL_HANDLE; }
	if ( s_worldIndexBuffer ) { vkDestroyBuffer( vk.device, s_worldIndexBuffer, nullptr ); s_worldIndexBuffer = VK_NULL_HANDLE; }
	if ( s_worldIndexBufferMemory ) { vkFreeMemory( vk.device, s_worldIndexBufferMemory, nullptr ); s_worldIndexBufferMemory = VK_NULL_HANDLE; }
	for ( image_t *img : s_lightmapImages ) VK_DestroyImage( img );
	s_lightmapImages.clear();
	VK_DestroyImage( s_whiteLightmap );
	s_whiteLightmap = nullptr;
	VK_DestroyImage( s_skyFallbackImage );
	s_skyFallbackImage = nullptr;
	if ( s_skyVertexBuffer ) { vkDestroyBuffer( vk.device, s_skyVertexBuffer, nullptr ); s_skyVertexBuffer = VK_NULL_HANDLE; }
	if ( s_skyVertexBufferMemory ) { vkFreeMemory( vk.device, s_skyVertexBufferMemory, nullptr ); s_skyVertexBufferMemory = VK_NULL_HANDLE; }
	if ( s_skyIndexBuffer ) { vkDestroyBuffer( vk.device, s_skyIndexBuffer, nullptr ); s_skyIndexBuffer = VK_NULL_HANDLE; }
	if ( s_skyIndexBufferMemory ) { vkFreeMemory( vk.device, s_skyIndexBufferMemory, nullptr ); s_skyIndexBufferMemory = VK_NULL_HANDLE; }
	s_skyFaces.clear();
	s_skySurfaces.clear();
	s_skyLoaded = false;
	s_numSkies = 0;
	s_skyIsClearColor.clear();
	s_worldFlares.clear();
	for ( std::vector<FlareSeen> &seen : s_flareSeen )
	{
		seen.clear();
	}
	for ( FlareQueryFrame &frame : s_flareQueries )
	{
		frame.asked.clear();
	}
	s_brushModels.clear();
	s_dlightSurfaces.clear();
	s_dlightSurfacesByModel.clear();
	s_patchLods.clear();
	s_dlightImage = nullptr;
	s_worldFogs.clear();
	s_globalFogIndex = -1;
	// Deliberately does NOT reset the Ghoul2 anim-handle numbering - that
	// happens in RE_SVModelInit instead (tr_init.cpp). This function runs
	// from the client's RE_LoadWorldMap, which in SP comes *after* the
	// server's game init has already precached that level's GLA handles, so
	// resetting here wiped them on every map - see README.md's "Wrong
	// animations from a mistimed anim-handle reset".
	s_rangedFog = 0.0f;
	s_oldRangedFog = 0.0f;
	s_distanceCull = 12000.0f;
	s_lightGridData.clear();
	s_lightGridArray.clear();
	// Reset to the real default (tr_local.h's own member initializer) so a
	// map with no global fog doesn't inherit a previously-loaded map's
	// fog-tinted clear colour - see VK_LoadWorldFog's own comment for why
	// this gets overwritten below when a global fog is actually found.
	vk.clearColor[0] = 0.0f;
	vk.clearColor[1] = 0.0f;
	vk.clearColor[2] = 0.0f;
	vk.clearColor[3] = 1.0f;
	// Descriptor sets allocated per-batch below come from this pool, not
	// individually tracked - reclaim them all at once rather than freeing
	// one by one (vk.worldDescriptorPool wasn't created with
	// VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, so individual
	// vkFreeDescriptorSets calls aren't valid on it anyway).
	if ( vk.worldDescriptorPool ) vkResetDescriptorPool( vk.device, vk.worldDescriptorPool, 0 );
	s_stageDescriptorSets.clear();
	s_styleDescriptorSets.clear();
	s_spriteGroups.clear();
	s_deformGroups.clear();
	s_styledVertices.clear();
	memset( s_styledValid, 0, sizeof( s_styledValid ) );
	s_styleLayerSize = 0;
	s_implicitStages.clear();
	for ( int i = 0; i < VK_FRAMES_IN_FLIGHT; i++ )
	{
		if ( s_deformVertexBufferMemories[i] )
		{
			vkUnmapMemory( vk.device, s_deformVertexBufferMemories[i] );
			vkDestroyBuffer( vk.device, s_deformVertexBuffers[i], nullptr );
			vkFreeMemory( vk.device, s_deformVertexBufferMemories[i], nullptr );
		}
		s_deformVertexBuffers[i] = VK_NULL_HANDLE;
		s_deformVertexBufferMemories[i] = VK_NULL_HANDLE;
		s_deformVertexBufferMappeds[i] = nullptr;
	}
	s_deformVertexBuffer = VK_NULL_HANDLE;
	s_deformVertexBufferMemory = VK_NULL_HANDLE;
	s_deformVertexBufferMapped = nullptr;
	for ( const auto &video : s_worldVideos )
	{
		ri.CIN_StopCinematic( video.second );
	}
	s_worldVideos.clear();
	s_worldSurfaces.clear();
	VK_ResetPvsViews( 0 );
	s_worldLoaded = false;
	s_skyboxPortal = false;
	VK_ClearVis();
	VK_ClearMarkSurfaces();
}

// Not static - reused by tr_model.cpp for Ghoul2 vertex/index buffers, see
// tr_local.h.
void VK_UploadDeviceLocalBuffer( const void *data, VkDeviceSize size, VkBufferUsageFlags usage,
	VkBuffer *outBuffer, VkDeviceMemory *outMemory )
{
	VkBuffer staging;
	VkDeviceMemory stagingMemory;
	VK_CreateBuffer( size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
		&staging, &stagingMemory );

	void *mapped;
	vkMapMemory( vk.device, stagingMemory, 0, size, 0, &mapped );
	memcpy( mapped, data, (size_t)size );
	vkUnmapMemory( vk.device, stagingMemory );

	VK_CreateBuffer( size, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, outBuffer, outMemory );

	VkCommandBuffer cmd = VK_BeginOneShotCommands();
	VkBufferCopy copy = { 0, 0, size };
	vkCmdCopyBuffer( cmd, staging, *outBuffer, 1, &copy );
	VK_EndOneShotCommands( cmd );

	vkDestroyBuffer( vk.device, staging, nullptr );
	vkFreeMemory( vk.device, stagingMemory, nullptr );
}

// Lightmaps are stored as a flat array of fixed-size (LIGHTMAP_WIDTH x
// LIGHTMAP_HEIGHT) RGB888 images, one after another - no header, no count
// field, just divide the lump length by one image's byte size. Expanded to
// RGBA here since VK_UploadImage (tr_image.cpp) - reused as-is, this is a
// plain texture upload once expanded - expects 4 bytes/pixel like every
// other image this renderer handles.
// Port of rd-vanilla's R_ColorShiftLightingBytes (tr_bsp.cpp), applied to
// the same data vanilla applies it to (lightmap texels and vertex colours)
// at load time: shift by r_mapOverBrightBits - tr.overbrightBits, then scale
// the colour back down by its largest channel instead of clipping to white.
// With the default r_mapOverBrightBits 0 this changes nothing - see README.md's
// "World lightmaps were drawn at twice vanilla's brightness".
static void VK_ColorShiftLightingBytes( const byte in[3], byte out[3] )
{
	int shift = ( r_mapOverBrightBits ? r_mapOverBrightBits->integer : 0 ) - vk.overbrightBits;
	if ( shift < 0 )
	{
		shift = 0;
	}
	int r = in[0] << shift;
	int g = in[1] << shift;
	int b = in[2] << shift;
	if ( ( r | g | b ) > 255 )
	{
		int max = r > g ? r : g;
		max = max > b ? max : b;
		r = r * 255 / max;
		g = g * 255 / max;
		b = b * 255 / max;
	}
	out[0] = (byte)r;
	out[1] = (byte)g;
	out[2] = (byte)b;
}

// r_lightmap 2: a lightmap texel as a colour for its brightness, rd-vanilla's
// HSVtoRGB( intensity, 1, 0.5 ).
static void VK_LightmapIntensityColor( const byte rgb[3], byte out[3] )
{
	const float intensity = 0.33f * rgb[0] + 0.685f * rgb[1] + 0.063f * rgb[2];
	const float h = ( intensity > 255.0f ? 1.0f : intensity / 255.0f ) * 5.0f;
	const int i = (int)h;
	const float f = h - i, v = 0.5f, q = v * ( 1.0f - f ), t = v * f;
	const float colors[6][3] = { { v, t, 0 }, { q, v, 0 }, { 0, v, t }, { 0, q, v }, { t, 0, v }, { v, 0, q } };
	for ( int c = 0; c < 3; c++ )
	{
		out[c] = (byte)( colors[i][c] * 255.0f );
	}
}

static void VK_LoadLightmaps( const byte *lumpData, int lumpLen )
{
	const int imageSize = LIGHTMAP_WIDTH * LIGHTMAP_HEIGHT * 3;
	int count = imageSize > 0 ? lumpLen / imageSize : 0;

	std::vector<byte> rgba( (size_t)LIGHTMAP_WIDTH * LIGHTMAP_HEIGHT * 4 );
	for ( int i = 0; i < count; i++ )
	{
		const byte *rgb = lumpData + (size_t)i * imageSize;
		for ( int p = 0; p < LIGHTMAP_WIDTH * LIGHTMAP_HEIGHT; p++ )
		{
			if ( r_lightmap->integer == 2 )
			{
				VK_LightmapIntensityColor( rgb + (size_t)p * 3, &rgba[(size_t)p * 4] );
			}
			else
			{
				VK_ColorShiftLightingBytes( rgb + (size_t)p * 3, &rgba[(size_t)p * 4] );
			}
			rgba[(size_t)p * 4 + 3] = 255;
		}

		image_t *img = new image_t();
		VK_UploadImage( img, rgba.data(), LIGHTMAP_WIDTH, LIGHTMAP_HEIGHT );
		s_lightmapImages.push_back( img );
	}

	byte white[4] = { 255, 255, 255, 255 };
	s_whiteLightmap = new image_t();
	VK_UploadImage( s_whiteLightmap, white, 1, 1 );
}

static VkDescriptorSet VK_GetStageDescriptorSet( image_t *diffuse, image_t *lightmap, bool clamp );

// One combined (diffuse, lightmap) descriptor set per surface batch - see
// WorldSurfaceBatch's comment for why this can't be cached per-texture the
// way the UI path's single-binding descriptor sets are (image_t::
// descriptorSet, unused here): the same diffuse image can legitimately pair
// with different lightmaps on different surfaces. Not static - also used by
// tr_model.cpp for Ghoul2 surfaces (paired with vk.whiteImage, since Ghoul2
// meshes have no lightmap of their own), see tr_local.h. Takes the pool
// explicitly (rather than always using vk.worldDescriptorPool) since Ghoul2
// models need their own pool with an independent lifetime - see
// vkGlobals_t::ghoul2DescriptorPool's comment.
VkDescriptorSet VK_BuildWorldDescriptorSet( VkDescriptorPool pool, image_t *diffuse, image_t *lightmap, bool diffuseClamp )
{
	VkDescriptorSetAllocateInfo alloc = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	alloc.descriptorPool = pool;
	alloc.descriptorSetCount = 1;
	alloc.pSetLayouts = &vk.worldDescriptorSetLayout;

	VkDescriptorSet set = VK_NULL_HANDLE;
	VK_Check( vkAllocateDescriptorSets( vk.device, &alloc, &set ), "vkAllocateDescriptorSets (world)" );

	VK_WriteWorldDescriptorSet( set, diffuse, lightmap, diffuseClamp );
	return set;
}

void VK_WriteWorldDescriptorSet( VkDescriptorSet set, const image_t *diffuse, const image_t *lightmap, bool diffuseClamp )
{
	VkDescriptorImageInfo imageInfos[2] = {};
	imageInfos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	imageInfos[0].imageView = diffuse->view;
	// Real `clampmap` addressing (VK_GetShaderClampMap's own comment,
	// tr_shader.cpp) - only the diffuse image ever needs this; the lightmap
	// slot always stays REPEAT (real vanilla never clamps `$lightmap`, and
	// lightmap UVs are baked within 0..1 anyway so it wouldn't matter if it
	// did).
	// Trilinear+anisotropic only for a mipmapped image, like rd-vanilla.
	if ( diffuse->mipLevels > 1 )
	{
		imageInfos[0].sampler = diffuseClamp ? vk.worldSamplerClamp : vk.worldSampler;
	}
	else
	{
		imageInfos[0].sampler = diffuseClamp ? vk.worldSamplerClampNoMip : vk.worldSamplerNoMip;
	}
	imageInfos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	imageInfos[1].imageView = lightmap->view;
	imageInfos[1].sampler = lightmap->mipLevels > 1 ? vk.worldSampler : vk.worldSamplerNoMip;

	VkWriteDescriptorSet writes[2] = {};
	writes[0] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	writes[0].dstSet = set;
	writes[0].dstBinding = 0;
	writes[0].descriptorCount = 1;
	writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	writes[0].pImageInfo = &imageInfos[0];
	writes[1] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	writes[1].dstSet = set;
	writes[1].dstBinding = 1;
	writes[1].descriptorCount = 1;
	writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	writes[1].pImageInfo = &imageInfos[1];

	vkUpdateDescriptorSets( vk.device, 2, writes, 0, nullptr );
}

// Standard Quake3 skybox: 6 face images named <baseName>_rt/_lf/_bk/_ft/_up/
// _dn, forming a box always centered on the camera (see RE_RenderScene) so
// it reads as infinitely distant. Face vertex XYZ/UV formulas are copied
// from rd-vanilla's tr_sky.cpp MakeSkyVec, evaluated only at the four
// s,t = +-1 corners - that function's actual job is subdividing/warping the
// sky into SKY_SUBDIVISIONS quads per face for a smoother dome and to
// texture-warp against the sky brush's real shape; this renderer draws each
// face as one flat quad instead (visible seams at the box edges, no
// per-brush warping) for a first pass, but uses the exact same corner
// formula so face orientation (which image goes on which side, right way
// up) matches rd-vanilla exactly rather than being guessed and gotten
// subtly wrong.
static void VK_LoadSky( const char *baseName )
{
	static const char *suffixes[6] = { "rt", "lf", "bk", "ft", "up", "dn" };
	static const int st_to_vec[6][3] = {
		{  3, -1,  2 }, { -3,  1,  2 },
		{  1,  3,  2 }, { -1, -3,  2 },
		{ -2, -1,  3 }, {  2, -1, -3 },
	};

	image_t *faces[6];
	// skyParms farbox "-": no box at all (fog-coloured fallback below).
	bool allFacesFound = strcmp( baseName, "-" ) != 0;
	for ( int i = 0; allFacesFound && i < 6; i++ )
	{
		char faceName[MAX_QPATH];
		Com_sprintf( faceName, sizeof( faceName ), "%s_%s", baseName, suffixes[i] );
		faces[i] = VK_FindImage( faceName );
		if ( !faces[i] )
		{
			ri.Printf( PRINT_WARNING, "rd-vulkan: sky face '%s' not found\n", faceName );
			allFacesFound = false;
			break;
		}
	}

	if ( !allFacesFound )
	{
		// Not every sky shader has 6 real face images to find in the first
		// place - `skyParms - <cloudheight> -` (a literal dash for the
		// farbox parameter) is valid Quake3 shader syntax for a fog/portal-
		// only sky with no textured cubemap at all (e.g. hoth2's
		// 'textures/skies/hoth', confirmed by reading skies.shader - no
		// hoth*_rt/_lf/etc face files exist in any assets*.pk3). This
		// renderer doesn't parse .shader skyParms (see README.md), so it
		// can't recover that shader's real fog colour or tell a genuinely
		// missing/misnamed face apart from an intentionally textureless sky
		// - but in both cases, falling all the way back to "no sky at all"
		// (leaving the Vulkan clear colour, pure black) reads far worse than
		// this actually looks in vanilla: those levels still show a lit,
		// foggy backdrop, not a black void. A flat neutral overcast-gray box
		// is a much closer approximation than black, even though it isn't
		// the shader's real colour.
		// Sky faces are drawn through the same world.frag as everything else,
		// but - see the sky push constant's own comment (RE_RenderScene,
		// this file) - with overbright *disabled* (factor 1.0, not the 2.0
		// real BSP lightmaps need): rd-vanilla's own real sky draw
		// (DrawSkyBox, tr_sky.cpp) sets a flat `tr.identityLight` vertex
		// colour specifically to cancel overbright for the sky, so a real
		// farbox texture displays at its own natural brightness, not
		// doubled. This fallback colour is the intended on-screen grey
		// directly, not pre-halved to compensate for a doubling that no
		// longer happens - an earlier version of this renderer got that
		// backwards (paired the *2.0 rd-vanilla's own sky code deliberately
		// avoids with a pre-halved fallback colour to compensate), which
		// happened to still look reasonable for this synthetic fallback but
		// would have clipped any real map's actual sky texture to solid
		// white - exactly the "much brighter than rd-vanilla" symptom a user
		// directly reported.
		// Now uses the map's own real global fog colour when it has one,
		// instead of a fixed generic blue-grey guess: hoth2's own worldspawn
		// `"fog" "textures/fogs/Hoth2fog"` (colour (0.7,0.7,0.7), confirmed
		// loading correctly - see VK_LoadWorldFog's own log line) IS exactly
		// what real vanilla's own screen looks like here, because real
		// rd-vanilla's RB_DrawBuffer clears the colour buffer to that same
		// fog colour every frame whenever a map has a global fog (see
		// vk.clearColor's own comment, VK_LoadWorldFog) - with no real
		// farbox texture for this shader to draw over that clear, the
		// "sky" real vanilla shows *is* the fog-coloured clear itself. This
		// renderer draws an actual flat-coloured sky box rather than
		// leaving the clear colour to show through unobstructed (see this
		// function's own comment above for why - a real void/black sky for
		// every OTHER shader missing its own real face textures would look
		// far worse), so matching that same real colour here is what makes
		// the two converge instead of this renderer's sky reading as a
		// distinctly different, cooler blue-grey than the terrain's own
		// fog-tinted horizon. Falls back to the old generic overcast grey
		// only for a map with no global fog at all. Not cached across calls
		// (unlike a real named image) since the right colour can now differ
		// per map - VK_CreateSolidImage's own 1x1-texture cost here is
		// negligible next to a real face texture regardless.
		int r = 140, g = 150, b = 160;
		if ( s_globalFogIndex >= 0 && (size_t)s_globalFogIndex < s_worldFogs.size() )
		{
			r = (int)( s_worldFogs[s_globalFogIndex].color[0] * 255.0f + 0.5f );
			g = (int)( s_worldFogs[s_globalFogIndex].color[1] * 255.0f + 0.5f );
			b = (int)( s_worldFogs[s_globalFogIndex].color[2] * 255.0f + 0.5f );
		}
		if ( !s_skyFallbackImage )
		{
			s_skyFallbackImage = VK_CreateSolidImage( "*skyFallback", r, g, b, 255 );
		}
		for ( int i = 0; i < 6; i++ )
		{
			faces[i] = s_skyFallbackImage;
		}
	}

	// Must be well inside [zNear, zFar] (see VK_BuildProjectionMatrix) so the
	// box is never near-or-far-plane clipped regardless of view direction;
	// its actual size is otherwise irrelevant since it's always camera-
	// centered, so a fixed constant well clear of both planes is fine.
	const float boxSize = 2048.0f;

	// Each side is vanilla's grid of cells (tr_sky.cpp), rows along t, so
	// that a scene can draw only the cells its sky surfaces open up
	// (VK_ProjectSky).
	std::vector<WorldVertex> cpuVerts;
	std::vector<uint32_t> cpuIndexes;
	cpuVerts.reserve( 6 * ( SKY_SUBDIVISIONS + 1 ) * ( SKY_SUBDIVISIONS + 1 ) );
	cpuIndexes.reserve( 6 * SKY_FACE_INDEXES );

	for ( int axis = 0; axis < 6; axis++ )
	{
		const uint32_t vertBase = (uint32_t)cpuVerts.size();
		for ( int row = 0; row <= SKY_SUBDIVISIONS; row++ )
		for ( int column = 0; column <= SKY_SUBDIVISIONS; column++ )
		{
			const float s = ( column - HALF_SKY_SUBDIVISIONS ) / (float)HALF_SKY_SUBDIVISIONS;
			const float t = ( row - HALF_SKY_SUBDIVISIONS ) / (float)HALF_SKY_SUBDIVISIONS;
			const float b[3] = { s * boxSize, t * boxSize, boxSize };

			WorldVertex v = {};
			for ( int j = 0; j < 3; j++ )
			{
				int k = st_to_vec[axis][j];
				v.pos[j] = ( k < 0 ) ? -b[-k - 1] : b[k - 1];
			}
			// MakeSkyVec's mapping, with its V flip (t = 1.0 - t).
			v.uv[0] = ( s + 1.0f ) * 0.5f;
			v.uv[1] = 1.0f - ( t + 1.0f ) * 0.5f;
			// White: a zeroed colour would draw the sky black (see
			// WorldVertex::color).
			v.color[0] = v.color[1] = v.color[2] = v.color[3] = 1.0f;
			cpuVerts.push_back( v );
		}

		const uint32_t firstIndex = (uint32_t)cpuIndexes.size();
		for ( uint32_t row = 0; row < SKY_SUBDIVISIONS; row++ )
		{
			for ( uint32_t column = 0; column < SKY_SUBDIVISIONS; column++ )
			{
				const uint32_t c0 = vertBase + row * ( SKY_SUBDIVISIONS + 1 ) + column, c1 = c0 + 1;
				const uint32_t c3 = c0 + SKY_SUBDIVISIONS + 1, c2 = c3 + 1;
				for ( uint32_t index : { c0, c1, c2, c0, c2, c3 } )
				{
					cpuIndexes.push_back( index );
				}
			}
		}

		VkDescriptorSet descriptorSet = VK_GetStageDescriptorSet( faces[axis], s_whiteLightmap, false );
		// vertexLit/fogIndex/scroll/blendMode are meaningless here - the sky
		// draw loop uses its own dedicated push constants (camPos.w=1.0,
		// fogColor.a=0, no scroll) and always vk.skyPipeline, never
		// s_worldSurfaces' per-batch values.
		s_skyFaces.push_back( { descriptorSet, firstIndex, SKY_FACE_INDEXES, { 0, 0, 0 }, { 0, 0, 0 }, false, -1, 0.0f, 0.0f, BLEND_OPAQUE } );
	}

	if ( !s_skyVertexBuffer )	// the same box for every sky shader
	{
		VK_UploadDeviceLocalBuffer( cpuVerts.data(), cpuVerts.size() * sizeof( WorldVertex ),
			VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &s_skyVertexBuffer, &s_skyVertexBufferMemory );
		VK_UploadDeviceLocalBuffer( cpuIndexes.data(), cpuIndexes.size() * sizeof( uint32_t ),
			VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &s_skyIndexBuffer, &s_skyIndexBufferMemory );
	}

	s_numSkies++;
	const bool globalFog = s_globalFogIndex >= 0 && (size_t)s_globalFogIndex < s_worldFogs.size();
	s_skyIsClearColor.push_back( !allFacesFound && globalFog );
	if ( globalFog )
	{
		VectorCopy( s_worldFogs[s_globalFogIndex].color, s_skyClearColor );
	}
	s_skyLoaded = true;
	// "-" is a sky without a box by design (hoth2, vjun1), not missing files:
	// say so, so the line isn't mistaken for an error (laptop_check.sh's
	// summary looked for "not found").
	if ( !strcmp( baseName, "-" ) )
	{
		ri.Printf( PRINT_ALL, "rd-vulkan: sky shader has no box (skyParms -), using a flat colour\n" );
	}
	else
	{
		ri.Printf( PRINT_ALL, "rd-vulkan: loaded sky '%s'%s\n", baseName,
			allFacesFound ? "" : " (using flat fallback colour, a face is missing)" );
	}
}

// Loads every one of this map's BSP LUMP_FOGS entries - both its single
// global fog (brushNum == -1, rd-vanilla's own R_LoadFogs/tr_bsp.cpp
// convention for "not bounded to a specific brush, covers the whole map" -
// confirmed by reading that function directly, not guessed) and any number
// of per-brush local fog volumes (a real brushNum, bounded to one convex
// region - e.g. vjun1's ship-interior `textures/fogs/fog_black`) - into
// s_worldFogs, indexed exactly as the BSP itself indexes them so
// dsurface_t.fogNum (WorldSurfaceBatch::fogIndex, set per-surface below in
// RE_LoadWorldMap) can look an entry up directly with no remapping needed.
//
// Each fog's bounds are vanilla R_LoadFogs': a volume's from its brush's
// first six sides (always the axial ones), the global fog's the whole
// world. Surfaces don't need them (the BSP gives each its fogNum), but
// entities and the eye do: R_ComputeFogNum, R_GComputeFogNum and
// R_SetViewFogIndex test against them.
static void VK_LoadWorldFog( const byte *fogData, int fogDataLen, const dbrush_t *brushes, int numBrushes,
	const dbrushside_t *sides, int numSides, const dplane_t *planes, int numPlanes )
{
	int numFogs = fogDataLen / (int)sizeof( dfog_t );
	const dfog_t *fogs = (const dfog_t *)fogData;

	s_worldFogs.assign( (size_t)numFogs, WorldFogEntry{ { 0.0f, 0.0f, 0.0f }, 0.0f,
		{ { MIN_WORLD_COORD, MIN_WORLD_COORD, MIN_WORLD_COORD }, { MAX_WORLD_COORD, MAX_WORLD_COORD, MAX_WORLD_COORD } } } );

	for ( int i = 0; i < numFogs; i++ )
	{
		const int brushNum = fogs[i].brushNum;
		if ( brushNum != -1 )
		{
			// Vanilla drops the map for these; here the fog just keeps
			// the world bounds.
			const int firstSide = ( brushNum >= 0 && brushNum < numBrushes ) ? brushes[brushNum].firstSide : -1;
			if ( firstSide >= 0 && firstSide <= numSides - 6 )
			{
				bool planesOk = true;
				for ( int k = 0; k < 6; k++ )
				{
					planesOk = planesOk && sides[firstSide + k].planeNum >= 0 && sides[firstSide + k].planeNum < numPlanes;
				}
				for ( int k = 0; planesOk && k < 6; k++ )
				{
					const float dist = planes[sides[firstSide + k].planeNum].dist;
					// Sides 0/1 are -x/+x, 2/3 -y/+y, 4/5 -z/+z.
					s_worldFogs[i].bounds[k & 1][k >> 1] = ( k & 1 ) ? dist : -dist;
				}
			}
			else
			{
				ri.Printf( PRINT_WARNING, "rd-vulkan: fog %d: brush %d out of range, no bounds\n", i, brushNum );
			}
		}

		float color[3];
		float opaqueDist;
		if ( !VK_GetShaderFogParms( fogs[i].shader, color, &opaqueDist ) )
		{
			continue;
		}
		s_worldFogs[i].color[0] = color[0];
		s_worldFogs[i].color[1] = color[1];
		s_worldFogs[i].color[2] = color[2];
		s_worldFogs[i].opaqueDist = opaqueDist;

		if ( fogs[i].brushNum == -1 )
		{
			s_globalFogIndex = i;
			// Real rd-vanilla's own RB_DrawBuffer (tr_backend.cpp) clears the
			// colour buffer to the global fog's own colour every frame,
			// instead of a fixed background colour, whenever a map has one:
			// `if (tr.world->globalFog != -1) qglClearColor(fog->parms.
			// color[0], ...)`. Real, confirmed-visible effect: for a sky
			// shader with no real farbox textures at all (a literal `-` for
			// the parameter, e.g. hoth2's own `textures/skies/hoth` -
			// VK_LoadSky's own comment), what real vanilla's screen actually
			// shows for "sky" *is* this fog-coloured clear, with nothing
			// drawn over it - see VK_LoadSky's own comment for how this
			// renderer's flat-coloured sky-box fallback now uses this same
			// colour instead of a generic guess, closing that gap using the
			// same real mechanism. Set once here (map load), not every frame
			// like real vanilla - equivalent in effect, since neither the
			// fog's colour nor whether a map has a global fog at all ever
			// changes after a map finishes loading.
			vk.clearColor[0] = color[0];
			vk.clearColor[1] = color[1];
			vk.clearColor[2] = color[2];
			ri.Printf( PRINT_ALL, "rd-vulkan: loaded global fog '%s' colour (%.2f %.2f %.2f) opaque dist %.0f\n",
				fogs[i].shader, color[0], color[1], color[2], opaqueDist );
		}
		else
		{
			ri.Printf( PRINT_ALL, "rd-vulkan: loaded local fog '%s' (brush %d) colour (%.2f %.2f %.2f) opaque dist %.0f\n",
				fogs[i].shader, fogs[i].brushNum, color[0], color[1], color[2], opaqueDist );
		}
	}
}

// Parses the map's worldspawn entity (BSP LUMP_ENTITIES's first entity
// block is always worldspawn - same convention rd-vanilla's own
// R_LoadEntities/tr_bsp.cpp relies on) for the two keys that feed this
// renderer's "ranged fog" - see s_rangedFog's own comment above for what
// that is and why it's implemented but unverified. `entityString` must be
// null-terminated - callers should NOT hand this the raw BSP lump pointer
// directly (the file continues past the lump's end with unrelated binary
// data, not guaranteed to be null-terminated at the boundary).
static void VK_LoadWorldspawnFogKeys( const char *entityString )
{
	s_distanceCull = 12000.0f;
	s_rangedFog = 0.0f;
	s_oldRangedFog = 0.0f;
	s_lightGridSize[0] = 64.0f;
	s_lightGridSize[1] = 64.0f;
	s_lightGridSize[2] = 128.0f;

	const char *text = entityString;
	COM_BeginParseSession();
	const char *token = COM_ParseExt( &text, qtrue );
	if ( strcmp( token, "{" ) != 0 )
	{
		COM_EndParseSession();
		return;
	}
	for ( ;; )
	{
		token = COM_ParseExt( &text, qtrue );
		if ( !token[0] || !strcmp( token, "}" ) )
		{
			break;
		}
		char key[MAX_QPATH];
		Q_strncpyz( key, token, sizeof( key ) );
		token = COM_ParseExt( &text, qtrue );
		if ( !token[0] )
		{
			break;
		}
		if ( !Q_stricmp( key, "distanceCull" ) )
		{
			s_distanceCull = (float)atof( token );
		}
		else if ( !Q_stricmp( key, "linFogStart" ) )
		{
			s_rangedFog = -(float)atof( token );
		}
		else if ( !Q_stricmp( key, "gridsize" ) )
		{
			// Same key/format as rd-vanilla's R_LoadEntities - read here
			// rather than in a second worldspawn pass. Used by
			// VK_LoadLightGrid.
			sscanf( token, "%f %f %f", &s_lightGridSize[0], &s_lightGridSize[1], &s_lightGridSize[2] );
		}
	}
	COM_EndParseSession();
}

// Port of rd-vanilla's R_LoadLightGrid + R_LoadLightGridArray (tr_bsp.cpp),
// including the R_ColorShiftLightingBytes pass over every cell's colours.
// Leaves the grid empty (entities then get vanilla's flat no-grid fallback,
// see VK_SetupEntityLighting) on the same mismatch vanilla rejects.
static void VK_LoadLightGrid( const byte *gridLump, int gridLen, const byte *arrayLump, int arrayLen,
	const byte *modelsLump, int modelsLen )
{
	s_lightGridData.clear();
	s_lightGridArray.clear();
	if ( modelsLen < (int)sizeof( dmodel_t ) || gridLen <= 0 )
	{
		return;
	}
	const dmodel_t *world = (const dmodel_t *)modelsLump;
	float maxs[3];
	for ( int i = 0; i < 3; i++ )
	{
		s_lightGridOrigin[i] = s_lightGridSize[i] * ceilf( world->mins[i] / s_lightGridSize[i] );
		maxs[i] = s_lightGridSize[i] * floorf( world->maxs[i] / s_lightGridSize[i] );
		s_lightGridBounds[i] = (int)( ( maxs[i] - s_lightGridOrigin[i] ) / s_lightGridSize[i] ) + 1;
	}

	const size_t numArray = (size_t)s_lightGridBounds[0] * s_lightGridBounds[1] * s_lightGridBounds[2];
	if ( (size_t)arrayLen != numArray * sizeof( unsigned short ) )
	{
		if ( arrayLen > 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: light grid array mismatch\n" );
		}
		return;
	}

	s_lightGridData.resize( (size_t)gridLen / sizeof( VkLightGridCell ) );
	memcpy( s_lightGridData.data(), gridLump, s_lightGridData.size() * sizeof( VkLightGridCell ) );
	for ( VkLightGridCell &cell : s_lightGridData )
	{
		for ( int j = 0; j < MAXLIGHTMAPS; j++ )
		{
			VK_ColorShiftLightingBytes( cell.ambientLight[j], cell.ambientLight[j] );
			VK_ColorShiftLightingBytes( cell.directLight[j], cell.directLight[j] );
		}
	}
	s_lightGridArray.resize( numArray );
	memcpy( s_lightGridArray.data(), arrayLump, numArray * sizeof( unsigned short ) );
	for ( unsigned short &index : s_lightGridArray )
	{
		index = LittleShort( index );
	}
	ri.Printf( PRINT_ALL, "rd-vulkan: loaded light grid %dx%dx%d (%d cells)\n",
		s_lightGridBounds[0], s_lightGridBounds[1], s_lightGridBounds[2], (int)s_lightGridData.size() );
}

// rd-vanilla's RE_GetLightStyle: the colour RE_SetLightStyle stored (no SP
// code calls it; the API has it).
void VK_GetLightStyle( int style, byte color[4] )
{
	if ( style < 0 || style >= MAX_LIGHT_STYLES )
	{
		ri.Error( ERR_FATAL, "RE_GetLightStyle: %d is out of range", style );
		return;
	}
	memcpy( color, s_styleColors[style], 4 );
}

void VK_SetLightStyle( int style, int color )
{
	if ( style < 0 || style >= MAX_LIGHT_STYLES )
	{
		return;
	}
	memcpy( s_styleColors[style], &color, 4 );
}

void VK_SetRangedFog( float dist )
{
	if ( s_rangedFog <= 0.0f )
	{
		s_oldRangedFog = s_rangedFog;
	}
	s_rangedFog = dist;
	if ( s_rangedFog == 0.0f && s_oldRangedFog )
	{
		s_rangedFog = s_oldRangedFog;
	}
}

// Returns the world-space distance before which fog should not apply yet
// (world.frag's fogStart.x) for one batch's fog - 0 (the common case, ramp
// starts right at the camera) unless this batch is in the map's single
// global fog AND ranged fog is active, exact port of the fStart half of
// rd-vanilla's real RB_IterateStagesGeneric (tr_shade.cpp) - see
// s_rangedFog's own comment for the full picture and why it's unverified.
// fogColor.a for a fog: its opaque distance, negative for a fog volume
// rather than the global fog (they use different curves, world.frag).
static float VK_FogPushDistance( int fogIndex, float opaqueDist )
{
	// r_drawfog 1: the global fog too is a pass over the surface.
	return fogIndex == s_globalFogIndex && r_drawfog->integer != 1 ? opaqueDist : -opaqueDist;
}

static float VK_ComputeRangedFogStart( int fogIndex, float opaqueDist );

// The fog push for a surface in fog fogIndex (-1: none): colour, fogColor.a
// and fogStart.x. False for no fog.
static bool VK_SurfaceFogPush( int fogIndex, float color[3], float &pushDistance, float &start )
{
	if ( !r_drawfog->integer )
	{
		return false;
	}
	if ( s_laGoggles )
	{
		VectorCopy( s_laGogglesFog.color, color );
		pushDistance = -s_laGogglesFog.opaqueDist;
		start = 10000.0f;	// plus GL_EXP2 at its depthForOpaque (world.frag)
		return true;
	}
	if ( fogIndex < 0 )
	{
		return false;
	}
	const WorldFogEntry &fog = s_worldFogs[fogIndex];
	VectorCopy( fog.color, color );
	pushDistance = VK_FogPushDistance( fogIndex, fog.opaqueDist );
	// (Ranged fog is GL fog: not with r_drawfog 1.)
	start = r_drawfog->integer == 1 ? 0.0f : VK_ComputeRangedFogStart( fogIndex, fog.opaqueDist );
	return true;
}

bool VK_TakeVolumeFog( vkWorldPushConstants_t &push )
{
	if ( push.fogColor[3] >= 0.0f )
	{
		return false;
	}
	push.fogColor[3] = push.fogStart[0];
	push.fogStart[0] = 0.0f;
	return true;
}

int VK_StageFogFade( const vkShaderStage_t &st )
{
	if ( !st.blend )
	{
		return 0;
	}
	if ( ( st.srcBlend == VK_BLEND_FACTOR_ONE && st.dstBlend == VK_BLEND_FACTOR_ONE ) ||
		( st.srcBlend == VK_BLEND_FACTOR_ZERO && st.dstBlend == VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR ) )
	{
		return 1;
	}
	if ( st.dstBlend != VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA )
	{
		return 0;
	}
	return st.srcBlend == VK_BLEND_FACTOR_SRC_ALPHA ? 2 : st.srcBlend == VK_BLEND_FACTOR_ONE ? 3 : 0;
}

void VK_FadeByFog( vkWorldPushConstants_t &push, int fade )
{
	const float opaque = fabsf( push.fogColor[3] );
	push.fogColor[0] = push.fogColor[1] = push.fogColor[2] = 0.0f;
	push.fogColor[3] = fade ? opaque : 0.0f;
	push.fogStart[0] = fade && opaque ? (float)-fade : 0.0f;	// world.vert
}

VkPipeline VK_FogPassPipeline( bool culled, bool polygonOffset, bool alphaTest )
{
	return VK_GetWorldStagePipeline( true, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, false, culled,
		polygonOffset, false, alphaTest );
}

// rd-vanilla's RE_LAGoggles: its fog's green varies a little every frame,
// and its density pulses with the (previous scene's) time. It sets
// depthForOpaque 10000 but tcScale 2 / ( 10000 * ( 1 + cos( t ) * 0.1 ) ),
// where a map fog's is 1 / ( depthForOpaque * 8 ): so it is opaque at
// 10000 * ( 1 + cos( t ) * 0.1 ) / 16 units.
void VK_SetLAGoggles( void )
{
	s_laGoggles = true;
	s_laGogglesFog.color[0] = 0.75f;
	s_laGogglesFog.color[1] = 0.42f + Q_flrand( 0.0f, 1.0f ) * 0.025f;
	s_laGogglesFog.color[2] = 0.07f;
	s_laGogglesFog.opaqueDist = 10000.0f * ( 1.0f + cosf( s_lastSceneTime * 0.001f ) * 0.1f ) / 16.0f;
}

void VK_ClearLAGoggles( void )
{
	s_laGoggles = false;
}

static float VK_ComputeRangedFogStart( int fogIndex, float opaqueDist )
{
	if ( fogIndex != s_globalFogIndex || s_rangedFog == 0.0f )
	{
		return 0.0f;
	}
	float fStart = opaqueDist;
	if ( s_rangedFog < 0.0f )
	{
		fStart = -s_rangedFog;
		float fEnd = opaqueDist;
		if ( fStart >= fEnd )
		{
			fStart = fEnd - 1.0f;
		}
	}
	else if ( ( s_distanceCull - fStart ) < s_rangedFog )
	{
		fStart = s_distanceCull - s_rangedFog;
		if ( fStart < 16.0f )
		{
			fStart = 16.0f;
		}
	}
	return fStart;
}

// ---------------------------------------------------------------------------
// rd-vanilla's patch subdivision (tr_curve.cpp: R_SubdividePatchToGrid,
// LerpDrawVert, PutPointsOnCurve, Transpose, InvertCtrl, MakeMeshNormals),
// ported onto WorldVertex. Vanilla doesn't evaluate the biquadratic patch at
// a fixed density: it inserts midpoint rows/columns only where a span bends
// more than r_subdivisions (4 units) off its chord, drops rows/columns that
// are collinear, and draws the resulting grid with everything - position,
// texture and lightmap coordinates, vertex colour - interpolated linearly
// between the rows it kept. A straight run of pipe keeps only its original
// rows, so its lightmap is spread linearly along it. Evaluating the exact
// Bezier instead slid the lightmap along t2_rancor's tunnel (unevenly spaced
// control rows), drawing its light bands as offset rings.
static const int VK_MAX_GRID_SIZE = 65;
static const float VK_PATCH_SUBDIVISIONS = 4.0f;	// r_subdivisions default

struct PatchVert
{
	float xyz[3];
	float st[2];
	float lm[2];
	float normal[3];
	byte color[4];
};

static void VK_LerpPatchVert( const PatchVert &a, const PatchVert &b, PatchVert &out )
{
	for ( int k = 0; k < 3; k++ ) out.xyz[k] = 0.5f * ( a.xyz[k] + b.xyz[k] );
	for ( int k = 0; k < 2; k++ ) out.st[k] = 0.5f * ( a.st[k] + b.st[k] );
	for ( int k = 0; k < 3; k++ ) out.normal[k] = 0.5f * ( a.normal[k] + b.normal[k] );
	for ( int k = 0; k < 2; k++ ) out.lm[k] = 0.5f * ( a.lm[k] + b.lm[k] );
	for ( int k = 0; k < 4; k++ ) out.color[k] = (byte)( ( a.color[k] + b.color[k] ) >> 1 );
}

typedef PatchVert PatchGrid[VK_MAX_GRID_SIZE][VK_MAX_GRID_SIZE];

static void VK_TransposePatch( int width, int height, PatchGrid &ctrl )
{
	if ( width > height )
	{
		for ( int i = 0; i < height; i++ )
		{
			for ( int j = i + 1; j < width; j++ )
			{
				if ( j < height )
				{
					PatchVert temp = ctrl[j][i];
					ctrl[j][i] = ctrl[i][j];
					ctrl[i][j] = temp;
				}
				else
				{
					ctrl[j][i] = ctrl[i][j];
				}
			}
		}
	}
	else
	{
		for ( int i = 0; i < width; i++ )
		{
			for ( int j = i + 1; j < height; j++ )
			{
				if ( j < width )
				{
					PatchVert temp = ctrl[i][j];
					ctrl[i][j] = ctrl[j][i];
					ctrl[j][i] = temp;
				}
				else
				{
					ctrl[i][j] = ctrl[j][i];
				}
			}
		}
	}
}

static void VK_InvertPatchCtrl( int width, int height, PatchGrid &ctrl )
{
	for ( int i = 0; i < height; i++ )
	{
		for ( int j = 0; j < width / 2; j++ )
		{
			PatchVert temp = ctrl[i][j];
			ctrl[i][j] = ctrl[i][width - 1 - j];
			ctrl[i][width - 1 - j] = temp;
		}
	}
}

static void VK_InvertPatchErrorTable( float errorTable[2][VK_MAX_GRID_SIZE], int width, int height )
{
	float copy[2][VK_MAX_GRID_SIZE];
	memcpy( copy, errorTable, sizeof( copy ) );
	for ( int i = 0; i < width; i++ )
	{
		errorTable[1][i] = copy[0][i];
	}
	for ( int i = 0; i < height; i++ )
	{
		errorTable[0][i] = copy[1][height - 1 - i];
	}
}

static void VK_PutPatchPointsOnCurve( PatchGrid &ctrl, int width, int height )
{
	PatchVert prev, next;
	for ( int i = 0; i < width; i++ )
	{
		for ( int j = 1; j < height; j += 2 )
		{
			VK_LerpPatchVert( ctrl[j][i], ctrl[j + 1][i], prev );
			VK_LerpPatchVert( ctrl[j][i], ctrl[j - 1][i], next );
			VK_LerpPatchVert( prev, next, ctrl[j][i] );
		}
	}
	for ( int j = 0; j < height; j++ )
	{
		for ( int i = 1; i < width; i += 2 )
		{
			VK_LerpPatchVert( ctrl[j][i], ctrl[j][i + 1], prev );
			VK_LerpPatchVert( ctrl[j][i], ctrl[j][i - 1], next );
			VK_LerpPatchVert( prev, next, ctrl[j][i] );
		}
	}
}

static void VK_MakePatchMeshNormals( int width, int height, PatchGrid &ctrl )
{
	static const int neighbors[8][2] = { { 0, 1 }, { 1, 1 }, { 1, 0 }, { 1, -1 }, { 0, -1 }, { -1, -1 }, { -1, 0 }, { -1, 1 } };
	vec3_t delta;
	bool wrapWidth = false;
	int i;
	for ( i = 0; i < height; i++ )
	{
		VectorSubtract( ctrl[i][0].xyz, ctrl[i][width - 1].xyz, delta );
		if ( VectorLength( delta ) > 1.0f )
		{
			break;
		}
	}
	if ( i == height )
	{
		wrapWidth = true;
	}
	bool wrapHeight = false;
	for ( i = 0; i < width; i++ )
	{
		VectorSubtract( ctrl[0][i].xyz, ctrl[height - 1][i].xyz, delta );
		if ( VectorLength( delta ) > 1.0f )
		{
			break;
		}
	}
	if ( i == width )
	{
		wrapHeight = true;
	}

	for ( i = 0; i < width; i++ )
	{
		for ( int j = 0; j < height; j++ )
		{
			PatchVert &dv = ctrl[j][i];
			vec3_t base, around[8], temp, normal, sum;
			bool good[8];
			VectorCopy( dv.xyz, base );
			for ( int k = 0; k < 8; k++ )
			{
				VectorClear( around[k] );
				good[k] = false;
				for ( int dist = 1; dist <= 3; dist++ )
				{
					int x = i + neighbors[k][0] * dist;
					int y = j + neighbors[k][1] * dist;
					if ( wrapWidth )
					{
						if ( x < 0 ) x = width - 1 + x;
						else if ( x >= width ) x = 1 + x - width;
					}
					if ( wrapHeight )
					{
						if ( y < 0 ) y = height - 1 + y;
						else if ( y >= height ) y = 1 + y - height;
					}
					if ( x < 0 || x >= width || y < 0 || y >= height )
					{
						break;
					}
					VectorSubtract( ctrl[y][x].xyz, base, temp );
					if ( VectorNormalize2( temp, temp ) == 0 )
					{
						continue;
					}
					good[k] = true;
					VectorCopy( temp, around[k] );
					break;
				}
			}
			VectorClear( sum );
			for ( int k = 0; k < 8; k++ )
			{
				if ( !good[k] || !good[( k + 1 ) & 7] )
				{
					continue;
				}
				CrossProduct( around[( k + 1 ) & 7], around[k], normal );
				if ( VectorNormalize2( normal, normal ) == 0 )
				{
					continue;
				}
				VectorAdd( normal, sum, sum );
			}
			VectorNormalize2( sum, dv.normal );
		}
	}
}

// R_SubdividePatchToGrid: points is width x height control points, row-major.
// Returns false for a patch too large to subdivide (vanilla's limits).
static bool VK_SubdividePatchToGrid( int width, int height, const PatchVert *points,
	std::vector<PatchVert> &outVerts, int &outWidth, int &outHeight,
	std::vector<float> *outWidthLodError = nullptr, std::vector<float> *outHeightLodError = nullptr )
{
	if ( width < 3 || height < 3 || width > VK_MAX_GRID_SIZE || height > VK_MAX_GRID_SIZE )
	{
		return false;
	}
	static PatchGrid ctrl;	// ~350 KB; not reentrant (map load only)
	float errorTable[2][VK_MAX_GRID_SIZE];
	for ( int i = 0; i < width; i++ )
	{
		for ( int j = 0; j < height; j++ )
		{
			ctrl[j][i] = points[j * width + i];
		}
	}

	for ( int dir = 0; dir < 2; dir++ )
	{
		for ( int j = 0; j < VK_MAX_GRID_SIZE; j++ )
		{
			errorTable[dir][j] = 0;
		}
		for ( int j = 0; j + 2 < width; j += 2 )
		{
			float maxLen = 0;
			for ( int i = 0; i < height; i++ )
			{
				vec3_t midxyz, chord, projected;
				for ( int l = 0; l < 3; l++ )
				{
					midxyz[l] = ( ctrl[i][j].xyz[l] + ctrl[i][j + 1].xyz[l] * 2 + ctrl[i][j + 2].xyz[l] ) * 0.25f;
				}
				VectorSubtract( midxyz, ctrl[i][j].xyz, midxyz );
				VectorSubtract( ctrl[i][j + 2].xyz, ctrl[i][j].xyz, chord );
				VectorNormalize( chord );
				const float d = DotProduct( midxyz, chord );
				VectorScale( chord, d, projected );
				VectorSubtract( midxyz, projected, midxyz );
				const float len = VectorLength( midxyz );
				if ( len > maxLen )
				{
					maxLen = len;
				}
			}
			if ( maxLen < 0.1f )
			{
				errorTable[dir][j + 1] = 999;
				continue;
			}
			if ( width + 2 > VK_MAX_GRID_SIZE || maxLen <= VK_PATCH_SUBDIVISIONS )
			{
				errorTable[dir][j + 1] = 1.0f / maxLen;
				continue;
			}
			errorTable[dir][j + 2] = 1.0f / maxLen;
			width += 2;
			for ( int i = 0; i < height; i++ )
			{
				PatchVert prev, next, mid;
				VK_LerpPatchVert( ctrl[i][j], ctrl[i][j + 1], prev );
				VK_LerpPatchVert( ctrl[i][j + 1], ctrl[i][j + 2], next );
				VK_LerpPatchVert( prev, next, mid );
				for ( int k = width - 1; k > j + 3; k-- )
				{
					ctrl[i][k] = ctrl[i][k - 2];
				}
				ctrl[i][j + 1] = prev;
				ctrl[i][j + 2] = mid;
				ctrl[i][j + 3] = next;
			}
			j -= 2;	// recheck this span
		}
		VK_TransposePatch( width, height, ctrl );
		const int t = width;
		width = height;
		height = t;
	}

	VK_PutPatchPointsOnCurve( ctrl, width, height );

	for ( int i = 1; i < width - 1; i++ )
	{
		if ( errorTable[0][i] != 999 )
		{
			continue;
		}
		for ( int j = i + 1; j < width; j++ )
		{
			for ( int k = 0; k < height; k++ )
			{
				ctrl[k][j - 1] = ctrl[k][j];
			}
			errorTable[0][j - 1] = errorTable[0][j];
		}
		width--;
	}
	for ( int i = 1; i < height - 1; i++ )
	{
		if ( errorTable[1][i] != 999 )
		{
			continue;
		}
		for ( int j = i + 1; j < height; j++ )
		{
			for ( int k = 0; k < width; k++ )
			{
				ctrl[j - 1][k] = ctrl[j][k];
			}
			errorTable[1][j - 1] = errorTable[1][j];
		}
		height--;
	}

	if ( height > width )
	{
		VK_TransposePatch( width, height, ctrl );
		VK_InvertPatchErrorTable( errorTable, width, height );
		const int t = width;
		width = height;
		height = t;
		VK_InvertPatchCtrl( width, height, ctrl );
	}

	VK_MakePatchMeshNormals( width, height, ctrl );

	if ( outWidthLodError )
	{
		outWidthLodError->assign( errorTable[0], errorTable[0] + width );
	}
	if ( outHeightLodError )
	{
		outHeightLodError->assign( errorTable[1], errorTable[1] + height );
	}
	outVerts.resize( (size_t)width * height );
	for ( int i = 0; i < width; i++ )
	{
		for ( int j = 0; j < height; j++ )
		{
			outVerts[(size_t)j * width + i] = ctrl[j][i];
		}
	}
	outWidth = width;
	outHeight = height;
	return true;
}

// r_lodCurveError: rd-vanilla's draw-time patch LOD (RB_SurfaceGrid,
// LodErrorForVolume in tr_surface.cpp). Each row and column of the grid
// between the edges has an error from the subdivision (1 / how far its
// span bent off the chord; 0 for a control point's own row, kept always).
// Per frame, lodError = r_lodCurveError / (the patch's distance along the
// view direction - its radius, at least 1), and only rows and columns with
// error <= lodError are drawn. The kept set only changes at those error
// values, so every set a patch can draw is triangulated at load, after the
// other surfaces' indices (s_patchLods), and the draw picks one.

static void VK_BuildPatchLodLevels( std::vector<uint32_t> &indexes )
{
	size_t added = 0;
	for ( PatchLod &lod : s_patchLods )
	{
		lod.thresholds.clear();
		for ( int i = 1; i < lod.width - 1; i++ )
		{
			if ( lod.widthLodError[i] > 0.0f ) lod.thresholds.push_back( lod.widthLodError[i] );
		}
		for ( int i = 1; i < lod.height - 1; i++ )
		{
			if ( lod.heightLodError[i] > 0.0f ) lod.thresholds.push_back( lod.heightLodError[i] );
		}
		std::sort( lod.thresholds.begin(), lod.thresholds.end() );
		lod.thresholds.erase( std::unique( lod.thresholds.begin(), lod.thresholds.end() ), lod.thresholds.end() );
		lod.levels.assign( lod.thresholds.size() + 1, PatchLodLevel() );
		for ( size_t k = 0; k < lod.levels.size(); k++ )
		{
			// Level k: lodError at least thresholds[k-1], below thresholds[k].
			const float lodError = k == 0 ? 0.0f : lod.thresholds[k - 1];
			std::vector<int> widthTable( 1, 0 ), heightTable( 1, 0 );
			for ( int i = 1; i < lod.width - 1; i++ )
			{
				if ( lod.widthLodError[i] <= lodError ) widthTable.push_back( i );
			}
			widthTable.push_back( lod.width - 1 );
			for ( int i = 1; i < lod.height - 1; i++ )
			{
				if ( lod.heightLodError[i] <= lodError ) heightTable.push_back( i );
			}
			heightTable.push_back( lod.height - 1 );
			PatchLodLevel &level = lod.levels[k];
			level.full = (int)widthTable.size() == lod.width && (int)heightTable.size() == lod.height;
			if ( level.full )
			{
				continue;
			}
			// RB_SurfaceGrid's triangles over the kept rows and columns.
			level.firstIndex = (uint32_t)indexes.size();
			for ( size_t r = 0; r + 1 < heightTable.size(); r++ )
			{
				for ( size_t c = 0; c + 1 < widthTable.size(); c++ )
				{
					const uint32_t v2 = lod.vertBase + heightTable[r] * lod.width + widthTable[c];
					const uint32_t v1 = lod.vertBase + heightTable[r] * lod.width + widthTable[c + 1];
					const uint32_t v3 = lod.vertBase + heightTable[r + 1] * lod.width + widthTable[c];
					const uint32_t v4 = lod.vertBase + heightTable[r + 1] * lod.width + widthTable[c + 1];
					indexes.push_back( v2 ); indexes.push_back( v3 ); indexes.push_back( v1 );
					indexes.push_back( v1 ); indexes.push_back( v3 ); indexes.push_back( v4 );
				}
			}
			level.indexCount = (uint32_t)indexes.size() - level.firstIndex;
			added += level.indexCount;
		}
		lod.widthLodError.clear();
		lod.widthLodError.shrink_to_fit();
		lod.heightLodError.clear();
		lod.heightLodError.shrink_to_fit();
	}
	ri.Printf( PRINT_DEVELOPER, "rd-vulkan: %d patches, %d indices for their LOD levels\n", (int)s_patchLods.size(), (int)added );
}

// The index range a patch draws this frame. cam and forward are the view
// in the batch's own frame (an inline model's is its model space, as
// vanilla's backEnd.ori transform of the lodOrigin).
static void VK_PatchLodRange( int patchLod, const float cam[3], const float forward[3], uint32_t &firstIndex, uint32_t &indexCount )
{
	const PatchLod &lod = s_patchLods[patchLod];
	float lodError = 0.0f;
	if ( r_lodCurveError->value >= 0.0f )
	{
		const float delta[3] = { lod.origin[0] - cam[0], lod.origin[1] - cam[1], lod.origin[2] - cam[2] };
		float d = fabsf( DotProduct( delta, forward ) ) - lod.radius;
		if ( d < 1.0f )
		{
			d = 1.0f;
		}
		lodError = r_lodCurveError->value / d;
	}
	const size_t k = std::upper_bound( lod.thresholds.begin(), lod.thresholds.end(), lodError ) - lod.thresholds.begin();
	const PatchLodLevel &level = lod.levels[k];
	if ( !level.full )
	{
		firstIndex = level.firstIndex;
		indexCount = level.indexCount;
	}
}

// One drawable pass of a multi-stage world shader, resolved for one
// surface (VK_BuildWorldStagePasses).
struct WorldStagePass
{
	const vkShaderStage_t *stage;
	std::vector<image_t *> frames;	// empty for $lightmap/$whiteimage
	bool blend;			// stage blend, after the by-vertex collapse
	bool exactVertex;	// rgb+alpha from the vertex colour (by-vertex collapse)
	int index;			// the stage's place in the script
	int styleLayer = 0;	// see WorldSurfaceBatch::styleLayer
	int lightStyle = -1;
	image_t *styleImage = nullptr;	// that style's lightmap
};

// Resolves a shader's parsed stages into drawable passes for one surface,
// including rd-vanilla's FinishShader handling of `$lightmap` on a surface
// lit by vertex colours (lightmapNum == LIGHTMAP_BY_VERTEX, -3): a lightmap
// first stage is dropped and the next stage becomes opaque with
// `rgbGen exactVertex`; a later lightmap stage keeps its blend but takes the
// vertex colour. Any other surface without a lightmap gets a white image for
// `$lightmap`. Stages this renderer can't draw, or whose images are all
// missing, are left out.
static void VK_BuildWorldStagePasses( const std::vector<vkShaderStage_t> &stages, int lightmapNum,
	std::vector<WorldStagePass> &passes )
{
	passes.clear();
	int lmStage = -1;
	for ( size_t i = 0; i < stages.size(); i++ )
	{
		if ( stages[i].mapType == STAGEMAP_LIGHTMAP )
		{
			lmStage = (int)i;
			break;
		}
	}
	const bool byVertex = ( lightmapNum == -3 );
	for ( size_t i = 0; i < stages.size(); i++ )
	{
		const vkShaderStage_t &stage = stages[i];
		WorldStagePass pass;
		pass.stage = &stage;
		pass.blend = stage.blend;
		pass.exactVertex = false;
		pass.index = (int)i;
		if ( byVertex && lmStage == 0 )
		{
			if ( i == 0 )
			{
				continue;
			}
			if ( i == 1 )
			{
				pass.blend = false;
				pass.exactVertex = true;
			}
		}
		else if ( byVertex && (int)i == lmStage )
		{
			pass.exactVertex = true;
		}
		if ( stage.unsupported || stage.ss.type != SURFSPRITE_TYPE_NONE )
		{
			continue;
		}
		if ( stage.mapType == STAGEMAP_IMAGE )
		{
			for ( const std::string &path : stage.images )
			{
				image_t *img = VK_FindImage( path.c_str() );
				if ( img )
				{
					pass.frames.push_back( img );
				}
			}
			if ( pass.frames.empty() )
			{
				continue;
			}
		}
		else if ( stage.mapType == STAGEMAP_VIDEO )
		{
			// One cinematic per video name for the whole map; the pass
			// samples its scratch image like any other texture.
			auto it = s_worldVideos.find( stage.images[0] );
			int video = ( it != s_worldVideos.end() ) ? it->second : VK_StartShaderVideo( stage.images[0].c_str() );
			if ( video < 0 )
			{
				continue;
			}
			s_worldVideos[stage.images[0]] = video;
			pass.frames.push_back( VK_GetScratchImage( video ) );
		}
		passes.push_back( pass );
	}
}

// rd-vanilla's per-stage hardware-fog colour choice (FinishShader's "hw fog"
// block, tr_shader.cpp; used by RB_IterateStagesGeneric whenever the global
// fog is drawn as GL fog, the default r_drawfog 2). Returns 0 to fog toward
// the fog's own colour, 1 toward black, 2 toward white.
static int VK_StageFogOverride( const WorldStagePass &pass, int index, bool nextIsLightmap )
{
	const vkShaderStage_t &stage = *pass.stage;
	const bool isLightmap = stage.mapType == STAGEMAP_LIGHTMAP;
	const VkBlendFactor src = pass.blend ? stage.srcBlend : VK_BLEND_FACTOR_ONE;
	const VkBlendFactor dst = pass.blend ? stage.dstBlend : VK_BLEND_FACTOR_ZERO;
	if ( !pass.blend )
	{
		if ( index > 0 )
		{
			return 2;
		}
		return ( isLightmap && nextIsLightmap ) ? 2 : 0;
	}
	if ( src == VK_BLEND_FACTOR_ONE && dst == VK_BLEND_FACTOR_ONE )
	{
		return 1;
	}
	if ( src == VK_BLEND_FACTOR_ZERO && dst == VK_BLEND_FACTOR_ZERO )
	{
		return 2;
	}
	if ( src == VK_BLEND_FACTOR_DST_COLOR && dst == VK_BLEND_FACTOR_ZERO )
	{
		return isLightmap ? 2 : 1;
	}
	if ( src == VK_BLEND_FACTOR_ONE && dst == VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR )
	{
		return 1;
	}
	return 0;
}

static image_t *VK_StyleLightmap( const dsurface_t &surf, int k )
{
	const int num = surf.lightmapStyles[k] < LS_UNUSED ? surf.lightmapNum[k] : -1;
	return num >= 0 && (size_t)num < s_lightmapImages.size() ? s_lightmapImages[num] : s_whiteLightmap;
}

// rd-vanilla's FinishShader for a surface with several light styles: after
// the shader's (first) lightmap stage, one more per further style, added on
// top in the style's current colour (CGEN_LIGHTMAPSTYLE). A style without a
// lightmap of its own is white there.
static void VK_AddLightStylePasses( const dsurface_t &surf, std::vector<WorldStagePass> &passes )
{
	static const vkShaderStage_t s_styleStage = []()
	{
		vkShaderStage_t stage;
		stage.mapType = STAGEMAP_LIGHTMAP;
		stage.blend = true;
		stage.srcBlend = stage.dstBlend = VK_BLEND_FACTOR_ONE;
		return stage;
	}();
	for ( size_t p = 0; p < passes.size(); p++ )
	{
		if ( passes[p].stage->mapType != STAGEMAP_LIGHTMAP )
		{
			continue;
		}
		for ( int k = 1; k < MAXLIGHTMAPS && surf.lightmapStyles[k] < LS_UNUSED; k++ )
		{
			WorldStagePass pass;
			pass.stage = &s_styleStage;
			pass.blend = true;
			pass.exactVertex = false;
			pass.index = -1;
			pass.styleLayer = k;
			pass.lightStyle = surf.lightmapStyles[k];
			pass.styleImage = VK_StyleLightmap( surf, k );
			passes.insert( passes.begin() + p + k, pass );
		}
		return;
	}
}

static bool VK_IsFilterBlend( const vkShaderStage_t &st )
{
	return ( st.srcBlend == VK_BLEND_FACTOR_DST_COLOR && st.dstBlend == VK_BLEND_FACTOR_ZERO ) ||
		( st.srcBlend == VK_BLEND_FACTOR_ZERO && st.dstBlend == VK_BLEND_FACTOR_SRC_COLOR );
}

// rd-vanilla's CollapseMultitexture for a `$lightmap` stage and an image
// stage, in either order: the first two stages become one, texture *
// lightmap, when the second multiplies onto the first and they agree in
// everything but their blend. In fog the picture depends on it: one stage is
// fogged once, in the fog's colour, where two would each be fogged and the
// second (toward black) would take the first one's fog away again.
static bool VK_CollapsesWithLightmap( const std::vector<WorldStagePass> &passes )
{
	if ( passes.size() < 2 || passes[0].index != 0 || passes[1].index != 1 || passes[0].exactVertex || passes[1].exactVertex )
	{
		return false;
	}
	const vkShaderStage_t &a = *passes[0].stage, &b = *passes[1].stage;
	const bool lightmapFirst = a.mapType == STAGEMAP_LIGHTMAP;
	if ( lightmapFirst == ( b.mapType == STAGEMAP_LIGHTMAP ) )
	{
		return false;
	}
	const vkShaderStage_t &lightmap = lightmapFirst ? a : b, &image = lightmapFirst ? b : a;
	if ( image.mapType != STAGEMAP_IMAGE || !lightmap.texMods.empty() || lightmap.turbAmplitude != 0.0f )
	{
		return false;
	}
	if ( !passes[1].blend || !VK_IsFilterBlend( b ) || ( passes[0].blend && !VK_IsFilterBlend( a ) ) )
	{
		return false;
	}
	if ( a.alphaFunc != b.alphaFunc || a.glow != b.glow || a.rgbGen != b.rgbGen || a.alphaGen != b.alphaGen ||
		a.alphaGenExplicit != b.alphaGenExplicit )
	{
		return false;
	}
	// Waves would have to be equal too; no shader has a pair of them.
	return a.rgbGen != STAGECOLOR_WAVE && a.alphaGen != STAGECOLOR_WAVE;
}

int VK_AnimMapFrame( const vkShaderStage_t *stage, int numFrames, float freq, float time, int entityIndex )
{
	const int frame = entityIndex >= 0 ? entityIndex : std::max( 0, (int)floorf( time * freq ) );
	return stage && stage->oneShotAnim ? std::min( frame, numFrames - 1 ) : frame % numFrames;
}

bool VK_StagesShareColor( const vkShaderStage_t &a, const vkShaderStage_t &b )
{
	if ( !b.blend || !VK_IsFilterBlend( b ) || ( a.blend && !VK_IsFilterBlend( a ) ) || a.alphaFunc != b.alphaFunc ||
		a.depthFunc != b.depthFunc || a.rgbGen != b.rgbGen || a.alphaGen != b.alphaGen ||
		a.rgbLightingDiffuse != b.rgbLightingDiffuse || a.rgbEntityColor != b.rgbEntityColor ||
		a.ss.type != SURFSPRITE_TYPE_NONE || b.ss.type != SURFSPRITE_TYPE_NONE || a.unsupported || b.unsupported )
	{
		return false;
	}
	const auto sameWave = []( const vkStageWave_t &x, const vkStageWave_t &y )
	{
		return x.func == y.func && x.base == y.base && x.amp == y.amp && x.phase == y.phase && x.freq == y.freq;
	};
	return ( a.rgbGen != STAGECOLOR_WAVE || sameWave( a.rgbWave, b.rgbWave ) ) &&
		( a.alphaGen != STAGECOLOR_WAVE || sameWave( a.alphaWave, b.alphaWave ) ) &&
		( !vk.overbrightBits || a.identityLight == b.identityLight );
}

// Whether a surface with several light styles can be drawn in one pass,
// texture * sum of its lightmaps (world_styles.frag), in place of a stage per
// style (VK_AddLightStylePasses): a plain lightmap, then a texture multiplied
// onto it. The passes are the shader's own. The other way round vanilla adds
// the further styles after the texture, which is another picture.
static bool VK_SumsLightStyles( const char *shaderName, const std::vector<WorldStagePass> &passes )
{
	if ( !VK_CollapsesWithLightmap( passes ) || VK_GetShaderDeforms( shaderName ) )
	{
		return false;
	}
	const vkShaderStage_t &lightmap = *passes[0].stage, &image = *passes[1].stage;
	return lightmap.mapType == STAGEMAP_LIGHTMAP && !passes[0].blend && image.srcBlend == VK_BLEND_FACTOR_DST_COLOR &&
		lightmap.rgbGen == STAGECOLOR_IDENTITY && image.alphaFunc == 0 && !image.glow && passes[1].frames.size() == 1 &&
		!image.tcGenEnvironment && !image.tcGenLightmap && image.turbAmplitude == 0.0f &&
		!( vk.overbrightBits && ( lightmap.identityLight || image.identityLight ) );
}

static VkDescriptorSet VK_GetStyleDescriptorSet( const dsurface_t &surf )
{
	std::array<image_t *, MAXLIGHTMAPS - 1> images;
	for ( int k = 1; k < MAXLIGHTMAPS; k++ )
	{
		images[k - 1] = VK_StyleLightmap( surf, k );
	}
	VkDescriptorSet &set = s_styleDescriptorSets[images];
	if ( set )
	{
		return set;
	}
	VkDescriptorSetAllocateInfo alloc = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	alloc.descriptorPool = vk.worldDescriptorPool;
	alloc.descriptorSetCount = 1;
	alloc.pSetLayouts = &vk.styleDescriptorSetLayout;
	VK_Check( vkAllocateDescriptorSets( vk.device, &alloc, &set ), "vkAllocateDescriptorSets (light styles)" );
	VkDescriptorImageInfo infos[MAXLIGHTMAPS - 1] = {};
	VkWriteDescriptorSet writes[MAXLIGHTMAPS - 1] = {};
	for ( int k = 0; k < MAXLIGHTMAPS - 1; k++ )
	{
		infos[k].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		infos[k].imageView = images[k]->view;
		infos[k].sampler = images[k]->mipLevels > 1 ? vk.worldSampler : vk.worldSamplerNoMip;
		writes[k] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
		writes[k].dstSet = set;
		writes[k].dstBinding = k;
		writes[k].descriptorCount = 1;
		writes[k].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		writes[k].pImageInfo = &infos[k];
	}
	vkUpdateDescriptorSets( vk.device, MAXLIGHTMAPS - 1, writes, 0, nullptr );
	return set;
}

static VkDescriptorSet VK_GetStageDescriptorSet( image_t *diffuse, image_t *lightmap, bool clamp )
{
	auto key = std::make_tuple( diffuse, lightmap, clamp );
	auto it = s_stageDescriptorSets.find( key );
	if ( it != s_stageDescriptorSets.end() )
	{
		return it->second;
	}
	VkDescriptorSet set = VK_BuildWorldDescriptorSet( vk.worldDescriptorPool, diffuse, lightmap, clamp );
	s_stageDescriptorSets[key] = set;
	return set;
}

// The light styles' sets hold lightmaps only, which have no mipmaps.
void VK_RewriteWorldDescriptorSets( void )
{
	for ( const auto &entry : s_stageDescriptorSets )
	{
		VK_WriteWorldDescriptorSet( entry.second, std::get<0>( entry.first ), std::get<1>( entry.first ), std::get<2>( entry.first ) );
	}
}

// ---- Surface sprites (rd-vanilla's tr_surfacesprites.cpp) ----------------
// Vertical/flattened sprites (grass, hanging vines) scattered over a
// surface whose shader has a `surfaceSprites` stage. Placement is a port of
// RB_DrawVerticalSurfaceSprites' per-triangle loop - same random table, same
// index stepping, so the same sprites land in the same places - done once at
// map load, since nothing in it depends on the frame. Each frame only the
// distance fade, fadeScale, idle sway and camera-facing quads are computed
// (VK_DrawWorldSurfaceSprites).
static const float s_ssRandomChart[256] = {
	0.6554f, 0.6909f, 0.4806f, 0.6218f, 0.5717f, 0.3896f, 0.0677f, 0.7356f,
	0.8333f, 0.1105f, 0.4445f, 0.8161f, 0.4689f, 0.0433f, 0.7152f, 0.0336f,
	0.0186f, 0.9140f, 0.1626f, 0.6553f, 0.8340f, 0.7094f, 0.2020f, 0.8087f,
	0.9119f, 0.8009f, 0.1339f, 0.8492f, 0.9173f, 0.5003f, 0.6012f, 0.6117f,
	0.5525f, 0.5787f, 0.1586f, 0.3293f, 0.9273f, 0.7791f, 0.8589f, 0.4985f,
	0.0883f, 0.8545f, 0.2634f, 0.4727f, 0.3624f, 0.1631f, 0.7825f, 0.0662f,
	0.6704f, 0.3510f, 0.7525f, 0.9486f, 0.4685f, 0.1535f, 0.1545f, 0.1121f,
	0.4724f, 0.8483f, 0.3833f, 0.1917f, 0.8207f, 0.3885f, 0.9702f, 0.9200f,
	0.8348f, 0.7501f, 0.6675f, 0.4994f, 0.0301f, 0.5225f, 0.8011f, 0.1696f,
	0.5351f, 0.2752f, 0.2962f, 0.7550f, 0.5762f, 0.7303f, 0.2835f, 0.4717f,
	0.1818f, 0.2739f, 0.6914f, 0.7748f, 0.7640f, 0.8355f, 0.7314f, 0.5288f,
	0.7340f, 0.6692f, 0.6813f, 0.2810f, 0.8057f, 0.0648f, 0.8749f, 0.9199f,
	0.1462f, 0.5237f, 0.3014f, 0.4994f, 0.0278f, 0.4268f, 0.7238f, 0.5107f,
	0.1378f, 0.7303f, 0.7200f, 0.3819f, 0.2034f, 0.7157f, 0.5552f, 0.4887f,
	0.0871f, 0.3293f, 0.2892f, 0.4545f, 0.0088f, 0.1404f, 0.0275f, 0.0238f,
	0.0515f, 0.4494f, 0.7206f, 0.2893f, 0.6060f, 0.5785f, 0.4182f, 0.5528f,
	0.9118f, 0.8742f, 0.3859f, 0.6030f, 0.3495f, 0.4550f, 0.9875f, 0.6900f,
	0.6416f, 0.2337f, 0.7431f, 0.9788f, 0.6181f, 0.2464f, 0.4661f, 0.7621f,
	0.7020f, 0.8203f, 0.8869f, 0.2145f, 0.7724f, 0.6093f, 0.6692f, 0.9686f,
	0.5609f, 0.0310f, 0.2248f, 0.2950f, 0.2365f, 0.1347f, 0.2342f, 0.1668f,
	0.3378f, 0.4330f, 0.2775f, 0.9901f, 0.7053f, 0.7266f, 0.4840f, 0.2820f,
	0.5733f, 0.4555f, 0.6049f, 0.0770f, 0.4760f, 0.6060f, 0.4159f, 0.3427f,
	0.1234f, 0.7062f, 0.8569f, 0.1878f, 0.9057f, 0.9399f, 0.8139f, 0.1407f,
	0.1794f, 0.9123f, 0.9493f, 0.2827f, 0.9934f, 0.0952f, 0.4879f, 0.5160f,
	0.4118f, 0.4873f, 0.3642f, 0.7470f, 0.0866f, 0.5172f, 0.6365f, 0.2676f,
	0.2407f, 0.7223f, 0.5761f, 0.1143f, 0.7137f, 0.2342f, 0.3353f, 0.6880f,
	0.2296f, 0.6023f, 0.6027f, 0.4138f, 0.5408f, 0.9859f, 0.1503f, 0.7238f,
	0.6054f, 0.2477f, 0.6804f, 0.1432f, 0.4540f, 0.9776f, 0.8762f, 0.7607f,
	0.9025f, 0.9807f, 0.0652f, 0.8661f, 0.7663f, 0.2586f, 0.3994f, 0.0335f,
	0.7328f, 0.0166f, 0.9589f, 0.4348f, 0.5493f, 0.7269f, 0.6867f, 0.6614f,
	0.6800f, 0.7804f, 0.5591f, 0.8381f, 0.0910f, 0.7573f, 0.8985f, 0.3083f,
	0.3188f, 0.8481f, 0.2356f, 0.6736f, 0.4770f, 0.4560f, 0.6266f, 0.4677f
};


// Builds sprite groups for one surface's sprite stages from its generated
// triangles (indices [firstIndex, end) into verts).
static void VK_BuildWorldSurfaceSprites( const std::vector<vkShaderStage_t> &stages, const std::vector<WorldVertex> &verts,
	const std::vector<uint32_t> &indexes, uint32_t firstIndex, int fogIndex )
{
	for ( const vkShaderStage_t &stage : stages )
	{
		const vkSurfaceSprite_t &ss = stage.ss;
		if ( ss.type != SURFSPRITE_TYPE_VERTICAL && ss.type != SURFSPRITE_TYPE_FLATTENED &&
			ss.type != SURFSPRITE_TYPE_ORIENTED )
		{
			continue;
		}
		const bool oriented = ( ss.type == SURFSPRITE_TYPE_ORIENTED );
		image_t *img = stage.images.empty() ? nullptr : VK_FindImage( stage.images[0].c_str() );
		if ( !img )
		{
			continue;
		}
		WorldSpriteGroup group;
		group.stage = &stage;
		group.descriptorSet = VK_GetStageDescriptorSet( img, s_whiteLightmap, stage.clamp );
		group.pipeline = VK_GetWorldStagePipeline( stage.blend, stage.srcBlend, stage.dstBlend, !stage.blend || stage.depthWrite, false );
		group.fogIndex = fogIndex;
		for ( int c = 0; c < 3; c++ )
		{
			group.mins[c] = 1e30f;
			group.maxs[c] = -1e30f;
		}
		std::unordered_map<uint32_t, uint16_t> localIndex;
		auto local = [&]( uint32_t vi ) -> uint16_t {
			auto it = localIndex.find( vi );
			if ( it != localIndex.end() )
			{
				return it->second;
			}
			const uint16_t li = (uint16_t)( group.vertPos.size() / 3 );
			group.vertPos.insert( group.vertPos.end(), verts[vi].pos, verts[vi].pos + 3 );
			localIndex[vi] = li;
			return li;
		};

		for ( size_t idx = firstIndex; idx + 2 < indexes.size(); idx += 3 )
		{
			const uint32_t vi[3] = { indexes[idx], indexes[idx + 1], indexes[idx + 2] };
			bool facingOk = true;
			for ( int k = 0; k < 3; k++ )
			{
				const float nz = verts[vi[k]].normal[2];
				if ( oriented )
				{
					// RB_DrawOrientedSurfaceSprites: upward-facing only,
					// near-flat with ssFaceup.
					if ( nz < ( ss.facing ? 0.99f : 0.5f ) )
					{
						facingOk = false;
					}
				}
				// Vertical: any non-normal facing is "hang down", like
				// rd-vanilla's `if (stage->ss->facing)`.
				else if ( ss.facing ? ( nz > -0.5f ) : ( nz < 0.5f ) )
				{
					facingOk = false;
				}
			}
			if ( !facingOk )
			{
				continue;
			}
			const float *v1 = verts[vi[0]].pos, *v2 = verts[vi[1]].pos, *v3 = verts[vi[2]].pos;
			const float vec1to2[2] = { v2[0] - v1[0], v2[1] - v1[1] };
			const float vec1to3[2] = { v3[0] - v1[0], v3[1] - v1[1] };
			const float triarea = fabsf( vec1to3[0] * vec1to2[1] - vec1to3[1] * vec1to2[0] );
			if ( triarea <= 1.0f )
			{
				continue;
			}
			const float step = ss.density / sqrtf( triarea );
			// rd-vanilla converts these float sums to a byte via int.
			uint8_t randomindex = (uint8_t)(int)( v1[0] + v1[1] + v2[0] + v2[1] + v3[0] + v3[1] );
			const uint8_t randominterval = (uint8_t)( (uint8_t)(int)( v1[0] + v2[1] + v3[2] ) | 0x03 );
			int rightvectorcount = 0;
			for ( float posi = 0.0f; posi < 1.0f; posi += step )
			{
				for ( float posj = 0.0f; posj < ( 1.0f - posi ); posj += step )
				{
					// Same draws as rd-vanilla's two loops, which step the
					// random index slightly differently.
					const float fa = posi + s_ssRandomChart[randomindex] * step;
					randomindex += randominterval;
					if ( oriented && fa > 1.0f )
					{
						continue;
					}
					const float fb = posj + s_ssRandomChart[randomindex] * step;
					randomindex += randominterval;
					if ( !oriented )
					{
						rightvectorcount = ( rightvectorcount + 1 ) & 3;
					}
					if ( fa > 1.0f || fb > ( 1.0f - fa ) )
					{
						continue;
					}
					const float fc = 1.0f - fa - fb;
					WorldSprite sp;
					sp.fadeRand = s_ssRandomChart[randomindex];
					randomindex += randominterval;
					if ( oriented )
					{
						randomindex += randominterval;
					}
					for ( int c = 0; c < 3; c++ )
					{
						sp.pos[c] = v1[c] * fa + v2[c] * fb + v3[c] * fc;
					}
					sp.light = verts[vi[0]].color[2] * fa + verts[vi[1]].color[2] * fb + verts[vi[2]].color[2] * fc;
					uint8_t randomindex2 = randomindex;
					sp.width = ss.width * ( 1.0f + ss.variance[0] * s_ssRandomChart[randomindex2] );
					sp.height = ss.height * ( 1.0f + ss.variance[1] * s_ssRandomChart[randomindex2++] );
					if ( s_ssRandomChart[randomindex2++] > 0.5f )
					{
						sp.width = -sp.width;
					}
					sp.skew[0] = sp.skew[1] = 0.0f;
					if ( !oriented && ss.vertSkew != 0.0f )
					{
						sp.skew[0] = sp.height * ( ( ss.vertSkew * 2.0f * s_ssRandomChart[randomindex2++] ) - ss.vertSkew );
						sp.skew[1] = sp.height * ( ( ss.vertSkew * 2.0f * s_ssRandomChart[randomindex2++] ) - ss.vertSkew );
					}
					sp.rightIndex = (uint8_t)rightvectorcount;
					sp.v[0] = local( vi[0] );
					sp.v[1] = local( vi[1] );
					sp.v[2] = local( vi[2] );
					sp.w[0] = fa;
					sp.w[1] = fb;
					sp.w[2] = fc;
					group.sprites.push_back( sp );
					const float reach = fabsf( sp.width ) + sp.height * ( 1.0f + ss.windIdle ) + 1.0f;
					for ( int c = 0; c < 3; c++ )
					{
						group.mins[c] = std::min( group.mins[c], sp.pos[c] - reach );
						group.maxs[c] = std::max( group.maxs[c], sp.pos[c] + reach );
					}
				}
			}
			if ( group.vertPos.size() / 3 > 60000 )
			{
				break;	// group-local indices are 16-bit
			}
		}
		if ( !group.sprites.empty() )
		{
			s_spriteGroups.push_back( std::move( group ) );
		}
	}
}

static float VK_DistanceToAABB( const float p[3], const float mins[3], const float maxs[3] )
{
	float d2 = 0.0f;
	for ( int c = 0; c < 3; c++ )
	{
		const float v = p[c] < mins[c] ? mins[c] - p[c] : ( p[c] > maxs[c] ? p[c] - maxs[c] : 0.0f );
		d2 += v * v;
	}
	return sqrtf( d2 );
}

static bool VK_AABBOutsideFrustum( const float mins[3], const float maxs[3], const float planes[6][4], int *outsidePlane = nullptr );

// Draws every visible sprite group (see VK_BuildWorldSurfaceSprites) with
// rd-vanilla's per-frame math: RB_DrawVerticalSurfaceSprites' distance fade
// (vertex alphas interpolated with the sprite's barycentric weights, a
// per-sprite random fade start, FADE_RANGE 250), fadeScale widening,
// R_SurfaceSpriteFrameUpdate's four view-right variants and range scale for
// a non-standard FOV, and RB_VerticalSurfaceSprite's quad with idle sway.
// Global wind is off (r_windSpeed defaults to 0) and weather wind points
// aren't modelled. worldPush is the world loop's last-pushed state; it's
// updated to what this pushes. Leaves the world vertex buffer bound again.
static void VK_DrawWorldSurfaceSprites( VkCommandBuffer cmd, const refdef_t *fd, const float planes[6][4],
	const vkWorldPushConstants_t &viewPush, vkWorldPushConstants_t &worldPush )
{
	if ( s_spriteGroups.empty() || !vk.spriteVertexBufferMapped || !r_surfaceSprites->integer || !r_drawworld->integer )
	{
		return;
	}
	// R_SurfaceSpriteFrameUpdate's range scale: shader fade ranges are tuned
	// for the first "normal" FOV seen; zoomed views scale them up.
	static float s_standardFovX = 0.0f;
	if ( s_standardFovX == 0.0f && fd->fov_x > 50.0f && fd->fov_x < 135.0f )
	{
		s_standardFovX = fd->fov_x;
	}
	float rangeScale = 1.0f;
	if ( s_standardFovX != 0.0f && fd->fov_x != s_standardFovX )
	{
		const float fov = std::min( fd->fov_x, 135.0f );
		rangeScale = tanf( s_standardFovX * 0.5f * (float)M_PI / 180.0f ) / tanf( fov * 0.5f * (float)M_PI / 180.0f );
	}
	const float *viewRight = fd->viewaxis[1];
	const float fwd[3] = { viewRight[1], -viewRight[0], 0.0f };	// cross( right, up )
	float rightVecs[4][3];
	const float rk[4][2] = { { 0.985f, 0.174f }, { 0.866f, -0.5f }, { 0.866f, 0.5f }, { 0.985f, -0.174f } };
	for ( int i = 0; i < 4; i++ )
	{
		for ( int c = 0; c < 3; c++ )
		{
			rightVecs[i][c] = viewRight[c] * rk[i][0] + fwd[c] * rk[i][1];
		}
	}
	const float timeMs = (float)fd->time;

	WorldVertex *out = (WorldVertex *)vk.spriteVertexBufferMapped;
	// This frame's write position, kept across the frame's scenes (the
	// buffer is read only when the frame is submitted).
	static uint32_t s_spriteCursor = 0;
	static uint64_t s_spriteCursorFrame = 0;
	if ( s_spriteCursorFrame != vk.frameSerial )
	{
		s_spriteCursorFrame = vk.frameSerial;
		s_spriteCursor = 0;
	}
	uint32_t &cursor = s_spriteCursor;
	std::vector<float> vertAlpha;
	bool drewAny = false;
	for ( const WorldSpriteGroup &group : s_spriteGroups )
	{
		const vkSurfaceSprite_t &ss = group.stage->ss;
		const float cutdist = ss.fadeMax * rangeScale;
		const float fadedist = ss.fadeDist * rangeScale;
		if ( cutdist <= fadedist || VK_DistanceToAABB( fd->vieworg, group.mins, group.maxs ) > cutdist ||
			VK_AABBOutsideFrustum( group.mins, group.maxs, planes ) )
		{
			continue;
		}
		const float cutdist2 = cutdist * cutdist, fadedist2 = fadedist * fadedist;
		const float invFadeDiff = 1.0f / ( cutdist2 - fadedist2 );
		const float faderange = std::min( 250.0f / ( cutdist - fadedist ), 1.0f );
		const size_t numVerts = group.vertPos.size() / 3;
		vertAlpha.resize( numVerts );
		for ( size_t i = 0; i < numVerts; i++ )
		{
			const float *vp = &group.vertPos[i * 3];
			const float dx = fd->vieworg[0] - vp[0], dy = fd->vieworg[1] - vp[1], dz = fd->vieworg[2] - vp[2];
			vertAlpha[i] = 1.0f - ( dx * dx + dy * dy + dz * dz - fadedist2 ) * invFadeDiff;
		}
		const bool additive = group.stage->blend && group.stage->srcBlend == VK_BLEND_FACTOR_ONE &&
			group.stage->dstBlend == VK_BLEND_FACTOR_ONE;
		const uint32_t first = cursor;
		for ( const WorldSprite &sp : group.sprites )
		{
			const float a1 = vertAlpha[sp.v[0]], a2 = vertAlpha[sp.v[1]], a3 = vertAlpha[sp.v[2]];
			if ( a1 <= 0.0f && a2 <= 0.0f && a3 <= 0.0f )
			{
				continue;
			}
			const float alphapos = a1 * sp.w[0] + a2 * sp.w[1] + a3 * sp.w[2];
			const float fadeStart = faderange + ( 1.0f - faderange ) * sp.fadeRand;
			float alpha = 1.0f - ( ( fadeStart - alphapos ) / faderange );
			if ( alpha <= 0.0f )
			{
				continue;
			}
			if ( cursor + 6 > SPRITE_VERTEX_BUFFER_CAPACITY )
			{
				break;
			}
			alpha = std::min( alpha, 1.0f );
			float light = sp.light;
			if ( additive )
			{
				// RB_DrawVerticalSurfaceSprites' additive case (light in
				// 0..255 there).
				light = ( 128.0f + sp.light * 255.0f * 0.5f ) * alpha / 255.0f;
				alpha = 1.0f;
			}
			float width = sp.width;
			if ( ss.fadeScale != 0.0f && alphapos < 1.0f )
			{
				width *= 1.0f + ss.fadeScale * ( 1.0f - alphapos );
			}
			const float height = sp.height;

			const float *loc = sp.pos;
			// SQuickSprite's texture coordinates per corner.
			const float uv[4][2] = { { 1.0f, 1.0f }, { 1.0f, 0.0f }, { 0.0f, 0.0f }, { 0.0f, 1.0f } };
			static const int order[6] = { 0, 1, 2, 0, 2, 3 };
			float corner[4][3];
			if ( ss.type == SURFSPRITE_TYPE_ORIENTED )
			{
				// RB_OrientedSurfaceSprite: a flat square just above the
				// ground (ssFaceup), else a full billboard.
				if ( ss.facing )
				{
					const float hw = width * 0.5f;
					const float sq[4][2] = { { hw, -hw }, { hw, hw }, { -hw, hw }, { -hw, -hw } };
					for ( int k = 0; k < 4; k++ )
					{
						corner[k][0] = loc[0] + sq[k][0];
						corner[k][1] = loc[1] + sq[k][1];
						corner[k][2] = loc[2] + 1.0f;
					}
				}
				else
				{
					for ( int c = 0; c < 3; c++ )
					{
						const float r = fd->viewaxis[1][c] * width * 0.5f;
						const float top = loc[c] + height * fd->viewaxis[2][c];
						corner[0][c] = loc[c] + r;
						corner[1][c] = top + r;
						corner[2][c] = top - r;
						corner[3][c] = loc[c] - r;
					}
				}
			}
			else
			{
			// RB_VerticalSurfaceSprite.
			float loc2[3];
			const float angle = ( loc[0] + loc[1] ) * 0.02f + timeMs * 0.0015f;
			const float sway = ss.windIdle > 0.0f ? height * ss.windIdle * 0.075f : 0.0f;
			loc2[0] = loc[0] + sp.skew[0] + cosf( angle ) * sway;
			loc2[1] = loc[1] + sp.skew[1] + sinf( angle ) * sway;
			loc2[2] = ss.facing ? loc[2] - height : loc[2] + height;
			float right[3];
			if ( ss.type == SURFSPRITE_TYPE_FLATTENED )
			{
				right[0] = sinf( DEG2RAD( loc[0] ) ) * width;
				right[1] = cosf( DEG2RAD( loc[0] ) ) * height;
				right[2] = 0.0f;
			}
			else
			{
				for ( int c = 0; c < 3; c++ )
				{
					right[c] = rightVecs[sp.rightIndex][c] * width * 0.5f;
				}
			}
			// Bottom right, top right, top left (nudged forward), bottom left.
			for ( int c = 0; c < 3; c++ )
			{
				corner[0][c] = loc[c] + right[c];
				corner[1][c] = loc2[c] + right[c];
				corner[2][c] = loc2[c] - right[c] + ( c < 2 ? fwd[c] * width * 0.2f : 0.0f );
				corner[3][c] = loc[c] - right[c];
			}
			}
			for ( int k = 0; k < 6; k++ )
			{
				const int ci = order[k];
				WorldVertex &v = out[cursor++];
				v.pos[0] = corner[ci][0];
				v.pos[1] = corner[ci][1];
				v.pos[2] = corner[ci][2];
				v.uv[0] = uv[ci][0];
				v.uv[1] = uv[ci][1];
				v.lightmapUV[0] = v.lightmapUV[1] = 0.0f;
				v.normal[0] = v.normal[1] = 0.0f;
				v.normal[2] = 1.0f;
				v.color[0] = v.color[1] = v.color[2] = light;
				v.color[3] = alpha;
			}
		}
		const uint32_t count = cursor - first;
		if ( count == 0 )
		{
			continue;
		}

		vkWorldPushConstants_t push = viewPush;
		push.uvScale[0] = 1.0f;
		push.uvScale[1] = 1.0f;
		push.uvScale[2] = 0.0f;
		push.camPos[3] = 0.0f;
		push.fogStart[1] = push.fogStart[2] = 0.0f;
		push.uvScale[3] = (float)group.stage->alphaFunc;
		push.turb[0] = push.turb[1] = 0.0f;
		push.lightDirPacked = s_laGoggles || r_fullbright->integer ? ( 64u << 24 ) : 0;	// vertex colour and alpha
		push.ambientPacked = 0;
		push.directedPacked = 0;
		if ( !VK_SurfaceFogPush( group.fogIndex, push.fogColor, push.fogColor[3], push.fogStart[0] ) )
		{
			push.fogColor[0] = push.fogColor[1] = push.fogColor[2] = push.fogColor[3] = 0.0f;
			push.fogStart[0] = 0.0f;
		}
		if ( group.pipeline != vk.lastBoundPipeline )
		{
			vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, group.pipeline );
			vk.lastBoundPipeline = group.pipeline;
		}
		if ( memcmp( &push, &worldPush, sizeof( push ) ) != 0 )
		{
			worldPush = push;
			vkCmdPushConstants( cmd, vk.worldPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
				0, sizeof( push ), &push );
		}
		vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipelineLayout, 0, 1, &group.descriptorSet, 0, nullptr );
		const VkDeviceSize offset = (VkDeviceSize)first * sizeof( WorldVertex );
		vkCmdBindVertexBuffers( cmd, 0, 1, &vk.spriteVertexBuffer, &offset );
		vkCmdDraw( cmd, count, 1, 0, 0 );
		VK_DebugBuffers( vk.spriteVertexBuffer, offset, VK_NULL_HANDLE );
		VK_DebugDraw( DEBUG_VERTEX_WORLD, push.mvp, 0, count );
		drewAny = true;
	}
	if ( drewAny )
	{
		const VkDeviceSize zero = 0;
		vkCmdBindVertexBuffers( cmd, 0, 1, &s_worldVertexBuffer, &zero );
	}
}

// Records a deform group for a surface just added (its batches are the last
// ones in s_worldSurfaces with this groupId). Autosprite surfaces get
// rd-vanilla's quad index pattern (RB_AddQuadStampExt: 0 1 3, 3 1 2), which
// the per-frame rebuild writes its vertices for; a surface that isn't made
// of 4-vertex quads keeps its geometry undeformed, where rd-vanilla errors.
static void VK_AddWorldDeformGroup( const std::vector<vkDeform_t> &deforms, int groupId, const std::vector<WorldVertex> &verts,
	std::vector<uint32_t> &indexes, uint32_t firstIndex )
{
	if ( firstIndex >= indexes.size() )
	{
		return;
	}
	uint32_t vMin = UINT32_MAX, vMax = 0;
	for ( size_t i = firstIndex; i < indexes.size(); i++ )
	{
		vMin = std::min( vMin, indexes[i] );
		vMax = std::max( vMax, indexes[i] );
	}
	const uint32_t numVerts = vMax - vMin + 1;
	const uint32_t numIndexes = (uint32_t)( indexes.size() - firstIndex );
	bool autosprite = false;
	for ( const vkDeform_t &d : deforms )
	{
		autosprite |= ( d.type == DEFORMV_AUTOSPRITE );
	}
	if ( autosprite )
	{
		if ( ( numVerts & 3 ) || numIndexes != ( numVerts >> 2 ) * 6 )
		{
			return;
		}
		for ( uint32_t q = 0; q < numVerts / 4; q++ )
		{
			const uint32_t b = vMin + q * 4;
			const uint32_t pattern[6] = { b, b + 1, b + 3, b + 3, b + 1, b + 2 };
			memcpy( &indexes[firstIndex + q * 6], pattern, sizeof( pattern ) );
		}
	}

	WorldDeformGroup group;
	group.deforms = &deforms;
	group.firstVertex = vMin;
	group.base.assign( verts.begin() + vMin, verts.begin() + vMax + 1 );
	for ( size_t i = firstIndex; i < indexes.size(); i++ )
	{
		group.indexes.push_back( indexes[i] - vMin );
	}
	group.bufferBase = 0;	// assigned once every group is known
	// The largest displacement any deform can cause, for culling.
	float reach = 0.0f;
	for ( const vkDeform_t &d : deforms )
	{
		switch ( d.type )
		{
		case DEFORMV_WAVE:
			reach += fabsf( d.wave.base ) + fabsf( d.wave.amp );
			break;
		case DEFORMV_BULGE:
			reach += fabsf( d.bulgeHeight );
			break;
		case DEFORMV_MOVE:
			reach += sqrtf( DotProduct( d.move, d.move ) ) * ( fabsf( d.wave.base ) + fabsf( d.wave.amp ) );
			break;
		case DEFORMV_AUTOSPRITE:
		case DEFORMV_AUTOSPRITE2:
			reach += 0.0f;	// handled below: whole quad size
			break;
		default:
			break;
		}
	}
	for ( int c = 0; c < 3; c++ )
	{
		group.mins[c] = 1e30f;
		group.maxs[c] = -1e30f;
	}
	for ( const WorldVertex &v : group.base )
	{
		for ( int c = 0; c < 3; c++ )
		{
			group.mins[c] = std::min( group.mins[c], v.pos[c] );
			group.maxs[c] = std::max( group.maxs[c], v.pos[c] );
		}
	}
	if ( autosprite )
	{
		// A quad turned to face the camera stays within its own size.
		float quadSize = 0.0f;
		for ( size_t q = 0; q + 3 < group.base.size(); q += 4 )
		{
			for ( int k = 1; k < 4; k++ )
			{
				float d[3];
				VectorSubtract( group.base[q].pos, group.base[q + k].pos, d );
				quadSize = std::max( quadSize, sqrtf( DotProduct( d, d ) ) );
			}
		}
		reach += quadSize;
	}
	for ( const vkDeform_t &d : deforms )
	{
		if ( d.type == DEFORMV_AUTOSPRITE2 )
		{
			reach += std::max( group.maxs[0] - group.mins[0], std::max( group.maxs[1] - group.mins[1], group.maxs[2] - group.mins[2] ) ) * 0.5f;
		}
	}
	for ( int c = 0; c < 3; c++ )
	{
		group.mins[c] -= reach;
		group.maxs[c] += reach;
	}

	const int index = (int)s_deformGroups.size();
	for ( auto it = s_worldSurfaces.rbegin(); it != s_worldSurfaces.rend() && it->groupId == groupId; ++it )
	{
		it->deformGroup = index;
		for ( int c = 0; c < 3; c++ )
		{
			it->mins[c] = std::min( it->mins[c], group.mins[c] );
			it->maxs[c] = std::max( it->maxs[c], group.maxs[c] );
		}
	}
	s_deformGroups.push_back( std::move( group ) );
}

// rd-vanilla's RB_DeformTessGeometry: deforms in order on n vertices.
void VK_ApplyVertexDeforms( const std::vector<vkDeform_t> &deforms, WorldVertex *out, size_t n,
	const uint32_t *indexes, size_t numIndexes, const float viewAxis[3][3], int timeMs )
{
	const float timeSeconds = (float)timeMs / 1000.0f;
	for ( const vkDeform_t &d : deforms )
	{
		switch ( d.type )
		{
		case DEFORMV_WAVE:
		{
			// RB_CalcDeformVertexes: along the normal, with the phase
			// offset by position (x + y + z) * spread unless frequency is 0.
			const float flat = VK_EvalStageWave( d.wave, timeSeconds );
			for ( size_t i = 0; i < n; i++ )
			{
				float scale = flat;
				if ( d.wave.freq != 0.0f )
				{
					vkStageWave_t w = d.wave;
					w.phase += ( out[i].pos[0] + out[i].pos[1] + out[i].pos[2] ) * d.spread;
					scale = VK_EvalStageWave( w, timeSeconds );
				}
				VectorMA( out[i].pos, scale, out[i].normal, out[i].pos );
			}
			break;
		}
		case DEFORMV_BULGE:
		{
			// RB_CalcBulgeVertexes: sin( s * width + time * speed ) * height.
			const float now = (float)timeMs * d.bulgeSpeed * 0.001f;
			for ( size_t i = 0; i < n; i++ )
			{
				const float scale = ( d.bulgeSpeed == 0.0f && d.bulgeWidth == 0.0f )
					? d.bulgeHeight : sinf( out[i].uv[0] * d.bulgeWidth + now ) * d.bulgeHeight;
				VectorMA( out[i].pos, scale, out[i].normal, out[i].pos );
			}
			break;
		}
		case DEFORMV_MOVE:
		{
			// RB_CalcMoveVertexes: the whole surface along vector * wave.
			const float scale = VK_EvalStageWave( d.wave, timeSeconds );
			for ( size_t i = 0; i < n; i++ )
			{
				VectorMA( out[i].pos, scale, d.move, out[i].pos );
			}
			break;
		}
		case DEFORMV_NORMAL:
		{
			// RB_CalcDeformNormals: noise-wiggled normals (env mapping,
			// specular).
			for ( size_t i = 0; i < n; i++ )
			{
				const float *xyz = out[i].pos;
				const float t = timeSeconds * d.wave.freq;
				out[i].normal[0] += d.wave.amp * R_NoiseGet4f( xyz[0] * 0.98f, xyz[1] * 0.98f, xyz[2] * 0.98f, t );
				out[i].normal[1] += d.wave.amp * R_NoiseGet4f( 100 + xyz[0] * 0.98f, xyz[1] * 0.98f, xyz[2] * 0.98f, t );
				out[i].normal[2] += d.wave.amp * R_NoiseGet4f( 200 + xyz[0] * 0.98f, xyz[1] * 0.98f, xyz[2] * 0.98f, t );
				VectorNormalize( out[i].normal );
			}
			break;
		}
		case DEFORMV_AUTOSPRITE:
		{
			// AutospriteDeform + RB_AddQuadStamp: each quad becomes a
			// camera-facing square of the same size around its centre,
			// UVs 0..1 (also used as lightmap UVs), first vertex's colour.
			const float *leftDir = viewAxis[1], *upDir = viewAxis[2];
			for ( size_t q = 0; q + 3 < n; q += 4 )
			{
				float mid[3], delta[3];
				for ( int c = 0; c < 3; c++ )
				{
					mid[c] = 0.25f * ( out[q].pos[c] + out[q + 1].pos[c] + out[q + 2].pos[c] + out[q + 3].pos[c] );
				}
				VectorSubtract( out[q].pos, mid, delta );
				const float radius = sqrtf( DotProduct( delta, delta ) ) * 0.707f;
				float color[4];
				memcpy( color, out[q].color, sizeof( color ) );
				const float sl[4] = { 1.0f, -1.0f, -1.0f, 1.0f };
				const float su[4] = { 1.0f, 1.0f, -1.0f, -1.0f };
				const float uvs[4][2] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };
				for ( int k = 0; k < 4; k++ )
				{
					WorldVertex &v = out[q + k];
					for ( int c = 0; c < 3; c++ )
					{
						v.pos[c] = mid[c] + sl[k] * leftDir[c] * radius + su[k] * upDir[c] * radius;
						v.normal[c] = -viewAxis[0][c];
					}
					v.uv[0] = v.lightmapUV[0] = uvs[k][0];
					v.uv[1] = v.lightmapUV[1] = uvs[k][1];
					memcpy( v.color, color, sizeof( color ) );
				}
			}
			break;
		}
		case DEFORMV_AUTOSPRITE2:
		{
			// Autosprite2Deform: pivot each quad about the centre line of
			// its long axis so its face turns toward the viewer.
			static const int edgeVerts[6][2] = { { 0, 1 }, { 0, 2 }, { 0, 3 }, { 1, 2 }, { 1, 3 }, { 2, 3 } };
			if ( !indexes )
			{
				break;
			}
			const float *forward = viewAxis[0];
			for ( size_t q = 0, idx = 0; q + 3 < n; q += 4, idx += 6 )
			{
				float lengths[2] = { 1e30f, 1e30f };
				int nums[2] = { 0, 0 };
				for ( int j = 0; j < 6; j++ )
				{
					float temp[3];
					VectorSubtract( out[q + edgeVerts[j][0]].pos, out[q + edgeVerts[j][1]].pos, temp );
					const float l = DotProduct( temp, temp );
					if ( l < lengths[0] )
					{
						nums[1] = nums[0];
						lengths[1] = lengths[0];
						nums[0] = j;
						lengths[0] = l;
					}
					else if ( l < lengths[1] )
					{
						nums[1] = j;
						lengths[1] = l;
					}
				}
				float mid[2][3];
				for ( int j = 0; j < 2; j++ )
				{
					const float *v1 = out[q + edgeVerts[nums[j]][0]].pos, *v2 = out[q + edgeVerts[nums[j]][1]].pos;
					for ( int c = 0; c < 3; c++ )
					{
						mid[j][c] = 0.5f * ( v1[c] + v2[c] );
					}
				}
				float major[3], minor[3];
				VectorSubtract( mid[1], mid[0], major );
				CrossProduct( major, forward, minor );
				VectorNormalize( minor );
				for ( int j = 0; j < 2; j++ )
				{
					const uint32_t a = (uint32_t)( q + edgeVerts[nums[j]][0] ), b = (uint32_t)( q + edgeVerts[nums[j]][1] );
					const float l = 0.5f * sqrtf( lengths[j] );
					// Keep the original winding: which way round this edge
					// appears in the quad's own triangles.
					int k = 0;
					for ( ; k < 5; k++ )
					{
						if ( idx + k + 1 < numIndexes && indexes[idx + k] == a && indexes[idx + k + 1] == b )
						{
							break;
						}
					}
					const float sgn = ( k == 5 ) ? 1.0f : -1.0f;
					float *v1 = out[a].pos, *v2 = out[b].pos;
					const float m[3] = { mid[j][0], mid[j][1], mid[j][2] };
					VectorMA( m, sgn * l, minor, v1 );
					VectorMA( m, -sgn * l, minor, v2 );
				}
			}
			break;
		}
		}
	}
}

// rd-vanilla's ComputeFinalVertexColor for a surface lit by vertex colours
// (which also makes them a step darker at full light: 255 * c >> 8).
static void VK_FinalVertexColor( const StyledVertex &v, float out[4] )
{
	if ( r_fullbright->integer )
	{
		out[0] = out[1] = out[2] = 1.0f;
		return;
	}
	uint32_t sum[3] = { 0, 0, 0 };
	for ( int k = 0; k < MAXLIGHTMAPS && v.styles[k] < LS_UNUSED; k++ )
	{
		for ( int c = 0; c < 3; c++ )
		{
			sum[c] += (uint32_t)v.color[k][c] * s_styleColors[v.styles[k]][c];
		}
	}
	for ( int c = 0; c < 3; c++ )
	{
		out[c] = std::min( sum[c] >> 8, 255u ) / 255.0f;
	}
}

// One deformed world surface for this frame: its base vertices, deformed,
// into its place in s_deformVertexBuffer.
static void VK_DeformWorldGroup( const WorldDeformGroup &group, const refdef_t *fd )
{
	if ( group.styled )
	{
		const int frame = vk.currentFrame;
		if ( s_styledValid[frame] && !memcmp( s_styledWith[frame], s_styleColors, sizeof( s_styleColors ) ) )
		{
			return;
		}
		memcpy( s_styledWith[frame], s_styleColors, sizeof( s_styleColors ) );
		s_styledValid[frame] = true;
		WorldVertex *styled = s_deformVertexBufferMapped + group.bufferBase;
		for ( size_t v = 0; v < s_styledVertices.size(); v++ )
		{
			VK_FinalVertexColor( s_styledVertices[v], styled[v].color );
		}
		return;
	}
	WorldVertex *out = s_deformVertexBufferMapped + group.bufferBase;
	memcpy( out, group.base.data(), group.base.size() * sizeof( WorldVertex ) );
	VK_ApplyVertexDeforms( *group.deforms, out, group.base.size(), group.indexes.data(), group.indexes.size(),
		fd->viewaxis, fd->time );
}

// rd-vanilla's dlight "dStage" (ProjectDlightTexture2): the first stage
// with a non-lightmap image, no tcMods and no environment/fog tcGen, that
// doesn't blend. Vanilla looks at the stages after CollapseMultitexture, so
// a `$lightmap` stage followed by a filter-blended texture (one stage there,
// lightmap and texture in its two bundles) counts too. Null: none.
static image_t *VK_WorldDlightImage( const std::vector<WorldStagePass> &passes, bool *clamp )
{
	for ( size_t k = 0; k < passes.size(); k++ )
	{
		const WorldStagePass &pass = passes[k];
		const vkShaderStage_t &st = *pass.stage;
		if ( st.mapType != STAGEMAP_IMAGE || pass.frames.empty() || st.tcGenEnvironment || st.tcGenLightmap ||
			!st.texMods.empty() || st.turbAmplitude != 0.0f || st.scrollS != 0.0f || st.scrollT != 0.0f ||
			st.scaleS != 1.0f || st.scaleT != 1.0f )
		{
			continue;
		}
		bool opaque = !pass.blend;
		if ( !opaque && k == 1 && !passes[0].blend && passes[0].stage->mapType == STAGEMAP_LIGHTMAP )
		{
			opaque = VK_IsFilterBlend( st );
		}
		if ( opaque )
		{
			*clamp = st.clamp;
			return pass.frames[0];
		}
	}
	return nullptr;
}

// A blend that scales what is already drawn by the stage or the stage by it.
static bool VK_MultipliesOnto( const vkShaderStage_t &st )
{
	return st.srcBlend == VK_BLEND_FACTOR_DST_COLOR || st.srcBlend == VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR ||
		st.dstBlend == VK_BLEND_FACTOR_SRC_COLOR;
}

// Appends one WorldSurfaceBatch per pass of a multi-stage surface - see
// WorldSurfaceBatch's multi-stage fields. lightmap is the surface's own
// lightmap image (s_whiteLightmap without one). lightStyles: it has more
// than one light style, so vanilla has a stage for each of them between the
// lightmap and the image, and collapses nothing. summed: that surface when
// VK_SumsLightStyles, the passes being without those stages; else null.
static void VK_AddWorldStageBatches( const std::vector<WorldStagePass> &passes, const char *shaderName, int groupId,
	uint32_t firstIndex, uint32_t indexCount, const float mins[3], const float maxs[3], int fogIndex, image_t *lightmap,
	bool lightStyles, const dsurface_t *summed )
{
	const bool twoSided = VK_GetShaderTwoSided( shaderName );
	const bool polygonOffset = VK_GetShaderPolygonOffset( shaderName );
	// Shader-level sort keys from the first pass, like rd-vanilla's sort
	// coming from stages[0]: unblended = opaque.
	const WorldStagePass &first = passes[0];
	const vkBlendMode_t groupBlend = !first.blend ? BLEND_OPAQUE :
		( first.stage->srcBlend == VK_BLEND_FACTOR_ONE && first.stage->dstBlend == VK_BLEND_FACTOR_ONE ) ? BLEND_ADDITIVE : BLEND_ALPHA;
	const bool groupDepthWrite = first.blend && first.stage->depthWrite;

	const bool collapse = summed || ( !lightStyles && VK_CollapsesWithLightmap( passes ) );
	const size_t firstBatch = s_worldSurfaces.size();
	const bool fades = first.blend && !VK_ShaderHasFogPass( shaderName );
	bool foggedLast = false;
	for ( size_t k = collapse ? 2 : 1; k < passes.size(); k++ )
	{
		foggedLast = foggedLast || ( !first.blend && passes[k].blend && VK_MultipliesOnto( *passes[k].stage ) );
	}
	for ( size_t k = collapse ? 1 : 0; k < passes.size(); k++ )
	{
		// The collapsed pair (drawn at k == 1) blends and is fogged as its
		// first stage; everything else comes from its image stage.
		const bool collapsed = collapse && k == 1;
		const WorldStagePass &pass = passes[collapsed ? 0 : k];
		const WorldStagePass &imagePass = collapsed && pass.stage->mapType == STAGEMAP_LIGHTMAP ? passes[1] : pass;
		const vkShaderStage_t &st = *imagePass.stage;
		WorldSurfaceBatch b = {};
		b.firstIndex = firstIndex;
		b.indexCount = indexCount;
		for ( int c = 0; c < 3; c++ )
		{
			b.mins[c] = mins[c];
			b.maxs[c] = maxs[c];
		}
		b.vertexLit = false;
		b.fogIndex = fogIndex;
		b.scrollS = st.scrollS;
		b.scrollT = st.scrollT;
		b.blendMode = groupBlend;
		b.needsBackdrop = pass.blend;	// VK_FindBackdropBatches refines both
		b.depthPrepass = !polygonOffset;
		b.scaleS = st.scaleS;
		b.scaleT = st.scaleT;
		b.envMap = st.tcGenEnvironment;
		b.alphaFunc = st.alphaFunc;
		b.turbAmplitude = st.turbAmplitude;
		b.turbPhase = st.turbPhase;
		b.turbFrequency = st.turbFrequency;
		b.depthWrite = groupDepthWrite;
		b.twoSided = twoSided;
		// Depth is written by unblended stages, and by blended ones only
		// with `depthWrite` - rd-vanilla's GLS_DEPTHMASK_TRUE rule.
		b.pipeline = VK_GetWorldStagePipeline( pass.blend, pass.stage->srcBlend, pass.stage->dstBlend,
			!pass.blend || pass.stage->depthWrite, !twoSided,
			polygonOffset, false, st.alphaFunc != 0, collapsed ? (int)STAGEDEPTH_LEQUAL : st.depthFunc );
		if ( collapsed && summed )
		{
			b.pipeline = VK_GetWorldStylesPipeline( !twoSided, polygonOffset );
			b.styleSet = VK_GetStyleDescriptorSet( *summed );
			for ( int s = 1; s < MAXLIGHTMAPS && summed->lightmapStyles[s] < LS_UNUSED; s++ )
			{
				b.sumStyles[s - 1] = summed->lightmapStyles[s];
			}
		}
		b.stage = &st;
		b.groupId = groupId;
		b.stageIndex = (int)k;

		// Colour sources. rd-vanilla: rgbGen vertex/exactVertex take the
		// vertex colour *including its alpha* unless an alphaGen says
		// otherwise; every other rgbGen gives alpha 1 by default.
		b.stageFlags = 0;
		if ( k == 1 && !collapse && passes[0].index == 0 && pass.index == 1 && !passes[0].exactVertex && !pass.exactVertex &&
			VK_StagesShareColor( *passes[0].stage, st ) )
		{
			b.stageFlags = 3u;	// white: the first stage had the colour
		}
		else if ( !pass.exactVertex && st.rgbLightingDiffuse )
		{
			// Vanilla has entity light for entities only: tr.worldEntity's is
			// never set, so RB_CalcDiffuseColor gives 0, for the alpha too
			// unless there is an alphaGen. Props baked into the map show it:
			// lamps black but for their glow, no glass, no grass_b.
			b.stageFlags = 3u;
			b.stageColor[0] = b.stageColor[1] = b.stageColor[2] = 0.0f;
			if ( !st.alphaGenExplicit || st.alphaGen == STAGECOLOR_IDENTITY )
			{
				b.stageColor[3] = 0.0f;
			}
			else if ( st.alphaGen == STAGECOLOR_CONST )
			{
				b.stageColor[3] = st.alphaConst;
			}
		}
		else if ( !pass.exactVertex )
		{
			b.identityLight = vk.overbrightBits && st.rgbGen != STAGECOLOR_WAVE &&
				( st.identityLight || ( collapsed && passes[0].stage->identityLight ) );
			if ( st.rgbGen != STAGECOLOR_VERTEX )
			{
				b.stageFlags |= 1u;
				if ( st.rgbGen == STAGECOLOR_CONST )
				{
					b.stageColor[0] = st.rgbConst[0];
					b.stageColor[1] = st.rgbConst[1];
					b.stageColor[2] = st.rgbConst[2];
				}
				else if ( st.rgbGen == STAGECOLOR_WAVE )
				{
					b.rgbWave = true;
					b.rgbWaveParams = st.rgbWave;
				}
			}
			const bool alphaFromVertex = st.alphaGenExplicit ? ( st.alphaGen == STAGECOLOR_VERTEX ) : ( st.rgbGen == STAGECOLOR_VERTEX );
			if ( !alphaFromVertex )
			{
				b.stageFlags |= 2u;
				if ( st.alphaGen == STAGECOLOR_CONST )
				{
					b.stageColor[3] = st.alphaConst;
				}
				else if ( st.alphaGen == STAGECOLOR_WAVE )
				{
					b.alphaWave = true;
					b.alphaWaveParams = st.alphaWave;
				}
			}
		}

		const bool nextIsLightmap = k + 1 < passes.size() && passes[k + 1].stage->mapType == STAGEMAP_LIGHTMAP;
		// (0 for a sum of light styles: world_styles.frag knows its parts' colours.)
		b.fogOverride = VK_StageFogOverride( pass, collapsed ? 0 : (int)k, !collapsed && nextIsLightmap );

		// The shared world.frag computes texture * lightmap * colour: a
		// collapsed pair is just that. Otherwise an image stage pairs its image with a white lightmap, a $lightmap
		// stage pairs a white image with the surface's lightmap (sampled
		// with the lightmap UVs), and $whiteimage is white * white.
		if ( pass.lightStyle >= 0 )
		{
			b.descriptorSet = VK_GetStageDescriptorSet( s_whiteLightmap, pass.styleImage, false );
			b.lightStyle = pass.lightStyle;
			b.styleLayer = pass.styleLayer;
			b.stageFlags = 3u;
			b.lightmap = pass.styleImage;
		}
		else if ( st.mapType == STAGEMAP_LIGHTMAP )
		{
			b.lightmap = lightmap;
			b.descriptorSet = VK_GetStageDescriptorSet( s_whiteLightmap, lightmap, false );
		}
		else if ( st.mapType == STAGEMAP_WHITE )
		{
			b.descriptorSet = VK_GetStageDescriptorSet( s_whiteLightmap, s_whiteLightmap, false );
		}
		else
		{
			// Image, animMap frames, or a video's scratch image (clamped,
			// like rd-vanilla's GL_CLAMP scratch images).
			const bool clamp = st.clamp || st.mapType == STAGEMAP_VIDEO;
			for ( image_t *frame : imagePass.frames )
			{
				b.animFrames.push_back( VK_GetStageDescriptorSet( frame, collapsed ? lightmap : s_whiteLightmap, clamp ) );
			}
			b.descriptorSet = b.animFrames[0];
			b.lightmap = collapsed ? lightmap : nullptr;
			if ( b.animFrames.size() > 1 )
			{
				b.animFreq = st.animFreq;
			}
			else
			{
				b.animFrames.clear();
			}
		}
		if ( b.lightmap == s_whiteLightmap )
		{
			b.lightmap = nullptr;	// lit by its vertices
		}
		b.foggedLast = foggedLast;
		b.fogFade = fades ? VK_StageFogFade( st ) : -1;
		s_worldSurfaces.push_back( b );
	}
	if ( foggedLast )
	{
		// The first stage again, for its alpha test.
		WorldSurfaceBatch b = s_worldSurfaces[firstBatch];
		b.foggedLast = false;
		b.fogPass = true;
		b.lightmap = nullptr;
		b.needsBackdrop = true;	// it blends
		b.pipeline = VK_FogPassPipeline( !twoSided, polygonOffset, b.alphaFunc != 0 );
		b.styleSet = VK_NULL_HANDLE;
		b.fogOverride = 0;
		b.stageIndex = (int)passes.size();
		s_worldSurfaces.push_back( b );
	}
}

// A surface with several light styles, while the map loads.
struct StyledVertexSource
{
	StyledVertex lit;
	float lm[MAXLIGHTMAPS][2];
};
struct StyledSurface
{
	int groupId;
	bool vertexLit;
	uint32_t firstIndex, indexCount, firstVertex;
	int patchLod;
	std::vector<StyledVertexSource> verts;
};

// Moves the vertices of all surfaces with several light styles to the end of
// the world's, so that one vertex offset serves all of a kind and their draws
// still merge. The lightmapped ones come once per lightmap, each time with
// that lightmap's coordinates (WorldSurfaceBatch::styleLayer); the vertex-lit
// ones become one WorldDeformGroup, relit when a style changes.
static void VK_PlaceStyledSurfaces( const std::vector<StyledSurface> &surfaces, std::vector<WorldVertex> &verts,
	std::vector<uint32_t> &indexes )
{
	std::unordered_map<int, bool> deformed;
	for ( const WorldSurfaceBatch &b : s_worldSurfaces )
	{
		deformed[b.groupId] = b.deformGroup >= 0;
	}
	int counts[2] = { 0, 0 };
	std::unordered_map<int, bool> relit;
	for ( int vertexLit = 0; vertexLit < 2; vertexLit++ )
	{
		std::vector<const StyledSurface *> placed;
		const uint32_t base = (uint32_t)verts.size();
		for ( const StyledSurface &s : surfaces )
		{
			// (No map has a deformed one; it would keep its style 0 look.)
			auto it = deformed.find( s.groupId );
			if ( s.vertexLit != ( vertexLit != 0 ) || it == deformed.end() || it->second )
			{
				continue;
			}
			const uint32_t at = (uint32_t)verts.size();
			for ( size_t v = 0; v < s.verts.size(); v++ )
			{
				const WorldVertex vertex = verts[s.firstVertex + v];
				verts.push_back( vertex );
			}
			for ( uint32_t i = s.firstIndex; i < s.firstIndex + s.indexCount; i++ )
			{
				indexes[i] = indexes[i] - s.firstVertex + at;
			}
			if ( s.patchLod >= 0 )
			{
				s_patchLods[s.patchLod].vertBase = at;
			}
			placed.push_back( &s );
		}
		counts[vertexLit] = (int)placed.size();
		if ( placed.empty() )
		{
			continue;
		}
		const uint32_t size = (uint32_t)verts.size() - base;
		if ( vertexLit )
		{
			WorldDeformGroup group;
			group.deforms = nullptr;
			group.firstVertex = base;
			group.base.assign( verts.begin() + base, verts.end() );
			group.bufferBase = 0;
			VectorClear( group.mins );
			VectorClear( group.maxs );
			group.styled = true;
			for ( const StyledSurface *s : placed )
			{
				for ( const StyledVertexSource &v : s->verts )
				{
					s_styledVertices.push_back( v.lit );
				}
				relit[s->groupId] = true;
			}
			for ( WorldSurfaceBatch &b : s_worldSurfaces )
			{
				if ( relit.count( b.groupId ) )
				{
					b.deformGroup = (int)s_deformGroups.size();
				}
			}
			s_deformGroups.push_back( std::move( group ) );
			continue;
		}
		s_styleLayerSize = size;
		for ( int k = 1; k < MAXLIGHTMAPS; k++ )
		{
			uint32_t at = base;
			for ( const StyledSurface *s : placed )
			{
				for ( const StyledVertexSource &v : s->verts )
				{
					WorldVertex vertex = verts[at++];
					if ( v.lit.styles[k] < LS_UNUSED )
					{
						vertex.lightmapUV[0] = v.lm[k][0];
						vertex.lightmapUV[1] = v.lm[k][1];
					}
					verts.push_back( vertex );
				}
			}
		}
	}
	if ( counts[0] || counts[1] )
	{
		ri.Printf( PRINT_ALL, "rd-vulkan: %d lightmapped and %d vertex-lit surface(s) with several light styles\n",
			counts[0], counts[1] );
	}
}

// Sets WorldSurfaceBatch::needsBackdrop. A surface's batches are consecutive
// and in stage order here.
static void VK_FindBackdropBatches( void )
{
	int groupId = -1;
	bool covered = false;	// an earlier pass of this surface wrote every pixel
	for ( WorldSurfaceBatch &b : s_worldSurfaces )
	{
		if ( b.groupId != groupId )
		{
			groupId = b.groupId;
			covered = false;
		}
		const bool blends = b.stage ? b.needsBackdrop : b.blendMode != BLEND_OPAQUE;
		b.needsBackdrop = blends && !covered;
		// A single-pass batch only has a pipeline of its own for a polygon
		// offset or as a fog volume's surface.
		const bool plain = b.stage ? b.depthPrepass : b.pipeline == VK_NULL_HANDLE;
		b.depthPrepass = plain && !blends && !covered && b.alphaFunc == 0 && !b.forceSight &&
			( b.deformGroup < 0 || s_deformGroups[b.deformGroup].styled );
		covered = covered || ( !blends && b.alphaFunc == 0 );
	}
}

// Groups surfaces (all batches of one surface share groupId and its index
// range) whose batches draw with identical state - every field the draw
// reads - and rewrites the index buffer so each group's ranges are
// contiguous, in their original order. Batches get their group's number as
// stateGroup and their new firstIndex. Indices no batch references (they
// were only used at load, by surface sprites) are dropped.
static void VK_GroupWorldSurfacesByState( std::vector<uint32_t> &indexes )
{
	struct BatchStateKey
	{
		VkPipeline pipeline;
		VkDescriptorSet descriptorSet, firstAnimFrame, styleSet;
		const vkShaderStage_t *stage;
		size_t animFrameCount;
		float animFreq, scrollS, scrollT, scaleS, scaleT, turb[3], stageColor[4];
		uint32_t stageFlags;
		int blendMode, alphaFunc, fogIndex, fogOverride, deformGroup, bmodel, stageIndex, lightStyle, styleLayer, fogFade, sumStyles[MAXLIGHTMAPS - 1];
		uint8_t vertexLit, envMap, depthWrite, twoSided, rgbWave, alphaWave, forceSight, foggedLast, fogPass, identityLight;
	};
	std::vector<int> groupOrder;							// groupIds in first-appearance order
	std::unordered_map<int, std::string> groupKeys;
	for ( const WorldSurfaceBatch &b : s_worldSurfaces )
	{
		BatchStateKey k;
		memset( &k, 0, sizeof( k ) );						// padding bytes are part of the key
		k.pipeline = b.pipeline;
		k.descriptorSet = b.descriptorSet;
		k.firstAnimFrame = b.animFrames.empty() ? VK_NULL_HANDLE : b.animFrames[0];
		k.stage = b.stage;
		k.animFrameCount = b.animFrames.size();
		k.animFreq = b.animFreq;
		k.scrollS = b.scrollS; k.scrollT = b.scrollT; k.scaleS = b.scaleS; k.scaleT = b.scaleT;
		k.turb[0] = b.turbAmplitude; k.turb[1] = b.turbPhase; k.turb[2] = b.turbFrequency;
		memcpy( k.stageColor, b.stageColor, sizeof( k.stageColor ) );
		k.stageFlags = b.stageFlags;
		k.blendMode = b.blendMode; k.alphaFunc = b.alphaFunc; k.fogIndex = b.fogIndex; k.fogOverride = b.fogOverride;
		// A deformed surface draws from its own vertex copy: never merged.
		// Relit ones share one copy.
		k.deformGroup = b.deformGroup < 0 ? -1 : s_deformGroups[b.deformGroup].styled ? -2 : b.groupId;
		k.lightStyle = b.lightStyle; k.styleLayer = b.styleLayer;
		k.styleSet = b.styleSet;
		memcpy( k.sumStyles, b.sumStyles, sizeof( k.sumStyles ) );
		k.bmodel = b.bmodel; k.stageIndex = b.stageIndex;
		k.vertexLit = b.vertexLit; k.envMap = b.envMap; k.depthWrite = b.depthWrite; k.twoSided = b.twoSided;
		k.rgbWave = b.rgbWave; k.alphaWave = b.alphaWave; k.forceSight = b.forceSight;
		k.foggedLast = b.foggedLast; k.fogPass = b.fogPass; k.fogFade = b.fogFade;
		k.identityLight = b.identityLight;
		auto it = groupKeys.find( b.groupId );
		if ( it == groupKeys.end() )
		{
			groupOrder.push_back( b.groupId );
			it = groupKeys.emplace( b.groupId, std::string() ).first;
		}
		it->second.append( (const char *)&k, sizeof( k ) );
	}

	// Batches of a surface are consecutive and in stage order here (they
	// were appended together), so each surface's key is its stages' keys in
	// order.
	std::unordered_map<std::string, int> keyGroup;
	std::unordered_map<int, int> surfaceGroup;
	for ( int groupId : groupOrder )
	{
		auto inserted = keyGroup.emplace( groupKeys[groupId], (int)keyGroup.size() );
		surfaceGroup[groupId] = inserted.first->second;
	}

	std::unordered_map<int, std::pair<uint32_t, uint32_t>> surfaceRange;	// groupId -> old first, count
	for ( const WorldSurfaceBatch &b : s_worldSurfaces )
	{
		surfaceRange.emplace( b.groupId, std::make_pair( b.firstIndex, b.indexCount ) );
	}
	std::vector<int> sortedSurfaces = groupOrder;
	std::stable_sort( sortedSurfaces.begin(), sortedSurfaces.end(),
		[&]( int a, int b ) { return surfaceGroup[a] < surfaceGroup[b]; } );

	std::vector<uint32_t> regrouped;
	regrouped.reserve( indexes.size() );
	std::unordered_map<int, uint32_t> newFirst;
	for ( int groupId : sortedSurfaces )
	{
		const auto &range = surfaceRange[groupId];
		newFirst[groupId] = (uint32_t)regrouped.size();
		regrouped.insert( regrouped.end(), indexes.begin() + range.first, indexes.begin() + range.first + range.second );
	}
	for ( WorldSurfaceBatch &b : s_worldSurfaces )
	{
		b.firstIndex = newFirst[b.groupId];
		b.stateGroup = surfaceGroup[b.groupId];
	}
	ri.Printf( PRINT_DEVELOPER, "rd-vulkan: %d surfaces in %d draw-state groups\n", (int)groupOrder.size(), (int)keyGroup.size() );
	indexes.swap( regrouped );
}

// ---------------------------------------------------------------------------
// PVS: which BSP surfaces a view can see, as rd-vanilla's R_MarkLeaves /
// R_RecursiveWorldNode decide it - the leaves whose cluster is in the view
// cluster's PVS row and whose area isn't closed off in the refdef's area mask
// (doors), and their surfaces. Without visibility data, or with the view in
// no cluster (outside the map), everything is visible, as in vanilla.
// Recomputed only when the view cluster or the area mask changes. Besides
// the speed, this is what keeps a sky portal's view (its camera sits in a
// sealed room of the map) to that room, as in vanilla.
// ---------------------------------------------------------------------------
// For tr_marks.cpp: a patch's grid as rd-vanilla's R_SubdividePatchToGrid
// makes it, positions and normals only (3 floats each, row-major).
bool VK_SubdividePatchPositions( int width, int height, const drawVert_t *controlPoints,
	std::vector<float> &xyz, std::vector<float> &normals, int &gridWidth, int &gridHeight )
{
	std::vector<PatchVert> points( (size_t)width * height );
	for ( size_t p = 0; p < points.size(); p++ )
	{
		PatchVert &dst = points[p];
		memset( &dst, 0, sizeof( dst ) );
		VectorCopy( controlPoints[p].xyz, dst.xyz );
		VectorCopy( controlPoints[p].normal, dst.normal );
		dst.st[0] = controlPoints[p].st[0];
		dst.st[1] = controlPoints[p].st[1];
	}
	std::vector<PatchVert> grid;
	if ( !VK_SubdividePatchToGrid( width, height, points.data(), grid, gridWidth, gridHeight ) )
	{
		return false;
	}
	xyz.resize( grid.size() * 3 );
	normals.resize( grid.size() * 3 );
	for ( size_t v = 0; v < grid.size(); v++ )
	{
		VectorCopy( grid[v].xyz, &xyz[v * 3] );
		VectorCopy( grid[v].normal, &normals[v * 3] );
	}
	return true;
}

struct VisNode
{
	int planeNum;
	int children[2];	// negative: -(leaf + 1)
};
struct VisLeaf
{
	int cluster;
	int area;
	int firstLeafSurface;
	int numLeafSurfaces;
};
static std::vector<dplane_t> s_visPlanes;
static std::vector<VisNode> s_visNodes;
static std::vector<VisLeaf> s_visLeafs;
static std::vector<int> s_visLeafSurfaces;
static std::vector<byte> s_visData;	// numClusters rows of clusterBytes
static int s_visNumClusters = 0;
static int s_visClusterBytes = 0;

static void VK_LoadVis( const byte *base, const dheader_t *header, int numSurfaces )
{
	auto lump = [&]( int index ) { return base + header->lumps[index].fileofs; };
	auto count = [&]( int index, size_t size ) { return (size_t)header->lumps[index].filelen / size; };
	const dplane_t *planes = (const dplane_t *)lump( LUMP_PLANES );
	s_visPlanes.assign( planes, planes + count( LUMP_PLANES, sizeof( dplane_t ) ) );
	const dnode_t *nodes = (const dnode_t *)lump( LUMP_NODES );
	s_visNodes.resize( count( LUMP_NODES, sizeof( dnode_t ) ) );
	for ( size_t i = 0; i < s_visNodes.size(); i++ )
	{
		s_visNodes[i] = { nodes[i].planeNum, { nodes[i].children[0], nodes[i].children[1] } };
	}
	const dleaf_t *leafs = (const dleaf_t *)lump( LUMP_LEAFS );
	s_visLeafs.resize( count( LUMP_LEAFS, sizeof( dleaf_t ) ) );
	for ( size_t i = 0; i < s_visLeafs.size(); i++ )
	{
		s_visLeafs[i] = { leafs[i].cluster, leafs[i].area, leafs[i].firstLeafSurface, leafs[i].numLeafSurfaces };
	}
	const int *leafSurfaces = (const int *)lump( LUMP_LEAFSURFACES );
	s_visLeafSurfaces.assign( leafSurfaces, leafSurfaces + count( LUMP_LEAFSURFACES, sizeof( int ) ) );
	s_visData.clear();
	s_visNumClusters = s_visClusterBytes = 0;
	if ( header->lumps[LUMP_VISIBILITY].filelen > 8 )
	{
		const int *vis = (const int *)lump( LUMP_VISIBILITY );
		s_visNumClusters = vis[0];
		s_visClusterBytes = vis[1];
		const byte *rows = (const byte *)( vis + 2 );
		const size_t size = (size_t)s_visNumClusters * s_visClusterBytes;
		if ( size + 8 <= (size_t)header->lumps[LUMP_VISIBILITY].filelen )
		{
			s_visData.assign( rows, rows + size );
		}
		else
		{
			s_visNumClusters = s_visClusterBytes = 0;
		}
	}
	VK_ResetPvsViews( numSurfaces );
}

static void VK_ClearVis( void )
{
	s_visPlanes.clear();
	s_visNodes.clear();
	s_visLeafs.clear();
	s_visLeafSurfaces.clear();
	s_visData.clear();
	VK_ResetPvsViews( 0 );
	s_visNumClusters = s_visClusterBytes = 0;
}

// R_PointInLeaf: the leaf, or -1 without nodes.
static int VK_PointInLeaf( const vec3_t p )
{
	if ( s_visNodes.empty() )
	{
		return -1;
	}
	int node = 0;
	while ( node >= 0 )
	{
		const VisNode &n = s_visNodes[node];
		const dplane_t &plane = s_visPlanes[n.planeNum];
		const float d = DotProduct( p, plane.normal ) - plane.dist;
		node = d > 0 ? n.children[0] : n.children[1];
	}
	return -( node + 1 );
}

// rd-vanilla's R_inPVS: whether p2's cluster is in the collision model's PVS
// row for p1's cluster (ri.CM_ClusterPVS, like vanilla). Without a world,
// everything is visible. A p2 outside every cluster (in solid) is not;
// vanilla reads the byte before the row for it.
qboolean R_inPVS( vec3_t p1, vec3_t p2 )
{
	const int leaf1 = VK_PointInLeaf( p1 );
	const int leaf2 = VK_PointInLeaf( p2 );
	if ( leaf1 < 0 || leaf2 < 0 )
	{
		return qtrue;
	}
	const int cluster2 = s_visLeafs[leaf2].cluster;
	if ( cluster2 < 0 )
	{
		return qfalse;
	}
	const byte *vis = ri.CM_ClusterPVS( s_visLeafs[leaf1].cluster );
	if ( !vis )
	{
		return qtrue;
	}
	return ( vis[cluster2 >> 3] & ( 1 << ( cluster2 & 7 ) ) ) ? qtrue : qfalse;
}

static void VK_MarkVisibleSurfaces( const refdef_t *fd )
{
	if ( s_pvsViews[s_pvsView].surfaces.empty() || r_lockpvs->integer )
	{
		return;
	}
	const int leaf = VK_PointInLeaf( fd->vieworg );
	int cluster = ( leaf >= 0 && leaf < (int)s_visLeafs.size() ) ? s_visLeafs[leaf].cluster : -1;
	vk_pc.viewCluster = cluster;
	static int s_shownCluster = -2;
	if ( !r_showcluster->integer )
	{
		s_shownCluster = -2;
	}
	else if ( cluster != s_shownCluster )
	{
		s_shownCluster = cluster;
		ri.Printf( PRINT_ALL, "cluster:%i  area:%i\n", cluster, leaf >= 0 && leaf < (int)s_visLeafs.size() ? s_visLeafs[leaf].area : -1 );
	}
	if ( r_novis->integer )
	{
		cluster = -1;	// all of it
	}
	for ( int i = 0; i < NUM_PVS_VIEWS; i++ )
	{
		if ( s_pvsViews[i].cluster == cluster && !memcmp( s_pvsViews[i].areamask, fd->areamask, sizeof( fd->areamask ) ) )
		{
			s_pvsView = i;
			return;
		}
	}
	s_pvsView = s_pvsNextView;
	s_pvsNextView = ( s_pvsNextView + 1 ) % NUM_PVS_VIEWS;
	PvsView &view = s_pvsViews[s_pvsView];
	view.cluster = cluster;
	view.leafs = 0;
	view.batchesDirty = true;
	memcpy( view.areamask, fd->areamask, sizeof( view.areamask ) );
	if ( cluster < 0 || cluster >= s_visNumClusters || s_visData.empty() )
	{
		std::fill( view.surfaces.begin(), view.surfaces.end(), 1 );
		return;
	}
	std::fill( view.surfaces.begin(), view.surfaces.end(), 0 );
	const byte *row = &s_visData[(size_t)cluster * s_visClusterBytes];
	for ( const VisLeaf &l : s_visLeafs )
	{
		if ( l.cluster < 0 || l.cluster >= s_visNumClusters || !( row[l.cluster >> 3] & ( 1 << ( l.cluster & 7 ) ) ) )
		{
			continue;
		}
		if ( l.area >= 0 && ( fd->areamask[l.area >> 3] & ( 1 << ( l.area & 7 ) ) ) )
		{
			continue;	// door closed
		}
		view.leafs++;
		for ( int i = 0; i < l.numLeafSurfaces; i++ )
		{
			const int index = l.firstLeafSurface + i;
			if ( index >= 0 && index < (int)s_visLeafSurfaces.size() )
			{
				const int surf = s_visLeafSurfaces[index];
				if ( surf >= 0 && surf < (int)view.surfaces.size() )
				{
					view.surfaces[surf] = 1;
				}
			}
		}
	}
}

static bool VK_SurfaceInPVS( int surface )
{
	const std::vector<char> &visible = s_pvsViews[s_pvsView].surfaces;
	return surface < 0 || surface >= (int)visible.size() || visible[surface];
}

// ---------------------------------------------------------------------------
// Which part of the sky box a scene shows, as rd-vanilla's tr_sky.cpp: the
// visible sky surfaces are clipped to the box's sides as seen from the eye,
// and each side is drawn within the bounds of what falls on it, rounded out
// to its grid of cells. Where the map has a gap but no sky surface, nothing
// is drawn, and the cleared background stays.
// ---------------------------------------------------------------------------
static void VK_AddSkySurface( int index, int skyIndex, const dsurface_t &surf, const drawVert_t *verts, int numVerts,
	const int *drawIndexes, int numDrawIndexes )
{
	if ( surf.firstVert < 0 || surf.numVerts <= 0 || surf.firstVert + surf.numVerts > numVerts )
	{
		return;
	}
	const drawVert_t *v = verts + surf.firstVert;
	SkySurface sky;
	sky.surface = index;
	sky.sky = skyIndex;
	sky.planar = surf.surfaceType == MST_PLANAR;
	VectorCopy( surf.lightmapVecs[2], sky.normal );
	sky.dist = DotProduct( v[0].xyz, sky.normal );
	ClearBounds( sky.mins, sky.maxs );
	auto addPoint = [&]( const float *p )
	{
		sky.triangles.insert( sky.triangles.end(), p, p + 3 );
		AddPointToBounds( p, sky.mins, sky.maxs );
	};
	if ( surf.surfaceType == MST_PATCH )
	{
		std::vector<float> xyz, normals;
		int width, height;
		if ( !VK_SubdividePatchPositions( surf.patchWidth, surf.patchHeight, v, xyz, normals, width, height ) )
		{
			return;
		}
		for ( int row = 0; row + 1 < height; row++ )
		{
			for ( int column = 0; column + 1 < width; column++ )
			{
				const int c0 = row * width + column;
				for ( int corner : { c0, c0 + width, c0 + 1, c0 + 1, c0 + width, c0 + width + 1 } )
				{
					addPoint( &xyz[(size_t)corner * 3] );
				}
			}
		}
	}
	else
	{
		if ( surf.firstIndex < 0 || surf.firstIndex + surf.numIndexes > numDrawIndexes )
		{
			return;
		}
		for ( int k = 0; k + 2 < surf.numIndexes; k += 3 )
		{
			const int *tri = drawIndexes + surf.firstIndex + k;
			if ( tri[0] < 0 || tri[0] >= surf.numVerts || tri[1] < 0 || tri[1] >= surf.numVerts || tri[2] < 0 || tri[2] >= surf.numVerts )
			{
				continue;
			}
			for ( int c = 0; c < 3; c++ )
			{
				addPoint( v[tri[c]].xyz );
			}
		}
	}
	if ( !sky.triangles.empty() )
	{
		s_skySurfaces.push_back( std::move( sky ) );
	}
}

struct SkyBounds
{
	float mins[2][6], maxs[2][6];
};

// AddSkyPolygon
static void VK_AddSkyPolygon( int numPoints, const vec3_t *points, SkyBounds &bounds )
{
	static const int vec_to_st[6][3] = {
		{ -2, 3, 1 }, { 2, 3, -1 }, { 1, 3, 2 }, { -1, 3, -2 }, { -2, -1, 3 }, { -2, 1, -3 },
	};
	vec3_t sum = { 0, 0, 0 };
	for ( int i = 0; i < numPoints; i++ )
	{
		VectorAdd( points[i], sum, sum );
	}
	const float ax = fabsf( sum[0] ), ay = fabsf( sum[1] ), az = fabsf( sum[2] );
	const int axis = ( ax > ay && ax > az ) ? ( sum[0] < 0 ? 1 : 0 )
		: ( ay > az && ay > ax ) ? ( sum[1] < 0 ? 3 : 2 ) : ( sum[2] < 0 ? 5 : 4 );
	auto component = [&]( const float *p, int k ) { return k > 0 ? p[k - 1] : -p[-k - 1]; };
	for ( int i = 0; i < numPoints; i++ )
	{
		const float dv = component( points[i], vec_to_st[axis][2] );
		if ( dv < 0.001f )
		{
			continue;	// don't divide by zero
		}
		for ( int k = 0; k < 2; k++ )
		{
			const float st = component( points[i], vec_to_st[axis][k] ) / dv;
			bounds.mins[k][axis] = std::min( bounds.mins[k][axis], st );
			bounds.maxs[k][axis] = std::max( bounds.maxs[k][axis], st );
		}
	}
}

// ClipSkyPolygon: a triangle gains at most one point per plane.
static void VK_ClipSkyPolygon( int numPoints, const vec3_t *points, int stage, SkyBounds &bounds )
{
	static const vec3_t planes[6] = { { 1, 1, 0 }, { 1, -1, 0 }, { 0, -1, 1 }, { 0, 1, 1 }, { 1, 0, 1 }, { -1, 0, 1 } };
	const float epsilon = 0.1f;
	const int MAX_POINTS = 16;
	float dists[MAX_POINTS];
	bool front = false, back = false;
	if ( numPoints > MAX_POINTS - 2 )
	{
		return;
	}
	for ( ; stage < 6; stage++ )
	{
		front = back = false;
		for ( int i = 0; i < numPoints; i++ )
		{
			dists[i] = DotProduct( points[i], planes[stage] );
			front = front || dists[i] > epsilon;
			back = back || dists[i] < -epsilon;
		}
		if ( front && back )
		{
			break;
		}
	}
	if ( stage == 6 )
	{
		VK_AddSkyPolygon( numPoints, points, bounds );
		return;
	}
	vec3_t clipped[2][MAX_POINTS];
	int count[2] = { 0, 0 };
	auto side = [&]( int i ) { return dists[i] > epsilon ? 0 : dists[i] < -epsilon ? 1 : 2; };	// 2: on the plane
	for ( int i = 0; i < numPoints; i++ )
	{
		const int next = ( i + 1 ) % numPoints;
		for ( int k = 0; k < 2; k++ )
		{
			if ( side( i ) == k || side( i ) == 2 )
			{
				VectorCopy( points[i], clipped[k][count[k]] );
				count[k]++;
			}
		}
		if ( side( i ) == 2 || side( next ) == 2 || side( next ) == side( i ) )
		{
			continue;
		}
		const float d = dists[i] / ( dists[i] - dists[next] );
		for ( int k = 0; k < 2; k++ )
		{
			for ( int c = 0; c < 3; c++ )
			{
				clipped[k][count[k]][c] = points[i][c] + d * ( points[next][c] - points[i][c] );
			}
			count[k]++;
		}
	}
	VK_ClipSkyPolygon( count[0], clipped[0], stage + 1, bounds );
	VK_ClipSkyPolygon( count[1], clipped[1], stage + 1, bounds );
}

// The cells to draw of each side of one sky shader's box: columns and rows
// [first, last). False if the scene shows nothing of it.
static bool VK_ProjectSky( int skyIndex, const float eye[3], const float planes[6][4], int first[6][2], int last[6][2] )
{
	SkyBounds bounds;
	for ( int axis = 0; axis < 6; axis++ )
	{
		for ( int k = 0; k < 2; k++ )
		{
			bounds.mins[k][axis] = MAX_WORLD_COORD;
			bounds.maxs[k][axis] = MIN_WORLD_COORD;
		}
	}
	for ( const SkySurface &sky : s_skySurfaces )
	{
		// R_CullSurface's plane test, with its slack.
		if ( sky.sky != skyIndex || !VK_SurfaceInPVS( sky.surface ) || ( sky.planar && DotProduct( eye, sky.normal ) < sky.dist - 8 ) ||
			VK_AABBOutsideFrustum( sky.mins, sky.maxs, planes ) )
		{
			continue;
		}
		for ( size_t v = 0; v < sky.triangles.size(); v += 9 )
		{
			vec3_t points[3];
			for ( int c = 0; c < 3; c++ )
			{
				VectorSubtract( &sky.triangles[v + c * 3], eye, points[c] );
			}
			VK_ClipSkyPolygon( 3, points, 0, bounds );
		}
	}
	bool any = false;
	for ( int axis = 0; axis < 6; axis++ )
	{
		for ( int k = 0; k < 2; k++ )
		{
			const float lo = Com_Clamp( -1.0f, 1.0f, bounds.mins[k][axis] ), hi = Com_Clamp( -1.0f, 1.0f, bounds.maxs[k][axis] );
			first[axis][k] = (int)floorf( lo * HALF_SKY_SUBDIVISIONS ) + HALF_SKY_SUBDIVISIONS;
			last[axis][k] = (int)ceilf( hi * HALF_SKY_SUBDIVISIONS ) + HALF_SKY_SUBDIVISIONS;
		}
		any = any || ( first[axis][0] < last[axis][0] && first[axis][1] < last[axis][1] );
	}
	return any;
}

static char s_worldBaseName[MAX_QPATH];

const char *VK_GetWorldBaseName( void )
{
	return s_worldBaseName;
}

// The loaded map as the weather sees it: its bounds, and whether its brushes
// mark the outside (CONTENTS_OUTSIDE) rather than the inside.
static vec3_t s_weatherWorldMins, s_weatherWorldMaxs;
static bool s_worldMarksOutside = false;

bool VK_GetWeatherWorld( vec3_t mins, vec3_t maxs )
{
	VectorCopy( s_weatherWorldMins, mins );
	VectorCopy( s_weatherWorldMaxs, maxs );
	return s_worldMarksOutside;
}

void RE_LoadWorldMap( const char *name )
{
	VK_ShutdownWorld();
	COM_StripExtension( COM_SkipPath( const_cast<char *>( name ) ), s_worldBaseName, sizeof( s_worldBaseName ) );

	void *buffer = nullptr;
	long len = ri.FS_ReadFile( name, &buffer );
	if ( !buffer || len <= 0 )
	{
		ri.Printf( PRINT_WARNING, "rd-vulkan: RE_LoadWorldMap: %s not found\n", name );
		return;
	}

	const dheader_t *header = (const dheader_t *)buffer;
	if ( header->ident != BSP_IDENT || header->version != BSP_VERSION )
	{
		ri.Printf( PRINT_WARNING, "rd-vulkan: RE_LoadWorldMap: %s is not a supported BSP (ident/version mismatch)\n", name );
		ri.FS_FreeFile( buffer );
		return;
	}

	const byte *base = (const byte *)buffer;
	auto lumpData = [&]( int lumpIndex ) -> const byte * { return base + header->lumps[lumpIndex].fileofs; };
	auto lumpCount = [&]( int lumpIndex, size_t elemSize ) -> int { return header->lumps[lumpIndex].filelen / (int)elemSize; };

	const dshader_t *shaders = (const dshader_t *)lumpData( LUMP_SHADERS );
	int numShaders = lumpCount( LUMP_SHADERS, sizeof( dshader_t ) );
	std::vector<dshader_t> singleShader;
	if ( r_singleShader->integer )
	{
		// rd-vanilla's default shader on everything but the sky.
		singleShader.assign( shaders, shaders + numShaders );
		for ( dshader_t &shader : singleShader )
		{
			if ( !( shader.surfaceFlags & SURF_SKY ) )
			{
				Q_strncpyz( shader.shader, VK_DefaultImage()->name.c_str(), sizeof( shader.shader ) );
				shader.contentFlags &= ~CONTENTS_FOG;
			}
		}
		shaders = singleShader.data();
	}

	const drawVert_t *verts = (const drawVert_t *)lumpData( LUMP_DRAWVERTS );
	int numVerts = lumpCount( LUMP_DRAWVERTS, sizeof( drawVert_t ) );

	const int *indexes = (const int *)lumpData( LUMP_DRAWINDEXES );
	int numIndexes = lumpCount( LUMP_DRAWINDEXES, sizeof( int ) );

	const dsurface_t *surfaces = (const dsurface_t *)lumpData( LUMP_SURFACES );
	int numSurfaces = lumpCount( LUMP_SURFACES, sizeof( dsurface_t ) );
	VK_LoadVis( base, header, numSurfaces );
	VK_LoadMarkSurfaces( base, header );

	VK_LoadLightmaps( lumpData( LUMP_LIGHTMAPS ), header->lumps[LUMP_LIGHTMAPS].filelen );
	VK_LoadWorldFog( lumpData( LUMP_FOGS ), header->lumps[LUMP_FOGS].filelen,
		(const dbrush_t *)lumpData( LUMP_BRUSHES ), lumpCount( LUMP_BRUSHES, sizeof( dbrush_t ) ),
		(const dbrushside_t *)lumpData( LUMP_BRUSHSIDES ), lumpCount( LUMP_BRUSHSIDES, sizeof( dbrushside_t ) ),
		(const dplane_t *)lumpData( LUMP_PLANES ), lumpCount( LUMP_PLANES, sizeof( dplane_t ) ) );
	// std::string, not the raw lump pointer directly - see
	// VK_LoadWorldspawnFogKeys' own comment on why it needs a guaranteed
	// null terminator.
	std::string entityLumpStr( (const char *)lumpData( LUMP_ENTITIES ), (size_t)header->lumps[LUMP_ENTITIES].filelen );
	VK_LoadWorldspawnFogKeys( entityLumpStr.c_str() );
	// After the worldspawn parse above (needs its "gridsize").
	VK_LoadLightGrid( lumpData( LUMP_LIGHTGRID ), header->lumps[LUMP_LIGHTGRID].filelen,
		lumpData( LUMP_LIGHTARRAY ), header->lumps[LUMP_LIGHTARRAY].filelen,
		lumpData( LUMP_MODELS ), header->lumps[LUMP_MODELS].filelen );

	// The skybox faces are the sky shader's `skyParms` farbox basename
	// (t2_rancor's textures/skies/NarKreeta -> textures/skies/korb), or the
	// shader's own name when it has no skyParms line. A farbox of "-" means
	// no box (hoth, taspir1): VK_LoadSky then finds no faces and fills with
	// the fog colour, like the cleared background rd-vanilla shows there.
	// Most maps have one sky shader, yavin2 and kor2 two: one for the level,
	// one for the scenery of their sky portal.
	std::vector<int> skyOfShader( (size_t)numShaders, 0 );
	for ( int i = 0; i < numShaders; i++ )
	{
		if ( shaders[i].surfaceFlags & SURF_SKY )
		{
			const char *box = VK_GetShaderSkyBox( shaders[i].shader );
			skyOfShader[i] = s_numSkies;
			VK_LoadSky( box && box[0] ? box : shaders[i].shader );
		}
	}

	std::vector<WorldVertex> cpuVerts( (size_t)numVerts );
	for ( int i = 0; i < numVerts; i++ )
	{
		cpuVerts[i].pos[0] = verts[i].xyz[0];
		cpuVerts[i].pos[1] = verts[i].xyz[1];
		cpuVerts[i].pos[2] = verts[i].xyz[2];
		cpuVerts[i].uv[0] = verts[i].st[0];
		cpuVerts[i].uv[1] = verts[i].st[1];
		// Lightmap UV set 0 - the other 3 (deluxe maps / secondary styles)
		// aren't used by this renderer, see WorldVertex's comment.
		cpuVerts[i].lightmapUV[0] = verts[i].lightmap[0][0];
		cpuVerts[i].lightmapUV[1] = verts[i].lightmap[0][1];
		// See WorldVertex::normal's own comment - always copied straight
		// from the BSP regardless of whether this vertex ends up on a
		// tcGen-environment surface.
		cpuVerts[i].normal[0] = verts[i].normal[0];
		cpuVerts[i].normal[1] = verts[i].normal[1];
		cpuVerts[i].normal[2] = verts[i].normal[2];
		// White (no-op) by default - overwritten below with this vertex's
		// real baked colour, but only for surfaces the per-surface loop
		// below determines are vertex-lit. See WorldVertex::color's own
		// comment for why every other vertex deliberately keeps this
		// hardcoded value instead of its own BSP-baked one.
		cpuVerts[i].color[0] = cpuVerts[i].color[1] = cpuVerts[i].color[2] = cpuVerts[i].color[3] = 1.0f;
	}

	std::vector<uint32_t> cpuIndexes;
	cpuIndexes.reserve( (size_t)numIndexes );

	// Which LUMP_MODELS entry owns each surface: 0 is the world, every
	// other entry an inline model ("*N": doors, movers, func_static, ...).
	// rd-vanilla only draws model 0's surfaces with the world
	// (R_RecursiveWorldNode); the others are drawn per entity
	// (R_AddBrushModelSurfaces), moved by the entity's origin and axis.
	std::vector<int> surfaceModel( (size_t)std::max( numSurfaces, 0 ), 0 );
	// Per surface (groupId) that dynamic lights can light: its texture for
	// the dlight pass and draw state (see WorldDlightSurface).
	struct PendingDlightSurface
	{
		image_t *diffuse;
		bool clamp, twoSided, polygonOffset;
	};
	std::unordered_map<int, PendingDlightSurface> pendingDlights;
	{
		const dmodel_t *bmodels = (const dmodel_t *)lumpData( LUMP_MODELS );
		const int numBModels = lumpCount( LUMP_MODELS, sizeof( dmodel_t ) );
		// For the weather (VK_GetWeatherWorld).
		if ( numBModels > 0 )
		{
			for ( int i = 0; i < 3; i++ )
			{
				s_weatherWorldMins[i] = LittleFloat( bmodels[0].mins[i] );
				s_weatherWorldMaxs[i] = LittleFloat( bmodels[0].maxs[i] );
			}
		}
		s_worldMarksOutside = false;
		const dbrush_t *weatherBrushes = (const dbrush_t *)lumpData( LUMP_BRUSHES );
		for ( int i = 0; i < lumpCount( LUMP_BRUSHES, sizeof( dbrush_t ) ); i++ )
		{
			const int shaderNum = LittleLong( weatherBrushes[i].shaderNum );
			if ( shaderNum >= 0 && shaderNum < numShaders && ( LittleLong( shaders[shaderNum].contentFlags ) & CONTENTS_OUTSIDE ) )
			{
				s_worldMarksOutside = true;
				break;
			}
		}
		s_brushModels.assign( (size_t)std::max( numBModels, 1 ), BrushSubmodel() );
		for ( int m = 1; m < numBModels; m++ )
		{
			VectorCopy( bmodels[m].mins, s_brushModels[m].mins );
			VectorCopy( bmodels[m].maxs, s_brushModels[m].maxs );
			for ( int s = bmodels[m].firstSurface; s < bmodels[m].firstSurface + bmodels[m].numSurfaces; s++ )
			{
				if ( s >= 0 && s < numSurfaces )
				{
					surfaceModel[s] = m;
					const dsurface_t &face = surfaces[s];
					if ( face.surfaceType == MST_PLANAR && face.numVerts >= 4 && face.firstVert >= 0 &&
						face.firstVert + face.numVerts <= lumpCount( LUMP_DRAWVERTS, sizeof( drawVert_t ) ) )
					{
						BrushFace bf;
						for ( int p = 0; p < 4; p++ )
						{
							VectorCopy( verts[face.firstVert + p].xyz, bf.points[p] );
						}
						VectorCopy( face.lightmapVecs[2], bf.normal );
						s_brushModels[m].faces.push_back( bf );
					}
				}
			}
		}
	}

	std::vector<StyledSurface> styledSurfaces;
	for ( int i = 0; i < numSurfaces; i++ )
	{
		const dsurface_t &surf = surfaces[i];
		// Flares (MST_FLARE) have their own data shape - lightmapOrigin/
		// lightmapVecs[2] hold a world-space point+normal, not real vertex/
		// index geometry - so they're parsed into s_worldFlares here rather
		// than falling into the shared vertex/index path below (which every
		// other branch of this loop feeds). See VK_DrawWorldFlares
		// (RE_RenderScene's caller) for how they're actually drawn - real
		// per-pixel depth-tested camera-facing quads, ported from
		// rd-vanilla's real RB_SurfaceFlare (tr_surface.cpp), not a copy of
		// its own single-point RB_TestZFlare pre-test (see that function's
		// own comment for why this renderer doesn't need an equivalent).
		// ParseFlare's real third field (lightmapVecs[0], a precomputed
		// colour tint) is deliberately not read: rd-vanilla's own
		// RB_SurfaceFlare never uses it as an actual draw colour either - it
		// only overwrites color[]/[3] with its own view-angle fade
		// (`color[0]=color[1]=color[2]=d*255`) before ever considering
		// per-vertex colour, and that only matters for a shader explicitly
		// using `rgbGen exact_vertex` (or `alphaGen vertex` for alpha) -
		// neither appears on any of this checkout's 3 real flare shaders
		// (flares.shader/gfx.shader - see rd-vulkan/README.md).
		if ( surf.surfaceType == MST_FLARE )
		{
			if ( !surfaceModel[i] && surf.shaderNum >= 0 && surf.shaderNum < numShaders &&
				!( shaders[surf.shaderNum].surfaceFlags & SURF_NODRAW ) )
			{
				// The image of the shader's stage. Its name can be another
				// image's: flare_white maps standard_flare, a soft glow,
				// but there is a flare_white.jpg too, a flat disc.
				const std::vector<vkShaderStage_t> *flareStages = VK_GetShaderStages( shaders[surf.shaderNum].shader );
				const vkShaderStage_t *flareStage = flareStages && !flareStages->empty() && !( *flareStages )[0].unsupported &&
					!( *flareStages )[0].images.empty() ? &( *flareStages )[0] : nullptr;
				image_t *flareImg = VK_FindImage( flareStage ? flareStage->images[0].c_str() : shaders[surf.shaderNum].shader );
				if ( flareImg )
				{
					WorldFlare flare;
					flare.origin[0] = surf.lightmapOrigin[0];
					flare.origin[1] = surf.lightmapOrigin[1];
					flare.origin[2] = surf.lightmapOrigin[2];
					flare.normal[0] = surf.lightmapVecs[2][0];
					flare.normal[1] = surf.lightmapVecs[2][1];
					flare.normal[2] = surf.lightmapVecs[2][2];
					flare.image = flareImg;
					flare.fogIndex = surf.fogNum >= 0 && surf.fogNum < (int)s_worldFogs.size() ? surf.fogNum : -1;
					flare.stage = flareStage;
					flare.fogFades = flareStage && flareStage->blend &&
						flareStage->srcBlend == VK_BLEND_FACTOR_ONE && flareStage->dstBlend == VK_BLEND_FACTOR_ONE;
					flare.radius = VK_GetShaderPortalRange( shaders[surf.shaderNum].shader );
					s_worldFlares.push_back( flare );
				}
			}
			continue;
		}
		bool isPatch = surf.surfaceType == MST_PATCH;
		if ( !isPatch && surf.surfaceType != MST_PLANAR && surf.surfaceType != MST_TRIANGLE_SOUP )
		{
			continue;
		}
		if ( surf.shaderNum < 0 || surf.shaderNum >= numShaders )
		{
			continue;
		}
		if ( isPatch )
		{
			// A patch's numVerts should be exactly patchWidth*patchHeight (its
			// flat control-point array) - guard against malformed/truncated
			// data rather than reading past the surface's own vertex range.
			// Must be at least a single 3x3 sub-patch (a lone control point
			// or a 1-wide/1-tall strip can't form one).
			if ( surf.patchWidth < 3 || surf.patchHeight < 3 ||
				surf.numVerts < surf.patchWidth * surf.patchHeight )
			{
				continue;
			}
		}
		else if ( surf.numIndexes <= 0 )
		{
			continue;
		}

		// SURF_NODRAW (game/surfaceflags.h - transitively available here via
		// q_shared.h, no extra include needed) marks editor-only geometry
		// (caulk, clip, trigger volumes, ...) that the real engine never
		// generates a drawsurface for at all. Without this check every one
		// of academy1's caulk/clip/nodraw shaders (3 of its 16) fails
		// VK_FindImage and paints a stray white polygon - not a
		// missing-texture bug, a missing "should this surface draw at all"
		// check. SURF_SKY: a textured polygon is actively misleading for
		// sky - it's supposed to be a portal/skybox, not a surface with its
		// own diffuse map, so skip it here too rather than draw the sky
		// shader's (usually unrelated or missing) base image as a wall.
		if ( ( shaders[surf.shaderNum].surfaceFlags & SURF_SKY ) && surfaceModel[i] == 0 )
		{
			VK_AddSkySurface( i, skyOfShader[surf.shaderNum], surf, verts, numVerts, indexes, numIndexes );
		}
		if ( shaders[surf.shaderNum].surfaceFlags & ( SURF_NODRAW | SURF_SKY ) )
		{
			continue;
		}

		int lightmapNum = r_singleShader->integer ? -1 : surf.lightmapNum[0];	// -1: none
		// A shader with a script definition is drawn stage by stage
		// (README.md's "Multi-stage shaders for world geometry"); one with
		// none, or whose stages can't be drawn at all, keeps the
		// single-pass texture * lightmap path below - rd-vanilla's implicit
		// default shader.
		const std::vector<vkShaderStage_t> *scriptStages = VK_GetShaderStages( shaders[surf.shaderNum].shader );
		std::vector<WorldStagePass> stagePasses;
		// More than one light style. Vanilla's implicit shader is two stages
		// then, lightmap and texture.
		const byte *lightStyles = lightmapNum == -3 ? surf.vertexStyles : surf.lightmapStyles;
		const bool multiStyle = lightStyles[1] < LS_UNUSED && ( lightmapNum == -3 || lightmapNum >= 0 );
		if ( !scriptStages && multiStyle && lightmapNum >= 0 && VK_FindImage( shaders[surf.shaderNum].shader ) )
		{
			std::vector<vkShaderStage_t> &implicit = s_implicitStages[shaders[surf.shaderNum].shader];
			if ( implicit.empty() )
			{
				implicit.resize( 2 );
				implicit[0].mapType = STAGEMAP_LIGHTMAP;
				implicit[1].images.push_back( shaders[surf.shaderNum].shader );
				implicit[1].blend = true;
				implicit[1].srcBlend = VK_BLEND_FACTOR_DST_COLOR;
				implicit[1].dstBlend = VK_BLEND_FACTOR_ZERO;
			}
			scriptStages = &implicit;
		}
		bool sumStyles = false;
		if ( scriptStages )
		{
			VK_BuildWorldStagePasses( *scriptStages, lightmapNum, stagePasses );
			sumStyles = multiStyle && lightmapNum >= 0 && VK_SumsLightStyles( shaders[surf.shaderNum].shader, stagePasses );
			if ( multiStyle && lightmapNum >= 0 && !sumStyles )
			{
				VK_AddLightStylePasses( surf, stagePasses );
			}
		}
		const bool multiStage = !stagePasses.empty();
		// A fog volume's visible side: no image or stages of its own, drawn
		// as its fog only (WorldSurfaceBatch::fogOnly).
		const bool fogOnly = !multiStage && ( shaders[surf.shaderNum].contentFlags & CONTENTS_FOG ) &&
			surf.fogNum >= 0 && surf.fogNum < (int)s_worldFogs.size();
		image_t *img = multiStage ? nullptr : fogOnly ? vk.whiteImage : VK_FindImage( shaders[surf.shaderNum].shader );
		// See WorldSurfaceBatch::envMap's own comment - only ever set true
		// below, and only for the specific fallback case where the resolved
		// image genuinely came from a `tcGen environment` first stage (the
		// common case, where `img` above already resolved directly by the
		// shader's own name matching a real texture file, is drawing that
		// surface's ordinary *second*-stage base texture - real vanilla's
		// own composited look for these shaders - with correct ordinary
		// UVs already; forcing reflection UVs onto that image would be
		// wrong, not an improvement).
		bool envMap = false;
		if ( !multiStage && !img )
		{
			// A shader's own name is not reliably the same path as its real
			// base texture - see VK_GetShaderMapImage's comment (tr_shader.cpp)
			// for the confirmed real-world case that motivated this fallback
			// (hoth2's terrain, ~40% of its opaque surfaces silently dropped
			// before this fix, not a handful of edge cases). Gated on
			// BLEND_OPAQUE (no blendFunc keyword in the first stage) -
			// confirmed the hard way: an earlier version of this fallback
			// applied unconditionally and made academy1's
			// textures/common/dark_dust (`clampmap textures/common/gradient`,
			// `blendFunc GL_ONE GL_ONE`) resolve to a real image and cover
			// large parts of the screen as an opaque wash, exactly the
			// failure mode the comment below already warned about for
			// shaders with no `map` at all - a real shader that legitimately
			// has one is no safer to draw opaque if it's meant to be
			// additive/blended. Only surfaces whose shader is genuinely
			// opaque, just differently-named than its texture (hoth2's
			// vertex-lit terrain, not a translucent effect), take this path.
			// If the shader has no recorded map at all, or isn't opaque, we
			// fall back to "no direct image at all" - genuinely true for a
			// stages-only effect shader (fog/dust volumes, decals) built
			// entirely from its stages' own `map` references in a way this
			// renderer doesn't parse for world geometry (see README.md).
			// This renderer DOES have real blend pipelines for world
			// geometry now (see WorldSurfaceBatch::blendMode,
			// VK_CreateWorldPipeline) - the OPAQUE-only gate here stayed
			// deliberately narrower than that for a long time, after
			// checking real shaders that would otherwise take this path:
			// several (`textures/common/env_glass`, `.../glass_security_hex`)
			// use `tcGen environment` on their first stage - a reflection-
			// vector UV generation mode this renderer didn't implement at
			// all - so resolving their fallback `map` and sampling it with
			// the surface's own baked UV would render an actively wrong
			// static texture, not a translucent glass look. Left unresolved
			// rather than drawn wrong, same "invisible beats wrong" call as
			// the RE_RegisterShaderNoMip videologo fix in tr_image.cpp.
			//
			// Update: real per-vertex reflection UV generation for `tcGen
			// environment` IS now implemented (see WorldSurfaceBatch::envMap
			// below and world.vert) - the "actively wrong static texture"
			// problem the comment above describes no longer applies when
			// this specific fallback image came from a tcGen-environment
			// first stage, so that case is now explicitly let through
			// alongside the no-tcGen-at-all case. Any OTHER tcGen type
			// (`tcGen lightmap`/`tcGen vector`, neither with a single real
			// per-map match on this renderer's test maps as of this writing)
			// stays blocked exactly as before.
			//
			// Widened to also allow BLEND_ADDITIVE through, but ONLY when
			// the shader has no `tcGen` at all (VK_ShaderHasTcGen) OR its
			// tcGen is specifically `environment` - env_glass/
			// glass_security_* are ALSO additive-classified (their first
			// stage really is `blendFunc GL_ONE GL_ONE`, checked directly
			// against real shader data, not assumed different from the
			// dust-cloud shaders below), so blend mode alone can't be the
			// gate; tcGen presence is the actual root cause the comment
			// above already identified. Confirmed real, safe targets before
			// widening: `textures/common/dark_dust`/`tan_gradient`/
			// `dark_orange`/`blue_gradient` (all `clampmap textures/common/
			// gradient`, `blendFunc GL_ONE GL_ONE`, `rgbGen const (r g b)`,
			// no tcGen at all) - 71 real surfaces on academy1 alone via
			// dark_dust (see "World geometry blend modes" above), previously
			// invisible outright rather than just wrongly-blended.
			vkBlendMode_t fallbackBlendMode = VK_GetShaderBlendMode( shaders[surf.shaderNum].shader );
			bool fallbackTcGenEnvironment = VK_GetShaderTcGenEnvironment( shaders[surf.shaderNum].shader );
			//
			// Widened again to BLEND_ALPHA under the same tcGen condition:
			// yavin1b's stream and waterfall (`textures/h_evil/lakewater`/
			// `wfall`, first stage `map textures/h_evil/wf3`, `blendFunc
			// GL_SRC_ALPHA GL_ONE_MINUS_SRC_ALPHA`, `tcMod scroll`) were
			// missing outright, showing the river bed through where vanilla
			// draws water. Only that first stage is drawn (its later stages,
			// including the `$lightmap` multiply, aren't composited), so the
			// water is a close approximation, not exact.
			bool safeForMapImageFallback = fallbackBlendMode == BLEND_OPAQUE ||
				( ( fallbackBlendMode == BLEND_ADDITIVE || fallbackBlendMode == BLEND_ALPHA ) &&
					( !VK_ShaderHasTcGen( shaders[surf.shaderNum].shader ) || fallbackTcGenEnvironment ) );
			if ( safeForMapImageFallback )
			{
				const char *mapImage = VK_GetShaderMapImage( shaders[surf.shaderNum].shader );
				if ( mapImage )
				{
					img = VK_FindImage( mapImage );
					if ( img && fallbackTcGenEnvironment )
					{
						envMap = true;
					}
				}
			}
		}
		if ( !multiStage && !img )
		{
			continue;
		}

		image_t *lightmap = s_whiteLightmap;
		if ( lightmapNum >= 0 && (size_t)lightmapNum < s_lightmapImages.size() )
		{
			lightmap = s_lightmapImages[lightmapNum];
		}

		// Real baked per-vertex colour (drawVert_t::color, style 0) for
		// vertex-lit surfaces only - see WorldVertex::color's own comment
		// for why every other surface keeps the white default already set
		// above. Must happen before the isPatch/else block below, which
		// reads cpuVerts (directly for triangle-soup/planar surfaces, via
		// captured control points for patches) - both cases pick up the
		// real colour automatically as long as it's written here first.
		// Multi-stage surfaces always get their real vertex colour: each
		// stage picks vertex colour or its own constant (stageFlags).
		if ( ( lightmapNum < 0 || multiStage ) && !r_singleShader->integer )
		{
			for ( int v = 0; v < surf.numVerts; v++ )
			{
				const byte *c = verts[surf.firstVert + v].color[0];
				byte shifted[3] = { 255, 255, 255 };
				if ( !r_fullbright->integer || lightmapNum != -3 )
				{
					VK_ColorShiftLightingBytes( c, shifted );
				}
				WorldVertex &wv = cpuVerts[surf.firstVert + v];
				wv.color[0] = shifted[0] / 255.0f;
				wv.color[1] = shifted[1] / 255.0f;
				wv.color[2] = shifted[2] / 255.0f;
				wv.color[3] = c[3] / 255.0f;
			}
		}

		// `rgbGen const (r g b)` (see VK_GetShaderRgbGenConst's own comment,
		// tr_shader.cpp) - a real shader-declared fixed tint, applied after
		// (and overriding) whatever the vertex-lit block above just set:
		// real rgbGen evaluation replaces the surface's colour source
		// entirely rather than layering with it, and this checkout's only
		// real users of `const` (the additive dust-cloud family the map-
		// image fallback above was just widened for) are all
		// `q3map_nolightmap` anyway, so there's no real baked colour this
		// would ever incorrectly discard. Alpha is left alone (real
		// `rgbGen const` only ever sets RGB) - the white-init default's 1.0
		// stays correct for these opaque-alpha, additive-blended shaders.
		float rgbConst[3];
		if ( !multiStage && VK_GetShaderRgbGenConst( shaders[surf.shaderNum].shader, rgbConst ) )
		{
			for ( int v = 0; v < surf.numVerts; v++ )
			{
				WorldVertex &wv = cpuVerts[surf.firstVert + v];
				wv.color[0] = rgbConst[0];
				wv.color[1] = rgbConst[1];
				wv.color[2] = rgbConst[2];
			}
		}

		// dsurface_t.fogNum directly indexes s_worldFogs (see VK_LoadWorldFog's
		// comment) - -1 means "not in any local fog volume", and an
		// out-of-range or opaqueDist==0 entry (shader had no real fogparms) is
		// treated the same way, so RE_RenderScene only ever needs to check
		// fogIndex >= 0.
		//
		// Real, confirmed bug this fallback fixes: a raw -1 does NOT mean "no
		// fog at all" in real rd-vanilla - tr_bsp.cpp's real ParseFace/
		// ParseTriSurf/ParseMesh/ParseFlare (`surf->fogIndex = ds->fogNum + 1;
		// if (!surf->fogIndex && tr.world->globalFog != -1) surf->fogIndex =
		// worldData.globalFog;`) substitutes the map's global fog for exactly
		// this case, at load time, in the *engine's* own code - not something
		// the BSP compiler bakes into dsurface_t itself. Every ordinary
		// outdoor surface with no specific local fog brush over it (the
		// overwhelming majority of any outdoor map's geometry) has a raw
		// fogNum of -1 and was relying entirely on this substitution to pick
		// up the map's atmospheric fog at all. Without it, hoth2's real global
		// fog (`worldspawn "fog" "textures/fogs/Hoth2fog"`, confirmed loading
		// correctly with its real colour/opaque-distance - see
		// VK_LoadWorldFog's own log line) was parsed and available the whole
		// time, but never actually applied to any ordinary terrain surface -
		// only to the handful of surfaces a mapper explicitly bounded with a
		// local fog brush. Confirmed the real, concrete cause of hoth2's
		// distant terrain rendering with crisp, fully unfogged detail instead
		// of vanilla's heavy, hazy whiteout.
		int fogIndex = -1;
		if ( surf.fogNum >= 0 && (size_t)surf.fogNum < s_worldFogs.size() && s_worldFogs[surf.fogNum].opaqueDist > 0.0f )
		{
			fogIndex = surf.fogNum;
		}
		else if ( s_globalFogIndex >= 0 )
		{
			fogIndex = s_globalFogIndex;
		}

		// See WorldSurfaceBatch::scrollS/scrollT/scaleS/scaleT's own
		// comments - 0,0/1,1 (no lookup hit) is exactly correct for the
		// vast majority of shaders that never declare a tcMod scroll or
		// scale at all.
		float scrollS = 0.0f, scrollT = 0.0f, scaleS = 1.0f, scaleT = 1.0f;
		VK_GetShaderTcModScroll( shaders[surf.shaderNum].shader, &scrollS, &scrollT, &scaleS, &scaleT );

		// BLEND_OPAQUE, not VK_GetShaderBlendMode's own default
		// (BLEND_ALPHA, correct for the 2D UI path's bare-image case) - a
		// shader with no `.shader` script at all is the common case for an
		// ordinary wall/floor texture and must stay opaque, matching real
		// Quake3's own implicit-shader behaviour for world geometry. See
		// WorldSurfaceBatch::blendMode's own comment for the real surfaces
		// this affects.
		vkBlendMode_t blendMode = VK_GetShaderBlendMode( shaders[surf.shaderNum].shader, BLEND_OPAQUE );

		uint32_t firstIndex = (uint32_t)cpuIndexes.size();
		// AABB from the generated/surface vertex range, for view-frustum
		// culling in RE_RenderScene - cheap to compute once here vs.
		// re-deriving it (or worse, testing every vertex) every frame.
		float mins[3] = { 1e30f, 1e30f, 1e30f };
		float maxs[3] = { -1e30f, -1e30f, -1e30f };
		int patchLodIndex = -1;	// this patch's s_patchLods entry
		const uint32_t patchVertBase = (uint32_t)cpuVerts.size();

		if ( isPatch )
		{
			// rd-vanilla's grid (VK_SubdividePatchToGrid), triangulated as
			// RB_SurfaceGrid does. Colours go through bytes, as in vanilla.
			std::vector<PatchVert> points( (size_t)surf.patchWidth * surf.patchHeight );
			for ( int p = 0; p < surf.patchWidth * surf.patchHeight; p++ )
			{
				const WorldVertex &src = cpuVerts[surf.firstVert + p];
				PatchVert &dst = points[p];
				VectorCopy( src.pos, dst.xyz );
				dst.st[0] = src.uv[0]; dst.st[1] = src.uv[1];
				dst.lm[0] = src.lightmapUV[0]; dst.lm[1] = src.lightmapUV[1];
				VectorCopy( src.normal, dst.normal );
				for ( int c = 0; c < 4; c++ )
				{
					const float v = src.color[c] < 0.0f ? 0.0f : ( src.color[c] > 1.0f ? 1.0f : src.color[c] );
					dst.color[c] = (byte)( v * 255.0f + 0.5f );
				}
			}
			std::vector<PatchVert> grid;
			int gridW = 0, gridH = 0;
			PatchLod lod = {};
			if ( VK_SubdividePatchToGrid( surf.patchWidth, surf.patchHeight, points.data(), grid, gridW, gridH,
				&lod.widthLodError, &lod.heightLodError ) )
			{
				// A copy: cpuVerts grows below.
				const WorldVertex tmpl = cpuVerts[surf.firstVert];
				const uint32_t vertBase = (uint32_t)cpuVerts.size();
				lod.vertBase = vertBase;
				lod.width = gridW;
				lod.height = gridH;
				for ( const PatchVert &g : grid )
				{
					WorldVertex out = tmpl;
					VectorCopy( g.xyz, out.pos );
					out.uv[0] = g.st[0]; out.uv[1] = g.st[1];
					out.lightmapUV[0] = g.lm[0]; out.lightmapUV[1] = g.lm[1];
					VectorCopy( g.normal, out.normal );
					for ( int c = 0; c < 4; c++ )
					{
						out.color[c] = g.color[c] / 255.0f;
					}
					for ( int k = 0; k < 3; k++ )
					{
						if ( out.pos[k] < mins[k] ) mins[k] = out.pos[k];
						if ( out.pos[k] > maxs[k] ) maxs[k] = out.pos[k];
					}
					cpuVerts.push_back( out );
				}
				for ( int row = 0; row < gridH - 1; row++ )
				{
					for ( int col = 0; col < gridW - 1; col++ )
					{
						const uint32_t v1 = vertBase + row * gridW + col + 1;
						const uint32_t v2 = v1 - 1;
						const uint32_t v3 = v2 + gridW;
						const uint32_t v4 = v3 + 1;
						cpuIndexes.push_back( v2 ); cpuIndexes.push_back( v3 ); cpuIndexes.push_back( v1 );
						cpuIndexes.push_back( v1 ); cpuIndexes.push_back( v3 ); cpuIndexes.push_back( v4 );
					}
				}
				// R_SubdividePatchToGrid's localOrigin/meshRadius.
				float half[3];
				for ( int k = 0; k < 3; k++ )
				{
					lod.origin[k] = ( mins[k] + maxs[k] ) * 0.5f;
					half[k] = mins[k] - lod.origin[k];
				}
				lod.radius = VectorLength( half );
				patchLodIndex = (int)s_patchLods.size();
				s_patchLods.push_back( std::move( lod ) );
			}
		}
		else
		{
			for ( int j = 0; j < surf.numIndexes; j++ )
			{
				// BSP drawIndexes are surface-local (0-based within the
				// surface's own [firstVert, firstVert+numVerts) range) -
				// offset by firstVert to get indices into the single
				// combined vertex buffer this renderer uploads for the
				// whole world.
				cpuIndexes.push_back( (uint32_t)( surf.firstVert + indexes[surf.firstIndex + j] ) );
			}
			for ( int v = 0; v < surf.numVerts; v++ )
			{
				const float *p = cpuVerts[surf.firstVert + v].pos;
				for ( int k = 0; k < 3; k++ )
				{
					if ( p[k] < mins[k] ) mins[k] = p[k];
					if ( p[k] > maxs[k] ) maxs[k] = p[k];
				}
			}
		}

		// The surface's vertices, and with several light styles each
		// further one's colours and lightmap coordinates for them.
		const uint32_t surfVert = isPatch ? patchVertBase : (uint32_t)surf.firstVert;
		const uint32_t surfVerts = isPatch ? (uint32_t)cpuVerts.size() - patchVertBase : (uint32_t)surf.numVerts;
		float unusedConst[3];
		if ( lightmapNum == -3 && ( multiStage || !VK_GetShaderRgbGenConst( shaders[surf.shaderNum].shader, unusedConst ) ) )
		{
			// Vanilla's rounding, for style 0 at full light.
			for ( uint32_t v = surfVert; v < surfVert + surfVerts; v++ )
			{
				for ( int c = 0; c < 3; c++ )
				{
					cpuVerts[v].color[c] = ( (uint32_t)( cpuVerts[v].color[c] * 255.0f + 0.5f ) * 255u >> 8 ) / 255.0f;
				}
			}
		}
		if ( multiStyle && surfVerts && cpuIndexes.size() > firstIndex )
		{
			StyledSurface styled;
			styled.groupId = i;
			styled.vertexLit = lightmapNum == -3;
			styled.firstIndex = firstIndex;
			styled.indexCount = (uint32_t)cpuIndexes.size() - firstIndex;
			styled.firstVertex = surfVert;
			styled.patchLod = patchLodIndex;
			styled.verts.resize( surfVerts );
			for ( StyledVertexSource &v : styled.verts )
			{
				memcpy( v.lit.styles, lightStyles, sizeof( v.lit.styles ) );
			}
			bool complete = true;
			for ( int k = 0; k < MAXLIGHTMAPS && lightStyles[k] < LS_UNUSED; k++ )
			{
				std::vector<PatchVert> points( surf.numVerts );
				for ( int p = 0; p < surf.numVerts; p++ )
				{
					const drawVert_t &src = verts[surf.firstVert + p];
					PatchVert &dst = points[p];
					VectorCopy( src.xyz, dst.xyz );
					VectorCopy( src.normal, dst.normal );
					dst.st[0] = src.st[0]; dst.st[1] = src.st[1];
					dst.lm[0] = src.lightmap[k][0]; dst.lm[1] = src.lightmap[k][1];
					VK_ColorShiftLightingBytes( src.color[k], dst.color );
					dst.color[3] = src.color[k][3];
				}
				if ( isPatch )
				{
					std::vector<PatchVert> grid;
					int gridW = 0, gridH = 0;
					std::vector<float> widthError, heightError;
					if ( !VK_SubdividePatchToGrid( surf.patchWidth, surf.patchHeight, points.data(), grid, gridW, gridH,
						&widthError, &heightError ) )
					{
						complete = false;
						break;
					}
					points.swap( grid );
				}
				if ( points.size() != surfVerts )
				{
					complete = false;
					break;
				}
				for ( uint32_t v = 0; v < surfVerts; v++ )
				{
					memcpy( styled.verts[v].lit.color[k], points[v].color, 4 );
					styled.verts[v].lm[k][0] = points[v].lm[0];
					styled.verts[v].lm[k][1] = points[v].lm[1];
				}
			}
			if ( complete )
			{
				styledSurfaces.push_back( std::move( styled ) );
			}
		}

		const size_t batchesBefore = s_worldSurfaces.size();
		const size_t deformsBefore = s_deformGroups.size();
		if ( multiStage )
		{
			VK_AddWorldStageBatches( stagePasses, shaders[surf.shaderNum].shader, i, firstIndex,
				(uint32_t)( cpuIndexes.size() - firstIndex ), mins, maxs, fogIndex, lightmap,
				surf.lightmapStyles[1] < LS_UNUSED, sumStyles ? &surf : nullptr );
			if ( !surfaceModel[i] )
			{
				VK_BuildWorldSurfaceSprites( *scriptStages, cpuVerts, cpuIndexes, firstIndex, fogIndex );
			}
			if ( const std::vector<vkDeform_t> *deforms = VK_GetShaderDeforms( shaders[surf.shaderNum].shader ) )
			{
				VK_AddWorldDeformGroup( *deforms, i, cpuVerts, cpuIndexes, firstIndex );
			}
		}
		else
		{
			// Shared per (image, lightmap, clamp), like the stage passes', so
			// same-state surfaces can merge into one draw (drawBatch).
			VkDescriptorSet descriptorSet = VK_GetStageDescriptorSet( img, lightmap,
				VK_GetShaderClampMap( shaders[surf.shaderNum].shader ) );
			// See WorldSurfaceBatch::turbAmplitude's own comment - 0,0,0 (no
			// lookup hit) is exactly correct for the vast majority of shaders
			// that never declare a tcMod turb at all.
			float turbAmplitude = 0.0f, turbPhase = 0.0f, turbFrequency = 0.0f;
			VK_GetShaderTcModTurb( shaders[surf.shaderNum].shader, &turbAmplitude, &turbPhase, &turbFrequency );
			s_worldSurfaces.push_back( { descriptorSet, firstIndex, (uint32_t)( cpuIndexes.size() - firstIndex ),
				{ mins[0], mins[1], mins[2] }, { maxs[0], maxs[1], maxs[2] }, lightmapNum < 0, fogIndex,
				scrollS, scrollT, blendMode, scaleS, scaleT, envMap,
				VK_GetShaderAlphaFunc( shaders[surf.shaderNum].shader ),
				turbAmplitude, turbPhase, turbFrequency,
				VK_GetShaderDepthWrite( shaders[surf.shaderNum].shader ),
				VK_GetShaderTwoSided( shaders[surf.shaderNum].shader ) } );
			s_worldSurfaces.back().groupId = i;
			s_worldSurfaces.back().lightmap = lightmap != s_whiteLightmap && !fogOnly ? lightmap : nullptr;
			if ( VK_GetShaderPolygonOffset( shaders[surf.shaderNum].shader ) )
			{
				// The fixed pipelines have no depth bias: the equivalent
				// stage pipeline with it (blend factors as those pipelines').
				WorldSurfaceBatch &b = s_worldSurfaces.back();
				const bool blend = b.blendMode != BLEND_OPAQUE;
				b.pipeline = VK_GetWorldStagePipeline( blend,
					b.blendMode == BLEND_ADDITIVE ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA,
					b.blendMode == BLEND_ADDITIVE ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
					!blend || b.depthWrite, !b.twoSided, true, false, b.alphaFunc != 0 );
			}
		}
		if ( fogOnly && s_worldSurfaces.size() > batchesBefore )
		{
			// The fog colour blended by the fog's density at each point:
			// SRC_ALPHA, ONE_MINUS_SRC_ALPHA, depth tested, not written.
			WorldSurfaceBatch &b = s_worldSurfaces.back();
			b.fogOnly = true;
			b.blendMode = BLEND_ALPHA;
			b.stageFlags = 128u;	// world.frag: output the fog colour, alpha = density
			b.pipeline = VK_GetWorldStagePipeline( true, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
				false, !b.twoSided, false, false, false );
			b.alphaFunc = 0;
		}
		for ( size_t b = batchesBefore; b < s_worldSurfaces.size(); b++ )
		{
			s_worldSurfaces[b].patchLod = patchLodIndex;
			s_worldSurfaces[b].curve = isPatch;
			s_worldSurfaces[b].bmodel = surfaceModel[i];
			s_worldSurfaces[b].forceSight = ( shaders[surf.shaderNum].surfaceFlags & SURF_FORCESIGHT ) != 0;
		}
		// Dynamic-light candidate (WorldDlightSurface): opaque, lightable.
		if ( !fogOnly && s_worldSurfaces.size() > batchesBefore && s_worldSurfaces[batchesBefore].blendMode == BLEND_OPAQUE &&
			!( shaders[surf.shaderNum].surfaceFlags & SURF_NODLIGHT ) )
		{
			PendingDlightSurface pending = {};
			if ( multiStage )
			{
				pending.diffuse = VK_WorldDlightImage( stagePasses, &pending.clamp );
			}
			else if ( !envMap && scrollS == 0.0f && scrollT == 0.0f && scaleS == 1.0f && scaleT == 1.0f &&
				s_worldSurfaces[batchesBefore].turbAmplitude == 0.0f )
			{
				pending.diffuse = img;
				pending.clamp = VK_GetShaderClampMap( shaders[surf.shaderNum].shader );
			}
			pending.twoSided = VK_GetShaderTwoSided( shaders[surf.shaderNum].shader );
			pending.polygonOffset = VK_GetShaderPolygonOffset( shaders[surf.shaderNum].shader );
			pendingDlights[i] = pending;
		}
		for ( size_t d = deformsBefore; d < s_deformGroups.size(); d++ )
		{
			s_deformGroups[d].bmodel = surfaceModel[i];
		}
	}

	ri.FS_FreeFile( buffer );

	if ( cpuVerts.empty() || cpuIndexes.empty() )
	{
		ri.Printf( PRINT_WARNING, "rd-vulkan: RE_LoadWorldMap: %s has no drawable static surfaces\n", name );
		return;
	}

	// Opaque batches first, then alpha, then additive - so RE_RenderScene's
	// single pass over s_worldSurfaces naturally draws all opaque geometry
	// (depth write on) before any translucent batch is depth-tested against
	// it, switching vk.worldPipeline/worldPipelineAlpha/worldPipelineAdditive
	// at most twice per frame rather than per-batch. A stable sort, not a
	// full depth sort between translucent surfaces themselves - see
	// vkGlobals_t::worldPipelineAlpha's own comment (tr_local.h) for why
	// that's an accepted simplification here, same as this renderer's
	// existing runtime-poly rendering. Reordering s_worldSurfaces itself is
	// safe: each batch's firstIndex/indexCount are offsets into the shared
	// vertex/index buffers uploaded below, independent of this vector's own
	// order.
	VK_PlaceStyledSurfaces( styledSurfaces, cpuVerts, cpuIndexes );
	VK_FindBackdropBatches();
	VK_GroupWorldSurfacesByState( cpuIndexes );
	VK_BuildPatchLodLevels( cpuIndexes );

	std::stable_sort( s_worldSurfaces.begin(), s_worldSurfaces.end(),
		[]( const WorldSurfaceBatch &a, const WorldSurfaceBatch &b )
		{
			auto rank = []( vkBlendMode_t m ) { return m == BLEND_OPAQUE ? 0 : ( m == BLEND_ALPHA ? 1 : 2 ); };
			if ( rank( a.blendMode ) != rank( b.blendMode ) )
			{
				return rank( a.blendMode ) < rank( b.blendMode );
			}
			// Secondary key: group real `depthWrite` batches (see
			// WorldSurfaceBatch::depthWrite's own comment) to the end of the
			// BLEND_ALPHA run, keeping RE_RenderScene's pipeline-switch count
			// close to its documented handful-per-frame bound instead of
			// scattering worldPipelineAlphaDepthWrite switches throughout it.
			if ( a.depthWrite != b.depthWrite )
			{
				return a.depthWrite < b.depthWrite;
			}
			// Tertiary key: culled vs two-sided pipeline (twoSided).
			if ( a.twoSided != b.twoSided )
			{
				return a.twoSided < b.twoSided;
			}
			// Then surface order, and a multi-stage surface's passes in
			// stage order (WorldSurfaceBatch::groupId/stageIndex) - its
			// passes share every key above, so they stay together.
			// State group, then stage, then index position: a shader's
			// surfaces are drawn stage by stage, like rd-vanilla's tess
			// batches, and consecutive ones merge into one draw.
			if ( a.stateGroup != b.stateGroup )
			{
				return a.stateGroup < b.stateGroup;
			}
			if ( a.stageIndex != b.stageIndex )
			{
				return a.stageIndex < b.stageIndex;
			}
			return a.firstIndex < b.firstIndex;
		} );

	int numInlineBatches = 0;
	for ( size_t b = 0; b < s_worldSurfaces.size(); b++ )
	{
		const int m = s_worldSurfaces[b].bmodel;
		if ( m > 0 && (size_t)m < s_brushModels.size() )
		{
			s_brushModels[m].batches.push_back( (uint32_t)b );
			numInlineBatches++;
		}
	}

	// Dynamic-light surfaces, now that every surface's indexes are where
	// they stay: one per candidate surface, from its first batch.
	s_dlightImage = VK_FindImage( "gfx/2d/dlight", true, false );
	if ( !s_dlightImage )
	{
		ri.Printf( PRINT_WARNING, "rd-vulkan: gfx/2d/dlight not found, dynamic lights won't light the world\n" );
		pendingDlights.clear();
	}
	s_dlightSurfacesByModel.assign( std::max<size_t>( s_brushModels.size(), 1 ), std::vector<uint32_t>() );
	for ( const WorldSurfaceBatch &b : s_worldSurfaces )
	{
		auto it = pendingDlights.find( b.groupId );
		if ( it == pendingDlights.end() )
		{
			continue;
		}
		const PendingDlightSurface &pending = it->second;
		WorldDlightSurface d = {};
		d.firstIndex = b.firstIndex;
		d.indexCount = b.indexCount;
		memcpy( d.mins, b.mins, sizeof( d.mins ) );
		memcpy( d.maxs, b.maxs, sizeof( d.maxs ) );
		d.textured = pending.diffuse != nullptr;
		d.pipeline = VK_GetWorldStagePipeline( true, d.textured ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_DST_COLOR,
			VK_BLEND_FACTOR_ONE, false, !pending.twoSided, pending.polygonOffset, true );
		d.descriptorSet = VK_GetStageDescriptorSet( d.textured ? pending.diffuse : s_whiteLightmap, s_dlightImage,
			pending.clamp );
		d.forceSight = b.forceSight;
		d.deformGroup = b.deformGroup;
		d.patchLod = b.patchLod;
		d.fogIndex = b.fogIndex;
		const int m = ( b.bmodel > 0 && (size_t)b.bmodel < s_dlightSurfacesByModel.size() ) ? b.bmodel : 0;
		s_dlightSurfacesByModel[m].push_back( (uint32_t)s_dlightSurfaces.size() );
		s_dlightSurfaces.push_back( d );
		pendingDlights.erase( it );		// once per surface
	}

	// Deformed surfaces' per-frame vertex copies (VK_DeformWorldGroup):
	// one host-visible buffer for the map, each group at its own offset.
	{
		uint32_t total = 0;
		for ( WorldDeformGroup &group : s_deformGroups )
		{
			group.bufferBase = total;
			total += (uint32_t)group.base.size();
		}
		if ( total )
		{
			for ( int i = 0; i < VK_FRAMES_IN_FLIGHT; i++ )
			{
				VK_CreateBuffer( (VkDeviceSize)total * sizeof( WorldVertex ), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
					VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
					&s_deformVertexBuffers[i], &s_deformVertexBufferMemories[i] );
				vkMapMemory( vk.device, s_deformVertexBufferMemories[i], 0, VK_WHOLE_SIZE, 0, (void **)&s_deformVertexBufferMappeds[i] );
				for ( const WorldDeformGroup &group : s_deformGroups )
				{
					memcpy( s_deformVertexBufferMappeds[i] + group.bufferBase, group.base.data(), group.base.size() * sizeof( WorldVertex ) );
				}
			}
			VK_SelectFrameDeformBuffer( vk.currentFrame );
			ri.Printf( PRINT_ALL, "rd-vulkan: %d deformed surface(s), %u vertices\n", (int)s_deformGroups.size(), total );
		}
	}
	VK_UploadDeviceLocalBuffer( cpuVerts.data(), cpuVerts.size() * sizeof( WorldVertex ),
		VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &s_worldVertexBuffer, &s_worldVertexBufferMemory );
	VK_UploadDeviceLocalBuffer( cpuIndexes.data(), cpuIndexes.size() * sizeof( uint32_t ),
		VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &s_worldIndexBuffer, &s_worldIndexBufferMemory );

	s_worldLoaded = true;

	{
		size_t numSprites = 0;
		for ( const WorldSpriteGroup &group : s_spriteGroups )
		{
			numSprites += group.sprites.size();
		}
		if ( numSprites )
		{
			ri.Printf( PRINT_ALL, "rd-vulkan: %d surface sprite group(s), %d sprites\n", (int)s_spriteGroups.size(), (int)numSprites );
		}
	}
	ri.Printf( PRINT_ALL, "rd-vulkan: loaded %s: %d draw batches, %d verts, %d indexes, %d lightmaps, %d flares\n",
		name, (int)s_worldSurfaces.size(), (int)cpuVerts.size(), (int)cpuIndexes.size(), (int)s_lightmapImages.size(),
		(int)s_worldFlares.size() );
	ri.Printf( PRINT_DEVELOPER, "rd-vulkan: %d inline model(s), %d of the draw batches\n",
		(int)s_brushModels.size() - 1, numInlineBatches );
}

// Byte-for-byte copy of rd-vanilla's tr_main.cpp myGlMultMatrix (not
// included, see file header) - kept identical since transform math is easy
// to get subtly wrong by rederiving. IMPORTANT, and easy to get backwards
// (this renderer's first attempt did): when a/b/out are read as GLSL-style
// column-major matrices (data[col*4+row], the layout a mat4 push constant
// actually gets), this computes out = b * a, not out = a * b - the
// arguments are effectively swapped relative to normal multiplication
// notation. Callers must pass (secondTransformApplied, firstTransformApplied)
// to get the usual "apply first, then second" composition - see
// VK_BuildViewMatrix and RE_RenderScene's mvp computation for both call
// sites and why each argument order is what it is. Not static - tr_model.cpp
// reuses it for entity model matrices rather than rederiving the same
// easy-to-get-backwards math, see tr_local.h.
int VK_BrushModelIndex( const char *name )
{
	if ( !name || name[0] != '*' || !name[1] )
	{
		return 0;
	}
	for ( const char *c = name + 1; *c; c++ )
	{
		if ( *c < '0' || *c > '9' )
		{
			return 0;	// e.g. misc_bsp's "*1-2"
		}
	}
	const int index = atoi( name + 1 );
	return ( index > 0 && (size_t)index < s_brushModels.size() ) ? index : 0;
}

// rd-vanilla's RE_GetBModelVerts (tr_world.cpp): the corners of the face
// breakable glass shatters from (g_breakable.cpp's funcGlassDie, then
// CG_DoGlass). Of the two largest faces, the one facing the last scene's
// view, else the largest. Like vanilla, the area is compared as an int and
// `normal` is not written (CG_DoGlass doesn't read it).
static float VK_QuadArea( const float *v1, const float *v2, const float *v3, const float *v4 )
{
	vec3_t vec1, vec2, dis1, dis2;
	VectorSubtract( v1, v2, vec1 );
	VectorSubtract( v1, v4, vec2 );
	CrossProduct( vec1, vec2, dis1 );
	VectorScale( dis1, 0.25f, dis1 );
	VectorSubtract( v3, v2, vec1 );
	VectorSubtract( v3, v4, vec2 );
	CrossProduct( vec1, vec2, dis2 );
	VectorScale( dis2, 0.25f, dis2 );
	return DotProduct( dis1, dis1 ) + DotProduct( dis2, dis2 );
}

void RE_GetBModelVerts( int bmodelIndex, vec3_t *verts, vec3_t normal )
{
	(void)normal;
	const int index = bmodelIndex - VK_BRUSH_MODEL_HANDLE_BASE;
	if ( !verts || index <= 0 || (size_t)index >= s_brushModels.size() || s_brushModels[index].faces.empty() )
	{
		if ( verts )
		{
			for ( int t = 0; t < 4; t++ )
			{
				VectorClear( verts[t] );
			}
		}
		return;
	}
	const std::vector<BrushFace> &faces = s_brushModels[index].faces;
	int maxDist[2] = { 0, 0 };
	int maxIndx[2] = { 0, 0 };
	for ( int i = 0; i < (int)faces.size(); i++ )
	{
		const int dist = (int)VK_QuadArea( faces[i].points[0], faces[i].points[1], faces[i].points[2], faces[i].points[3] );
		if ( dist > maxDist[0] )
		{
			maxDist[1] = maxDist[0];
			maxIndx[1] = maxIndx[0];
			maxDist[0] = dist;
			maxIndx[0] = i;
		}
		else if ( dist >= maxDist[1] )
		{
			maxDist[1] = dist;
			maxIndx[1] = i;
		}
	}
	const float dot1 = DotProduct( faces[maxIndx[0]].normal, s_lastViewForward );
	const float dot2 = DotProduct( faces[maxIndx[1]].normal, s_lastViewForward );
	int i = maxIndx[0];
	if ( dot2 < dot1 && dot2 < 0.0f )
	{
		i = maxIndx[1];
	}
	for ( int t = 0; t < 4; t++ )
	{
		VectorCopy( faces[i].points[t], verts[t] );
	}
}

bool VK_BrushModelBounds( qhandle_t handle, float mins[3], float maxs[3] )
{
	const int index = handle - VK_BRUSH_MODEL_HANDLE_BASE;
	if ( index <= 0 || (size_t)index >= s_brushModels.size() )
	{
		return false;
	}
	VectorCopy( s_brushModels[index].mins, mins );
	VectorCopy( s_brushModels[index].maxs, maxs );
	return true;
}

void VK_MultiplyMatrix( const float *a, const float *b, float *out )
{
	for ( int i = 0; i < 4; i++ )
	{
		for ( int j = 0; j < 4; j++ )
		{
			out[i * 4 + j] =
				a[i * 4 + 0] * b[0 * 4 + j]
				+ a[i * 4 + 1] * b[1 * 4 + j]
				+ a[i * 4 + 2] * b[2 * 4 + j]
				+ a[i * 4 + 3] * b[3 * 4 + j];
		}
	}
}

// World-to-camera-space matrix from refdef_t's origin/axis, using the same
// construction as rd-vanilla's R_RotateForViewer (tr_main.cpp): rotate by
// the view axes, translate by -origin, then apply a fixed rotation from
// Quake's "looking down +X" world convention into a GL-style "looking down
// -Z" camera space. That fixed rotation is convention-only (not a GL call),
// so it applies to Vulkan's camera space the same way.
static void VK_BuildViewMatrix( const refdef_t *fd, float *out )
{
	float viewer[16] = {};
	viewer[0] = fd->viewaxis[0][0]; viewer[4] = fd->viewaxis[0][1]; viewer[8] = fd->viewaxis[0][2];
	viewer[1] = fd->viewaxis[1][0]; viewer[5] = fd->viewaxis[1][1]; viewer[9] = fd->viewaxis[1][2];
	viewer[2] = fd->viewaxis[2][0]; viewer[6] = fd->viewaxis[2][1]; viewer[10] = fd->viewaxis[2][2];
	viewer[12] = -fd->vieworg[0] * viewer[0] - fd->vieworg[1] * viewer[4] - fd->vieworg[2] * viewer[8];
	viewer[13] = -fd->vieworg[0] * viewer[1] - fd->vieworg[1] * viewer[5] - fd->vieworg[2] * viewer[9];
	viewer[14] = -fd->vieworg[0] * viewer[2] - fd->vieworg[1] * viewer[6] - fd->vieworg[2] * viewer[10];
	viewer[15] = 1;

	static const float flip[16] = {
		0, 0, -1, 0,
		-1, 0, 0, 0,
		0, 1, 0, 0,
		0, 0, 0, 1
	};

	// Want: out = flip * viewer (apply viewer's world->quake-camera-space
	// rotation/translation first, then flip into GL/Vulkan axes). Per
	// VK_MultiplyMatrix's comment, that means passing (viewer, flip).
	VK_MultiplyMatrix( viewer, flip, out );
}

// Perspective projection, same x/y formulas as rd-vanilla's R_SetupProjection
// (tr_main.cpp) but with the z row rederived for Vulkan's [0,1] depth-clip
// range instead of GL's [-1,1] (GL: z_ndc = row2.v / -z_view with row2 =
// (-(zFar+zNear)/depth, -2*zFar*zNear/depth); Vulkan needs (z_ndc+1)/2, i.e.
// new_row2 = 0.5*row2 + 0.5*row3 where row3 = (0,0,-1,0) - works out to the
// standard Vulkan-clip perspective z row below). The x/y rows are untouched
// by that change. Y-flip (Vulkan NDC is Y-down, GL is Y-up) is handled
// separately via a negative-height VkViewport in RE_RenderScene, not here.
static void VK_BuildProjectionMatrix( const refdef_t *fd, float *out )
{
	const float zNear = 4.0f;
	// No dynamic far-clip/visBounds computation yet (see README.md) - a
	// generous fixed distance is safe for a first pass, just less efficient
	// depth precision-wise than rd-vanilla's per-frame computed zFar. This
	// was 4096 originally ("generous" for academy1's compact indoor
	// courtyard, the scene it was tuned against) but far too short for a
	// real open outdoor level: hoth2's BSP bounds span roughly 25400 units
	// corner-to-corner, so any camera more than 4096 units from a piece of
	// visible terrain - trivially true for most of an open snow field, not
	// an edge case - had that terrain silently far-plane-clipped every
	// frame, confirmed directly (raising this value made previously-missing
	// terrain reappear) while chasing a user report that hoth2 rendered as
	// almost entirely flat grey. 65536 comfortably covers hoth2's actual
	// measured worst case (camera at one corner, geometry at the opposite
	// one) with margin for other maps, without being large enough to cause
	// obviously bad depth-buffer precision for near geometry.
	const float zFar = VK_Z_FAR;

	float ymax = zNear * tanf( fd->fov_y * (float)M_PI / 360.0f );
	float ymin = -ymax;
	float xmax = zNear * tanf( fd->fov_x * (float)M_PI / 360.0f );
	float xmin = -xmax;

	float width = xmax - xmin;
	float height = ymax - ymin;
	float depth = zFar - zNear;

	memset( out, 0, sizeof( float ) * 16 );
	out[0] = 2 * zNear / width;
	out[8] = ( xmax + xmin ) / width;
	out[5] = 2 * zNear / height;
	out[9] = ( ymax + ymin ) / height;
	out[10] = -zFar / depth;
	out[14] = -zFar * zNear / depth;
	out[11] = -1;
}

// Standard Gribb-Hartmann plane extraction from a combined view-projection
// matrix, adjusted for Vulkan's [0,1] depth-clip range instead of GL's
// [-1,1] (only the near plane's formula differs between the two - see the
// comment inline below). Each plane is (a,b,c,d) such that a point is
// "inside" when a*x + b*y + c*z + d >= 0. mvp is column-major (data[col*4+
// row], the same convention VK_BuildProjectionMatrix/VK_MultiplyMatrix use
// throughout this file), so "row i" of the matrix is { mvp[i], mvp[4+i],
// mvp[8+i], mvp[12+i] }, not four consecutive elements.
static void VK_ExtractFrustumPlanes( const float *mvp, float planes[6][4] )
{
	float row0[4] = { mvp[0], mvp[4], mvp[8], mvp[12] };
	float row1[4] = { mvp[1], mvp[5], mvp[9], mvp[13] };
	float row2[4] = { mvp[2], mvp[6], mvp[10], mvp[14] };
	float row3[4] = { mvp[3], mvp[7], mvp[11], mvp[15] };

	for ( int i = 0; i < 4; i++ ) planes[0][i] = row3[i] + row0[i]; // left
	for ( int i = 0; i < 4; i++ ) planes[1][i] = row3[i] - row0[i]; // right
	for ( int i = 0; i < 4; i++ ) planes[2][i] = row3[i] + row1[i]; // bottom
	for ( int i = 0; i < 4; i++ ) planes[3][i] = row3[i] - row1[i]; // top
	// Near: Vulkan's clip-space z ranges [0,1] (not GL's [-1,1]), and z_clip
	// >= 0 is exactly row2.v >= 0 - no row3 term needed, unlike GL's near
	// plane (row3+row2) or Vulkan's own far plane (row3-row2) below.
	for ( int i = 0; i < 4; i++ ) planes[4][i] = row2[i];           // near
	for ( int i = 0; i < 4; i++ ) planes[5][i] = row3[i] - row2[i]; // far
}

// True if the AABB is entirely on the outside of at least one frustum plane
// (a real intersection/inside case returns false, including partial overlap
// - this is a conservative "definitely not visible" test, not an exact
// visibility test, which is exactly what culling needs: false negatives
// here would incorrectly hide visible geometry, false positives just mean
// an off-screen box gets submitted anyway, harmless).
// outsidePlane, if given, gets the plane that rejected it.
static bool VK_AABBOutsideFrustum( const float mins[3], const float maxs[3], const float planes[6][4], int *outsidePlane )
{
	if ( r_nocull->integer == 1 )
	{
		return false;
	}
	for ( int i = 0; i < 6; i++ )
	{
		const float *p = planes[i];
		// The AABB corner most positive along this plane's normal - if even
		// that corner is outside, every other corner is too.
		float x = ( p[0] >= 0 ) ? maxs[0] : mins[0];
		float y = ( p[1] >= 0 ) ? maxs[1] : mins[1];
		float z = ( p[2] >= 0 ) ? maxs[2] : mins[2];
		if ( p[0] * x + p[1] * y + p[2] * z + p[3] < 0 )
		{
			if ( outsidePlane )
			{
				*outsidePlane = i;
			}
			return true;
		}
	}
	return false;
}

bool VK_BoxOutsideView( const float *mvp, const float mins[3], const float maxs[3] )
{
	float planes[6][4];
	VK_ExtractFrustumPlanes( mvp, planes );
	return VK_AABBOutsideFrustum( mins, maxs, planes );
}

void VK_BeginFlareFrame( VkCommandBuffer cmd )
{
	FlareQueryFrame &frame = s_flareQueries[vk.currentFrame];
	s_flareScene = 0;
	s_flareCursor = 0;
	if ( s_worldFlares.empty() )
	{
		return;
	}
	if ( !frame.pool )
	{
		VkQueryPoolCreateInfo info = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
		info.queryType = VK_QUERY_TYPE_OCCLUSION;
		info.queryCount = FLARE_QUERIES;
		VK_Check( vkCreateQueryPool( vk.device, &info, nullptr, &frame.pool ), "vkCreateQueryPool (flares)" );
	}
	else if ( !frame.asked.empty() )
	{
		// Value and availability; the frame's fence has been waited for.
		std::vector<std::array<uint32_t, 2>> results( frame.asked.size() );
		vkGetQueryPoolResults( vk.device, frame.pool, 0, (uint32_t)results.size(), results.size() * sizeof( results[0] ), results.data(),
			sizeof( results[0] ), VK_QUERY_RESULT_WITH_AVAILABILITY_BIT );
		for ( size_t i = 0; i < results.size(); i++ )
		{
			if ( results[i][1] )
			{
				s_flareSeen[frame.asked[i].first][frame.asked[i].second] = { frame.serial, results[i][0] != 0 };
			}
		}
	}
	frame.asked.clear();
	frame.serial = vk.frameSerial;
	vkCmdResetQueryPool( cmd, frame.pool, 0, FLARE_QUERIES );
}

void VK_ShutdownFlareQueries( void )
{
	for ( FlareQueryFrame &frame : s_flareQueries )
	{
		if ( frame.pool )
		{
			vkDestroyQueryPool( vk.device, frame.pool, nullptr );
		}
		frame = FlareQueryFrame();
	}
}

// Draws the map's flares (MST_FLARE, glows on light sources), camera-facing
// quads: rd-vanilla's RB_SurfaceFlare with the shader's stage. The quad is 3
// units off the surface and shrinks with the distance below 512 units.
void VK_DrawWorldFlares( const float *mvp, const refdef_t *fd )
{
	static cvar_t *r_flares = ri.Cvar_Get( "r_flares", "1", CVAR_ARCHIVE_ND );
	if ( s_worldFlares.empty() || !vk.frameActive || !r_flares->integer || vk.glowPass || !r_drawworld->integer )
	{
		return;
	}
	VkCommandBuffer cmd = vk.activeCommandBuffer;
	const int scene = s_flareScene++;
	FlareQueryFrame &queries = s_flareQueries[vk.currentFrame];
	// (Not in a frame that began before the map was there: its queries weren't reset.)
	const bool test = r_flares->integer == 1 && scene < FLARE_SCENES && queries.pool && queries.serial == vk.frameSerial;
	if ( test && s_flareSeen[scene].size() != s_worldFlares.size() )
	{
		s_flareSeen[scene].assign( s_worldFlares.size(), FlareSeen() );
	}
	const float timeSeconds = (float)fd->time / 1000.0f;

	// Six vertices of a camera-facing quad.
	auto addQuad = [&]( const float origin[3], float halfWidth, float halfHeight, const float color[4] )
	{
		static const float corner[6][2] = { { 1, 1 }, { -1, 1 }, { 1, -1 }, { 1, -1 }, { -1, 1 }, { -1, -1 } };	// left, up
		PolyVertex *out = (PolyVertex *)vk.flareVertexBufferMapped + s_flareCursor;
		for ( const float *c : corner )
		{
			PolyVertex v = {};
			for ( int k = 0; k < 3; k++ )
			{
				v.pos[k] = origin[k] + fd->viewaxis[1][k] * c[0] * halfWidth + fd->viewaxis[2][k] * c[1] * halfHeight;
			}
			v.uv[0] = c[0] > 0.0f ? 0.0f : 1.0f;
			v.uv[1] = c[1] > 0.0f ? 0.0f : 1.0f;
			memcpy( v.color, color, sizeof( v.color ) );
			*out++ = v;
		}
		s_flareCursor += 6;
	};

	// The flares to draw (first vertex, flare), and the tests for the next
	// frames, a pixel each.
	static std::vector<std::pair<uint32_t, const WorldFlare *>> draws;
	static std::vector<std::pair<uint32_t, uint32_t>> tests;
	draws.clear();
	tests.clear();
	for ( uint32_t n = 0; n < (uint32_t)s_worldFlares.size() && s_flareCursor + 12 <= FLARE_VERTEX_BUFFER_CAPACITY; n++ )
	{
		const WorldFlare &flare = s_worldFlares[n];
		vec3_t delta;
		VectorSubtract( flare.origin, fd->vieworg, delta );
		const float depth = DotProduct( delta, fd->viewaxis[0] );
		const float w = tanf( DEG2RAD( fd->fov_x * 0.5f ) ), h = tanf( DEG2RAD( fd->fov_y * 0.5f ) );
		if ( depth <= 4.0f || fabsf( DotProduct( delta, fd->viewaxis[1] ) ) >= depth * w || fabsf( DotProduct( delta, fd->viewaxis[2] ) ) >= depth * h )
		{
			continue;	// off the screen
		}
		// Nothing can be 24 units nearer than a light that near.
		if ( test && depth > 29.0f )
		{
			const float nearer = ( depth - 24.0f ) / depth;
			vec3_t at;
			VectorMA( fd->vieworg, nearer, delta, at );
			static const float black[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			if ( queries.asked.size() + tests.size() < FLARE_QUERIES )
			{
				tests.push_back( { s_flareCursor, n } );
				addQuad( at, w * ( depth - 24.0f ) / fd->width, h * ( depth - 24.0f ) / fd->height, black );
			}
			const FlareSeen &seen = s_flareSeen[scene][n];
			if ( !seen.visible || seen.serial + VK_FRAMES_IN_FLIGHT + 1 < vk.frameSerial )
			{
				continue;
			}
		}

		vec3_t origin, dir;
		VectorMA( flare.origin, 3.0f, flare.normal, origin );
		VectorSubtract( origin, fd->vieworg, dir );
		const float dist = VectorNormalize( dir );
		// rgbGen vertex: fades as the light's surface turns away.
		float color[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		const vkStageColorGen_t rgbGen = flare.stage ? flare.stage->rgbGen : STAGECOLOR_VERTEX;
		if ( rgbGen == STAGECOLOR_VERTEX )
		{
			color[0] = color[1] = color[2] = fabsf( DotProduct( dir, flare.normal ) );
		}
		else if ( rgbGen == STAGECOLOR_CONST )
		{
			VectorCopy( flare.stage->rgbConst, color );
		}
		else if ( rgbGen == STAGECOLOR_WAVE )
		{
			color[0] = color[1] = color[2] = Com_Clamp( 0.0f, 1.0f, VK_EvalStageRgbWave( flare.stage->rgbWave, timeSeconds ) );
		}
		if ( flare.stage && flare.stage->identityLight && rgbGen != STAGECOLOR_WAVE )
		{
			VectorScale( color, VK_IdentityLightColor(), color );
		}
		// rd-vanilla's adjustColorsForFog for an additive stage (poly.vert's
		// flag 8). The quad faces the camera, so all of it is at one depth.
		if ( flare.fogFades && ( s_laGoggles || flare.fogIndex >= 0 ) )
		{
			const float opaque = s_laGoggles ? s_laGogglesFog.opaqueDist : s_worldFogs[flare.fogIndex].opaqueDist;
			const float fogDepth = DotProduct( origin, fd->viewaxis[0] ) - DotProduct( fd->vieworg, fd->viewaxis[0] );
			if ( opaque > 0.0f && fogDepth > 0.0f )
			{
				VectorScale( color, 1.0f - sqrtf( std::min( fogDepth / opaque, 1.0f ) ), color );
			}
		}
		const float radius = std::max( 5.0f, dist < 512.0f ? flare.radius * dist / 512.0f : flare.radius );
		draws.push_back( { s_flareCursor, &flare } );
		addQuad( origin, radius, radius, color );
	}
	vk_pc.flareAdds += (int)s_worldFlares.size();
	vk_pc.flareTests += (int)tests.size();
	vk_pc.flareRenders += (int)draws.size();
	if ( draws.empty() && tests.empty() )
	{
		return;
	}

	vkPolyPushConstants_t polyPush;
	VK_PolyPushIdentity( polyPush, mvp );
	vkCmdPushConstants( cmd, vk.polyPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof( polyPush ), &polyPush );
	const VkDeviceSize offset = 0;
	vkCmdBindVertexBuffers( cmd, 0, 1, &vk.flareVertexBuffer, &offset );
	auto bindPipeline = [&]( VkPipeline pipeline )
	{
		if ( pipeline != vk.lastBoundPipeline )
		{
			vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
			vk.lastBoundPipeline = pipeline;
		}
	};
	if ( !tests.empty() )
	{
		// Leaves the picture as it is.
		bindPipeline( VK_GetPolyStagePipeline( true, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE ) );
		vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.polyPipelineLayout,
			0, 1, &s_worldFlares[0].image->descriptorSet, 0, nullptr );
		for ( const std::pair<uint32_t, uint32_t> &t : tests )
		{
			const uint32_t query = (uint32_t)queries.asked.size();
			vkCmdBeginQuery( cmd, queries.pool, query, 0 );
			vkCmdDraw( cmd, 6, 1, t.first, 0 );
			vkCmdEndQuery( cmd, queries.pool, query );
			queries.asked.push_back( { scene, t.second } );
		}
	}
	for ( const std::pair<uint32_t, const WorldFlare *> &draw : draws )
	{
		const WorldFlare &flare = *draw.second;
		bindPipeline( flare.stage
			? VK_GetPolyStagePipeline( flare.stage->blend, flare.stage->srcBlend, flare.stage->dstBlend, false, flare.stage->depthFunc )
			: vk.polyPipelineAdditive );
		vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.polyPipelineLayout, 0, 1, &flare.image->descriptorSet, 0, nullptr );
		vkCmdDraw( cmd, 6, 1, draw.first, 0 );
	}
}

// Back to the full-screen viewport/scissor after a scene: 2D drawing
// (RE_StretchPic) that follows in the same frame doesn't set its own.
static void VK_RestoreFullViewport( VkCommandBuffer cmd )
{
	VkViewport fullViewport = { 0, 0, (float)vk.swapchainExtent.width, (float)vk.swapchainExtent.height, 0.0f, 1.0f };
	VkRect2D fullScissor = { { 0, 0 }, vk.swapchainExtent };
	vkCmdSetViewport( cmd, 0, 1, &fullViewport );
	vkCmdSetScissor( cmd, 0, 1, &fullScissor );
}


static void VK_RenderSceneView( const refdef_t *fd );
static void VK_SetViewFogIndex( const refdef_t *fd );

// The scene's rectangle in pixels, top-down, clamped to the framebuffer, and
// its (Y-flipped) viewport. The refdef is in the pixels the game was given
// (vk.gameWidth/gameHeight); after a window resize the swapchain has
// another size, and the rectangle is scaled to it, so the view still fills
// the window (the 2D screen is a fixed 640x480 stretched over it anyway).
static void VK_SceneRect( const refdef_t *fd, VkViewport &viewport, VkRect2D &scissor )
{
	const float sx = vk.gameWidth > 0 ? (float)vk.swapchainExtent.width / vk.gameWidth : 1.0f;
	const float sy = vk.gameHeight > 0 ? (float)vk.swapchainExtent.height / vk.gameHeight : 1.0f;
	const float x0 = fd->x * sx, y0 = fd->y * sy;
	const float x1 = ( fd->x + fd->width ) * sx, y1 = ( fd->y + fd->height ) * sy;
	viewport = { x0, y1, x1 - x0, -( y1 - y0 ),
		vk.scenery == vk.SCENERY_RECORDING ? SCENERY_DEPTH : 0.0f, vk.scenery == vk.SCENERY_WAITING ? SCENERY_DEPTH : 1.0f };
	const int scissorX0 = std::max( (int)lroundf( x0 ), 0 ), scissorY0 = std::max( (int)lroundf( y0 ), 0 );
	const int scissorX1 = std::min( (int)lroundf( x1 ), (int)vk.swapchainExtent.width );
	const int scissorY1 = std::min( (int)lroundf( y1 ), (int)vk.swapchainExtent.height );
	scissor = { { scissorX0, scissorY0 },
		{ (uint32_t)std::max( scissorX1 - scissorX0, 0 ), (uint32_t)std::max( scissorY1 - scissorY0, 0 ) } };
}

// Nothing but the clear colour is behind the scene, and it's the fog's.
static bool s_sceneOnClearColor = false;

void RE_RenderScene( const refdef_t *fd )
{
	if ( r_norefresh->integer )
	{
		VK_ConsumeSceneLists();
		return;
	}
	if ( !r_drawentities->integer )
	{
		VK_DropSceneEntities();
	}
	VectorCopy( fd->viewaxis[0], s_lastViewForward );
	// Dynamic glow (r_DynamicGlow): like vanilla, for scenes with a world.
	const bool glow = r_DynamicGlow->integer && vk.frameActive && s_worldLoaded && !( fd->rdflags & RDF_NOWORLDMODEL );
	// The sky portal scene, if nothing is in the way of drawing it after the
	// main scene's solid surfaces (VK_BeginScenery). r_sceneryLast 0: first,
	// as vanilla, to compare.
	static cvar_t *r_sceneryLast = ri.Cvar_Get( "r_sceneryLast", "1", CVAR_ARCHIVE );
	static int s_sceneryRect[4];
	const int rect[4] = { fd->x, fd->y, fd->width, fd->height };
	const bool world = vk.frameActive && s_worldLoaded && !( fd->rdflags & RDF_NOWORLDMODEL );
	if ( !world || ( fd->rdflags & RDF_SKYBOXPORTAL ) || memcmp( rect, s_sceneryRect, sizeof( rect ) ) )
	{
		VK_InsertScenery();	// not the scene that covers it
	}
	const bool scenery = world && ( fd->rdflags & RDF_SKYBOXPORTAL ) && r_sceneryLast->integer && !glow &&
		vk.depthFormat != VK_FORMAT_D24_UNORM_S8_UINT && !vk.sceneDrawn && VK_SceneFitsScenery();
	vk.sceneDrawn = vk.sceneDrawn || vk.frameActive;
	s_sceneOnClearColor = vk.colorClean && VectorCompare( vk.clearColor, s_skyClearColor );
	vk.colorClean = false;
	if ( scenery )
	{
		memcpy( s_sceneryRect, rect, sizeof( rect ) );
		VK_BeginScenery();
	}
	vk.glowRecord = glow;
	VK_RenderSceneView( fd );
	vk.glowRecord = false;
	if ( scenery )
	{
		VK_EndScenery();
	}
	if ( glow )
	{
		VkViewport viewport;
		VkRect2D view;
		VK_SceneRect( fd, viewport, view );
		if ( VK_DynamicGlowBegin( view, viewport ) )
		{
			vk.glowPass = true;
			VK_RenderSceneView( fd );
			vk.glowPass = false;
			VK_DynamicGlowEnd( view, viewport );
		}
		VK_RestoreFullViewport( vk.activeCommandBuffer );
	}
	// As vanilla (r_firstSceneEntity etc.): a scene uses what was added since
	// the previous one, so the portal scene's own entities - added for it
	// alone - don't reach the real scene.
	VK_ConsumeSceneLists();
}

static void VK_RenderSceneView( const refdef_t *fd )
{
	if ( fd->rdflags & RDF_SKYBOXPORTAL )
	{
		s_skyboxPortal = true;
	}
	if ( !vk.frameActive )
	{
		return;
	}
	VK_SetViewFogIndex( fd );
	// RDF_NOWORLDMODEL: a scene of entities only, no map geometry - the UI's
	// 3D model items (the character, saber and force-power menus) and
	// cgame's own model views. rd-vanilla draws these with no world loaded
	// at all; here they take the early-out branch after the depth clear
	// below. A normal scene needs the map.
	const bool noWorld = ( fd->rdflags & RDF_NOWORLDMODEL ) != 0;
	if ( !noWorld && !s_worldLoaded )
	{
		return;
	}

	VkCommandBuffer cmd = vk.activeCommandBuffer;
	s_lastSceneRdflags = fd->rdflags;
	s_lastSceneTime = fd->time;

	float viewMatrix[16], projMatrix[16], mvp[16];
	VK_BuildViewMatrix( fd, viewMatrix );
	VK_BuildProjectionMatrix( fd, projMatrix );
	// Want: mvp = projection * view (apply view first, then projection).
	// Per VK_MultiplyMatrix's comment, that means passing (view, projection).
	VK_MultiplyMatrix( viewMatrix, projMatrix, mvp );

	// Vulkan's NDC is Y-down where GL's is Y-up; a negative-height viewport
	// (core since Vulkan 1.1, which this renderer already requires) flips Y
	// back without touching the projection matrix, so VK_BuildProjectionMatrix
	// above can otherwise mirror rd-vanilla's formulas directly.
	// Clamped to the framebuffer: a UI model's view rectangle can reach past
	// the screen edge, and a clear rectangle (below) must lie inside the
	// render area.
	VkViewport viewport;
	VkRect2D scissor;
	VK_SceneRect( fd, viewport, scissor );
	vkCmdSetViewport( cmd, 0, 1, &viewport );
	vkCmdSetScissor( cmd, 0, 1, &scissor );
	VK_SetSceneViewport( viewport );

	// Every scene starts with a fresh depth buffer in its own rectangle,
	// like rd-vanilla's RB_BeginDrawingView (qglClear of GL_DEPTH_BUFFER_BIT
	// with the scissor set to the view). The render pass already clears
	// depth once per frame, which covers a single scene; a second scene in
	// the same frame (a UI model drawn over the menu, or over a paused
	// game's world) would otherwise be depth-tested against the first.
	VkClearAttachment depthClear = {};
	depthClear.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | ( vk.depthHasStencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0 );
	depthClear.clearValue.depthStencil = { 1.0f, 0 };
	VkClearRect depthRect = { scissor, 0, 1 };
	if ( scissor.extent.width && scissor.extent.height && !vk.glowPass )
	{
		// Not for the first scene: the pass did, and this clear isn't cheap
		// (0.15 ms at 1920x1080 on an Intel HD 620).
		if ( !vk.depthClean )
		{
			vkCmdClearAttachments( cmd, 1, &depthClear, 1, &depthRect );
		}
		vk.depthClean = false;
	}

	if ( noWorld )
	{
		VK_DrawGhoul2Entities( mvp, fd );
		VK_DrawStencilShadows( mvp );
		VK_DrawLateModelDraws( LATE_BLENDED, mvp, fd );
		VK_DrawScenePolys( mvp, fd );
		VK_DrawLateModelDraws( LATE_POST, mvp, fd );
		VK_DrawBurningEntities();
		VK_DrawDistortionEntities( mvp, fd, viewport, scissor );
		VK_DrawDistortionFill( fd, viewport, scissor );
		VK_DrawDebugLines( &viewport );
		VK_RestoreFullViewport( vk.activeCommandBuffer );
		return;
	}


	if ( vk.worldPipeline != vk.lastBoundPipeline )
	{
		vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipeline );
		vk.lastBoundPipeline = vk.worldPipeline;
	}

	vkWorldPushConstants_t worldPush = {};
	memcpy( worldPush.mvp, mvp, sizeof( mvp ) );
	worldPush.camPos[0] = fd->vieworg[0];
	worldPush.camPos[1] = fd->vieworg[1];
	worldPush.camPos[2] = fd->vieworg[2];
	// Overbright factor (world.frag) - 1.0 for every world batch, lightmapped
	// or vertex-lit, like rd-vanilla: with its default cvars
	// (r_overBrightBits 0, r_mapOverBrightBits 0) the lightmap stage is a
	// plain texture * lightmap, and any r_mapOverBrightBits boost is baked
	// into the texels at load instead (VK_ColorShiftLightingBytes). This was
	// 2.0 (a Quake 3 "overbright bits" assumption) and rendered every
	// lightmapped surface twice as bright as vanilla - see README.md's
	// "World lightmaps were drawn at twice vanilla's brightness".
	worldPush.camPos[3] = 0.0f; // texture matrix m1 (see world.vert)
	// fogColor/fogStart left zeroed (no fog) here - each batch's own fog
	// assignment, or lack of one, is applied per-batch in the draw loop
	// below via batch.fogIndex, matching real Quake3's per-surface
	// dsurface_t.fogNum rather than blanket-applying one fog to the whole
	// world regardless of what each surface actually compiled into (see
	// WorldSurfaceBatch::fogIndex's comment).
	// uvScale must be set explicitly to the identity (1,1), not left at
	// zero-init's 0,0 - see vkWorldPushConstants_t's own comment (tr_local.h)
	// for why a missed uvScale init is a silent wrong-texture bug, not a
	// crash.
	worldPush.uvScale[0] = 1.0f;
	worldPush.uvScale[1] = 1.0f;
	// uvScale.z is the tcGen-environment flag (see the per-batch loop below,
	// and vkWorldPushConstants_t's own comment) - 0.0 (ordinary UVs) is the
	// correct starting state here, same explicit-not-implicit-zero
	// discipline as uvScale.xy above.
	worldPush.uvScale[2] = 0.0f;
	// uvScale.w is this batch's alphaFunc mode (see the per-batch loop
	// below, and vkWorldPushConstants_t's own comment) - 0.0 (no test) is
	// the correct starting state here, same explicit-not-implicit-zero
	// discipline as uvScale.xy/z above.
	worldPush.uvScale[3] = 0.0f;
	// turb.xy is this batch's tcMod-turb amplitude/precomputed-now (see the
	// per-batch loop below, and vkWorldPushConstants_t's own comment) - 0,0
	// (amplitude 0 is a true no-op regardless of the second component) is
	// the correct starting state here, same explicit-not-implicit-zero
	// discipline as uvScale above.
	worldPush.turb[0] = 0.0f;
	worldPush.turb[1] = 0.0f;
	vkCmdPushConstants( cmd, vk.worldPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
		0, sizeof( worldPush ), &worldPush );

	VkDeviceSize vertexOffset = 0;
	vkCmdBindVertexBuffers( cmd, 0, 1, &s_worldVertexBuffer, &vertexOffset );
	vkCmdBindIndexBuffer( cmd, s_worldIndexBuffer, 0, VK_INDEX_TYPE_UINT32 );

	float frustumPlanes[6][4];
	VK_ExtractFrustumPlanes( mvp, frustumPlanes );

	// Real rd-vanilla's own R_SetupFrustum (tr_main.cpp) doesn't derive its
	// far plane from the projection matrix's own zFar at all - that's set
	// separately, generously, from the farthest visible BSP-model corner
	// (R_SetupProjection: `zFar = Com_Clamp(2048, distanceCull*1.732,
	// sqrt(farthestCornerDistance))`), specifically so shadow/other passes
	// that need real depth range aren't clipped early. The far *culling*
	// plane real vanilla actually tests scene geometry against is a
	// completely separate, tighter one: a plane perpendicular to the view
	// direction at `distanceCull*1.02` (the `*1.02` is real vanilla's own
	// "a little slack so we don't cull stuff" - see that function's own
	// comment). Extracting this renderer's far plane from the projection
	// matrix instead inherited whatever generous zFar the projection
	// actually used, silently losing this real, separate far-cull distance
	// entirely - confirmed the real, concrete cause of hoth2's distant
	// terrain (visible in the sky above the near horizon) rendering with
	// full unfogged detail instead of real vanilla's real behavior: not
	// drawing it at all past its own real `distancecull` "1850" worldspawn
	// key (`s_distanceCull`, parsed by VK_LoadWorldspawnFogKeys already,
	// but until now only consumed by this renderer's own ranged-fog
	// `fStart` computation, never for actual culling). Real vanilla applies
	// this to every scene, not just fogged ones - `s_distanceCull` defaults
	// to 12000 (matching real vanilla's own `DEFAULT_DISTANCE_CULL`) when a
	// map has no explicit key, so replacing the matrix-derived far plane
	// unconditionally, rather than only when a map sets one, matches real
	// vanilla exactly rather than only fixing hoth2 specifically.
	{
		float cullDist = s_distanceCull * 1.02f;
		const float *forward = fd->viewaxis[0];
		float originDotForward = fd->vieworg[0] * forward[0] + fd->vieworg[1] * forward[1] + fd->vieworg[2] * forward[2];
		frustumPlanes[5][0] = -forward[0];
		frustumPlanes[5][1] = -forward[1];
		frustumPlanes[5][2] = -forward[2];
		frustumPlanes[5][3] = originDotForward + cullDist;
	}

	static int s_debugCullLogsRemaining = 3;
	VK_MarkVisibleSurfaces( fd );

	float timeSeconds = (float)fd->time / 1000.0f;
	// Rebuild every visible deformed surface for this frame.
	for ( const WorldDeformGroup &group : s_deformGroups )
	{
		if ( group.bmodel || group.styled || !VK_AABBOutsideFrustum( group.mins, group.maxs, frustumPlanes ) )
		{
			VK_DeformWorldGroup( group, fd );
		}
	}
	bool deformBufferBound = false;
	// Advance this map's surface videos and upload their frames first (an
	// upload waits for the queue, so do it before this frame's draws).
	for ( const auto &video : s_worldVideos )
	{
		VK_RunShaderVideo( video.second );
	}
	// Surface sprites draw once the opaque world batches are done, before
	// the first translucent one (VK_DrawWorldSurfaceSprites).
	// One batch's draw, shared by the world pass and inline models: base
	// carries the transform (mvp, camPos); worldPush is what's currently
	// pushed, so unchanged constants aren't pushed again.
	// The draw being accumulated by drawBatch (count 0: none), and the
	// descriptor set last bound by it. Anything else recording commands in
	// between (surface sprites) must flushPending() first and reset boundSet.
	struct
	{
		uint32_t firstIndex = 0, count = 0;
		int32_t vertexOffset = 0;
		// Indices of surfaces outside the view right after the range: a
		// batch that follows them extends the draw across them
		// (skipOutsideBatch).
		uint32_t bridge = 0;
		// The state group and stage it was built for (-1: don't compare).
		int stateGroup = -1, stageIndex = 0;
		bool culled = false;	// for VK_DebugDraw
	} pending;
	// A surface left out because it is outside one of the view's side
	// planes has no pixels, so drawing it changes nothing but costs its
	// vertices - far less than splitting the draw around it, up to a point.
	// Not for the far plane (vanilla's distance cull, nearer than the
	// projection's) or the PVS: those surfaces could show.
	const uint32_t MAX_BRIDGE_INDEXES = 3000;
	auto skipOutsideBatch = [&]( const WorldSurfaceBatch &batch )
	{
		if ( pending.count && batch.firstIndex == pending.firstIndex + pending.count + pending.bridge )
		{
			pending.bridge += batch.indexCount;
		}
	};
	// boundStyleSet: set 1 and vertex bindings 1-3 (WorldSurfaceBatch::styleSet).
	VkDescriptorSet boundSet = VK_NULL_HANDLE, boundStyleSet = VK_NULL_HANDLE;
	bool drawingDlights = false;
	auto flushPending = [&]()
	{
		if ( pending.count )
		{
			vkCmdDrawIndexed( cmd, pending.count, 1, pending.firstIndex, pending.vertexOffset, 0 );
			vk.statsWorldDraws++;
			if ( drawingDlights )
			{
				vk_pc.dlightIndexes += pending.count;
			}
			else
			{
				VK_DebugBuffers( deformBufferBound ? s_deformVertexBuffer : s_worldVertexBuffer, 0, s_worldIndexBuffer );
				VK_DebugDraw( DEBUG_VERTEX_WORLD, worldPush.mvp, pending.firstIndex, pending.count, pending.vertexOffset, pending.culled );
			}
			pending.count = 0;
			pending.bridge = 0;
			pending.stateGroup = -1;
		}
	};

	// The view for patch LOD (VK_PatchLodRange) in the frame of the batches
	// being drawn: the world's, or an inline model's (drawBrushEntities).
	const float *lodCam = fd->vieworg;
	const float *lodForward = fd->viewaxis[0];
	auto drawBatch = [&]( const WorldSurfaceBatch &batch, const vkWorldPushConstants_t &base, float batchTime, int animIndex )
	{
		if ( batch.forceSight && !( fd->rdflags & RDF_ForceSightOn ) )
		{
			return;
		}
		if ( vk.glowPass && !( batch.stage && batch.stage->glow ) )
		{
			return;	// the glow pass draws `glow` stages only
		}
		if ( batch.fogOnly && batch.fogIndex != s_viewFogIndex )
		{
			// Vanilla fogs nothing on a fog volume's surface seen from
			// outside (RB_CalcFogTexCoords: a point on the fog plane is at
			// depth 0); from inside it fogs by distance.
			return;
		}
		if ( batch.fogPass && ( vk.glowPass || !( s_laGoggles || ( batch.fogIndex >= 0 && ( batch.fogIndex != s_globalFogIndex || r_drawfog->integer == 1 ) ) ) ) )
		{
			return;	// not in a fog volume
		}
		if ( batch.lightStyle >= 0 && !( s_styleColors[batch.lightStyle][0] | s_styleColors[batch.lightStyle][1] |
			s_styleColors[batch.lightStyle][2] ) )
		{
			return;	// a light that's off: this pass would add black
		}
		uint32_t firstIndex = batch.firstIndex, indexCount = batch.indexCount;
		if ( batch.patchLod >= 0 )
		{
			VK_PatchLodRange( batch.patchLod, lodCam, lodForward, firstIndex, indexCount );
		}
		auto extendPending = [&]()
		{
			if ( firstIndex != pending.firstIndex + pending.count &&
				( firstIndex != pending.firstIndex + pending.count + pending.bridge || pending.bridge > MAX_BRIDGE_INDEXES ) )
			{
				return false;
			}
			pending.count = firstIndex + indexCount - pending.firstIndex;
			pending.bridge = 0;
			return true;
		};
		// Batches of one state group and stage have the same state by
		// definition (VK_GroupWorldSurfacesByState), and what's pending has
		// it bound and pushed already.
		if ( pending.count && batch.stateGroup == pending.stateGroup && batch.stageIndex == pending.stageIndex )
		{
			vk.statsWorldBatches++;
			if ( !extendPending() )
			{
				const int32_t vertexOffset = pending.vertexOffset;
				flushPending();
				pending.firstIndex = firstIndex;
				pending.count = indexCount;
				pending.vertexOffset = vertexOffset;
				pending.stateGroup = batch.stateGroup;
				pending.stageIndex = batch.stageIndex;
			}
			return;
		}
		// s_worldSurfaces is sorted by blend mode (RE_LoadWorldMap), so this
		// switches at most a handful of times per frame in practice, not
		// per-batch - see WorldSurfaceBatch::blendMode's own comment. Real
		// `depthWrite` batches (WorldSurfaceBatch::depthWrite - see its own
		// comment) aren't separately sorted out from the rest of the
		// BLEND_ALPHA range, so on a map with one of the 3 real matches this
		// closes, expect one or two extra switches into/out of
		// worldPipelineAlphaDepthWrite rather than a strict two-total bound -
		// an accepted, minor cost for how rare real usage is, not worth a
		// second sort key over.
		const bool onlyLightmap = r_lightmap->integer && batch.lightmap;
		if ( r_lightmap->integer && !batch.lightmap && batch.stageIndex && !batch.fogPass )
		{
			return;	// only a surface's lightmap, or else its first stage
		}
		VkPipeline pipeline;
		if ( onlyLightmap )
		{
			// In place of the earlier stages, not blended with them.
			pipeline = VK_GetWorldStagePipeline( false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, true, !batch.twoSided, false, false, false );
		}
		else if ( batch.pipeline )
		{
			pipeline = batch.pipeline;
		}
		else if ( batch.twoSided )
		{
			pipeline = ( batch.blendMode == BLEND_ALPHA )
				? ( batch.depthWrite ? vk.worldPipelineAlphaDepthWrite : vk.worldPipelineAlpha )
				: ( batch.blendMode == BLEND_ADDITIVE ) ? vk.worldPipelineAdditive : vk.worldPipeline;
		}
		else
		{
			pipeline = ( batch.blendMode == BLEND_ALPHA )
				? ( batch.depthWrite ? vk.worldPipelineAlphaDepthWriteCulled : vk.worldPipelineAlphaCulled )
				: ( batch.blendMode == BLEND_ADDITIVE ) ? vk.worldPipelineAdditiveCulled : vk.worldPipelineCulled;
		}
		if ( !batch.pipeline && !onlyLightmap )
		{
			pipeline = VK_WorldPipelineFor( pipeline, batch.alphaFunc );
		}
		// This batch's push constants, rebuilt every time and only sent when
		// they differ from the last push - consecutive batches usually match.
		vkWorldPushConstants_t next = base;

		// Texture matrix (see world.vert): a multi-stage pass composes its
		// stage's tcMods for this frame; a single-pass batch has the
		// first-stage table's scale + scroll (scroll speed already scaled
		// when the script scrolls before scaling).
		float texMatrix[6];
		uint32_t flags = batch.stageFlags;
		if ( batch.stage )
		{
			VK_StageTexMatrix( *batch.stage, batchTime, nullptr, texMatrix );
			if ( batch.stage->tcGenLightmap )
			{
				flags |= 8u;
			}
			if ( batch.stage->alphaGen == STAGECOLOR_SPECULAR )
			{
				flags |= 16u;
			}
		}
		else
		{
			float ss = batch.scrollS * batchTime, st = batch.scrollT * batchTime;
			ss -= floorf( ss );
			st -= floorf( st );
			texMatrix[0] = batch.scaleS; texMatrix[1] = 0.0f; texMatrix[2] = ss;
			texMatrix[3] = 0.0f; texMatrix[4] = batch.scaleT; texMatrix[5] = st;
		}
		if ( batch.envMap )
		{
			flags |= 4u;
		}
		next.uvScale[0] = texMatrix[0];
		next.camPos[3] = texMatrix[1];
		next.fogStart[1] = texMatrix[2];
		next.uvScale[2] = texMatrix[3];
		next.uvScale[1] = texMatrix[4];
		next.fogStart[2] = texMatrix[5];
		// alphaFunc mode (VK_GetShaderAlphaFunc) - world.frag discards.
		next.uvScale[3] = (float)batch.alphaFunc;
		// tcMod turb: amplitude and `phase + time * frequency`
		// (RB_CalcTurbulentTexCoords).
		next.turb[0] = batch.turbAmplitude;
		next.turb[1] = batch.turbPhase + batch.turbFrequency * batchTime;

		// Stage colour (WorldSurfaceBatch::stageFlags): constants, with
		// rgbGen/alphaGen waves evaluated now and clamped to 0..1 like
		// rd-vanilla's RB_CalcWaveColor/RB_CalcWaveAlpha.
		uint32_t stageColorPacked = 0;
		if ( batch.stageFlags )
		{
			float color[4] = { batch.stageColor[0], batch.stageColor[1], batch.stageColor[2], batch.stageColor[3] };
			if ( batch.lightStyle >= 0 )
			{
				for ( int c = 0; c < 3; c++ )
				{
					color[c] = s_styleColors[batch.lightStyle][c] / 255.0f;
				}
			}
			if ( batch.rgbWave )
			{
				const float glow = VK_EvalStageRgbWave( batch.rgbWaveParams, batchTime );
				color[0] = color[1] = color[2] = glow;
			}
			if ( batch.alphaWave )
			{
				color[3] = VK_EvalStageWave( batch.alphaWaveParams, batchTime );
			}
			if ( batch.identityLight )
			{
				VectorScale( color, VK_IdentityLightColor(), color );
			}
			for ( int c = 0; c < 4; c++ )
			{
				const float v = color[c] < 0.0f ? 0.0f : ( color[c] > 1.0f ? 1.0f : color[c] );
				stageColorPacked |= (uint32_t)( v * 255.0f + 0.5f ) << ( c * 8 );
			}
		}
		// Bit 6: lightmaps white (light amplification goggles).
		next.lightDirPacked = ( flags | ( s_laGoggles || r_fullbright->integer ? 64u : 0u ) ) << 24;
		next.directedPacked = stageColorPacked;
		if ( batch.identityLight && !( flags & 1u ) )
		{
			next.ambientPacked = 0x007f7f7fu;	// world.vert's tint for the vertex colour
		}

		if ( VK_SurfaceFogPush( batch.fogIndex, next.fogColor, next.fogColor[3], next.fogStart[0] ) )
		{
			if ( batch.fogFade >= 0 )
			{
				VK_FadeByFog( next, batch.fogFade );
			}
			else if ( batch.foggedLast )
			{
				VK_TakeVolumeFog( next );
			}
			else if ( batch.fogPass )
			{
				next.fogStart[0] = 0.0f;	// the volume's fog alone
				next.lightDirPacked |= 128u << 24;
			}
			// A multi-stage pass may fog toward black or white instead
			// (WorldSurfaceBatch::fogOverride).
			if ( batch.fogOverride != 0 && batch.fogFade < 0 )
			{
				const float v = batch.fogOverride == 2 ? 1.0f : 0.0f;
				next.fogColor[0] = next.fogColor[1] = next.fogColor[2] = v;
			}
		}
		else
		{
			next.fogColor[0] = next.fogColor[1] = next.fogColor[2] = next.fogColor[3] = 0.0f;
			next.fogStart[0] = 0.0f;
		}
		if ( onlyLightmap )
		{
			next.lightDirPacked = ( next.lightDirPacked & ( 64u << 24 ) ) | ( 3u << 24 );
			next.directedPacked = batch.lightStyle >= 0 ? stageColorPacked : 0xffffffffu;
			next.ambientPacked = 0;
			next.uvScale[3] = next.turb[0] = 0.0f;
		}
		else if ( batch.styleSet )
		{
			// world_styles.frag: the further styles' current colours.
			uint32_t colors[MAXLIGHTMAPS - 1] = {};
			for ( int k = 0; k < MAXLIGHTMAPS - 1; k++ )
			{
				if ( batch.sumStyles[k] >= 0 )
				{
					const byte *c = s_styleColors[batch.sumStyles[k]];
					colors[k] = c[0] | ( c[1] << 8 ) | ( c[2] << 16 );
				}
			}
			memcpy( next.turb, colors, sizeof( next.turb ) );
			next.ambientPacked = colors[2];
		}
		VkDescriptorSet set = batch.descriptorSet;
		if ( !batch.animFrames.empty() )
		{
			set = batch.animFrames[VK_AnimMapFrame( batch.stage, (int)batch.animFrames.size(), batch.animFreq, batchTime, animIndex )];
		}
		if ( onlyLightmap )
		{
			set = VK_GetStageDescriptorSet( s_whiteLightmap, batch.lightmap, false );
		}
		const VkDescriptorSet styleSet = onlyLightmap ? VK_NULL_HANDLE : batch.styleSet;
		// A deformed surface draws its per-frame copy: same indices, which
		// point into the world buffer, shifted by vertexOffset onto the
		// copy's place in s_deformVertexBuffer.
		int32_t vertexOffset = 0;
		const bool deformed = batch.deformGroup >= 0 && s_deformVertexBuffer;
		if ( deformed )
		{
			const WorldDeformGroup &group = s_deformGroups[batch.deformGroup];
			vertexOffset = (int32_t)group.bufferBase - (int32_t)group.firstVertex;
		}
		else
		{
			vertexOffset = (int32_t)( batch.styleLayer * s_styleLayerSize );
		}
		vk.statsWorldBatches++;

		// Same state as the pending draw and the next index range: extend it
		// instead of issuing another draw (surfaces of one state group are
		// contiguous in the index buffer, see RE_LoadWorldMap). This is
		// rd-vanilla's batching of consecutive same-shader surfaces into one
		// tess buffer; driver cost is per draw call, and t2_rancor issued
		// ~12000 of them per frame.
		if ( pending.count && pipeline == vk.lastBoundPipeline && set == boundSet &&
			( !styleSet || styleSet == boundStyleSet ) && deformed == deformBufferBound &&
			vertexOffset == pending.vertexOffset && memcmp( &next, &worldPush, sizeof( next ) ) == 0 && extendPending() )
		{
			pending.stateGroup = batch.stateGroup;
			pending.stageIndex = batch.stageIndex;
			return;
		}
		flushPending();
		if ( pipeline != vk.lastBoundPipeline )
		{
			vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
			vk.lastBoundPipeline = pipeline;
		}
		if ( memcmp( &next, &worldPush, sizeof( next ) ) != 0 )
		{
			worldPush = next;
			vkCmdPushConstants( cmd, vk.worldPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
				0, sizeof( worldPush ), &worldPush );
		}
		if ( set != boundSet )
		{
			vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipelineLayout,
				0, 1, &set, 0, nullptr );
			boundSet = set;
		}
		if ( styleSet && styleSet != boundStyleSet )
		{
			if ( !boundStyleSet )
			{
				const VkBuffer buffers[MAXLIGHTMAPS - 1] = { s_worldVertexBuffer, s_worldVertexBuffer, s_worldVertexBuffer };
				VkDeviceSize offsets[MAXLIGHTMAPS - 1];
				for ( int k = 0; k < MAXLIGHTMAPS - 1; k++ )
				{
					offsets[k] = (VkDeviceSize)( k + 1 ) * s_styleLayerSize * sizeof( WorldVertex );
				}
				vkCmdBindVertexBuffers( cmd, 1, MAXLIGHTMAPS - 1, buffers, offsets );
			}
			vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipelineLayout,
				1, 1, &styleSet, 0, nullptr );
			boundStyleSet = styleSet;
		}
		if ( deformed != deformBufferBound )
		{
			const VkDeviceSize zero = 0;
			vkCmdBindVertexBuffers( cmd, 0, 1, deformed ? &s_deformVertexBuffer : &s_worldVertexBuffer, &zero );
			deformBufferBound = deformed;
		}
		pending.firstIndex = firstIndex;
		pending.count = indexCount;
		pending.vertexOffset = vertexOffset;
		pending.stateGroup = batch.stateGroup;
		pending.stageIndex = batch.stageIndex;
		pending.culled = !batch.twoSided;
	};

	// Inline BSP models (doors, movers, fans, func_static, breakables),
	// rd-vanilla's R_AddBrushModelSurfaces: the model's own surfaces, culled
	// by its bounds moved into the world, drawn with the entity's transform.
	// Opaque batches go in with the world's opaque ones, blended ones after
	// the world's blended ones.
	std::vector<const refEntity_t *> brushEntities;
	VK_GetBrushEntities( brushEntities );
	const vkWorldPushConstants_t viewPush = worldPush;
	auto drawBrushEntities = [&]( bool blended )
	{
		for ( const refEntity_t *ent : brushEntities )
		{
			const int m = ent->hModel - VK_BRUSH_MODEL_HANDLE_BASE;
			if ( m <= 0 || (size_t)m >= s_brushModels.size() || s_brushModels[m].batches.empty() )
			{
				continue;
			}
			const BrushSubmodel &bm = s_brushModels[m];
			float wmins[3] = { 1e30f, 1e30f, 1e30f }, wmaxs[3] = { -1e30f, -1e30f, -1e30f };
			for ( int corner = 0; corner < 8; corner++ )
			{
				const float local[3] = { ( corner & 1 ) ? bm.maxs[0] : bm.mins[0], ( corner & 2 ) ? bm.maxs[1] : bm.mins[1],
					( corner & 4 ) ? bm.maxs[2] : bm.mins[2] };
				for ( int k = 0; k < 3; k++ )
				{
					const float w = ent->origin[k] + local[0] * ent->axis[0][k] + local[1] * ent->axis[1][k] + local[2] * ent->axis[2][k];
					wmins[k] = std::min( wmins[k], w );
					wmaxs[k] = std::max( wmaxs[k], w );
				}
			}
			if ( VK_AABBOutsideFrustum( wmins, wmaxs, frustumPlanes ) )
			{
				continue;
			}
			float model[16] = {};
			model[0] = ent->axis[0][0]; model[4] = ent->axis[1][0]; model[8] = ent->axis[2][0]; model[12] = ent->origin[0];
			model[1] = ent->axis[0][1]; model[5] = ent->axis[1][1]; model[9] = ent->axis[2][1]; model[13] = ent->origin[1];
			model[2] = ent->axis[0][2]; model[6] = ent->axis[1][2]; model[10] = ent->axis[2][2]; model[14] = ent->origin[2];
			model[15] = 1.0f;
			vkWorldPushConstants_t base = viewPush;
			VK_MultiplyMatrix( model, mvp, base.mvp );
			// The camera in the model's frame (env maps, specular and fog
			// distance are computed against camPos in world.vert).
			const float d[3] = { fd->vieworg[0] - ent->origin[0], fd->vieworg[1] - ent->origin[1], fd->vieworg[2] - ent->origin[2] };
			for ( int k = 0; k < 3; k++ )
			{
				base.camPos[k] = DotProduct( d, ent->axis[k] );
			}
			// rd-vanilla: shader time = refdef time - shaderTime (cgame sets
			// it to freeze shader animation, EF_DISABLE_SHADER_ANIM).
			const float entTime = timeSeconds - ent->shaderTime;
			float forwardLocal[3];
			for ( int k = 0; k < 3; k++ )
			{
				forwardLocal[k] = DotProduct( fd->viewaxis[0], ent->axis[k] );
			}
			lodCam = base.camPos;
			lodForward = forwardLocal;
			pending.stateGroup = -1;	// another transform and time
			for ( uint32_t index : bm.batches )
			{
				const WorldSurfaceBatch &batch = s_worldSurfaces[index];
				if ( ( batch.blendMode != BLEND_OPAQUE ) == blended && !( batch.curve && r_nocurves->integer ) )
				{
					drawBatch( batch, base, entTime, VK_EntityAnimIndex( *ent ) );
				}
			}
			lodCam = fd->vieworg;
			lodForward = fd->viewaxis[0];
		}
		pending.stateGroup = -1;
	};

	// Dynamic lights on the opaque world and inline models, rd-vanilla's
	// ProjectDlightTexture2 pass (dlight.vert/frag): drawn once all opaque
	// surfaces are down, which is equivalent to vanilla drawing it right
	// after each opaque surface (additive, depth-equal) - the blended
	// surfaces come later in both. Per light, every lightable surface whose
	// bounds reach the light's cube (vanilla's per-vertex clip test).
	auto drawDlights = [&]()
	{
		const std::vector<vkDlight_t> &dlights = VK_GetSceneDlights();
		if ( dlights.empty() || s_dlightSurfaces.empty() )
		{
			return;
		}
		flushPending();
		drawingDlights = true;
		struct
		{
			float mvp[16];
			float lightOrigin[4];
			float lightColor[4];
			float camPos[4];
		} push;
		static_assert( sizeof( push ) <= sizeof( vkWorldPushConstants_t ), "dlight push must fit the world push range" );
		const bool forceSightOn = ( fd->rdflags & RDF_ForceSightOn ) != 0;
		auto drawSurfaces = [&]( const std::vector<uint32_t> &list, const float *modelMvp, const float origin[3],
			const float camPos[3], const float forward[3], const vkDlight_t &dl, bool cullToFrustum )
		{
			const float r = dl.radius;
			bool pushed = false;
			bool textured = false;
			float pushedFog = 0.0f;
			for ( uint32_t index : list )
			{
				const WorldDlightSurface &surf = s_dlightSurfaces[index];
				if ( ( surf.forceSight && !forceSightOn ) ||
					origin[0] + r < surf.mins[0] || origin[0] - r > surf.maxs[0] ||
					origin[1] + r < surf.mins[1] || origin[1] - r > surf.maxs[1] ||
					origin[2] + r < surf.mins[2] || origin[2] - r > surf.maxs[2] ||
					( cullToFrustum && VK_AABBOutsideFrustum( surf.mins, surf.maxs, frustumPlanes ) ) )
				{
					vk_pc.dlightSurfacesCulled++;
					continue;
				}
				vk_pc.dlightSurfaces++;
				int32_t vertexOffset = 0;
				const bool deformed = surf.deformGroup >= 0 && s_deformVertexBuffer;
				if ( deformed )
				{
					const WorldDeformGroup &group = s_deformGroups[surf.deformGroup];
					vertexOffset = (int32_t)group.bufferBase - (int32_t)group.firstVertex;
				}
				// A fog volume's (or the goggles') opaque distance: dlight.frag
				// fades the light as vanilla's fog pass over it does.
				const float fog = s_laGoggles ? s_laGogglesFog.opaqueDist
					: ( surf.fogIndex >= 0 && surf.fogIndex != s_globalFogIndex ) ? s_worldFogs[surf.fogIndex].opaqueDist : 0.0f;
				// The same rows and columns as the surface's own draw.
				uint32_t firstIndex = surf.firstIndex, indexCount = surf.indexCount;
				if ( surf.patchLod >= 0 )
				{
					VK_PatchLodRange( surf.patchLod, camPos, forward, firstIndex, indexCount );
				}
				// Contiguous with the pending draw in the same state: extend.
				if ( pending.count && pushed && textured == surf.textured && fog == pushedFog && surf.pipeline == vk.lastBoundPipeline &&
					surf.descriptorSet == boundSet && deformed == deformBufferBound && vertexOffset == pending.vertexOffset &&
					firstIndex == pending.firstIndex + pending.count )
				{
					pending.count += indexCount;
					continue;
				}
				flushPending();
				if ( surf.pipeline != vk.lastBoundPipeline )
				{
					vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, surf.pipeline );
					vk.lastBoundPipeline = surf.pipeline;
				}
				if ( !pushed || textured != surf.textured || fog != pushedFog )
				{
					memcpy( push.mvp, modelMvp, sizeof( push.mvp ) );
					VectorCopy( origin, push.lightOrigin );
					push.lightOrigin[3] = r;
					VectorCopy( dl.color, push.lightColor );
					push.lightColor[3] = surf.textured ? 1.0f : 0.0f;
					VectorCopy( camPos, push.camPos );
					push.camPos[3] = fog;
					vkCmdPushConstants( cmd, vk.worldPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
						0, sizeof( push ), &push );
					pushed = true;
					textured = surf.textured;
					pushedFog = fog;
				}
				if ( surf.descriptorSet != boundSet )
				{
					vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipelineLayout,
						0, 1, &surf.descriptorSet, 0, nullptr );
					boundSet = surf.descriptorSet;
				}
				if ( deformed != deformBufferBound )
				{
					const VkDeviceSize zero = 0;
					vkCmdBindVertexBuffers( cmd, 0, 1, deformed ? &s_deformVertexBuffer : &s_worldVertexBuffer, &zero );
					deformBufferBound = deformed;
				}
				pending.firstIndex = firstIndex;
				pending.count = indexCount;
				pending.vertexOffset = vertexOffset;
			}
			flushPending();
		};
		for ( const vkDlight_t &dl : dlights )
		{
			drawSurfaces( s_dlightSurfacesByModel[0], mvp, dl.origin, fd->vieworg, fd->viewaxis[0], dl, true );
		}
		// Inline models: the light and camera moved into the model's frame
		// (vanilla's R_TransformDlights / R_DlightBmodel).
		for ( const refEntity_t *ent : brushEntities )
		{
			const int m = ent->hModel - VK_BRUSH_MODEL_HANDLE_BASE;
			if ( m <= 0 || (size_t)m >= s_dlightSurfacesByModel.size() || s_dlightSurfacesByModel[m].empty() )
			{
				continue;
			}
			float model[16] = {};
			model[0] = ent->axis[0][0]; model[4] = ent->axis[1][0]; model[8] = ent->axis[2][0]; model[12] = ent->origin[0];
			model[1] = ent->axis[0][1]; model[5] = ent->axis[1][1]; model[9] = ent->axis[2][1]; model[13] = ent->origin[1];
			model[2] = ent->axis[0][2]; model[6] = ent->axis[1][2]; model[10] = ent->axis[2][2]; model[14] = ent->origin[2];
			model[15] = 1.0f;
			float modelMvp[16];
			VK_MultiplyMatrix( model, mvp, modelMvp );
			float camLocal[3], forwardLocal[3], d[3];
			VectorSubtract( fd->vieworg, ent->origin, d );
			for ( int k = 0; k < 3; k++ )
			{
				camLocal[k] = DotProduct( d, ent->axis[k] );
				forwardLocal[k] = DotProduct( fd->viewaxis[0], ent->axis[k] );
			}
			for ( const vkDlight_t &dl : dlights )
			{
				float local[3];
				VectorSubtract( dl.origin, ent->origin, d );
				for ( int k = 0; k < 3; k++ )
				{
					local[k] = DotProduct( d, ent->axis[k] );
				}
				drawSurfaces( s_dlightSurfacesByModel[m], modelMvp, local, camLocal, forwardLocal, dl, false );
			}
		}
		if ( deformBufferBound )
		{
			const VkDeviceSize zero = 0;
			vkCmdBindVertexBuffers( cmd, 0, 1, &s_worldVertexBuffer, &zero );
			deformBufferBound = false;
		}
		drawingDlights = false;
		// The dlight push overwrote the world push constants: make the next
		// drawBatch push its own again (no real push is all 0xff bytes).
		memset( &worldPush, 0xff, sizeof( worldPush ) );
	};

	PvsView &pvsView = s_pvsViews[s_pvsView];
	if ( pvsView.batchesDirty )
	{
		pvsView.batchesDirty = false;
		pvsView.batches.clear();
		for ( size_t i = 0; i < s_worldSurfaces.size(); i++ )
		{
			const WorldSurfaceBatch &batch = s_worldSurfaces[i];
			if ( !batch.bmodel && VK_SurfaceInPVS( batch.groupId ) )
			{
				VisibleBatch visible;
				VectorCopy( batch.mins, visible.mins );
				VectorCopy( batch.maxs, visible.maxs );
				visible.index = (uint32_t)i;
				visible.depthPrepass = batch.depthPrepass;
				pvsView.batches.push_back( visible );
			}
		}
	}

	// Sky, drawn once the surfaces that cover their pixels are down, at the
	// farthest depth (the viewport's depth range is 1 to 1): it appears
	// exactly where nothing was drawn yet, the same picture as drawing it
	// first, without shading the part that ends up hidden. Must come before
	// anything that blends with what is behind it (see
	// WorldSurfaceBatch::needsBackdrop). Uses a translation-stripped view
	// matrix (origin forced to 0, same rotation) so the box is always
	// camera-centered regardless of player position, i.e. reads as
	// infinitely distant.
	bool skyDrawn = false;
	auto drawSky = [&]()
	{
		skyDrawn = true;
		int skyFirst[6][2], skyLast[6][2];
		const bool showsSky = s_skyLoaded && r_drawworld->integer && !( s_skyboxPortal && !( fd->rdflags & RDF_SKYBOXPORTAL ) ) && !vk.glowPass;
		for ( int skyIndex = 0; showsSky && skyIndex < s_numSkies; skyIndex++ )
		{
			if ( s_sceneOnClearColor && s_skyIsClearColor[skyIndex] )
			{
				continue;	// it's there already
			}
			if ( !VK_ProjectSky( skyIndex, fd->vieworg, frustumPlanes, skyFirst, skyLast ) )
			{
				continue;
			}
			refdef_t skyFd = *fd;
			VectorClear( skyFd.vieworg );
			float skyView[16], skyMvp[16];
			VK_BuildViewMatrix( &skyFd, skyView );
			VK_MultiplyMatrix( skyView, projMatrix, skyMvp );

			if ( vk.skyPipeline != vk.lastBoundPipeline )
			{
				vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.skyPipeline );
				vk.lastBoundPipeline = vk.skyPipeline;
			}

			// Sky never gets fogged (fogColor.a = 0 disables the mix in
			// world.frag) - it's meant to read as infinitely distant, and this
			// renderer's flat-colour fog fallback for farbox-less skies (see
			// VK_LoadSky) already approximates the same "hazy backdrop" look
			// fog would otherwise add here. camPos.xyz is irrelevant with fog
			// off, left zeroed - but camPos.w (the overbright factor, see
			// world.frag's comment) is NOT irrelevant, and is deliberately 1.0
			// here, NOT the 2.0 real BSP-lightmapped world geometry needs:
			// rd-vanilla's own real sky draw (DrawSkyBox, tr_sky.cpp) sets a flat
			// `tr.identityLight` vertex colour specifically to cancel overbright
			// for sky faces, so a farbox texture shows at its own natural
			// brightness rather than doubled - sky is paired with a white
			// "lightmap" purely so it can reuse this same descriptor-set/shader
			// plumbing (VK_LoadSky), not because it should be shaded like a real
			// baked-and-overbright-compensated lightmapped surface. Getting this
			// backwards silently clipped any map's real sky texture toward solid
			// white - a user-reported "Vulkan looks much brighter than
			// rd-vanilla" symptom, not a subtle one. Push the whole struct, not
			// just mvp - an undersized push leaves camPos/fogColor holding
			// whatever a previous draw call in this command buffer wrote there
			// (Vulkan push constants persist across draws until overwritten),
			// not zero.
			vkWorldPushConstants_t skyPush = {};
			memcpy( skyPush.mvp, skyMvp, sizeof( skyMvp ) );
			skyPush.camPos[3] = 0.0f; // texture matrix m1 (see world.vert)
			// Identity, not zero-init's 0,0 - see vkWorldPushConstants_t's own
			// comment (tr_local.h). Sky doesn't support tcMod scale (not a real
			// .shader-driven surface the same way BSP geometry is).
			skyPush.uvScale[0] = 1.0f;
			skyPush.uvScale[1] = 1.0f;
			if ( vk.overbrightBits && !s_skyIsClearColor[skyIndex] )
			{
				skyPush.ambientPacked = 0x007f7f7fu;	// DrawSkyBox: tr.identityLight
			}
			vkCmdPushConstants( cmd, vk.worldPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
				0, sizeof( skyPush ), &skyPush );

			VkViewport skyViewport = viewport;
			skyViewport.minDepth = skyViewport.maxDepth = r_showsky->integer ? viewport.minDepth : 1.0f;
			vkCmdSetViewport( cmd, 0, 1, &skyViewport );

			VkDeviceSize skyVertexOffset = 0;
			vkCmdBindVertexBuffers( cmd, 0, 1, &s_skyVertexBuffer, &skyVertexOffset );
			vkCmdBindIndexBuffer( cmd, s_skyIndexBuffer, 0, VK_INDEX_TYPE_UINT32 );

			for ( size_t axis = 0; axis < 6; axis++ )
			{
				const WorldSurfaceBatch &face = s_skyFaces[skyIndex * 6 + axis];
				const int columns = skyLast[axis][0] - skyFirst[axis][0], rows = skyLast[axis][1] - skyFirst[axis][1];
				if ( columns <= 0 || rows <= 0 )
				{
					continue;
				}
				vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipelineLayout,
					0, 1, &face.descriptorSet, 0, nullptr );
				// Whole rows are one range.
				const int numDraws = columns == SKY_SUBDIVISIONS ? 1 : rows;
				for ( int row = 0; row < numDraws; row++ )
				{
					vkCmdDrawIndexed( cmd, (uint32_t)( columns * ( numDraws == 1 ? rows : 1 ) * 6 ), 1,
						face.firstIndex + ( ( skyFirst[axis][1] + row ) * SKY_SUBDIVISIONS + skyFirst[axis][0] ) * 6, 0, 0 );
				}
			}
			vkCmdSetViewport( cmd, 0, 1, &viewport );
		}
	};
	auto drawSkyOverWorld = [&]()
	{
		if ( skyDrawn )
		{
			return;
		}
		flushPending();
		if ( vk.scenery == vk.SCENERY_WAITING && !vk.glowPass )
		{
			VK_InsertScenery( &viewport, &scissor );
			cmd = vk.activeCommandBuffer;
		}
		drawSky();
		// Back to the world's buffers; its push constants and descriptor set
		// were replaced (no real push is all 0xff bytes).
		const VkDeviceSize zero = 0;
		vkCmdBindVertexBuffers( cmd, 0, 1, &s_worldVertexBuffer, &zero );
		vkCmdBindIndexBuffer( cmd, s_worldIndexBuffer, 0, VK_INDEX_TYPE_UINT32 );
		deformBufferBound = false;
		boundSet = boundStyleSet = VK_NULL_HANDLE;
		memset( &worldPush, 0xff, sizeof( worldPush ) );
	};

	// Depth pre-pass: the solid surfaces' depth first, without shading, so
	// that afterwards only the nearest surface of each pixel is shaded. The
	// picture is the same: the passes test LESS_OR_EQUAL against the depth
	// the same vertex shader wrote, so of several surfaces at one depth the
	// last one drawn still wins.
	static cvar_t *r_depthPrepass = ri.Cvar_Get( "r_depthPrepass", "1", CVAR_ARCHIVE );
	if ( r_depthPrepass->integer && !vk.glowPass && r_drawworld->integer && !r_nocurves->integer )
	{
		for ( int culled = 0; culled < 2; culled++ )
		{
			uint32_t first = 0, count = 0;
			auto flushDepth = [&]()
			{
				if ( count )
				{
					if ( vk.lastBoundPipeline != vk.worldPipelineDepth[culled] )
					{
						vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipelineDepth[culled] );
						vk.lastBoundPipeline = vk.worldPipelineDepth[culled];
					}
					vkCmdDrawIndexed( cmd, count, 1, first, 0, 0 );
					count = 0;
				}
			};
			for ( const VisibleBatch &visible : pvsView.batches )
			{
				if ( !visible.depthPrepass || VK_AABBOutsideFrustum( visible.mins, visible.maxs, frustumPlanes ) )
				{
					continue;
				}
				const WorldSurfaceBatch &batch = s_worldSurfaces[visible.index];
				if ( batch.twoSided == ( culled != 0 ) )
				{
					continue;
				}
				uint32_t firstIndex = batch.firstIndex, indexCount = batch.indexCount;
				if ( batch.patchLod >= 0 )
				{
					VK_PatchLodRange( batch.patchLod, lodCam, lodForward, firstIndex, indexCount );
				}
				if ( count && firstIndex == first + count )
				{
					count += indexCount;
					continue;
				}
				flushDepth();
				first = firstIndex;
				count = indexCount;
			}
			flushDepth();
		}
		// Push the constants again for the passes below. They should still be
		// valid, but after draws without a fragment stage Mesa 25.2's lavapipe
		// no longer hands them to the fragment shader: the walls came out black.
		memset( &worldPush, 0xff, sizeof( worldPush ) );
	}

	// Everything else solid once the opaque world surfaces are down: surface
	// sprites, inline models, their dynamic lights, then the models and
	// shadows. The world's blended surfaces come after it, as rd-vanilla's
	// shader sort has it - they write no depth, so a model drawn later would
	// cover the foliage, glass or water in front of it.
	bool solidDone = false;
	auto finishSolid = [&]()
	{
		solidDone = true;
		// The scenery around a sky portal's camera often is a model that hides
		// all of its sky (yavin): that first.
		const bool modelsFirst = !skyDrawn && !vk.glowPass && ( fd->rdflags & RDF_SKYBOXPORTAL ) && VK_SceneModelsHideSky();
		if ( modelsFirst )
		{
			flushPending();
			VK_DrawGhoul2Entities( mvp, fd );
		}
		drawSkyOverWorld();
		flushPending();
		const VkDeviceSize zero = 0;
		if ( deformBufferBound )
		{
			vkCmdBindVertexBuffers( cmd, 0, 1, &s_worldVertexBuffer, &zero );
			deformBufferBound = false;
		}
		if ( !vk.glowPass )
		{
			VK_DrawWorldSurfaceSprites( cmd, fd, frustumPlanes, viewPush, worldPush );
		}
		boundSet = boundStyleSet = VK_NULL_HANDLE;
		drawBrushEntities( false );
		if ( vk.glowPass )
		{
			return;	// its models: at the end
		}
		drawDlights();
		flushPending();
		// Models (tr_model.cpp): same mvp and viewport, each entity's own
		// matrix on top.
		if ( !modelsFirst )
		{
			VK_DrawGhoul2Entities( mvp, fd );
		}
		VK_DrawStencilShadows( mvp );
		// Back to the world's state, as after the sky.
		vkCmdBindVertexBuffers( cmd, 0, 1, &s_worldVertexBuffer, &zero );
		vkCmdBindIndexBuffer( cmd, s_worldIndexBuffer, 0, VK_INDEX_TYPE_UINT32 );
		deformBufferBound = false;
		boundSet = boundStyleSet = VK_NULL_HANDLE;
		memset( &worldPush, 0xff, sizeof( worldPush ) );
	};

	// r_showsky: the sky over everything, at the end.
	const bool showSkyLast = r_showsky->integer && !vk.glowPass;
	skyDrawn = showSkyLast;

	int drawnCount = 0;
	vk_pc.leafs += pvsView.leafs;
	static const std::vector<VisibleBatch> noBatches;
	for ( const VisibleBatch &visible : r_drawworld->integer ? pvsView.batches : noBatches )
	{
		int outsidePlane = 0;
		if ( VK_AABBOutsideFrustum( visible.mins, visible.maxs, frustumPlanes, &outsidePlane ) )
		{
			if ( outsidePlane < 5 )
			{
				skipOutsideBatch( s_worldSurfaces[visible.index] );
			}
			vk_pc.surfacesCulled++;
			continue;
		}
		const WorldSurfaceBatch &batch = s_worldSurfaces[visible.index];
		if ( batch.curve && r_nocurves->integer )
		{
			continue;
		}
		drawnCount++;
		if ( !solidDone && batch.blendMode != BLEND_OPAQUE )
		{
			finishSolid();	// the sky too
		}
		if ( !skyDrawn && batch.needsBackdrop )
		{
			drawSkyOverWorld();
		}
		drawBatch( batch, viewPush, timeSeconds, -1 );
	}

	if ( !solidDone )
	{
		finishSolid();
	}
	drawBrushEntities( true );
	flushPending();
	vk_pc.surfaces += drawnCount;
	if ( s_debugCullLogsRemaining > 0 )
	{
		s_debugCullLogsRemaining--;
		ri.Printf( PRINT_DEVELOPER, "rd-vulkan: frustum culling: %d/%d world batches culled\n",
			(int)s_worldSurfaces.size() - drawnCount, (int)s_worldSurfaces.size() );
	}

	if ( vk.glowPass )
	{
		// The glow pass (VK_DrawDynamicGlow): models and effects with glow
		// stages; no shadows, flares, refraction or weather.
		VK_DrawGhoul2Entities( mvp, fd );
		VK_DrawScenePolys( mvp, fd );
		return;
	}
	VK_DrawLateModelDraws( LATE_BLENDED, mvp, fd );

	// Runtime polys (RE_AddPolyToScene) and sprite/oriented-quad entities -
	// world-space so they use the same mvp directly (no per-entity model
	// matrix, unlike Ghoul2 above); fd is passed for its viewaxis, which
	// camera-facing RT_SPRITE entities need. See VK_DrawScenePolys
	// (tr_model.cpp).
	VK_DrawScenePolys( mvp, fd );

	// Static world flares (MST_FLARE, this file's own VK_DrawWorldFlares) -
	// drawn after Ghoul2/scene polys, same reasoning as rd-vanilla's real
	// sort order (flares' SF_FLARE surface type sorts near the very end of a
	// frame's draw list) - so they layer on top of everything solid the
	// depth buffer already holds, which is exactly what their own depth-
	// tested-but-not-depth-writing draw state needs already present.
	VK_DrawWorldFlares( mvp, fd );
	VK_DrawLateModelDraws( LATE_POST, mvp, fd );

	// World weather/particle effects (tr_weather.cpp) - same call-site
	// convention as rd-vanilla's real RE_RenderWorldEffects (tr_scene.cpp:
	// called once per rendered scene, right after everything else), so a
	// portal/mirror's separate scene render gets its own weather draw too,
	// matching real behavior.
	VK_DrawBurningEntities();
	VK_DrawDistortionEntities( mvp, fd, viewport, scissor );
	VK_DrawDistortionFill( fd, viewport, scissor );

	if ( !( fd->rdflags & RDF_SKYBOXPORTAL ) )
	{
		VK_DrawWeatherEffects( mvp, fd );
	}
	if ( showSkyLast )
	{
		skyDrawn = false;
		drawSkyOverWorld();
	}
	VK_DrawDebugLines( &viewport );

	// Restore the full-screen viewport/scissor for any 2D drawing
	// (RE_StretchPic) that follows this scene render within the same frame -
	// it doesn't set its own, it relies on whatever RE_BeginFrame or the
	// last RE_RenderScene left bound.
	VK_RestoreFullViewport( cmd );
}

// Used only by tr_weather.cpp's VK_SetTempGlobalFogColor - see that
// function's own comment (tr_local.h) for why weather needs to reach into
// this file's fog state via accessors instead of touching s_worldFogs
// directly. All three only ever look at the map's single global fog
// (s_globalFogIndex), matching rd-vanilla's own tr.world->globalFog-scoped
// behaviour - a local fog volume's colour is never overridden by this.
bool VK_HasWorldFog( void )
{
	return s_globalFogIndex >= 0;
}

// rd-vanilla's R_FogParmsMatch: compares red and green only (its loop
// stops at 2), kept as it is.
static bool VK_FogParmsMatch( int a, int b )
{
	return s_worldFogs[a].color[0] == s_worldFogs[b].color[0] && s_worldFogs[a].color[1] == s_worldFogs[b].color[1];
}

// rd-vanilla's R_SetViewFogIndex: the eye is in a fog if it's in fog
// contents and inside a fog's bounds (the global fog's are the world, so
// fog contents outside every volume pick it if it comes first).
static void VK_SetViewFogIndex( const refdef_t *fd )
{
	s_viewFogIndex = -1;
	if ( s_worldFogs.empty() || ( fd->rdflags & RDF_NOWORLDMODEL ) || !( ri.CM_PointContents( fd->vieworg, 0 ) & CONTENTS_FOG ) )
	{
		return;
	}
	for ( int i = 0; i < (int)s_worldFogs.size(); i++ )
	{
		const WorldFogEntry &fog = s_worldFogs[i];
		if ( fd->vieworg[0] >= fog.bounds[0][0] && fd->vieworg[1] >= fog.bounds[0][1] && fd->vieworg[2] >= fog.bounds[0][2]
			&& fd->vieworg[0] <= fog.bounds[1][0] && fd->vieworg[1] <= fog.bounds[1][1] && fd->vieworg[2] <= fog.bounds[1][2] )
		{
			s_viewFogIndex = i;
			return;
		}
	}
}

// rd-vanilla's R_GComputeFogNum (Ghoul2) and R_ComputeFogNum (MD3), which
// differ only in the sphere they test: the first fog whose bounds hold the
// whole sphere; else the first one it overlaps (vanilla tests the sphere's
// two box corners) that is the eye's fog or matches its colour; else the
// first one it overlaps at all. The global fog's bounds are the world, so
// it's taken unless a volume before it in the BSP holds the entity.
static int VK_FogIndexForBounds( const float lo[3], const float hi[3] )
{
	int partialFog = -1;
	for ( int i = 0; i < (int)s_worldFogs.size(); i++ )
	{
		const float (*b)[3] = s_worldFogs[i].bounds;
		if ( lo[0] >= b[0][0] && hi[0] <= b[1][0] && lo[1] >= b[0][1] && hi[1] <= b[1][1]
			&& lo[2] >= b[0][2] && hi[2] <= b[1][2] )
		{
			return i;
		}
		const bool lowIn = lo[0] >= b[0][0] && lo[1] >= b[0][1] && lo[2] >= b[0][2]
			&& lo[0] <= b[1][0] && lo[1] <= b[1][1] && lo[2] <= b[1][2];
		const bool highIn = hi[0] >= b[0][0] && hi[1] >= b[0][1] && hi[2] >= b[0][2]
			&& hi[0] <= b[1][0] && hi[1] <= b[1][1] && hi[2] <= b[1][2];
		if ( lowIn || highIn )
		{
			// Vanilla's tr.refdef.fogIndex is 0 (its unused slot) when the
			// eye is in no fog, and fogs[0]'s colour is zero, so a black
			// volume "matches" then.
			const bool matches = s_viewFogIndex >= 0 ? ( s_viewFogIndex == i || VK_FogParmsMatch( s_viewFogIndex, i ) )
				: ( s_worldFogs[i].color[0] == 0.0f && s_worldFogs[i].color[1] == 0.0f );
			if ( matches )
			{
				return i;
			}
			if ( partialFog < 0 )
			{
				partialFog = i;
			}
		}
	}
	return partialFog;
}

static int VK_EntityFogIndex( const float c[3], float r )
{
	const float lo[3] = { c[0] - r, c[1] - r, c[2] - r }, hi[3] = { c[0] + r, c[1] + r, c[2] + r };
	return VK_FogIndexForBounds( lo, hi );
}

bool VK_GetPolyFog( const refdef_t *fd, const float mins[3], const float maxs[3], vkPolyFog_t &fog )
{
	if ( ( fd->rdflags & RDF_NOWORLDMODEL ) || !s_worldLoaded )
	{
		return false;
	}
	fog.goggles = s_laGoggles;
	const int fogIndex = s_laGoggles ? -1 : VK_FogIndexForBounds( mins, maxs );
	if ( !s_laGoggles && ( fogIndex < 0 || s_worldFogs[fogIndex].opaqueDist <= 0.0f ) )
	{
		return false;
	}
	fog.opaque = s_laGoggles ? s_laGogglesFog.opaqueDist : s_worldFogs[fogIndex].opaqueDist;
	return VK_SurfaceFogPush( fogIndex, fog.color, fog.distance, fog.start );
}

// Fog for one RT_MODEL entity draw (Ghoul2 or static .md3), which shares
// world.vert/world.frag with world geometry: the fog VK_EntityFogIndex
// picks (vanilla's), drawn as a world surface in that fog would be.
//
// world.vert measures fog distance from the untransformed vertex position,
// which for a model is entity-local. The fog distance itself is clip w. The
// camera, for environment maps and specular light, is vanilla's viewOrigin
// (R_RotateForEntity): on a scaled model that isn't the true place in the
// model's space (it is divided by the scale once, not twice), and the
// highlights show it (t1_fatal's generators, 2.75 times their size).
void VK_SetEntityFogPush( const refdef_t *fd, const refEntity_t &ent, const float fogCenter[3], float fogRadius,
	vkWorldPushConstants_t &push )
{
	float delta[3] = {
		fd->vieworg[0] - ent.origin[0],
		fd->vieworg[1] - ent.origin[1],
		fd->vieworg[2] - ent.origin[2],
	};
	float axisScale = 1.0f;
	if ( ent.nonNormalizedAxes )
	{
		const float length = VectorLength( ent.axis[0] );
		axisScale = length > 0.0f ? 1.0f / length : 0.0f;
	}
	for ( int i = 0; i < 3; i++ )
	{
		push.camPos[i] = DotProduct( delta, ent.axis[i] ) * axisScale;
	}

	push.fogColor[0] = push.fogColor[1] = push.fogColor[2] = push.fogColor[3] = 0.0f;
	push.fogStart[0] = 0.0f;
	if ( ( fd->rdflags & RDF_NOWORLDMODEL ) || !s_worldLoaded )
	{
		return;
	}
	if ( s_laGoggles )
	{
		VK_SurfaceFogPush( -1, push.fogColor, push.fogColor[3], push.fogStart[0] );
		return;
	}
	const int fogIndex = VK_EntityFogIndex( fogCenter, fogRadius );
	if ( fogIndex < 0 || s_worldFogs[fogIndex].opaqueDist <= 0.0f )
	{
		return;
	}
	VK_SurfaceFogPush( fogIndex, push.fogColor, push.fogColor[3], push.fogStart[0] );
}

// Decodes a light grid / MD3 lat-long byte pair the way rd-vanilla does
// (tr.sinTable lookups with FUNCTABLE_SIZE/256 scaling == angle * 2pi/256).
void VK_DecodeLatLong( int lat, int lng, float out[3] )
{
	const float a = (float)lat * ( 2.0f * (float)M_PI / 256.0f );
	const float b = (float)lng * ( 2.0f * (float)M_PI / 256.0f );
	out[0] = cosf( a ) * sinf( b );
	out[1] = sinf( a ) * sinf( b );
	out[2] = cosf( b );
}

// Port of rd-vanilla's R_SetupEntityLightingGrid (tr_light.cpp): trilinear
// blend of the 8 surrounding grid cells, skipping cells inside walls
// (styles[0] == LS_NONE) and renormalizing by the weight that remained.
static void VK_SampleLightGrid( const float origin[3], float ambient[3], float directed[3], float dir[3] )
{
	float lightOrigin[3];
	int pos[3];
	float frac[3];
	for ( int i = 0; i < 3; i++ )
	{
		lightOrigin[i] = origin[i] - s_lightGridOrigin[i];
		// rd-vanilla multiplies by a stored float inverse; the same
		// arithmetic keeps RE_GetLighting's results bit-identical.
		const float inverseSize = 1.0f / s_lightGridSize[i];
		float v = lightOrigin[i] * inverseSize;
		pos[i] = (int)floorf( v );
		frac[i] = v - (float)pos[i];
		if ( pos[i] < 0 )
		{
			pos[i] = 0;
		}
		else if ( pos[i] >= s_lightGridBounds[i] - 1 )
		{
			pos[i] = s_lightGridBounds[i] - 1;
		}
	}

	VectorClear( ambient );
	VectorClear( directed );
	float direction[3] = { 0.0f, 0.0f, 0.0f };
	const int gridStep[3] = { 1, s_lightGridBounds[0], s_lightGridBounds[0] * s_lightGridBounds[1] };
	const size_t start = (size_t)pos[0] * gridStep[0] + (size_t)pos[1] * gridStep[1] + (size_t)pos[2] * gridStep[2];
	float totalFactor = 0.0f;
	for ( int i = 0; i < 8; i++ )
	{
		float factor = 1.0f;
		size_t gridPos = start;
		for ( int j = 0; j < 3; j++ )
		{
			if ( i & ( 1 << j ) )
			{
				factor *= frac[j];
				gridPos += gridStep[j];
			}
			else
			{
				factor *= 1.0f - frac[j];
			}
		}
		if ( gridPos >= s_lightGridArray.size() || s_lightGridArray[gridPos] >= s_lightGridData.size() )
		{
			continue;
		}
		const VkLightGridCell &data = s_lightGridData[s_lightGridArray[gridPos]];
		if ( data.styles[0] == LS_NONE )
		{
			continue;
		}
		totalFactor += factor;
		for ( int j = 0; j < MAXLIGHTMAPS && data.styles[j] != LS_NONE; j++ )
		{
			const byte *style = s_styleColors[data.styles[j]];
			for ( int c = 0; c < 3; c++ )
			{
				ambient[c] += factor * data.ambientLight[j][c] * style[c] / 255.0f;
				directed[c] += factor * data.directLight[j][c] * style[c] / 255.0f;
			}
		}
		float normal[3];
		VK_DecodeLatLong( data.latLong[1], data.latLong[0], normal );
		VectorMA( direction, factor, normal, direction );
	}

	if ( totalFactor > 0.0f && totalFactor < 0.99f )
	{
		VectorScale( ambient, 1.0f / totalFactor, ambient );
		VectorScale( directed, 1.0f / totalFactor, directed );
	}
	VectorScale( ambient, r_ambientScale->value, ambient );
	VectorScale( directed, r_directedScale->value, directed );
	VectorNormalize2( direction, dir );
}

// rd-vanilla's RE_GetLighting (tr_light.cpp): the light grid at a point -
// ambient, directed and direction as R_SetupEntityLightingGrid computes
// them, without the entity minimum add or clamp - or full white without a
// light grid / with light-amp goggles. This was a stub reporting no
// directed light. cgame takes the player's stealth light level from it
// every frame (CG_GetPlayerLightLevel), and NPC AI decides from that
// whether it can see the player, so under rd-vulkan enemies behaved
// differently (and the game's random number stream diverged from
// vanilla's, which is how this was found).
qboolean RE_GetLighting( const vec3_t origin, vec3_t ambientLight, vec3_t directedLight, vec3_t lightDir )
{
	if ( !s_worldLoaded || s_lightGridData.empty() || ( s_lastSceneRdflags & RDF_doLAGoggles ) )
	{
		ambientLight[0] = ambientLight[1] = ambientLight[2] = 255.0f;
		directedLight[0] = directedLight[1] = directedLight[2] = 255.0f;
		// rd-vanilla's default tr.sunDirection (RE_LoadWorldMap_Actual).
		lightDir[0] = 0.45f; lightDir[1] = 0.3f; lightDir[2] = 0.9f;
		VectorNormalize( lightDir );
		return ( s_worldLoaded && !s_lightGridData.empty() ) ? qtrue : qfalse;
	}
	float ambient[3], directed[3], dir[3];
	VK_SampleLightGrid( origin, ambient, directed, dir );
	VectorCopy( ambient, ambientLight );
	VectorCopy( directed, directedLight );
	VectorCopy( dir, lightDir );
	return qtrue;
}

static uint32_t VK_PackUnorm4x8( float r, float g, float b, float a )
{
	auto q = []( float v ) -> uint32_t {
		v = v < 0.0f ? 0.0f : ( v > 1.0f ? 1.0f : v );
		return (uint32_t)( v * 255.0f + 0.5f );
	};
	return q( r ) | ( q( g ) << 8 ) | ( q( b ) << 16 ) | ( q( a ) << 24 );
}

static uint32_t VK_PackSnorm4x8( float x, float y, float z )
{
	auto q = []( float v ) -> uint32_t {
		v = v < -1.0f ? -1.0f : ( v > 1.0f ? 1.0f : v );
		return (uint32_t)(uint8_t)(int8_t)lrintf( v * 127.0f );
	};
	return q( x ) | ( q( y ) << 8 ) | ( q( z ) << 16 );
}

// Port of rd-vanilla's R_SetupEntityLighting (tr_light.cpp) for one RT_MODEL
// entity, minus dynamic lights (not implemented in this renderer): light
// grid sample (or vanilla's flat 150/150 + sun direction fallback without a
// grid / for RDF_NOWORLDMODEL views like menus), the RF_MORELIGHT or
// minimum ambient add, ambient clamped to 255, and the light direction
// moved into entity space. Packed for world.vert (vkWorldPushConstants_t's
// comment, tr_local.h), which evaluates RB_CalcDiffuseColor per vertex.
float VK_SetEntityLightingPush( const refdef_t *fd, const refEntity_t &ent, vkWorldPushConstants_t &push, float *outLocalLightDir )
{
	const float *lightOrigin = ( ent.renderfx & RF_LIGHTING_ORIGIN ) ? ent.lightingOrigin : ent.origin;
	float ambient[3], directed[3], dir[3];
	if ( !( fd->rdflags & RDF_NOWORLDMODEL ) && !s_lightGridData.empty() )
	{
		if ( r_fullbright->integer )
		{
			ambient[0] = ambient[1] = ambient[2] = 255.0f;
			directed[0] = directed[1] = directed[2] = 255.0f;
			dir[0] = 0.45f; dir[1] = 0.3f; dir[2] = 0.9f;	// tr.sunDirection
			VectorNormalize( dir );
		}
		else
		{
			VK_SampleLightGrid( lightOrigin, ambient, directed, dir );
		}
	}
	else
	{
		ambient[0] = ambient[1] = ambient[2] = 150.0f * VK_IdentityLight();
		directed[0] = directed[1] = directed[2] = 150.0f * VK_IdentityLight();
		// rd-vanilla's default tr.sunDirection (RE_LoadWorldMap_Actual).
		dir[0] = 0.45f; dir[1] = 0.3f; dir[2] = 0.9f;
		VectorNormalize( dir );
	}
	const float add = ( ( ent.renderfx & RF_MORELIGHT ) ? 96.0f : 32.0f ) * VK_IdentityLight();
	const float maxAmbient = 255.0f * VK_IdentityLightColor();
	for ( int i = 0; i < 3; i++ )
	{
		ambient[i] += add;
		if ( ambient[i] > maxAmbient )
		{
			ambient[i] = maxAmbient;
		}
	}
	// Dynamic lights, rd-vanilla's R_SetupEntityLighting: each adds
	// DLIGHT_AT_RADIUS * radius^2 / distance^2 (distance at least
	// DLIGHT_MINIMUM_RADIUS) of its colour to the directed light, and pulls
	// the light direction toward itself by the same weight - the grid
	// direction weighted by the grid's directed intensity.
	const std::vector<vkDlight_t> &dlights = VK_GetSceneDlights();
	if ( !dlights.empty() )
	{
		const float gridWeight = VectorLength( directed );
		float lightDir[3] = { dir[0] * gridWeight, dir[1] * gridWeight, dir[2] * gridWeight };
		for ( const vkDlight_t &dl : dlights )
		{
			float toLight[3];
			VectorSubtract( dl.origin, lightOrigin, toLight );
			float d = VectorNormalize( toLight );
			const float power = 16.0f * dl.radius * dl.radius; // DLIGHT_AT_RADIUS
			if ( d < 16.0f ) // DLIGHT_MINIMUM_RADIUS
			{
				d = 16.0f;
			}
			d = power / ( d * d );
			VectorMA( directed, d, dl.color, directed );
			VectorMA( lightDir, d, toLight, lightDir );
		}
		VectorNormalize( lightDir );
		VectorCopy( lightDir, dir );
	}
	if ( r_debugLight->integer )
	{
		ri.Printf( PRINT_ALL, "amb:%i  dir:%i  direction: (%4.2f, %4.2f, %4.2f)\n", (int)VectorLength( ambient ),
			(int)VectorLength( directed ), dir[0], dir[1], dir[2] );
	}
	float localDir[3] = {
		DotProduct( dir, ent.axis[0] ),
		DotProduct( dir, ent.axis[1] ),
		DotProduct( dir, ent.axis[2] ),
	};
	// Vanilla leaves the direction as long as the entity's scale makes it, so
	// a model twice its size gets twice the directed light, and highlights 16
	// times as strong.
	const float length = VectorNormalize( localDir );
	if ( fabsf( length - 1.0f ) > 0.001f )
	{
		VectorScale( directed, length, directed );
	}

	// rd-vanilla clamps only the ambient light; the directed light (which
	// dlights can push far past 255) is clamped per vertex after the
	// incidence scaling (RB_CalcDiffuseColor). Ambient's alpha byte A is
	// both the "apply lighting" flag (non-zero, world.vert) and the
	// directed light's scale, A / 64: 64 for the usual directed <= 255, up
	// to 255 (about 4x) for brighter light.
	float directedMax = std::max( directed[0], std::max( directed[1], directed[2] ) );
	float scaleCode = 64.0f;
	if ( directedMax > 255.0f )
	{
		scaleCode = std::min( 255.0f, ceilf( 64.0f * directedMax / 255.0f ) );
	}
	const float directedScale = 255.0f * scaleCode / 64.0f;
	push.ambientPacked = VK_PackUnorm4x8( ambient[0] / 255.0f, ambient[1] / 255.0f, ambient[2] / 255.0f, scaleCode / 255.0f );
	push.directedPacked = VK_PackUnorm4x8( std::min( directed[0] / directedScale, 1.0f ), std::min( directed[1] / directedScale, 1.0f ),
		std::min( directed[2] / directedScale, 1.0f ), 1.0f );
	push.lightDirPacked = VK_PackSnorm4x8( localDir[0], localDir[1], localDir[2] );
	if ( outLocalLightDir )
	{
		VectorCopy( localDir, outLocalLightDir );
	}
	return length;
}

void VK_GetWorldFogColor( float outColor[3] )
{
	if ( s_globalFogIndex < 0 )
	{
		return;
	}
	outColor[0] = s_worldFogs[s_globalFogIndex].color[0];
	outColor[1] = s_worldFogs[s_globalFogIndex].color[1];
	outColor[2] = s_worldFogs[s_globalFogIndex].color[2];
}

void VK_SetWorldFogColor( const float color[3] )
{
	if ( s_globalFogIndex < 0 || (size_t)s_globalFogIndex >= s_worldFogs.size() )
	{
		return;
	}
	// t1_rail's lightning asks for 200 200 200, and GL clamps its fog colour.
	// rd-vanilla also clears every frame to the fog's colour, so the sky
	// flashes where that is all there is of it.
	for ( int k = 0; k < 3; k++ )
	{
		const float c = std::max( 0.0f, std::min( color[k], 1.0f ) );
		s_worldFogs[s_globalFogIndex].color[k] = c;
		s_skyClearColor[k] = c;
		vk.clearColor[k] = c;
	}
}
