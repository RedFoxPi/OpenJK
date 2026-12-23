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

// Ghoul2 (character/weapon model, .glm) drawing. Everything a Ghoul2
// instance *is* - its model registry handle, animation, bone angles, bolts,
// surface on/off, ragdoll, IK, collision, save games - belongs to the
// vanilla Ghoul2 core (rd-vanilla's own G2_*.cpp, tr_ghoul2.cpp and
// tr_model.cpp compiled into this renderer, g2core/; README.md, "The
// vanilla Ghoul2 core"). This file turns a posed instance into Vulkan draws:
// it keeps a drawable copy of each .glm per skin (vertex/index buffers,
// per-surface shader stages), takes the bone matrices the core computes
// (G2Core_EvalRenderBones) and skins the mesh with them, at the LOD the core
// picks, with its skin gore on top (VK_DrawGhoul2Gore).
//
// GLM parsing for the drawable copy follows rd-vanilla's R_LoadMDXM offset
// arithmetic field-for-field.
//
// Loaded models reuse tr_world.cpp's WorldVertex layout, pipeline, and
// descriptor-set-building helper wholesale: a Ghoul2 surface is, for
// drawing purposes, just another indexed (position, diffuse UV) triangle
// batch with a paired lightmap texture - only here it's always
// vk.whiteImage, since Ghoul2 meshes have no baked lightmap of their own.

#include "../server/exe_headers.h"

#include "tr_local.h"
#include "../rd-common/mdx_format.h"
#include <functional>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <algorithm>
#include <vector>
#include <unordered_map>
#include <string>
#if defined( __SSE2__ ) || defined( _M_X64 ) || ( defined( _M_IX86_FP ) && _M_IX86_FP >= 2 )
#include <emmintrin.h>
#define VK_SKIN_SSE 1
#endif

// One stage of a multi-stage model shader (README.md's "Multi-stage
// shaders"), resolved at model load - see VK_BuildModelStagePasses.
struct ModelStagePass
{
	VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
	std::vector<VkDescriptorSet> animFrames;	// animMap frames, else empty
	float animFreq = 0.0f;
	VkPipeline pipeline = VK_NULL_HANDLE;
	bool culled = false, polygonOffset = false;	// the pipeline's, for VK_ModelFadePipeline
	bool entityLit = false;		// rgbGen lightingDiffuse(Entity)
	bool entityColor = false;	// rgbGen lightingDiffuseEntity
	int alphaFunc = 0;
	bool envMap = false;
	float scaleS = 1.0f, scaleT = 1.0f, scrollS = 0.0f, scrollT = 0.0f;
	float turbAmplitude = 0.0f, turbPhase = 0.0f, turbFrequency = 0.0f;
	uint32_t stageFlags = 0;	// world.vert stage colour bits
	float stageColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	bool identityLight = false;	// vkShaderStage_t::identityLight, but for waves
	bool rgbWave = false, alphaWave = false;
	vkStageWave_t rgbWaveParams, alphaWaveParams;
	int fogOverride = 0;		// 0 fog colour, 1 black, 2 white
	int fogFade = -1;			// VK_StageFogFade, -1: fogged
	// The stage (tcMods, tcGen, specular alpha, entity colour) - points into
	// tr_shader.cpp's stage table, fixed once the scripts are loaded.
	const vkShaderStage_t *stage = nullptr;
};

struct GhoulSurfaceDraw
{
	VkDescriptorSet descriptorSet;
	uint32_t firstIndex;
	uint32_t indexCount;
	// This surface's original mdxmSurfHierarchy_t index (thisSurfaceIndex) -
	// -1 for VulkanStaticModel's surfaces (plain .md3, no Ghoul2 surface
	// hierarchy to index into). Lets VK_DrawGhoul2Entities apply an
	// instance's surface on/off state (CGhoul2Info::mSlist) to this baked
	// draw-call list without re-baking per-instance geometry.
	int surfIndex;
	// Whether this surface's shader gets the entity's light grid lighting
	// (VK_ShaderUsesEntityLighting, tr_shader.cpp) - rd-vanilla's
	// rgbGen lightingDiffuse, which every model shader without its own
	// script definition implicitly uses.
	bool entityLit;
	// This surface's shader's alphaFunc mode (VK_GetShaderAlphaFunc, 0 =
	// none), pushed as uvScale.w so world.frag discards like it does for
	// world geometry - e.g. yavin's alpha-tested tree canopies and grass.
	int alphaFunc;
	// rgbGen lightingDiffuseEntity on the (first) stage: the lighting is
	// tinted by the entity's shaderRGBA (VK_TintEntityLight).
	bool entityColor;
	// Non-empty when this surface's shader script has more than one
	// drawable stage: then these passes are drawn, in order, instead of the
	// single descriptorSet/entityLit/alphaFunc pass above.
	std::vector<ModelStagePass> stagePasses;
	// Casts a stencil shadow: vanilla's shader->sort == SS_OPAQUE.
	bool shadowCaster = false;
	// Drawn after the solid surfaces (VK_ShaderSortsLate).
	bool late = false;
	// Its single pass is a `glow` stage (the dynamic glow pass draws it).
	bool glow = false;
	// The shader draws both faces (`cull none`/`twosided`/`disable`,
	// VK_GetShaderTwoSided); otherwise back faces are culled like vanilla's
	// default CT_FRONT_SIDED (vk.worldPipelineCulled).
	bool twoSided = false;
	// Ghoul2: this surface's own vertices in Ghoul2DrawLod::skinSource.
	uint32_t firstVertex = 0, vertexCount = 0;
};

// One vertex's CPU-side skinning inputs, parallel (same index) to the
// uploaded vertex buffer's contents - VK_SkinGhoul2Model derives a slot's
// vertices from these on every draw. boneIndex entries are already
// remapped from the surface-local indices G2_GetVertBoneIndex returns to
// global skeleton bone indices (via that surface's own ofsBoneReferences
// table) at load time, once, rather than needing that indirection redone
// on every skin - see VK_LoadGhoul2Model.
struct GhoulSkinVertex
{
	float bindPos[3];
	// Bind-pose normal (mdxmVertex_t::normal), skinned by the bones'
	// rotation for the entity lighting in world.vert.
	float bindNormal[3];
	float uv[2];
	int numWeights;
	int boneIndex[iMAX_G2_BONEWEIGHTS_PER_VERT];
	float boneWeight[iMAX_G2_BONEWEIGHTS_PER_VERT];
};

// Skinned vertices of one model, for GHOUL2_SKIN_SLOTS_PER_CHUNK instances
// per frame in flight (each frame in flight has its own slots, since the GPU
// may still read the previous frame's). A model gets another chunk when a
// frame draws more instances of it than its chunks hold; chunks live until
// the model is freed, so a buffer the GPU may still read is never destroyed
// early.
static const uint32_t GHOUL2_SKIN_SLOTS_PER_CHUNK = 8;
struct GhoulSkinChunk
{
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	void *mapped = nullptr;
	// Per slot: its UVs and colours are written (they never change, so
	// skinning only writes positions and normals).
	std::vector<char> slotReady;
};

// One LOD of a drawable Ghoul2 model: its surfaces, skinning inputs and
// index buffer, and the skinned-vertex slots of the instances drawn at it.
struct Ghoul2DrawLod
{
	std::vector<GhoulSurfaceDraw> surfaces;
	// One slot of skinned vertex data per drawn instance per frame, not one
	// shared copy: two entities sharing this one cached model
	// (keyed by file+skin - see s_ghoul2ModelsByKey's comment, not by
	// entity) can legitimately be at two different frames in the same
	// drawn scene, and a *single* shared buffer would be a real bug, not
	// just an inefficiency: every vkCmdDrawIndexed recorded against it
	// would end up reading whichever entity's CPU skin write happened to
	// land last, because a Vulkan command buffer's recorded commands don't
	// actually execute until the whole buffer is submitted - by then every
	// CPU memcpy this frame has already happened. Writing each entity's
	// skin to its own slot (see VK_AllocGhoul2SkinSlot) instead of the same one
	// avoids that entirely. Host-visible/coherent and persistently mapped
	// (unlike tr_world.cpp's device-local geometry, which never changes
	// post-upload), since VK_SkinGhoul2Model rewrites a slot's contents
	// from the CPU on every draw, not just once at load time.
	std::vector<GhoulSkinChunk> skinChunks;
	VkBuffer indexBuffer = VK_NULL_HANDLE;
	VkDeviceMemory indexBufferMemory = VK_NULL_HANDLE;
	// The index buffer's contents, for stencil shadow volumes.
	std::vector<uint32_t> cpuIndices;
	// Parallel to one slot's worth of skinned vertices - see
	// GhoulSkinVertex. skinSource.size() vertices per slot.
	std::vector<GhoulSkinVertex> skinSource;
	// Where each surface's vertices start in a slot, by surface number (-1
	// for a surface this LOD doesn't draw) - gore records index a base
	// surface's own vertices.
	std::vector<int> surfaceVertBase;
	// Instances drawn in frame skinFrameSerial (vk.frameSerial) - all
	// scenes of a frame count, since every draw of the frame executes only
	// when the frame is submitted.
	uint32_t skinSlotsUsed = 0;
	uint64_t skinFrameSerial = 0;
};

struct VulkanGhoul2Model
{
	// Every LOD of the .glm, index = LOD number; the draw picks the one the
	// vanilla Ghoul2 core chose (G2Core_ModelLod).
	std::vector<Ghoul2DrawLod> lods;
	// Baked-default G2SURFACEFLAG_* flags, indexed by the same original
	// mdxmSurfHierarchy_t index (thisSurfaceIndex) GhoulSurfaceDraw::surfIndex
	// carries - for the visible-surface walk (VK_GetGhoul2VisibleSurfaces).
	std::vector<unsigned int> surfaceFlags;
	// Each surface's children in .glm order (mdxmSurfHierarchy_t::
	// childIndexes), for the draw walk from mSurfaceRoot.
	std::vector<std::vector<int>> surfaceChildren;
	// For VK_FreeUnusedMedia: its images, the level it was last drawn on, and
	// whether it was freed (it loads again when it's drawn).
	std::vector<image_t *> images;
	int lastLevel = 0;
	bool freed = false;
};

// Index 0 is reserved/invalid, so VK_LoadGhoul2Model's 0 means "failed".
static std::vector<VulkanGhoul2Model> s_ghoul2Models;
// Cache key is fileName+"#"+skin handle (as text), not fileName alone: the
// same .glm loaded with two different skins is two different sets of
// per-surface textures (see VulkanSkin below), so it needs two different
// cached VulkanGhoul2Model entries, each with its own baked descriptor sets.
static std::unordered_map<std::string, int> s_ghoul2ModelsByKey;

// Humanoid player/NPC models (unlike weapon/droid models) ship every
// surface's mdxmSurfHierarchy_t::shader field EMPTY - their actual per-
// surface textures come entirely from an external .skin file (a simple
// "surfacename,shaderpath" text format, one pair per line) applied at
// runtime, exactly like rd-vanilla's real skin system (see rd-vanilla's
// tr_skin.cpp for the format this parser matches). Without this,
// VK_LoadGhoul2Model would resolve zero images for any humanoid model and
// skip every surface - this was confirmed against real game data
// (kyle/model.glm has 82 surfaces, all with shader=="") before this was
// added.
struct VulkanSkin
{
	std::unordered_map<std::string, std::string> surfaceShaders; // lowercased surface name -> shader path
	// Every line in file order, duplicates kept, like rd-vanilla's
	// skin_t::surfaces - see VK_GetSkinEntries.
	std::vector<std::pair<std::string, std::string>> entries;
};
// Index 0 reserved as "no skin" (empty map - every surface falls back to its
// own embedded mdxmSurfHierarchy_t::shader, unchanged behavior for models
// that don't need one, e.g. weapons).
static std::vector<VulkanSkin> s_skins;
// Lowercased name -> handle, 0 for a name that failed to load. Like
// rd-vanilla's RE_RegisterSkin, which keeps a failed name in tr.skins (with
// no surfaces) and matches with Q_stricmp: a skin that isn't there is read
// and warned about once, not on every request. The game asks for some that
// don't exist several times per map (models/players/player/
// model_default.skin, for one).
static std::unordered_map<std::string, int> s_skinsByName;

// Parses one real .skin file's "surfacename,shaderpath" lines into skin,
// merging rather than replacing (a three-part composite skin - see
// VK_RegisterSkin - calls this once per part, into the same VulkanSkin, just
// like rd-vanilla's real RE_RegisterIndividualSkin keeps writing into the
// same tr.skins[hSkin] across all three calls). Mirrors that function's
// "_off" convention too: a line whose surface name ends in "_off" either
// means "this is a redundant off-marker, already covered by the real
// surface being skipped elsewhere" (shader literally "*off" - skip the line
// entirely) or means "the surface normally named without _off should use
// this shader" (any other shader - strip the suffix before storing). Returns
// false only on a real read failure (file not found) - a per-line parse
// issue is silently skipped, same as rd-vanilla's tokenizer would do for a
// malformed line.
static bool VK_ParseSkinFile( const char *fileName, VulkanSkin &skin )
{
	void *buffer = nullptr;
	long len = ri.FS_ReadFile( fileName, &buffer );
	if ( !buffer || len <= 0 )
	{
		ri.Printf( PRINT_WARNING, "rd-vulkan: VK_RegisterSkin: %s not found\n", fileName );
		return false;
	}

	const char *text = (const char *)buffer;
	const char *lineStart = text;
	for ( const char *p = text; ; p++ )
	{
		if ( *p == '\n' || *p == '\0' )
		{
			std::string line( lineStart, p - lineStart );
			lineStart = p + 1;

			size_t comma = line.find( ',' );
			if ( comma != std::string::npos )
			{
				std::string surfName = line.substr( 0, comma );
				std::string shaderName = line.substr( comma + 1 );
				// Strip trailing '\r' (CRLF line endings) and any stray
				// whitespace CommaParse's real tokenizer would have skipped,
				// on BOTH ends of BOTH tokens - real vanilla's CommaParse
				// (tr_skin.cpp) skips leading whitespace before every token it
				// reads, not just trailing. A real, confirmed-substantial bug
				// without this: `models/players/tauntaun/model_wild.skin` (the
				// skin hoth2's wild tauntaun NPCs actually use) writes
				// "torso, models/players/tauntaun/tauntaun_body_bare_back.tga"
				// - a space *after* the comma, unlike the more common
				// no-space convention (e.g. this same model's own
				// model_default.skin) - leaving a leading space on every one
				// of its real shader names when only trailing whitespace was
				// stripped, so every surface's VK_FindImage lookup failed on
				// a name that was never a real file to begin with, and this
				// specific NPC never drew a single surface (see README.md).
				while ( !shaderName.empty() && (unsigned char)shaderName.back() <= ' ' ) shaderName.pop_back();
				while ( !shaderName.empty() && (unsigned char)shaderName.front() <= ' ' ) shaderName.erase( shaderName.begin() );
				while ( !surfName.empty() && (unsigned char)surfName.back() <= ' ' ) surfName.pop_back();
				for ( char &c : surfName ) c = (char)tolower( (unsigned char)c );

				if ( surfName.size() > 4 && surfName.compare( surfName.size() - 4, 4, "_off" ) == 0 )
				{
					if ( shaderName == "*off" )
					{
						surfName.clear(); // redundant off-marker, skip below
					}
					else
					{
						surfName.resize( surfName.size() - 4 );
					}
				}

				if ( !surfName.empty() && !shaderName.empty() && surfName.compare( 0, 4, "tag_" ) != 0 )
				{
					skin.surfaceShaders[surfName] = shaderName;
					skin.entries.emplace_back( surfName, shaderName );
				}
			}

			if ( *p == '\0' ) break;
		}
	}
	ri.FS_FreeFile( buffer );
	return true;
}

// Splits a three-part composite skin macro ("models/players/jedi_tf/
// |head_a1|torso_a1|lower_a1") into its three real .skin file paths -
// exact port of rd-vanilla's real RE_SplitSkins (tr_skin.cpp), which this
// engine's NPC-customization system (randomized/selectable head+torso+
// lower-body skin combinations, e.g. the generic "jedi_tf"/"jedi_hm"/...
// models used for filler NPCs) relies on. Returns false (leaving the out
// params untouched) if name has no '|' or is missing one of the two
// required separators.
static bool VK_SplitCompositeSkinName( const std::string &name, std::string &head, std::string &torso, std::string &lower )
{
	size_t bar1 = name.find( '|' );
	if ( bar1 == std::string::npos )
	{
		return false;
	}
	size_t bar2 = name.find( '|', bar1 + 1 );
	if ( bar2 == std::string::npos )
	{
		return false;
	}
	size_t bar3 = name.find( '|', bar2 + 1 );
	if ( bar3 == std::string::npos )
	{
		return false;
	}
	std::string base = name.substr( 0, bar1 );
	head = base + name.substr( bar1 + 1, bar2 - bar1 - 1 ) + ".skin";
	torso = base + name.substr( bar2 + 1, bar3 - bar2 - 1 ) + ".skin";
	lower = base + name.substr( bar3 + 1 ) + ".skin";
	return true;
}

// Every "surface,shader" line of a registered skin, in file order with
// duplicates kept - what rd-vanilla's skin_t::surfaces holds. The vanilla
// Ghoul2 core reads skins through R_GetSkinByHandle (g2core_shim.cpp), which
// builds its skin_t from this. Null for no/unknown skin.
const std::vector<std::pair<std::string, std::string>> *VK_GetSkinEntries( int skinHandle )
{
	if ( skinHandle <= 0 || (size_t)skinHandle >= s_skins.size() )
	{
		return nullptr;
	}
	return &s_skins[skinHandle].entries;
}

int VK_RegisterSkin( const char *name )
{
	if ( !name || !name[0] )
	{
		return 0;
	}
	std::string key( name );
	for ( char &c : key ) c = (char)tolower( (unsigned char)c );
	auto cached = s_skinsByName.find( key );
	if ( cached != s_skinsByName.end() )
	{
		return cached->second;
	}

	VulkanSkin skin;
	std::string head, torso, lower;
	bool ok;
	if ( VK_SplitCompositeSkinName( name, head, torso, lower ) )
	{
		// Same de-duplication as RE_RegisterSkin: a part shared verbatim
		// with an already-parsed one (very common - jedi_tf's generic
		// customizations often reuse the same file for two of the three
		// slots) is only read once, but that's a pure optimization here -
		// re-parsing it again into the same map would be harmless, just
		// redundant, since later identical-content writes overwrite
		// identically. Kept anyway for a direct match against the real
		// function's structure and log output.
		ok = VK_ParseSkinFile( head.c_str(), skin );
		if ( ok && torso != head )
		{
			ok = VK_ParseSkinFile( torso.c_str(), skin );
		}
		if ( ok && lower != head && lower != torso )
		{
			ok = VK_ParseSkinFile( lower.c_str(), skin );
		}
	}
	else
	{
		ok = VK_ParseSkinFile( name, skin );
	}
	if ( !ok )
	{
		s_skinsByName[key] = 0;
		return 0;
	}

	if ( s_skins.empty() )
	{
		s_skins.emplace_back(); // burn index 0, see the cache comment above
	}
	s_skins.push_back( std::move( skin ) );
	int index = (int)s_skins.size() - 1;
	s_skinsByName[key] = index;
	return index;
}

// Per-frame queue of entities added via RE_AddRefEntityToScene, cleared by
// RE_ClearScene. RT_MODEL entities carrying a Ghoul2 model are drawn by
// VK_DrawGhoul2Entities; every other refEntityType_t (RT_SPRITE,
// RT_ORIENTED_QUAD, RT_SABER_GLOW, RT_BEAM, RT_LINE, RT_CYLINDER,
// RT_ELECTRICITY, RT_LATHE, RT_CLOUDS) is drawn by VK_DrawScenePolys (same
// function that draws RE_AddPolyToScene polys - see its comment for why),
// except RT_PORTALSURFACE, which real rd-vanilla doesn't draw either (see
// README.md). Runtime polys (RE_AddPolyToScene) are a separate queue, not
// a refEntity_t at all - see s_scenePolys below.
static std::vector<refEntity_t> s_sceneEntities;
// rd-vanilla's limit. With 256, t3_bounty's opening lost its fireball: the
// explosion's debris alone used them up.
static const size_t MAX_SCENE_ENTITIES = MAX_REFENTITIES;

// Per-frame queue of polys added via RE_AddPolyToScene (particles, sparks,
// decals, ...), drawn by VK_DrawScenePolys from RE_RenderScene and cleared
// by RE_ClearScene. verts is a copy, not a pointer into the caller's own
// buffer - rd-vanilla's real RE_AddPolyToScene (tr_scene.cpp) also copies
// immediately for the same reason: callers routinely reuse/free their
// polyVert_t buffer right after this call returns, well before the scene
// actually gets drawn.
struct VulkanScenePoly
{
	qhandle_t hShader;
	std::vector<polyVert_t> verts;
};
static std::vector<VulkanScenePoly> s_scenePolys;
// Same order of magnitude as rd-vanilla's real MAX_POLYS (tr_local.h) - not
// meant to be a hard engine-parity number, just a generous per-frame cap.
static const size_t MAX_SCENE_POLYS = 2048;

static const VulkanSkin s_emptySkin;

// Whether a model surface's shader tints its lighting by the entity colour:
// its first drawable stage says `rgbGen lightingDiffuseEntity`.
static bool VK_ShaderUsesEntityColor( const char *shaderName )
{
	const std::vector<vkShaderStage_t> *stages = VK_GetShaderStages( shaderName );
	if ( !stages )
	{
		return false;
	}
	for ( const vkShaderStage_t &st : *stages )
	{
		if ( !st.unsupported )
		{
			return st.rgbEntityColor;
		}
	}
	return false;
}

// Descriptor sets for model stage passes, shared by every pass with the same
// (image, clamp). vk.ghoul2DescriptorPool lives as long as the renderer, and
// so do these.
static std::map<std::pair<image_t *, bool>, VkDescriptorSet> s_modelStageDescriptorSets;
// vanilla's tr.screenImage: the screen region an RF_DISTORTION entity is
// drawn with (VK_DrawDistortionEntities). Fixed 256x256 - vanilla's
// largest capture, which it sizes per entity (32-256) - with the capture
// scaled to fill it, so the model's 0..1 texture coordinates span the
// captured region as in vanilla.
static image_t *s_screenImage = nullptr;
// The cloak refraction's state: set when cloaked surfaces marked the
// stencil, and the screen copy VK_DrawDistortionFill draws.
static bool s_distortionStencilled = false;
static image_t *s_distortionImage = nullptr;
// The screen dissolve's copy of the old screen (RE_InitDissolve).
static image_t *s_dissolveImage = nullptr;
// The dynamic glow's copies: the scene, its glow pass, the blur.
static image_t *s_glowSceneImage = nullptr, *s_glowImage = nullptr, *s_glowBlurImage = nullptr;
// The finished frame, for r_gamma.
static image_t *s_gammaImage = nullptr;

// See VK_GetCustomShaderDraw.
struct CustomShaderDraw
{
	std::vector<ModelStagePass> passes;
	const std::vector<vkDeform_t> *deforms = nullptr;
	bool late = false;	// VK_ShaderSortsLate
};
static std::unordered_map<qhandle_t, CustomShaderDraw> s_customShaderDraws;

static VkDescriptorSet VK_GetModelStageDescriptorSet( image_t *image, bool clamp )
{
	auto key = std::make_pair( image, clamp );
	auto it = s_modelStageDescriptorSets.find( key );
	if ( it != s_modelStageDescriptorSets.end() )
	{
		return it->second;
	}
	VkDescriptorSet set = VK_BuildWorldDescriptorSet( vk.ghoul2DescriptorPool, image, vk.whiteImage, clamp );
	s_modelStageDescriptorSets[key] = set;
	return set;
}

void VK_RewriteModelDescriptorSets( void )
{
	for ( const auto &entry : s_modelStageDescriptorSets )
	{
		VK_WriteWorldDescriptorSet( entry.second, entry.first.first, vk.whiteImage, entry.first.second );
	}
}

// rd-vanilla's per-stage hardware fog colour, same rules as
// VK_StageFogOverride (tr_world.cpp): 0 the fog's own, 1 black, 2 white.
static int VK_EntityStageFogOverride( const vkShaderStage_t &st, int index )
{
	if ( !st.blend )
	{
		return index > 0 ? 2 : 0;
	}
	if ( st.srcBlend == VK_BLEND_FACTOR_ONE && ( st.dstBlend == VK_BLEND_FACTOR_ONE || st.dstBlend == VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR ) )
	{
		return 1;
	}
	if ( st.srcBlend == VK_BLEND_FACTOR_ZERO && st.dstBlend == VK_BLEND_FACTOR_ZERO )
	{
		return 2;
	}
	if ( st.srcBlend == VK_BLEND_FACTOR_DST_COLOR && st.dstBlend == VK_BLEND_FACTOR_ZERO )
	{
		return st.mapType == STAGEMAP_LIGHTMAP ? 2 : 1;
	}
	return 0;
}

// Resolves a model surface shader's script stages into draw passes, but only
// when the script has more than one drawable stage - a single-stage shader
// keeps the existing single-pass path (VK_LoadGhoul2Model/VK_LoadMD3Model).
// Same per-stage rules as world geometry (VK_AddWorldStageBatches,
// tr_world.cpp), except: models have no lightmap ($lightmap draws white, as
// rd-vanilla's LIGHTMAP_NONE does), no vertex colours (rgbGen vertex is
// white), `rgbGen lightingDiffuse` means the entity's light-grid lighting,
// and nothing is face-culled (like this renderer's other model draws).
static void VK_BuildModelStagePasses( const char *shaderName, std::vector<ModelStagePass> &passes, size_t minPasses = 2 )
{
	passes.clear();
	const std::vector<vkShaderStage_t> *stages = VK_GetShaderStages( shaderName );
	if ( !stages )
	{
		return;
	}
	for ( const vkShaderStage_t &st : *stages )
	{
		// Video stages on models aren't drawn (none in this game's model
		// shaders); their cinematic lifetime is tied to the world.
		if ( st.unsupported || st.ss.type != SURFSPRITE_TYPE_NONE || st.mapType == STAGEMAP_VIDEO )
		{
			continue;
		}
		std::vector<image_t *> frames;
		if ( st.mapType == STAGEMAP_IMAGE )
		{
			for ( const std::string &path : st.images )
			{
				if ( image_t *img = VK_FindImage( path.c_str() ) )
				{
					frames.push_back( img );
				}
			}
			if ( frames.empty() )
			{
				continue;
			}
		}
		else
		{
			frames.push_back( vk.whiteImage );
		}

		ModelStagePass pass;
		for ( image_t *frame : frames )
		{
			pass.animFrames.push_back( VK_GetModelStageDescriptorSet( frame, st.clamp ) );
		}
		pass.descriptorSet = pass.animFrames[0];
		if ( pass.animFrames.size() > 1 )
		{
			pass.animFreq = st.animFreq;
		}
		else
		{
			pass.animFrames.clear();
		}
		// Back-face culled like vanilla unless the shader is `cull none`/
		// `twosided`: an additive crystal's back faces would otherwise add
		// their light too, and a camera inside a model (the zoomed eye view
		// inside the player's head) would see its inside.
		const bool culled = !VK_GetShaderTwoSided( shaderName );
		pass.pipeline = VK_GetWorldStagePipeline( st.blend, st.srcBlend, st.dstBlend, !st.blend || st.depthWrite, culled,
			VK_GetShaderPolygonOffset( shaderName ), false, st.alphaFunc != 0, st.depthFunc );
		pass.culled = culled;
		pass.polygonOffset = VK_GetShaderPolygonOffset( shaderName );
		pass.stage = &st;
		// The first two stages' common colour counts once.
		const bool plain = &st == &( *stages )[0] + 1 && passes.size() == 1 && VK_StagesShareColor( ( *stages )[0], st );
		pass.entityLit = st.rgbLightingDiffuse && !plain;
		pass.entityColor = st.rgbEntityColor && !plain;
		pass.alphaFunc = st.alphaFunc;
		pass.envMap = st.tcGenEnvironment;
		pass.scaleS = st.scaleS;
		pass.scaleT = st.scaleT;
		pass.scrollS = st.scrollS;
		pass.scrollT = st.scrollT;
		pass.turbAmplitude = st.turbAmplitude;
		pass.turbPhase = st.turbPhase;
		pass.turbFrequency = st.turbFrequency;
		if ( !pass.entityLit )
		{
			// Model vertices are white, so "vertex" sources and identity
			// agree; only const/wave need the stage constant.
			pass.stageFlags = 1u | 2u;
			pass.identityLight = st.identityLight && !plain && st.rgbGen != STAGECOLOR_WAVE;
			if ( plain )
			{
				// white
			}
			else if ( st.rgbGen == STAGECOLOR_CONST )
			{
				pass.stageColor[0] = st.rgbConst[0];
				pass.stageColor[1] = st.rgbConst[1];
				pass.stageColor[2] = st.rgbConst[2];
			}
			else if ( st.rgbGen == STAGECOLOR_WAVE )
			{
				pass.rgbWave = true;
				pass.rgbWaveParams = st.rgbWave;
			}
			if ( plain )
			{
				// opaque
			}
			else if ( st.alphaGen == STAGECOLOR_CONST )
			{
				pass.stageColor[3] = st.alphaConst;
			}
			else if ( st.alphaGen == STAGECOLOR_WAVE )
			{
				pass.alphaWave = true;
				pass.alphaWaveParams = st.alphaWave;
			}
		}
		pass.fogOverride = VK_EntityStageFogOverride( st, (int)passes.size() );
		if ( ( *stages )[0].blend && !VK_ShaderHasFogPass( shaderName ) )
		{
			pass.fogFade = VK_StageFogFade( st );
		}
		passes.push_back( pass );
	}
	if ( passes.size() < minPasses )
	{
		passes.clear();
	}
}

// Stage passes for a model surface's shader: every multi-stage shader, and
// a single-stage one the plain textured path (the image named like the
// shader, opaque, plain UVs) can't draw:
// - colour that isn't the implicit lit/identity one - `rgbGen const` /
//   `wave` or `alphaGen const` / `wave`. hoth2's cave props (cave1_b.md3,
//   textures/hoth/snow_01_b: `rgbGen const ( 0.435 ... )`) were drawn lit at
//   full brightness instead of vanilla's dark grey.
// - blending, `tcGen environment` or tcMods, or a stage map that isn't the
//   file of the shader's own name. t3_rift's wall crystal lamps
//   (crystal_wall_lamp.md3, textures/rift/env_crystal: one additive,
//   environment-mapped stage of env_crystal_2) were drawn as the opaque,
//   plainly mapped env_crystal.jpg - dark purple stripes where vanilla
//   shows a bright blue-white glow.
static void VK_BuildModelSurfacePasses( const char *shaderName, std::vector<ModelStagePass> &passes )
{
	size_t minPasses = 2;
	if ( const std::vector<vkShaderStage_t> *stages = VK_GetShaderStages( shaderName ) )
	{
		auto stripExt = []( const std::string &path ) {
			const size_t dot = path.find_last_of( '.' );
			const size_t slash = path.find_last_of( '/' );
			return ( dot != std::string::npos && ( slash == std::string::npos || dot > slash ) ) ? path.substr( 0, dot ) : path;
		};
		for ( const vkShaderStage_t &st : *stages )
		{
			if ( st.unsupported )
			{
				continue;
			}
			const bool otherMap = st.mapType == STAGEMAP_IMAGE && !st.images.empty() &&
				Q_stricmp( stripExt( st.images[0] ).c_str(), stripExt( shaderName ).c_str() ) != 0;
			if ( st.rgbGen == STAGECOLOR_CONST || st.rgbGen == STAGECOLOR_WAVE ||
				st.alphaGen == STAGECOLOR_CONST || st.alphaGen == STAGECOLOR_WAVE ||
				st.blend || ( st.identityLight && vk.overbrightBits ) || st.tcGenEnvironment || !st.texMods.empty() || st.turbAmplitude != 0.0f || otherMap )
			{
				minPasses = 1;
			}
		}
	}
	VK_BuildModelStagePasses( shaderName, passes, minPasses );
}

// A surface's name as rd-vanilla's R_LoadMDXM leaves it (JA, not JK2):
// lowercased, and a trailing "_off" removed. Default-off parts are named
// "..._off" in the .glm (the dismemberment caps, "torso_cap_hips_off"),
// but the game and the skins use the stripped name: G_Dismember turns
// "torso_cap_hips" on, and a skin's "torso_cap_hips_off,caps.tga" line is
// stored as "torso_cap_hips" (VK_ParseSkinFile, as vanilla).
static std::string VK_Ghoul2SurfaceName( const char *fileName )
{
	std::string name = fileName;
	for ( char &c : name ) c = (char)tolower( (unsigned char)c );
	if ( name.size() >= 4 && name.compare( name.size() - 4, 4, "_off" ) == 0 )
	{
		name.resize( name.size() - 4 );
	}
	return name;
}

int VK_LoadGhoul2Model( const char *fileName, int skinHandle )
{
	std::string cacheKey = std::string( fileName ) + "#" + std::to_string( skinHandle );
	auto cached = s_ghoul2ModelsByKey.find( cacheKey );
	int slot = 0;	// of a model that was freed
	if ( cached != s_ghoul2ModelsByKey.end() )
	{
		if ( cached->second <= 0 )
		{
			return cached->second;
		}
		VulkanGhoul2Model &known = s_ghoul2Models[cached->second];
		if ( !known.freed )
		{
			known.lastLevel = RE_RegisterMedia_GetLevel();
			return cached->second;
		}
		slot = cached->second;
	}
	const VulkanSkin &skin = ( skinHandle > 0 && (size_t)skinHandle < s_skins.size() ) ? s_skins[skinHandle] : s_emptySkin;

	// The game gives item pickups a Ghoul2 instance naming their .md3
	// (g_items.cpp); rd-vanilla never draws it as Ghoul2 (the entity's MD3
	// hModel takes precedence), so it's not worth a warning per call.
	if ( COM_CompareExtension( fileName, ".md3" ) )
	{
		return 0;
	}

	void *buffer = nullptr;
	long len = ri.FS_ReadFile( fileName, &buffer );
	if ( !buffer || len <= 0 )
	{
		ri.Printf( PRINT_WARNING, "rd-vulkan: VK_LoadGhoul2Model: %s not found\n", fileName );
		s_ghoul2ModelsByKey[cacheKey] = 0;	// failed: not retried every draw
		return 0;
	}

	const byte *base = (const byte *)buffer;
	const mdxmHeader_t *hdr = (const mdxmHeader_t *)buffer;
	if ( hdr->ident != MDXM_IDENT || hdr->version != MDXM_VERSION )
	{
		ri.Printf( PRINT_WARNING, "rd-vulkan: VK_LoadGhoul2Model: %s is not a supported GLM (ident/version mismatch)\n", fileName );
		ri.FS_FreeFile( buffer );
		s_ghoul2ModelsByKey[cacheKey] = 0;	// failed: not retried every draw
		return 0;
	}

	// Surface hierarchy: one variable-length mdxmSurfHierarchy_t per surface
	// (mdx_format.h), giving each surface's name, shader name (usually empty
	// for humanoid models - see the skin comment above), and
	// G2SURFACEFLAG_OFF state. Indexed by mdxmSurface_t::thisSurfaceIndex
	// below, not by walk order - carcass doesn't guarantee those match, per
	// R_LoadMDXM.
	std::vector<std::string> surfaceNames( hdr->numSurfaces );
	std::vector<std::string> surfaceShaders( hdr->numSurfaces );
	std::vector<unsigned int> surfaceFlags( hdr->numSurfaces, 0 );
	std::vector<std::vector<int>> surfaceChildren( hdr->numSurfaces );
	const mdxmSurfHierarchy_t *surfInfo = (const mdxmSurfHierarchy_t *)( base + hdr->ofsSurfHierarchy );
	for ( int i = 0; i < hdr->numSurfaces; i++ )
	{
		if ( i < (int)surfaceShaders.size() )
		{
			surfaceNames[i] = VK_Ghoul2SurfaceName( surfInfo->name );
			surfaceShaders[i] = surfInfo->shader;
			surfaceFlags[i] = surfInfo->flags;
			for ( int c = 0; c < surfInfo->numChildren; c++ )
			{
				surfaceChildren[i].push_back( surfInfo->childIndexes[c] );
			}
		}
		// Struct is variable-sized (numChildren-dependent childIndexes[]) -
		// this pointer-arithmetic idiom (offsetting by the address of the
		// N-th array element of a null pointer) is copied verbatim from
		// R_LoadMDXM, which is itself carcass/tr_ghoul2.cpp's own idiom for
		// "sizeof a variable-length struct instance".
		surfInfo = (const mdxmSurfHierarchy_t *)( (const byte *)surfInfo +
			(intptr_t)( &((mdxmSurfHierarchy_t *)0)->childIndexes[ surfInfo->numChildren ] ) );
	}

	// Each surface's material (texture descriptor set, stage passes,
	// lighting flags), resolved once and shared by every LOD.
	struct SurfaceMaterial
	{
		bool resolved = false;
		bool drawable = false;
		GhoulSurfaceDraw draw = {};
	};
	std::vector<SurfaceMaterial> materials( hdr->numSurfaces );
	std::vector<image_t *> images;
	vk_imageCollector = &images;
	auto resolveMaterial = [&]( int surfIndex ) -> SurfaceMaterial &
	{
		SurfaceMaterial &m = materials[surfIndex];
		if ( m.resolved )
		{
			return m;
		}
		m.resolved = true;
		// A skin's per-surface override takes priority over the .glm's
		// own (usually empty, for humanoid models) embedded shader name -
		// same precedence as rd-vanilla's real skin system.
		const std::string *shaderName = &surfaceShaders[surfIndex];
		auto skinOverride = skin.surfaceShaders.find( surfaceNames[surfIndex] );
		if ( skinOverride != skin.surfaceShaders.end() )
		{
			shaderName = &skinOverride->second;
		}
		image_t *img = VK_FindImage( shaderName->c_str() );
		if ( !img )
		{
			// Same fallback as tr_world.cpp's world surfaces: an opaque
			// script shader with no direct image uses its first stage's map.
			if ( VK_GetShaderBlendMode( shaderName->c_str() ) == BLEND_OPAQUE )
			{
				const char *mapImage = VK_GetShaderMapImage( shaderName->c_str() );
				if ( mapImage )
				{
					img = VK_FindImage( mapImage );
				}
			}
		}
		std::vector<ModelStagePass> stagePasses;
		VK_BuildModelSurfacePasses( shaderName->c_str(), stagePasses );
		// No image and no stages: skipped rather than drawn as an opaque
		// white surface, like tr_world.cpp's RE_LoadWorldMap.
		if ( img || !stagePasses.empty() )
		{
			m.drawable = true;
			// See vkGlobals_t::ghoul2DescriptorPool's comment for why this
			// can't use vk.worldDescriptorPool; vk.whiteImage as the
			// lightmap, since Ghoul2 meshes have no baked lightmap.
			m.draw.descriptorSet = img ? VK_GetModelStageDescriptorSet( img, false ) : VK_NULL_HANDLE;
			m.draw.surfIndex = surfIndex;
			m.draw.entityLit = VK_ShaderUsesEntityLighting( shaderName->c_str() );
			m.draw.alphaFunc = VK_GetShaderAlphaFunc( shaderName->c_str() );
			m.draw.entityColor = VK_ShaderUsesEntityColor( shaderName->c_str() );
			m.draw.twoSided = VK_GetShaderTwoSided( shaderName->c_str() );
			m.draw.stagePasses = std::move( stagePasses );
			m.draw.shadowCaster = VK_GetShaderBlendMode( shaderName->c_str() ) == BLEND_OPAQUE;
			m.draw.glow = VK_ShaderHasGlow( shaderName->c_str() );
			m.draw.late = VK_ShaderSortsLate( shaderName->c_str() );
		}
		return m;
	};

	VulkanGhoul2Model model;
	model.lods.resize( hdr->numLODs > 0 ? hdr->numLODs : 0 );
	const byte *lodData = base + hdr->ofsLODs;
	size_t totalVerts = 0, totalIndexes = 0;
	for ( int l = 0; l < hdr->numLODs; l++ )
	{
		const mdxmLOD_t *lod = (const mdxmLOD_t *)lodData;
		Ghoul2DrawLod &drawLod = model.lods[l];
		drawLod.surfaceVertBase.assign( hdr->numSurfaces, -1 );
		std::vector<uint32_t> cpuIndexes;
		const mdxmSurface_t *surf = (const mdxmSurface_t *)
			( lodData + sizeof( mdxmLOD_t ) + (size_t)hdr->numSurfaces * sizeof( mdxmLODSurfOffset_t ) );
		for ( int i = 0; i < hdr->numSurfaces; i++ )
		{
			int surfIndex = surf->thisSurfaceIndex;
			// A bolt-only surface (G2SURFACEFLAG_ISBOLT, "*name") is
			// attachment-point geometry, never a mesh. Surfaces that are off
			// by default load too: an instance can switch them on
			// (G2API_SetSurfaceOnOff - dismemberment's limb caps), and the
			// draw walk (VK_GetGhoul2VisibleSurfaces) decides what shows.
			const bool skip = ( surfIndex < 0 || surfIndex >= hdr->numSurfaces )
				|| ( surfaceFlags[surfIndex] & G2SURFACEFLAG_ISBOLT )
				|| surf->numVerts <= 0 || surf->numTriangles <= 0;
			const SurfaceMaterial *material = skip ? nullptr : &resolveMaterial( surfIndex );
			if ( material && material->drawable )
			{
				// Texture coordinates follow the vertex array, not
				// interleaved into mdxmVertex_t (mdx_format.h).
				const mdxmVertex_t *verts = (const mdxmVertex_t *)( (const byte *)surf + surf->ofsVerts );
				const mdxmVertexTexCoord_t *texCoords = (const mdxmVertexTexCoord_t *)&verts[surf->numVerts];
				// Surface-local weight bone indices (G2_GetVertBoneIndex)
				// index this table (rd-vanilla's RB_SurfaceGhoul:
				// `piBoneReferences[G2_GetVertBoneIndex(v,k)]`); remapped to
				// skeleton bone indices once here.
				const int *boneReferences = (const int *)( (const byte *)surf + surf->ofsBoneReferences );

				uint32_t vertBase = (uint32_t)drawLod.skinSource.size();
				drawLod.surfaceVertBase[surfIndex] = (int)vertBase;
				for ( int v = 0; v < surf->numVerts; v++ )
				{
					GhoulSkinVertex sv = {};
					sv.bindPos[0] = verts[v].vertCoords[0];
					sv.bindPos[1] = verts[v].vertCoords[1];
					sv.bindPos[2] = verts[v].vertCoords[2];
					sv.bindNormal[0] = verts[v].normal[0];
					sv.bindNormal[1] = verts[v].normal[1];
					sv.bindNormal[2] = verts[v].normal[2];
					sv.uv[0] = texCoords[v].texCoords[0];
					sv.uv[1] = texCoords[v].texCoords[1];
					sv.numWeights = G2_GetVertWeights( &verts[v] );
					float totalWeight = 0.0f;
					for ( int k = 0; k < sv.numWeights && k < iMAX_G2_BONEWEIGHTS_PER_VERT; k++ )
					{
						int localBoneIndex = G2_GetVertBoneIndex( &verts[v], k );
						sv.boneIndex[k] = ( localBoneIndex >= 0 && localBoneIndex < surf->numBoneReferences )
							? boneReferences[localBoneIndex] : 0;
						sv.boneWeight[k] = G2_GetVertBoneWeight( &verts[v], k, totalWeight, sv.numWeights );
					}
					drawLod.skinSource.push_back( sv );
				}

				const mdxmTriangle_t *tris = (const mdxmTriangle_t *)( (const byte *)surf + surf->ofsTriangles );
				GhoulSurfaceDraw draw = material->draw;
				draw.firstIndex = (uint32_t)cpuIndexes.size();
				draw.indexCount = (uint32_t)surf->numTriangles * 3;
				draw.firstVertex = vertBase;
				draw.vertexCount = (uint32_t)surf->numVerts;
				for ( int t = 0; t < surf->numTriangles; t++ )
				{
					cpuIndexes.push_back( vertBase + (uint32_t)tris[t].indexes[0] );
					cpuIndexes.push_back( vertBase + (uint32_t)tris[t].indexes[1] );
					cpuIndexes.push_back( vertBase + (uint32_t)tris[t].indexes[2] );
				}
				drawLod.surfaces.push_back( std::move( draw ) );
			}
			surf = (const mdxmSurface_t *)( (const byte *)surf + surf->ofsEnd );
		}
		if ( !cpuIndexes.empty() )
		{
			VK_UploadDeviceLocalBuffer( cpuIndexes.data(), cpuIndexes.size() * sizeof( uint32_t ),
				VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &drawLod.indexBuffer, &drawLod.indexBufferMemory );
			drawLod.cpuIndices = cpuIndexes;
		}
		totalVerts += drawLod.skinSource.size();
		totalIndexes += cpuIndexes.size();
		lodData += lod->ofsEnd;
	}

	ri.FS_FreeFile( buffer );
	vk_imageCollector = nullptr;

	if ( model.lods.empty() || model.lods[0].surfaces.empty() )
	{
		ri.Printf( PRINT_DEVELOPER, "rd-vulkan: VK_LoadGhoul2Model: %s has no drawable surfaces\n", fileName );
		for ( Ghoul2DrawLod &drawLod : model.lods )
		{
			if ( drawLod.indexBuffer ) vkDestroyBuffer( vk.device, drawLod.indexBuffer, nullptr );
			if ( drawLod.indexBufferMemory ) vkFreeMemory( vk.device, drawLod.indexBufferMemory, nullptr );
		}
		s_ghoul2ModelsByKey[cacheKey] = 0;	// failed: not retried every draw
		return 0;
	}

	model.surfaceFlags = std::move( surfaceFlags );
	model.surfaceChildren = std::move( surfaceChildren );

	model.images = std::move( images );
	model.lastLevel = RE_RegisterMedia_GetLevel();

	if ( s_ghoul2Models.empty() )
	{
		s_ghoul2Models.emplace_back(); // burn index 0, see the cache comment above
	}
	const int index = slot ? slot : (int)s_ghoul2Models.size();
	if ( !slot )
	{
		s_ghoul2Models.emplace_back();
	}
	s_ghoul2Models[index] = std::move( model );
	s_ghoul2ModelsByKey[cacheKey] = index;

	ri.Printf( PRINT_DEVELOPER, "rd-vulkan: loaded Ghoul2 model %s (skin %d): %d LODs, %d LOD-0 surfaces, %d verts, %d indexes\n",
		fileName, skinHandle, (int)s_ghoul2Models[index].lods.size(), (int)s_ghoul2Models[index].lods[0].surfaces.size(),
		(int)totalVerts, (int)totalIndexes );

	return index;
}

// Non-Ghoul2 static models (.md3) - map set pieces (misc_model_static),
// weapon world models, gibs/props. Confirmed real-world motivation: vjun1's
// opening cutscene camera sits inside a cockpit interior
// (models/map_objects/cinematics/raven_cockpit.md3) that isn't Ghoul2 and
// isn't world BSP geometry either - the nearest real BSP surfaces to that
// camera position are ~1300 units away (the level's sky shader), so before
// this, the scene rendered as a flat gray/sky background with the seated
// NPCs (real Ghoul2 entities, drawn correctly) floating in open air and no
// visible cabin at all. Reuses tr_world.cpp's WorldVertex layout/pipeline/
// descriptor-set helper wholesale, same as Ghoul2 (see this file's header
// comment) - here paired with vk.whiteImage in the lightmap slot exactly
// like Ghoul2, for the same reason (no baked lightmap of its own).
//
// Frame 0 is uploaded once, and every entity that shows it draws that one
// vertex buffer with its own matrix. A model with more frames (switches,
// turbines, beacons) also keeps them here; an entity at another frame or
// between two gets its vertices blended into this frame's stream
// (VK_StaticModelVertices). The simpler versions vanilla draws at a distance
// are models of their own, name_1.md3 and name_2.md3 (`lods`).
struct VulkanStaticModel
{
	std::vector<GhoulSurfaceDraw> surfaces;
	// md3Frame_t::bounds per frame: mins then maxs.
	std::vector<std::array<float, 6>> frameBounds;
	// md3Frame_t::localOrigin and radius per frame, for the fog volume
	// choice (VK_SetEntityFogPush, as vanilla's R_ComputeFogNum).
	std::vector<std::array<float, 4>> frameSpheres;
	// md3Tag_t for every frame (numTags per frame), for R_LerpTag.
	std::vector<md3Tag_t> tags;
	int numTags = 0;
	int numFrames = 0;
	// Only with more than one frame: frame 0's vertices, and every frame's
	// positions and normals, baseVerts.size() per frame.
	std::vector<WorldVertex> baseVerts;
	std::vector<md3XyzNormal_t> frameVerts;
	// Levels of detail 1 and up, into s_staticModels.
	std::vector<int> lods;
	VkBuffer vertexBuffer = VK_NULL_HANDLE;
	VkDeviceMemory vertexBufferMemory = VK_NULL_HANDLE;
	VkBuffer indexBuffer = VK_NULL_HANDLE;
	VkDeviceMemory indexBufferMemory = VK_NULL_HANDLE;
	// Real bind-pose bounding box, frame 0's md3Frame_t::bounds (already
	// real-world float units, not vertex-scaled shorts like xyz/normal data
	// - no MD3_XYZ_SCALE needed here) - see VK_ModelBounds's own comment
	// (this file) for the real caller this exists for.
	float mins[3] = { 0.0f, 0.0f, 0.0f };
	float maxs[3] = { 0.0f, 0.0f, 0.0f };
	// The box of the vertices drawn, in any frame, for culling: the file's
	// bounds need not hold them all.
	vec3_t drawMins, drawMaxs;
	// For VK_FreeUnusedMedia, as VulkanGhoul2Model's (here the level it was
	// last registered on).
	std::vector<image_t *> images;
	int lastLevel = 0;
	bool freed = false;
};
// Index 0 reserved/invalid, same convention as s_ghoul2Models.
static std::vector<VulkanStaticModel> s_staticModels;
static std::unordered_map<std::string, int> s_staticModelsByName;

int VK_LoadMD3Model( const char *fileName )
{
	auto cached = s_staticModelsByName.find( fileName );
	int slot = 0;	// of a model that was freed
	if ( cached != s_staticModelsByName.end() )
	{
		if ( cached->second <= 0 )
		{
			return cached->second;
		}
		VulkanStaticModel &known = s_staticModels[cached->second];
		if ( !known.freed )
		{
			known.lastLevel = RE_RegisterMedia_GetLevel();
			for ( int lod : known.lods )
			{
				s_staticModels[lod].lastLevel = known.lastLevel;
			}
			return cached->second;
		}
		slot = cached->second;
	}

	void *buffer = nullptr;
	long len = ri.FS_ReadFile( fileName, &buffer );
	if ( !buffer || len <= 0 )
	{
		ri.Printf( PRINT_WARNING, "rd-vulkan: VK_LoadMD3Model: %s not found\n", fileName );
		s_staticModelsByName[fileName] = 0;	// failed: not retried
		return 0;
	}

	const byte *base = (const byte *)buffer;
	const md3Header_t *hdr = (const md3Header_t *)buffer;
	if ( hdr->ident != MD3_IDENT || hdr->version != MD3_VERSION )
	{
		ri.Printf( PRINT_WARNING, "rd-vulkan: VK_LoadMD3Model: %s is not a supported MD3 (ident/version mismatch)\n", fileName );
		ri.FS_FreeFile( buffer );
		s_staticModelsByName[fileName] = 0;	// failed: not retried
		return 0;
	}

	std::vector<WorldVertex> cpuVerts;
	std::vector<uint32_t> cpuIndexes;
	std::vector<std::vector<md3XyzNormal_t>> frameVerts( hdr->numFrames > 1 ? hdr->numFrames : 0 );
	std::vector<GhoulSurfaceDraw> drawSurfaces;
	std::vector<image_t *> images;
	vk_imageCollector = &images;
	// The shader of drawSurfaces.back(), for merging (see below).
	char lastShader[MAX_QPATH] = "";

	const md3Surface_t *surf = (const md3Surface_t *)( base + hdr->ofsSurfaces );
	for ( int i = 0; i < hdr->numSurfaces; i++ )
	{
		if ( surf->numVerts > 0 && surf->numTriangles > 0 && surf->numShaders > 0 )
		{
			// First shader only - the same "one texture per surface" scope this
			// renderer already applies to world/Ghoul2 geometry (no multi-stage
			// compositing). When the name isn't a texture file itself, fall
			// back to its shader script's first-stage `map`, exactly like
			// VK_LoadGhoul2Model above: yavin1/yavin1b's huge background
			// boulders and stream banks (rock_b.md3/y_bank_b.md3, shader
			// "models/map_objects/yavin/ymix_b", sometimes written with a
			// stray ".jpg" - VK_GetShaderMapImage strips it, like vanilla's
			// R_FindShader) were missing entirely without this. Same
			// BLEND_OPAQUE gate. Alpha-tested shaders (yavin's grass_b/
			// grass_tall_b and tree canopies, `alphaFunc GE128`) are drawn
			// too: GhoulSurfaceDraw::alphaFunc makes world.frag discard.
			const md3Shader_t *shaders = (const md3Shader_t *)( (const byte *)surf + surf->ofsShaders );
			image_t *img = VK_FindImage( shaders[0].name );
			if ( !img && VK_GetShaderBlendMode( shaders[0].name ) == BLEND_OPAQUE )
			{
				const char *mapImage = VK_GetShaderMapImage( shaders[0].name );
				if ( mapImage )
				{
					img = VK_FindImage( mapImage );
				}
			}
			std::vector<ModelStagePass> stagePasses;
			VK_BuildModelSurfacePasses( shaders[0].name, stagePasses );
			if ( img || !stagePasses.empty() )
			{
				const md3St_t *st = (const md3St_t *)( (const byte *)surf + surf->ofsSt );
				// XyzNormals is laid out [numFrames][numVerts].
				const md3XyzNormal_t *xyz = (const md3XyzNormal_t *)( (const byte *)surf + surf->ofsXyzNormals );

				for ( size_t f = 0; f < frameVerts.size(); f++ )
				{
					frameVerts[f].insert( frameVerts[f].end(), xyz + f * surf->numVerts, xyz + ( f + 1 ) * surf->numVerts );
				}

				uint32_t vertBase = (uint32_t)cpuVerts.size();
				for ( int v = 0; v < surf->numVerts; v++ )
				{
					WorldVertex wv = {};
					wv.pos[0] = xyz[v].xyz[0] * (float)MD3_XYZ_SCALE;
					wv.pos[1] = xyz[v].xyz[1] * (float)MD3_XYZ_SCALE;
					wv.pos[2] = xyz[v].xyz[2] * (float)MD3_XYZ_SCALE;
					// Packed lat/long normal, decoded like rd-vanilla's
					// LerpMeshVertexes (tr_surface.cpp) - for the entity
					// lighting in world.vert.
					VK_DecodeLatLong( ( xyz[v].normal >> 8 ) & 0xff, xyz[v].normal & 0xff, wv.normal );
					wv.uv[0] = st[v].st[0];
					wv.uv[1] = st[v].st[1];
					wv.lightmapUV[0] = 0.0f;
					wv.lightmapUV[1] = 0.0f;
					// See the other `WorldVertex wv = {}` site above (Ghoul2
					// meshes) for why this needs to be white, not the
					// zero-inited black.
					wv.color[0] = wv.color[1] = wv.color[2] = wv.color[3] = 1.0f;
					cpuVerts.push_back( wv );
				}

				const md3Triangle_t *tris = (const md3Triangle_t *)( (const byte *)surf + surf->ofsTriangles );
				uint32_t firstIndex = (uint32_t)cpuIndexes.size();
				for ( int t = 0; t < surf->numTriangles; t++ )
				{
					cpuIndexes.push_back( vertBase + (uint32_t)tris[t].indexes[0] );
					cpuIndexes.push_back( vertBase + (uint32_t)tris[t].indexes[1] );
					cpuIndexes.push_back( vertBase + (uint32_t)tris[t].indexes[2] );
				}

				// A surface with the previous one's shader joins its draw:
				// the indexes follow on, and one draw over both ranges
				// rasterizes exactly like the two in a row. rd-vanilla does
				// the same and more (RB_RenderDrawSurfList puts an entity's
				// surfaces with one shader into one tess and runs each stage
				// over all of it). t3_rift's crystal models are one shader
				// over up to 61 surfaces: 440 draws a frame became about 40.
				if ( !drawSurfaces.empty() && !Q_stricmp( lastShader, shaders[0].name ) &&
					drawSurfaces.back().firstIndex + drawSurfaces.back().indexCount == firstIndex )
				{
					drawSurfaces.back().indexCount += (uint32_t)surf->numTriangles * 3;
					surf = (const md3Surface_t *)( (const byte *)surf + surf->ofsEnd );
					continue;
				}
				Q_strncpyz( lastShader, shaders[0].name, sizeof( lastShader ) );

				// Same pool/white-lightmap reasoning as Ghoul2's identical call
				// (see vkGlobals_t::ghoul2DescriptorPool's comment) - a static
				// model is cached by filename and expected to survive a world
				// reload exactly like a Ghoul2 model does.
				VkDescriptorSet descriptorSet = img ? VK_GetModelStageDescriptorSet( img, false ) : VK_NULL_HANDLE;
				// -1: plain .md3 statics have no Ghoul2 surface hierarchy to
				// index into - see GhoulSurfaceDraw::surfIndex's own comment.
				drawSurfaces.push_back( { descriptorSet, firstIndex, (uint32_t)surf->numTriangles * 3, -1,
					VK_ShaderUsesEntityLighting( shaders[0].name ), VK_GetShaderAlphaFunc( shaders[0].name ),
					VK_ShaderUsesEntityColor( shaders[0].name ), std::move( stagePasses ) } );
				drawSurfaces.back().late = VK_ShaderSortsLate( shaders[0].name );
			}
			// No image resolved - skip rather than draw an opaque white quad,
			// same call as tr_world.cpp's RE_LoadWorldMap and VK_LoadGhoul2Model
			// above.
		}

		surf = (const md3Surface_t *)( (const byte *)surf + surf->ofsEnd );
	}

	// Real R_ModelBounds formula (rd-vanilla's tr_model.cpp): frame 0's
	// md3Frame_t::bounds, the first entry at hdr->ofsFrames - read here,
	// before the buffer is freed below, and stashed on VulkanStaticModel
	// for VK_ModelBounds (this file's own comment there) to hand back later.
	float mdlMins[3], mdlMaxs[3];
	{
		const md3Frame_t *frame0 = (const md3Frame_t *)( base + hdr->ofsFrames );
		VectorCopy( frame0->bounds[0], mdlMins );
		VectorCopy( frame0->bounds[1], mdlMaxs );
	}
	// Every frame's bounds, for RE_GetModelBounds.
	std::vector<std::array<float, 6>> frameBounds( hdr->numFrames > 0 ? hdr->numFrames : 0 );
	std::vector<std::array<float, 4>> frameSpheres( frameBounds.size() );
	for ( size_t f = 0; f < frameBounds.size(); f++ )
	{
		const md3Frame_t *frame = (const md3Frame_t *)( base + hdr->ofsFrames ) + f;
		for ( int k = 0; k < 3; k++ )
		{
			frameBounds[f][k] = frame->bounds[0][k];
			frameBounds[f][3 + k] = frame->bounds[1][k];
			frameSpheres[f][k] = frame->localOrigin[k];
		}
		frameSpheres[f][3] = frame->radius;
	}

	// Every frame's tags (md3Tag_t, numTags per frame), for R_LerpTag.
	std::vector<md3Tag_t> tags;
	if ( hdr->numTags > 0 && hdr->numFrames > 0 )
	{
		const md3Tag_t *fileTags = (const md3Tag_t *)( base + hdr->ofsTags );
		tags.assign( fileTags, fileTags + (size_t)hdr->numTags * hdr->numFrames );
	}
	const int numTags = hdr->numTags;
	const int numFrames = hdr->numFrames;

	ri.FS_FreeFile( buffer );
	vk_imageCollector = nullptr;

	const bool drawable = !cpuVerts.empty() && !cpuIndexes.empty();
	// A tag-only model still registers, as in rd-vanilla: a first-person
	// weapon's "_hand.md3" holds just the tags (tag_weapon, tag_barrel) that
	// cgame positions the view weapon on through R_LerpTag.
	if ( !drawable && tags.empty() )
	{
		ri.Printf( PRINT_DEVELOPER, "rd-vulkan: VK_LoadMD3Model: %s has no drawable surfaces\n", fileName );
		s_staticModelsByName[fileName] = 0;	// failed: not retried
		return 0;
	}

	VulkanStaticModel model;
	model.surfaces = std::move( drawSurfaces );
	VectorCopy( mdlMins, model.mins );
	VectorCopy( mdlMaxs, model.maxs );
	model.frameBounds = std::move( frameBounds );
	model.frameSpheres = std::move( frameSpheres );
	ClearBounds( model.drawMins, model.drawMaxs );
	for ( const WorldVertex &v : cpuVerts )
	{
		AddPointToBounds( v.pos, model.drawMins, model.drawMaxs );
	}
	if ( drawable && !frameVerts.empty() )
	{
		model.baseVerts = cpuVerts;
		model.frameVerts.reserve( cpuVerts.size() * frameVerts.size() );
		for ( const std::vector<md3XyzNormal_t> &verts : frameVerts )
		{
			for ( const md3XyzNormal_t &v : verts )
			{
				const vec3_t pos = { v.xyz[0] * (float)MD3_XYZ_SCALE, v.xyz[1] * (float)MD3_XYZ_SCALE, v.xyz[2] * (float)MD3_XYZ_SCALE };
				AddPointToBounds( pos, model.drawMins, model.drawMaxs );
				model.frameVerts.push_back( v );
			}
		}
	}
	model.tags = std::move( tags );
	model.numTags = numTags;
	model.numFrames = numFrames;
	if ( drawable )
	{
		VK_UploadDeviceLocalBuffer( cpuVerts.data(), cpuVerts.size() * sizeof( WorldVertex ),
			VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &model.vertexBuffer, &model.vertexBufferMemory );
		VK_UploadDeviceLocalBuffer( cpuIndexes.data(), cpuIndexes.size() * sizeof( uint32_t ),
			VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &model.indexBuffer, &model.indexBufferMemory );
	}

	if ( s_staticModels.empty() )
	{
		s_staticModels.emplace_back(); // burn index 0, same convention as s_ghoul2Models
	}
	model.images = std::move( images );
	model.lastLevel = RE_RegisterMedia_GetLevel();
	const int index = slot ? slot : (int)s_staticModels.size();
	if ( !slot )
	{
		s_staticModels.emplace_back();
	}
	s_staticModels[index] = std::move( model );
	s_staticModelsByName[fileName] = index;

	ri.Printf( PRINT_DEVELOPER, "rd-vulkan: loaded static model %s: %d surfaces, %d verts, %d indexes\n",
		fileName, (int)s_staticModels[index].surfaces.size(), (int)cpuVerts.size(), (int)cpuIndexes.size() );

	// Vanilla looks for the levels of detail of any "name.md3".
	const char *extension = strrchr( fileName, '.' );
	for ( int lod = 1; lod < MD3_MAX_LODS && extension && strstr( fileName, ".md3" ); lod++ )
	{
		char lodName[MAX_QPATH];
		Com_sprintf( lodName, sizeof( lodName ), "%.*s_%d.md3", (int)( extension - fileName ), fileName, lod );
		const int lodIndex = ri.FS_ReadFile( lodName, nullptr ) > 0 ? VK_LoadMD3Model( lodName ) : 0;
		if ( lodIndex <= 0 )
		{
			break;
		}
		s_staticModels[index].lods.push_back( lodIndex );
	}

	return index;
}

// The frames an entity shows, as vanilla's R_AddMD3Surfaces corrects them.
static void VK_StaticModelFrames( const VulkanStaticModel &model, const refEntity_t &ent, int &frame, int &oldframe )
{
	const int numFrames = std::max( model.numFrames, 1 );
	frame = ent.frame;
	oldframe = ent.oldframe;
	if ( ent.renderfx & RF_CAP_FRAMES )
	{
		frame = std::min( frame, numFrames - 1 );
		oldframe = std::min( oldframe, numFrames - 1 );
	}
	else if ( ent.renderfx & RF_WRAP_FRAMES )
	{
		frame %= numFrames;
		oldframe %= numFrames;
	}
	if ( frame < 0 || frame >= numFrames || oldframe < 0 || oldframe >= numFrames )
	{
		frame = oldframe = 0;
	}
}

// The model to draw for an entity: itself, or a simpler one at a distance
// (vanilla's R_ComputeLOD).
static const VulkanStaticModel &VK_StaticModelLod( const VulkanStaticModel &model, const refEntity_t &ent )
{
	int frame, oldframe;
	VK_StaticModelFrames( model, ent, frame, oldframe );
	if ( model.lods.empty() || (size_t)frame >= model.frameBounds.size() )
	{
		return model;
	}
	const std::array<float, 6> &bounds = model.frameBounds[frame];
	const float radius = RadiusFromBounds( &bounds[0], &bounds[3] );
	const int lod = G2Core_ComputeMD3Lod( radius, ent.origin, (int)model.lods.size() + 1, r_lodbias->integer );
	return lod > 0 ? s_staticModels[model.lods[lod - 1]] : model;
}

// Real R_ModelBounds (rd-vanilla's tr_model.cpp) dispatches on the model's
// actual type - a real .md3 handle returns frame 0's baked bounds, a BSP
// inline submodel (*N, not registered by this renderer at all - see
// RE_RegisterModel's own comment, tr_init.cpp) returns its brush bounds,
// and anything else (including every real Ghoul2 handle) falls through to
// zero. Only the .md3 case is real here, matching VK_STATIC_MODEL_HANDLE_
// BASE-offset handles from RE_RegisterModel - every other handle (Ghoul2,
// the generic "1" fallback) correctly gets zero too, exactly like real
// vanilla's own model->md3[0]==nullptr branch does for a genuine Ghoul2
// model_t. Confirmed real, exercised caller: CG_CreateMiscEnts
// (cg_main.cpp) computes every misc_model_static entity's cull radius from
// this - e.g. vjun1's raven_cockpit.md3 (see VulkanStaticModel's own
// comment for that model's story) - previously always zero regardless of
// the model's real size.
// rd-vanilla's R_LerpTag (tr_model.cpp): the named tag of an .md3,
// linearly blended between two frames, axes renormalized. A frame past the
// end uses the last frame (R_GetTag); an unknown model or tag gives the
// identity at the origin. cgame places the first-person weapon on its hands
// model's tag_weapon this way, and muzzle flashes on tag_flash.
bool VK_LerpModelTag( qhandle_t handle, int startFrame, int endFrame, float frac, const char *tagName, orientation_t *tag )
{
	if ( handle < VK_STATIC_MODEL_HANDLE_BASE || !tagName )
	{
		return false;
	}
	const int index = handle - VK_STATIC_MODEL_HANDLE_BASE;
	if ( index <= 0 || (size_t)index >= s_staticModels.size() )
	{
		return false;
	}
	const VulkanStaticModel &model = s_staticModels[index];
	if ( model.tags.empty() || model.numTags <= 0 || model.numFrames <= 0 )
	{
		return false;
	}
	auto findTag = [&model, tagName]( int frame ) -> const md3Tag_t * {
		if ( frame >= model.numFrames )
		{
			frame = model.numFrames - 1;
		}
		if ( frame < 0 )
		{
			frame = 0;
		}
		const md3Tag_t *t = &model.tags[(size_t)frame * model.numTags];
		for ( int i = 0; i < model.numTags; i++, t++ )
		{
			if ( !strcmp( t->name, tagName ) )
			{
				return t;
			}
		}
		return nullptr;
	};
	const md3Tag_t *start = findTag( startFrame );
	const md3Tag_t *finish = findTag( endFrame );
	if ( !start || !finish )
	{
		return false;
	}
	const float frontLerp = frac;
	const float backLerp = 1.0f - frac;
	for ( int i = 0; i < 3; i++ )
	{
		tag->origin[i] = start->origin[i] * backLerp + finish->origin[i] * frontLerp;
		tag->axis[0][i] = start->axis[0][i] * backLerp + finish->axis[0][i] * frontLerp;
		tag->axis[1][i] = start->axis[1][i] * backLerp + finish->axis[1][i] * frontLerp;
		tag->axis[2][i] = start->axis[2][i] * backLerp + finish->axis[2][i] * frontLerp;
	}
	VectorNormalize( tag->axis[0] );
	VectorNormalize( tag->axis[1] );
	VectorNormalize( tag->axis[2] );
	return true;
}

// rd-vanilla's RE_GetModelBounds (tr_mesh.cpp): refEnt->frame's bounds of
// an .md3. Nothing in the SP engine calls it; vanilla has no range check
// (it reads past the frame array), here an unknown handle or frame gives
// zero bounds.
bool VK_ModelFrameBounds( qhandle_t handle, int frame, float mins[3], float maxs[3] )
{
	if ( handle < VK_STATIC_MODEL_HANDLE_BASE )
	{
		return false;
	}
	const int index = handle - VK_STATIC_MODEL_HANDLE_BASE;
	if ( index <= 0 || (size_t)index >= s_staticModels.size() )
	{
		return false;
	}
	const VulkanStaticModel &model = s_staticModels[index];
	if ( frame < 0 || (size_t)frame >= model.frameBounds.size() )
	{
		return false;
	}
	for ( int k = 0; k < 3; k++ )
	{
		mins[k] = model.frameBounds[frame][k];
		maxs[k] = model.frameBounds[frame][3 + k];
	}
	return true;
}

bool VK_ModelBounds( qhandle_t handle, float mins[3], float maxs[3] )
{
	if ( handle < VK_STATIC_MODEL_HANDLE_BASE )
	{
		return false;
	}
	int index = handle - VK_STATIC_MODEL_HANDLE_BASE;
	if ( index <= 0 || (size_t)index >= s_staticModels.size() )
	{
		return false;
	}
	VectorCopy( s_staticModels[index].mins, mins );
	VectorCopy( s_staticModels[index].maxs, maxs );
	return true;
}

// One instance's skinned-vertex slot for this frame: the chunk's buffer and
// the slot's byte offset in it (for vkCmdBindVertexBuffers), and its mapped
// vertices (for VK_SkinGhoul2Model and deforms).
struct GhoulSkinSlot
{
	VkBuffer buffer;
	VkDeviceSize offset;
	WorldVertex *verts;
	char *ready;	// GhoulSkinChunk::slotReady
};

// Hands out the next free slot of this frame, adding a chunk when all of the
// model's chunks are taken. Host-visible/coherent and persistently mapped,
// not device-local like tr_world.cpp's static geometry: VK_SkinGhoul2Model
// rewrites a slot from the CPU on every draw. Slots start uninitialized;
// VK_AllocGhoul2SkinSlot and VK_SkinGhoul2Model write every field of the
// visible surfaces before a draw reads it.
static GhoulSkinSlot VK_AllocGhoul2SkinSlot( Ghoul2DrawLod &model )
{
	if ( model.skinFrameSerial != vk.frameSerial )
	{
		model.skinFrameSerial = vk.frameSerial;
		model.skinSlotsUsed = 0;
	}
	const uint32_t instance = model.skinSlotsUsed++;
	const uint32_t chunkIndex = instance / GHOUL2_SKIN_SLOTS_PER_CHUNK;
	const VkDeviceSize slotSize = model.skinSource.size() * sizeof( WorldVertex );
	if ( chunkIndex >= model.skinChunks.size() )
	{
		GhoulSkinChunk chunk;
		const VkDeviceSize chunkSize = slotSize * GHOUL2_SKIN_SLOTS_PER_CHUNK * VK_FRAMES_IN_FLIGHT;
		VK_CreateBuffer( chunkSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			&chunk.buffer, &chunk.memory );
		vkMapMemory( vk.device, chunk.memory, 0, chunkSize, 0, &chunk.mapped );
		chunk.slotReady.assign( GHOUL2_SKIN_SLOTS_PER_CHUNK * VK_FRAMES_IN_FLIGHT, 0 );
		model.skinChunks.push_back( chunk );
	}
	GhoulSkinChunk &chunk = model.skinChunks[chunkIndex];
	const VkDeviceSize slot = (VkDeviceSize)vk.currentFrame * GHOUL2_SKIN_SLOTS_PER_CHUNK + instance % GHOUL2_SKIN_SLOTS_PER_CHUNK;
	GhoulSkinSlot result;
	result.buffer = chunk.buffer;
	result.offset = slot * slotSize;
	result.verts = (WorldVertex *)( (byte *)chunk.mapped + result.offset );
	result.ready = &chunk.slotReady[slot];
	if ( !*result.ready )
	{
		// White: a slot left with zero colour multiplies its whole texture
		// to black (once the cause of black hoth2 tauntauns - README.md).
		*result.ready = 1;
		for ( size_t v = 0; v < model.skinSource.size(); v++ )
		{
			WorldVertex &out = result.verts[v];
			out.uv[0] = model.skinSource[v].uv[0];
			out.uv[1] = model.skinSource[v].uv[1];
			out.lightmapUV[0] = out.lightmapUV[1] = 0.0f;
			out.color[0] = out.color[1] = out.color[2] = out.color[3] = 1.0f;
		}
	}
	return result;
}

// Recomputes one model instance's vertex buffer for a given pose - linear
// blend skinning, weighted sum of (bone.matrix applied to bindPos) over
// each vertex's up-to-4 weighted bones, as rd-vanilla's RB_SurfaceGhoul
// (tr_ghoul2.cpp) does: the pose matrices are the bone cache's EvalRender
// output (G2Core_EvalRenderBones, one per skeleton bone), which already
// includes BasePoseMatInv.
// Writes the instance's own slot (VK_AllocGhoul2SkinSlot). Only the visible
// surfaces' vertices: nothing reads the others, and their bones aren't
// evaluated either. A character model carries many surfaces that are off
// (other heads and outfits, dismemberment caps).
static void VK_SkinGhoul2Vertices( const GhoulSkinVertex *source, size_t count, const std::vector<mdxaBone_t> &pose, WorldVertex *out )
{
	for ( size_t v = 0; v < count; v++ )
	{
		const GhoulSkinVertex &sv = source[v];
#if VK_SKIN_SSE
		// The same sum, but the weighted bone matrices are added first and
		// the position and normal go through the result once.
		__m128 row0 = _mm_setzero_ps(), row1 = _mm_setzero_ps(), row2 = _mm_setzero_ps();
		for ( int k = 0; k < sv.numWeights; k++ )
		{
			const int boneIndex = sv.boneIndex[k];
			if ( boneIndex < 0 || (size_t)boneIndex >= pose.size() )
			{
				continue;
			}
			const mdxaBone_t &m = pose[boneIndex];
			const __m128 w = _mm_set1_ps( sv.boneWeight[k] );
			row0 = _mm_add_ps( row0, _mm_mul_ps( w, _mm_loadu_ps( m.matrix[0] ) ) );
			row1 = _mm_add_ps( row1, _mm_mul_ps( w, _mm_loadu_ps( m.matrix[1] ) ) );
			row2 = _mm_add_ps( row2, _mm_mul_ps( w, _mm_loadu_ps( m.matrix[2] ) ) );
		}
		__m128 col0 = row0, col1 = row1, col2 = row2, col3 = _mm_setzero_ps();
		_MM_TRANSPOSE4_PS( col0, col1, col2, col3 );
		const __m128 rotatedPos = _mm_add_ps( _mm_add_ps( _mm_mul_ps( col0, _mm_set1_ps( sv.bindPos[0] ) ),
			_mm_mul_ps( col1, _mm_set1_ps( sv.bindPos[1] ) ) ), _mm_mul_ps( col2, _mm_set1_ps( sv.bindPos[2] ) ) );
		float pos[4], normal[4];
		_mm_storeu_ps( pos, _mm_add_ps( rotatedPos, col3 ) );
		_mm_storeu_ps( normal, _mm_add_ps( _mm_add_ps( _mm_mul_ps( col0, _mm_set1_ps( sv.bindNormal[0] ) ),
			_mm_mul_ps( col1, _mm_set1_ps( sv.bindNormal[1] ) ) ), _mm_mul_ps( col2, _mm_set1_ps( sv.bindNormal[2] ) ) ) );
#else
		float pos[3] = { 0.0f, 0.0f, 0.0f };
		float normal[3] = { 0.0f, 0.0f, 0.0f };

		for ( int k = 0; k < sv.numWeights; k++ )
		{
			int boneIndex = sv.boneIndex[k];
			if ( boneIndex < 0 || (size_t)boneIndex >= pose.size() )
			{
				continue;
			}
			const mdxaBone_t &m = pose[boneIndex];
			float w = sv.boneWeight[k];
			pos[0] += w * ( m.matrix[0][0] * sv.bindPos[0] + m.matrix[0][1] * sv.bindPos[1] + m.matrix[0][2] * sv.bindPos[2] + m.matrix[0][3] );
			pos[1] += w * ( m.matrix[1][0] * sv.bindPos[0] + m.matrix[1][1] * sv.bindPos[1] + m.matrix[1][2] * sv.bindPos[2] + m.matrix[1][3] );
			pos[2] += w * ( m.matrix[2][0] * sv.bindPos[0] + m.matrix[2][1] * sv.bindPos[1] + m.matrix[2][2] * sv.bindPos[2] + m.matrix[2][3] );
			// Rotation part only, weighted like the position - the
			// same normal skinning rd-vanilla's RB_SurfaceGhoul does.
			normal[0] += w * ( m.matrix[0][0] * sv.bindNormal[0] + m.matrix[0][1] * sv.bindNormal[1] + m.matrix[0][2] * sv.bindNormal[2] );
			normal[1] += w * ( m.matrix[1][0] * sv.bindNormal[0] + m.matrix[1][1] * sv.bindNormal[1] + m.matrix[1][2] * sv.bindNormal[2] );
			normal[2] += w * ( m.matrix[2][0] * sv.bindNormal[0] + m.matrix[2][1] * sv.bindNormal[1] + m.matrix[2][2] * sv.bindNormal[2] );
		}
#endif

		out[v].pos[0] = pos[0];
		out[v].pos[1] = pos[1];
		out[v].pos[2] = pos[2];
		out[v].normal[0] = normal[0];
		out[v].normal[1] = normal[1];
		out[v].normal[2] = normal[2];
	}
}

static void VK_SkinGhoul2Model( const Ghoul2DrawLod &model, const std::vector<mdxaBone_t> &pose,
	const std::vector<char> &visibleSurfaces, WorldVertex *out )
{
	for ( const GhoulSurfaceDraw &surface : model.surfaces )
	{
		if ( surface.surfIndex >= 0 && (size_t)surface.surfIndex < visibleSurfaces.size() && visibleSurfaces[surface.surfIndex] )
		{
			VK_SkinGhoul2Vertices( &model.skinSource[surface.firstVertex], surface.vertexCount, pose, out + surface.firstVertex );
		}
	}
}

// MD3 models loaded before a vid_restart, in handle order (index i holds
// what handle i + 1 was), for VK_ReplayModelRegistrations.
static std::vector<std::string> s_replayStaticModels;

// Stage-by-stage entity surfaces (VK_DrawPolyStages, below): this scene's
// refdef time, and each stage's resolved images - cleared here, since the
// images go away with a renderer restart.
static float s_polyTimeSeconds = 0.0f;
static std::unordered_map<const vkShaderStage_t *, std::vector<image_t *>> s_polyStageImages;

// What drawing effects needs to know about a shader, by its handle (cleared
// with the above): looked up once, not for every quad.
struct PolyShaderInfo
{
	float sort;		// VK_ShaderSort
	bool glow;		// has a `glow` stage
	bool timeless;	// looks the same at any shader time
	bool mergeable;	// surfaces may share a draw, see VK_DrawSortedPolys
};
static std::unordered_map<int, PolyShaderInfo> s_polyShaderInfo;

static void VK_ShutdownGoreStream( void );	// with the gore drawing, below

static void VK_DestroyModelBuffers( VulkanGhoul2Model &model )
{
	for ( Ghoul2DrawLod &drawLod : model.lods )
	{
		for ( GhoulSkinChunk &chunk : drawLod.skinChunks )
		{
			vkDestroyBuffer( vk.device, chunk.buffer, nullptr );
			vkFreeMemory( vk.device, chunk.memory, nullptr );
		}
		if ( drawLod.indexBuffer ) vkDestroyBuffer( vk.device, drawLod.indexBuffer, nullptr );
		if ( drawLod.indexBufferMemory ) vkFreeMemory( vk.device, drawLod.indexBufferMemory, nullptr );
	}
}

static void VK_DestroyModelBuffers( VulkanStaticModel &model )
{
	if ( model.vertexBuffer ) vkDestroyBuffer( vk.device, model.vertexBuffer, nullptr );
	if ( model.vertexBufferMemory ) vkFreeMemory( vk.device, model.vertexBufferMemory, nullptr );
	if ( model.indexBuffer ) vkDestroyBuffer( vk.device, model.indexBuffer, nullptr );
	if ( model.indexBufferMemory ) vkFreeMemory( vk.device, model.indexBufferMemory, nullptr );
}

// rd-vanilla frees what the new level doesn't use once it is loaded
// (RE_RegisterMedia_LevelLoadEnd). Without it every level's textures and
// models stayed until the game was left, and after 24 levels the
// descriptor pool was used up. Ghoul2 models load here when they are first
// drawn, so those drawn on the level before are kept as well: the new one
// has drawn nothing yet. Runs between two frames.
void VK_FreeUnusedMedia( void )
{
	vkDeviceWaitIdle( vk.device );
	const int level = RE_RegisterMedia_GetLevel();
	size_t modelsFreed = 0;
	auto freeModels = [&]( auto &models, int oldest ) {
		for ( size_t i = 1; i < models.size(); i++ )	// 0: "failed"
		{
			auto &model = models[i];
			if ( model.freed )
			{
				continue;
			}
			if ( model.lastLevel >= oldest )
			{
				for ( image_t *img : model.images )
				{
					VK_TouchImage( img );
				}
				continue;
			}
			VK_DestroyModelBuffers( model );
			model = {};
			model.freed = true;
			modelsFreed++;
		}
	};
	freeModels( s_ghoul2Models, level - 1 );
	freeModels( s_staticModels, level );
	VK_TouchWeatherImages();
	// Built again when next drawn.
	s_polyStageImages.clear();
	s_polyShaderInfo.clear();
	s_customShaderDraws.clear();

	const std::vector<image_t *> unused = VK_TakeUnusedImages();
	for ( image_t *img : unused )
	{
		for ( bool clamp : { false, true } )
		{
			auto it = s_modelStageDescriptorSets.find( { img, clamp } );
			if ( it != s_modelStageDescriptorSets.end() )
			{
				vkFreeDescriptorSets( vk.device, vk.ghoul2DescriptorPool, 1, &it->second );
				s_modelStageDescriptorSets.erase( it );
			}
		}
	}
	for ( image_t *img : unused )
	{
		VK_DestroyImage( img );
	}
	ri.Printf( PRINT_DEVELOPER, "rd-vulkan: level %d: freed %d image(s), %d model(s) it doesn't use\n",
		level, (int)unused.size(), (int)modelsFreed );
}

void VK_ShutdownGhoul2Models( bool restarting )
{
	s_polyStageImages.clear();
	s_polyShaderInfo.clear();
	s_replayStaticModels.clear();
	if ( restarting )
	{
		// The renderer module isn't actually unloaded by vid_restart (its
		// statics, including the Ghoul2 core and skins, survive), but the
		// game's MD3 handles index the table cleared below, so it is rebuilt
		// in its old order and every handle keeps its meaning. Ghoul2
		// handles are the core's (unaffected); the drawable copies below
		// reload on first draw.
		s_replayStaticModels.resize( s_staticModels.empty() ? 0 : s_staticModels.size() - 1 );
		for ( const auto &entry : s_staticModelsByName )
		{
			if ( entry.second > 0 && (size_t)entry.second < s_staticModels.size() && !s_staticModels[entry.second].freed )
			{
				s_replayStaticModels[entry.second - 1] = entry.first;
			}
		}
	}

	// Both hold descriptor sets from vk.ghoul2DescriptorPool, which goes
	// away with the renderer (vid_restart recreates it).
	s_modelStageDescriptorSets.clear();
	s_screenImage = nullptr;	// in vk.images, freed with them
	s_distortionImage = nullptr;
	s_dissolveImage = nullptr;	// a running dissolve stops drawing
	s_glowSceneImage = s_glowImage = s_glowBlurImage = s_gammaImage = nullptr;
	s_customShaderDraws.clear();
	for ( VulkanGhoul2Model &model : s_ghoul2Models )
	{
		VK_DestroyModelBuffers( model );
	}
	s_ghoul2Models.clear();
	s_ghoul2ModelsByKey.clear();
	VK_ShutdownGoreStream();
	// Static (.md3) models - see VulkanStaticModel's comment for why these
	// share vk.ghoul2DescriptorPool and this same shutdown/lifetime with
	// Ghoul2 models rather than getting their own.
	for ( VulkanStaticModel &model : s_staticModels )
	{
		VK_DestroyModelBuffers( model );
	}
	s_staticModels.clear();
	s_staticModelsByName.clear();
	s_sceneEntities.clear();
	// Descriptor sets built above come from vk.ghoul2DescriptorPool, not
	// individually tracked - reclaim them all at once, same reasoning as
	// tr_world.cpp's VK_ShutdownWorld and vk.worldDescriptorPool.
	if ( vk.ghoul2DescriptorPool ) vkResetDescriptorPool( vk.device, vk.ghoul2DescriptorPool, 0 );
}

static std::vector<vkDlight_t> s_sceneDlights;

// After each RE_RenderScene: the next scene starts with empty lists, as
// vanilla's r_firstSceneEntity/Poly/Dlight do.
void VK_DropSceneEntities( void )
{
	s_sceneEntities.clear();
}

void VK_ConsumeSceneLists( void )
{
	s_sceneEntities.clear();
	s_scenePolys.clear();
	s_sceneDlights.clear();
}

void RE_ClearScene( void )
{
	VK_ConsumeSceneLists();
	VK_ClearLAGoggles();	// rd-vanilla's tr.refdef.doLAGoggles = qfalse
}

// rd-vanilla's RE_AddLightToScene (tr_scene.cpp): at most MAX_DLIGHTS per
// scene, non-positive intensities ignored, intensity is the radius.
void RE_AddLightToScene( const vec3_t org, float intensity, float r, float g, float b )
{
	if ( s_sceneDlights.size() >= MAX_DLIGHTS || intensity <= 0.0f )
	{
		return;
	}
	vkDlight_t dl;
	VectorCopy( org, dl.origin );
	dl.radius = intensity;
	dl.color[0] = r;
	dl.color[1] = g;
	dl.color[2] = b;
	s_sceneDlights.push_back( dl );
}

const std::vector<vkDlight_t> &VK_GetSceneDlights( void )
{
	static const std::vector<vkDlight_t> none;
	return ( r_dynamiclight && r_dynamiclight->integer ) ? s_sceneDlights : none;
}

void RE_AddRefEntityToScene( const refEntity_t *re )
{
	if ( !re || s_sceneEntities.size() >= MAX_SCENE_ENTITIES )
	{
		return;
	}
	s_sceneEntities.push_back( *re );
}

void RE_AddPolyToScene( qhandle_t hShader, int numVerts, const polyVert_t *verts )
{
	// hShader == 0 means "no shader" (RE_RegisterShader's failure return,
	// same convention RE_StretchPic's image lookup uses) - never a valid
	// poly. numVerts < 3 can't form a triangle fan at all.
	if ( !hShader || numVerts < 3 || !verts || s_scenePolys.size() >= MAX_SCENE_POLYS )
	{
		return;
	}
	VulkanScenePoly poly;
	poly.hShader = hShader;
	poly.verts.assign( verts, verts + numVerts );
	s_scenePolys.push_back( std::move( poly ) );
}

// Binds the right vk.polyPipeline* variant for img's blend mode (only if
// it's not already bound - same "skip redundant binds" convention as
// RE_StretchPic/VK_DrawGhoul2Entities), binds img's descriptor set, and
// draws vertexCount non-indexed vertices starting at firstVertex within
// vk.polyVertexBuffer. Shared by the RE_AddPolyToScene fan-expansion loop
// and every quad/tube loop below - they only differ in how they fill
// PolyVertex data, not in how they get drawn. forcedPipeline overrides the
// img->blendMode lookup entirely when set (VK_NULL_HANDLE, the default,
// means "look it up normally") - RT_SABER_GLOW and RT_BEAM need this
// because rd-vanilla's real RB_SurfaceSaberGlow/RB_SurfaceBeam
// (tr_surface.cpp) both hardcode additive blending via GL_State
// unconditionally, ignoring whatever the entity's own shader/customShader
// would have specified.
//
// A handle whose shader has a script is drawn stage by stage instead
// (VK_DrawPolyStages): explosions (gfx/exp/explosion1: two additive,
// cross-fading oneshotanimMap stages) only exist as scripts, so they used
// to come out as the transparent placeholder RE_RegisterShaderNoMip gives
// script-only shaders, and effects whose shader shares a file's name drew
// just that file.

// The fog of the poly or entity being drawn (VK_SetPolyFog); none unless
// s_polyFogged.
static bool s_polyFogged = false;
static vkPolyFog_t s_polyFog;

// One effect's vertices, collected by VK_DrawPolyRange and drawn by
// VK_DrawSortedPolys in the order of rd-vanilla's R_SortDrawSurfs: fading
// entities (RF_ALPHA_FADE) last, then by the shader's sort, then shaders in
// the order they were registered, then entities in scene order with polys
// behind them. Without it an effect of several particles came out in the
// order they were added: force drain's dark puffs over its bright core.
struct SortedPoly
{
	image_t *img;
	uint32_t firstVertex, vertexCount;
	VkPipeline forcedPipeline;
	float shaderTime;
	bool fogged;
	vkPolyFog_t fog;
	bool alphaFade, mergeable;
	float sort;
	int shader, entity;
};
static std::vector<SortedPoly> s_sortedPolys;

// The entity (or poly) being added: the sort fields it shares.
static bool s_polyAlphaFade = false;
static const float *s_polyMvp = nullptr;	// the scene's, for VK_DebugDraw
static int s_polyShader = 0, s_polyEntity = REFENTITYNUM_WORLD;

static void VK_SetPolySort( qhandle_t shader, const refEntity_t *ent )
{
	s_polyShader = shader;
	s_polyAlphaFade = ent && ( ent->renderfx & RF_ALPHA_FADE );
	s_polyEntity = ent ? (int)( ent - s_sceneEntities.data() ) : REFENTITYNUM_WORLD;
}

static void VK_SetPolyFog( const refdef_t *fd, const float mins[3], const float maxs[3] )
{
	s_polyFogged = VK_GetPolyFog( fd, mins, maxs, s_polyFog );
}

// R_SpriteFogNum: the entity's origin and radius, whatever its type.
static void VK_SetSpriteFog( const refdef_t *fd, const refEntity_t &ent )
{
	VK_SetPolySort( ent.customShader, &ent );
	const float r = ent.radius;
	const float mins[3] = { ent.origin[0] - r, ent.origin[1] - r, ent.origin[2] - r };
	const float maxs[3] = { ent.origin[0] + r, ent.origin[1] + r, ent.origin[2] + r };
	VK_SetPolyFog( fd, mins, maxs );
}

// Fogs one stage of a runtime poly or sprite as rd-vanilla does, in two
// independent ways:
// - adjustColorsForFog (FinishShader): in any fog, a blended stage of a
//   shader whose first stage is blended too fades out with the fog texture's
//   density, so what's behind it (fogged already) shows instead.
// - fog toward the fog colour, only for shaders that sort no later than
//   see-through surfaces (decals: the blob shadow, scorch marks). In the
//   global fog that is GL fog, with black or white for some blend modes. In
//   a fog volume it is RB_FogPass, which needs an equal depth: a surface that
//   writes none, such as a decal, gets nothing from it.
static void VK_PolyFogStage( vkPolyPushConstants_t &push, uint32_t &flags, bool shaderBlended, bool fogPass, bool depthWrite,
	bool blend, VkBlendFactor src, VkBlendFactor dst, int fogOverride )
{
	if ( !s_polyFogged )
	{
		return;
	}
	if ( blend && shaderBlended )
	{
		if ( ( src == VK_BLEND_FACTOR_ONE && dst == VK_BLEND_FACTOR_ONE ) ||
			( src == VK_BLEND_FACTOR_ZERO && dst == VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR ) )
		{
			flags |= 8u;
		}
		else if ( src == VK_BLEND_FACTOR_SRC_ALPHA && dst == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA )
		{
			flags |= 16u;
		}
		else if ( src == VK_BLEND_FACTOR_ONE && dst == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA )
		{
			flags |= 8u | 16u;
		}
		push.fog[3] = s_polyFog.opaque;
	}
	if ( !fogPass )
	{
		return;
	}
	float distance = s_polyFog.distance, start = s_polyFog.start;
	if ( distance < 0.0f && shaderBlended && !depthWrite )
	{
		if ( !s_polyFog.goggles )
		{
			return;
		}
		// The goggles' fog is GL fog as well; world.frag's start is its depth.
		distance = start;
		start = 0.0f;
	}
	float color[3] = { s_polyFog.color[0], s_polyFog.color[1], s_polyFog.color[2] };
	if ( fogOverride != 0 || vk.glowPass )
	{
		color[0] = color[1] = color[2] = fogOverride == 2 ? 1.0f : 0.0f;
	}
	uint32_t packed = 0;
	for ( int i = 0; i < 3; i++ )
	{
		const float c = color[i] < 0.0f ? 0.0f : ( color[i] > 1.0f ? 1.0f : color[i] );
		packed |= (uint32_t)( c * 255.0f + 0.5f ) << ( i * 8 );
	}
	memcpy( &push.fog[0], &packed, sizeof( packed ) );
	push.fog[1] = distance;
	push.fog[2] = start;
}

static bool VK_DrawPolyStages( VkCommandBuffer cmd, const image_t *img, uint32_t firstVertex, uint32_t vertexCount, float shaderTime )
{
	const std::vector<vkShaderStage_t> *stages = VK_GetShaderStages( img->name.c_str() );
	if ( !stages )
	{
		return false;
	}
	// rd-vanilla: shader time is the refdef time minus the entity's
	// shaderTime (FX particles with setShaderTime start their animMaps and
	// waves at their own spawn time).
	const float timeSeconds = s_polyTimeSeconds - shaderTime;
	bool drewAny = false;
	const bool shaderBlended = !stages->empty() && ( *stages )[0].blend;
	const bool shaderDepthWrite = !stages->empty() && ( *stages )[0].depthWrite;
	const bool polygonOffset = VK_GetShaderPolygonOffset( img->name.c_str() );
	const bool fogPass = s_polyFogged && VK_ShaderHasFogPass( img->name.c_str() );
	VkDeviceSize offset = (VkDeviceSize)firstVertex * sizeof( PolyVertex );
	for ( const vkShaderStage_t &st : *stages )
	{
		if ( st.unsupported || st.ss.type != SURFSPRITE_TYPE_NONE || st.mapType == STAGEMAP_VIDEO ||
			st.mapType == STAGEMAP_LIGHTMAP || ( vk.glowPass && !st.glow ) )
		{
			continue;
		}
		image_t *stageImage = vk.whiteImage;
		if ( st.mapType == STAGEMAP_IMAGE )
		{
			auto cached = s_polyStageImages.find( &st );
			if ( cached == s_polyStageImages.end() )
			{
				std::vector<image_t *> frames;
				for ( const std::string &path : st.images )
				{
					if ( image_t *frame = VK_FindImage( path.c_str() ) )
					{
						frames.push_back( frame );
					}
				}
				cached = s_polyStageImages.emplace( &st, std::move( frames ) ).first;
			}
			const std::vector<image_t *> &frames = cached->second;
			if ( frames.empty() )
			{
				continue;
			}
			// rd-vanilla's R_BindAnimatedImage: frame = floor(time * freq),
			// held on the last frame for oneshotanimMap, wrapped otherwise.
			int frame = 0;
			if ( frames.size() > 1 && st.animFreq > 0.0f )
			{
				frame = (int)floorf( timeSeconds * st.animFreq );
				if ( frame < 0 )
				{
					frame = 0;
				}
				frame = st.oneShotAnim ? std::min( frame, (int)frames.size() - 1 ) : frame % (int)frames.size();
			}
			stageImage = frames[frame];
		}

		// Colour, as for 2D stages (VK_DrawQuadStages): identity is white,
		// vertex (and entity, which the entity paths write into the vertex
		// colour) takes the vertex colour, const/wave a constant.
		vkPolyPushConstants_t push;
		uint32_t flags = 0;
		push.color[0] = push.color[1] = push.color[2] = push.color[3] = 1.0f;
		push.fog[0] = push.fog[1] = push.fog[2] = push.fog[3] = 0.0f;
		VK_PolyFogStage( push, flags, shaderBlended, fogPass, shaderDepthWrite, st.blend, st.srcBlend, st.dstBlend,
			VK_EntityStageFogOverride( st, (int)( &st - stages->data() ) ) );
		switch ( st.rgbGen )
		{
		case STAGECOLOR_VERTEX:
		case STAGECOLOR_ENTITY:
			break;
		case STAGECOLOR_CONST:
			flags |= 1u;
			push.color[0] = st.rgbConst[0]; push.color[1] = st.rgbConst[1]; push.color[2] = st.rgbConst[2];
			break;
		case STAGECOLOR_WAVE:
			flags |= 1u;
			push.color[0] = push.color[1] = push.color[2] = VK_EvalStageRgbWave( st.rgbWave, timeSeconds );
			break;
		default:
			if ( !st.rgbLightingDiffuse )
			{
				flags |= 1u;
			}
			break;
		}
		if ( vk.overbrightBits && st.identityLight && st.rgbGen != STAGECOLOR_WAVE )
		{
			flags |= 32u;
		}
		switch ( st.alphaGen )
		{
		case STAGECOLOR_VERTEX:
		case STAGECOLOR_ENTITY:		// alphaGen entity: written into the vertex alpha
			break;
		case STAGECOLOR_CONST:
			flags |= 2u;
			push.color[3] = st.alphaConst;
			break;
		case STAGECOLOR_WAVE:
			flags |= 2u;
			push.color[3] = VK_EvalStageWave( st.alphaWave, timeSeconds );
			break;
		default:
			// alphaGen identity, given or not: rd-vanilla's ComputeColors
			// leaves rgbGen vertex's alpha alone (identityLight is 1) and
			// writes 1 for everything else, entity colour included.
			if ( st.rgbGen != STAGECOLOR_VERTEX )
			{
				flags |= 2u;
			}
			break;
		}
		for ( float &c : push.color )
		{
			c = c < 0.0f ? 0.0f : ( c > 1.0f ? 1.0f : c );
		}
		float m[6];
		VK_StageTexMatrix( st, timeSeconds, nullptr, m );
		push.tex0[0] = m[0]; push.tex0[1] = m[1]; push.tex0[2] = m[2]; push.tex0[3] = (float)flags;
		push.tex1[0] = m[3]; push.tex1[1] = m[4]; push.tex1[2] = m[5]; push.tex1[3] = 0.0f;

		VkPipeline pipeline = VK_GetPolyStagePipeline( st.blend, st.srcBlend, st.dstBlend, polygonOffset, st.depthFunc );
		if ( pipeline != vk.lastBoundPipeline )
		{
			vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
			vk.lastBoundPipeline = pipeline;
		}
		// The mvp (the first 64 bytes) stays as VK_DrawScenePolys pushed it.
		vkCmdPushConstants( cmd, vk.polyPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, offsetof( vkPolyPushConstants_t, color ),
			sizeof( push ) - offsetof( vkPolyPushConstants_t, color ), push.color );
		vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.polyPipelineLayout,
			0, 1, &stageImage->descriptorSet, 0, nullptr );
		vkCmdBindVertexBuffers( cmd, 0, 1, &vk.polyVertexBuffer, &offset );
		vkCmdDraw( cmd, vertexCount, 1, 0, 0 );
		drewAny = true;
	}
	if ( drewAny )
	{
		// Back to plain textured, vertex-coloured for the next draw.
		vkPolyPushConstants_t identity;
		const float unusedMvp[16] = {};
		VK_PolyPushIdentity( identity, unusedMvp );
		vkCmdPushConstants( cmd, vk.polyPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, offsetof( vkPolyPushConstants_t, color ),
			sizeof( identity ) - offsetof( vkPolyPushConstants_t, color ), identity.color );
	}
	return true;
}

static void VK_DrawPolyNow( VkCommandBuffer cmd, image_t *img, uint32_t firstVertex, uint32_t vertexCount,
	VkPipeline forcedPipeline, float shaderTime )
{
	// (The polys' mvp stays pushed for all of them: VK_DrawScenePolys.)
	VK_DebugBuffers( vk.polyVertexBuffer, (VkDeviceSize)firstVertex * sizeof( PolyVertex ), VK_NULL_HANDLE );
	VK_DebugDraw( DEBUG_VERTEX_POLY, s_polyMvp, 0, vertexCount );
	if ( !forcedPipeline && VK_DrawPolyStages( cmd, img, firstVertex, vertexCount, shaderTime ) )
	{
		return;
	}
	if ( vk.glowPass )
	{
		return;	// no script, so no `glow` stage
	}
	VkPipeline pipeline = forcedPipeline;
	if ( !pipeline )
	{
		pipeline = vk.polyPipeline;
		if ( img->blendMode == BLEND_ADDITIVE )
		{
			pipeline = vk.polyPipelineAdditive;
		}
		else if ( img->blendMode == BLEND_OPAQUE )
		{
			pipeline = vk.polyPipelineOpaque;
		}
	}
	if ( pipeline != vk.lastBoundPipeline )
	{
		vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
		vk.lastBoundPipeline = pipeline;
	}

	// Reusing img->descriptorSet (built once at upload time against
	// vk.uiDescriptorSetLayout/vk.uiSampler - VK_UploadImage, tr_image.cpp)
	// against vk.polyPipelineLayout works because that layout's one set
	// layout is vk.uiDescriptorSetLayout too - see vkGlobals_t::
	// polyPipelineLayout's comment (tr_local.h).
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.polyPipelineLayout,
		0, 1, &img->descriptorSet, 0, nullptr );

	VkDeviceSize offset = (VkDeviceSize)firstVertex * sizeof( PolyVertex );
	vkCmdBindVertexBuffers( cmd, 0, 1, &vk.polyVertexBuffer, &offset );
	// No script: vanilla's implicit shader, one stage blended by alpha. A
	// forced pipeline is RT_BEAM's, which vanilla draws without fog.
	const bool fogged = s_polyFogged && !forcedPipeline;
	const bool halved = vk.overbrightBits && !forcedPipeline;	// its rgbGen vertex
	const size_t pushOffset = offsetof( vkPolyPushConstants_t, color );
	const float unusedMvp[16] = {};
	vkPolyPushConstants_t push;
	VK_PolyPushIdentity( push, unusedMvp );
	if ( fogged || halved )
	{
		vkPolyPushConstants_t fogPush = push;
		uint32_t flags = halved ? 32u : 0u;
		const bool blend = img->blendMode != BLEND_OPAQUE, additive = img->blendMode == BLEND_ADDITIVE;
		if ( fogged )
		{
			VK_PolyFogStage( fogPush, flags, blend, !blend, !blend, blend,
				additive ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA,
				additive ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, 0 );
		}
		fogPush.tex0[3] = (float)flags;
		vkCmdPushConstants( cmd, vk.polyPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, pushOffset, sizeof( push ) - pushOffset, fogPush.color );
	}
	vkCmdDraw( cmd, vertexCount, 1, 0, 0 );
	if ( fogged || halved )
	{
		vkCmdPushConstants( cmd, vk.polyPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, pushOffset, sizeof( push ) - pushOffset, push.color );
	}
}

static const PolyShaderInfo &VK_GetPolyShaderInfo( int shader )
{
	auto it = s_polyShaderInfo.find( shader );
	if ( it != s_polyShaderInfo.end() )
	{
		return it->second;
	}
	const image_t *img = VK_GetImageByHandle( shader );
	PolyShaderInfo info;
	info.sort = VK_ShaderSort( img->name.c_str(), img->blendMode );
	info.glow = false;
	info.timeless = true;
	bool additive = true;
	const std::vector<vkShaderStage_t> *stages = VK_GetShaderStages( img->name.c_str() );
	if ( stages )
	{
		for ( const vkShaderStage_t &st : *stages )
		{
			info.glow = info.glow || st.glow;
			additive = additive && st.blend && st.srcBlend == VK_BLEND_FACTOR_ONE && st.dstBlend == VK_BLEND_FACTOR_ONE;
			if ( st.images.size() > 1 || st.rgbGen == STAGECOLOR_WAVE || st.alphaGen == STAGECOLOR_WAVE || !st.texMods.empty() )
			{
				info.timeless = false;
			}
		}
	}
	info.mergeable = !stages || stages->size() <= 1 || additive;
	return s_polyShaderInfo.emplace( shader, info ).first->second;
}

// This scene's effect vertices as they are emitted, at the same positions as
// their space in vk.polyVertexBuffer; VK_DrawSortedPolys copies them there in
// drawing order.
static std::vector<PolyVertex> s_polyScratch;

static void VK_DrawPolyRange( image_t *img, uint32_t firstVertex, uint32_t vertexCount,
	VkPipeline forcedPipeline = VK_NULL_HANDLE, float shaderTime = 0.0f )
{
	const PolyShaderInfo &info = VK_GetPolyShaderInfo( s_polyShader );
	if ( vk.glowPass && ( forcedPipeline || !info.glow ) )
	{
		return;	// the glow pass draws `glow` stages only
	}
	SortedPoly p;
	p.img = img;
	p.firstVertex = firstVertex;
	p.vertexCount = vertexCount;
	p.forcedPipeline = forcedPipeline;
	p.shaderTime = info.timeless ? 0.0f : shaderTime;
	p.fogged = s_polyFogged;
	p.fog = s_polyFog;
	p.alphaFade = s_polyAlphaFade;
	p.mergeable = info.mergeable;
	p.shader = s_polyShader;
	p.entity = s_polyEntity;
	p.sort = info.sort;
	s_sortedPolys.push_back( p );
}

// Whether b, drawn right after a, can be part of a's draw.
static bool VK_CanMergePolys( const SortedPoly &a, const SortedPoly &b )
{
	return a.mergeable && a.shader == b.shader && a.img == b.img && a.forcedPipeline == b.forcedPipeline &&
		a.shaderTime == b.shaderTime && a.fogged == b.fogged &&
		( !a.fogged || ( a.fog.color[0] == b.fog.color[0] && a.fog.color[1] == b.fog.color[1] && a.fog.color[2] == b.fog.color[2] &&
			a.fog.opaque == b.fog.opaque && a.fog.distance == b.fog.distance && a.fog.start == b.fog.start &&
			a.fog.goggles == b.fog.goggles ) );
}

// Sorts the collected effects, writes their vertices to the vertex buffer
// from firstVertex on, and draws neighbours of the same state together: a
// lightning bolt is hundreds of quads of one shader. The picture is the same
// as with a draw each, since a draw blends its triangles in order. With
// several stages that would swap one surface's later stage with the next
// one's first, so only purely additive shaders do it then (a sum doesn't
// depend on the order).
static void VK_DrawSortedPolys( VkCommandBuffer cmd, uint32_t firstVertex, const float *mvp, const refdef_t *fd )
{
	std::stable_sort( s_sortedPolys.begin(), s_sortedPolys.end(), []( const SortedPoly &a, const SortedPoly &b )
	{
		if ( a.alphaFade != b.alphaFade )
		{
			return b.alphaFade;
		}
		if ( a.sort != b.sort )
		{
			return a.sort < b.sort;
		}
		if ( a.shader != b.shader )
		{
			return a.shader < b.shader;
		}
		return a.entity < b.entity;
	} );
	PolyVertex *out = (PolyVertex *)vk.polyVertexBufferMapped;
	bool fadingModelsDrawn = false;
	for ( size_t i = 0; i < s_sortedPolys.size(); )
	{
		const SortedPoly &p = s_sortedPolys[i];
		if ( p.alphaFade && !fadingModelsDrawn )
		{
			fadingModelsDrawn = true;
			VK_DrawLateModelDraws( LATE_FADING, mvp, fd );
			vkPolyPushConstants_t polyPush;	// the models have their own layout
			VK_PolyPushIdentity( polyPush, mvp );
			vkCmdPushConstants( cmd, vk.polyPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof( polyPush ), &polyPush );
		}
		const uint32_t first = firstVertex;
		do
		{
			const SortedPoly &q = s_sortedPolys[i];
			memcpy( out + firstVertex, &s_polyScratch[q.firstVertex], q.vertexCount * sizeof( PolyVertex ) );
			firstVertex += q.vertexCount;
			i++;
		} while ( i < s_sortedPolys.size() && p.alphaFade == s_sortedPolys[i].alphaFade && VK_CanMergePolys( p, s_sortedPolys[i] ) );
		s_polyFogged = p.fogged;
		s_polyFog = p.fog;
		VK_DrawPolyNow( cmd, p.img, first, firstVertex - first, p.forcedPipeline, p.shaderTime );
	}
	s_sortedPolys.clear();
	s_polyFogged = false;
}

// Writes one screen-facing/oriented quad (RT_SPRITE, RT_ORIENTED_QUAD) into
// s_polyScratch at *cursor as 6 non-indexed vertices, advancing
// *cursor by 6. Corner positions and winding match rd-vanilla's real
// RB_AddQuadStampExt (tr_surface.cpp) exactly: corners at
// origin +-left +-up with triangles (0,1,3) and (3,1,2) - re-expressed here
// as a plain 6-vertex sequence in that same order since this renderer's
// poly path has no index buffer (see poly.vert's comment). color is the
// entity's shaderRGBA, constant across all 4 corners, same as rd-vanilla.
static void VK_EmitQuadStamp( const float origin[3], const float left[3], const float up[3],
	const byte color[4], uint32_t *cursor )
{
	float corners[4][3];
	for ( int i = 0; i < 3; i++ )
	{
		corners[0][i] = origin[i] + left[i] + up[i];
		corners[1][i] = origin[i] - left[i] + up[i];
		corners[2][i] = origin[i] - left[i] - up[i];
		corners[3][i] = origin[i] + left[i] - up[i];
	}
	static const float cornerUv[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
	static const int winding[6] = { 0, 1, 3, 3, 1, 2 };

	PolyVertex *out = &s_polyScratch[*cursor];
	for ( int i = 0; i < 6; i++ )
	{
		int c = winding[i];
		out[i].pos[0] = corners[c][0];
		out[i].pos[1] = corners[c][1];
		out[i].pos[2] = corners[c][2];
		out[i].uv[0] = cornerUv[c][0];
		out[i].uv[1] = cornerUv[c][1];
		out[i].color[0] = color[0] / 255.0f;
		out[i].color[1] = color[1] / 255.0f;
		out[i].color[2] = color[2] / 255.0f;
		out[i].color[3] = color[3] / 255.0f;
	}
	*cursor += 6;
}

// RT_ELECTRICITY support (lightning bolts) - see VK_DrawScenePolys' own
// RT_ELECTRICITY loop for the top-level entry point and README.md's "Lightning
// (electricity) ref entities" section for the full algorithm explanation.
// Split into three functions mirroring rd-vanilla's real
// DoLine2/ApplyShape/DoBoltSeg (tr_surface.cpp) one-for-one, rather than
// flattened, because the real functions are genuinely mutually recursive
// (ApplyShape calls itself; DoBoltSeg calls ApplyShape and, when forking,
// itself) - flattening would obscure the real algorithm's shape rather
// than simplify it.

// Emits one DoLine2-equivalent quad (2 triangles: (0,1,2),(2,1,3), the same
// winding DoLine/RT_LINE above use) with two independent widths (sradius at
// start, eradius at end, since a bolt segment tapers) and two independent
// texture-coordinate V values - real DoLine2's exact vertex/uv layout,
// copied rather than reusing VK_EmitQuadStamp (which assumes one shared
// width and a fixed 0/1 UV square, neither true here). Draws immediately
// with its own VK_DrawPolyRange call, same one-draw-call-per-emitted-quad
// style already established for RT_SABER_GLOW above, rather than batching -
// simplest given how deeply nested and data-dependent this call site is.
static void VK_EmitElectricityQuad( VkCommandBuffer cmd, image_t *img,
	const float start[3], const float end[3], const float right[3],
	float startWidth, float endWidth, float tcStart, float tcEnd,
	const byte color[4], uint32_t *cursor )
{
	if ( *cursor + 6 > POLY_VERTEX_BUFFER_CAPACITY )
	{
		// out of per-frame scratch space - drop this and every later quad
		// rather than corrupt the buffer, same convention as everywhere else.
		return;
	}

	float p0[3], p1[3], p2[3], p3[3];
	VectorMA( start, startWidth, right, p0 );
	VectorMA( start, -startWidth, right, p1 );
	VectorMA( end, endWidth, right, p2 );
	VectorMA( end, -endWidth, right, p3 );

	const float *corners[6] = { p0, p1, p2, p2, p1, p3 };
	const float cornerUv[6][2] = {
		{ 0, tcStart }, { 1, tcStart }, { 0, tcEnd },
		{ 0, tcEnd }, { 1, tcStart }, { 1, tcEnd },
	};

	PolyVertex *out = &s_polyScratch[*cursor];
	for ( int i = 0; i < 6; i++ )
	{
		out[i].pos[0] = corners[i][0];
		out[i].pos[1] = corners[i][1];
		out[i].pos[2] = corners[i][2];
		out[i].uv[0] = cornerUv[i][0];
		out[i].uv[1] = cornerUv[i][1];
		out[i].color[0] = color[0] / 255.0f;
		out[i].color[1] = color[1] / 255.0f;
		out[i].color[2] = color[2] / 255.0f;
		out[i].color[3] = color[3] / 255.0f;
	}

	VK_DrawPolyRange( img, *cursor, 6 );
	*cursor += 6;
}

// Real ApplyShape (tr_surface.cpp): recursively splits [start,end] into a
// jittered ternary "fractal" tree - each level picks two random points
// (CreateShape's sh1/sh2, real Q_flrand values, the global RNG, not
// e->frame-seeded like DoBoltSeg's jitter below) biased off the ideal
// straight line and off to either side (rt/up, MakeNormalVectors of the
// segment's own direction), then recurses into 3 child segments one level
// shallower, terminating (drawing one quad via VK_EmitElectricityQuad,
// rd-vanilla's real DoLine2) at count == 0. sradius/eradius are the bolt's
// width at each end, interpolated 2/3-1/3 into rads1/rads2 for the child
// segments exactly as the real code does. startPerc/endPerc are texture-V
// coordinates tracking how far along the *original*, pre-split segment
// this leaf quad falls, so the texture doesn't restart at every split.
static void VK_ApplyElectricityShape( VkCommandBuffer cmd, image_t *img,
	const float start[3], const float end[3], const float right[3],
	float sradius, float eradius, int count, float startPerc, float endPerc,
	const byte color[4], uint32_t *cursor )
{
	if ( count < 1 )
	{
		VK_EmitElectricityQuad( cmd, img, start, end, right, sradius, eradius, startPerc, endPerc, color, cursor );
		return;
	}

	// CreateShape, inlined (real tr_surface.cpp keeps sh1/sh2 as module-
	// static scratch reused across calls; here they're plain locals -
	// every use happens before any recursive call could overwrite them, so
	// this is behaviorally identical without needing shared mutable state).
	float sh1[3], sh2[3];
	sh1[0] = 0.66f;
	sh1[1] = 0.08f + Q_flrand( -1.0f, 1.0f ) * 0.02f;
	sh1[2] = 0.08f + Q_flrand( -1.0f, 1.0f ) * 0.02f;
	sh2[0] = 0.33f;
	sh2[1] = -sh1[1] + Q_flrand( -1.0f, 1.0f ) * 0.02f;
	sh2[2] = -sh1[2] + Q_flrand( -1.0f, 1.0f ) * 0.02f;

	float fwd[3];
	VectorSubtract( end, start, fwd );
	float dis = VectorNormalize( fwd ) * 0.7f;
	float rt[3], up[3];
	MakeNormalVectors( fwd, rt, up );

	float perc = sh1[0];
	float point1[3];
	VectorScale( start, perc, point1 );
	VectorMA( point1, 1.0f - perc, end, point1 );
	VectorMA( point1, dis * sh1[1], rt, point1 );
	VectorMA( point1, dis * sh1[2], up, point1 );

	float rads1 = sradius * 0.666f + eradius * 0.333f;
	float rads2 = sradius * 0.333f + eradius * 0.666f;

	VK_ApplyElectricityShape( cmd, img, start, point1, right, sradius, rads1, count - 1,
		startPerc, startPerc * 0.666f + endPerc * 0.333f, color, cursor );

	perc = sh2[0];
	float point2[3];
	VectorScale( start, perc, point2 );
	VectorMA( point2, 1.0f - perc, end, point2 );
	VectorMA( point2, dis * sh2[1], rt, point2 );
	VectorMA( point2, dis * sh2[2], up, point2 );

	VK_ApplyElectricityShape( cmd, img, point2, point1, right, rads1, rads2, count - 1,
		startPerc * 0.333f + endPerc * 0.666f, startPerc * 0.666f + endPerc * 0.333f, color, cursor );
	VK_ApplyElectricityShape( cmd, img, point2, end, right, rads2, eradius, count - 1,
		startPerc * 0.333f + endPerc * 0.666f, endPerc, color, cursor );
}

// Real DoBoltSeg (tr_surface.cpp): walks from start to end in fixed 16-unit
// steps, each step jittering "off" (a running, ever-accumulating offset -
// not reset per step) by a random amount seeded from rngSeed (the entity's
// own e->frame, threaded through by pointer exactly like the real code
// threads &e->frame - the one part of this whole algorithm that's
// per-entity-deterministic rather than using the engine's global RNG), then
// calls VK_ApplyElectricityShape once per step for the segment from the
// previous step's point to this one. chaosScale is e->angles[0] (RF_FORKED/
// RF_TAPERED bolts overload angles[0] as a jitter multiplier - see
// refEntity_t, rd-common/tr_types.h); topLevelEnd is the *entity's* real
// endpoint (constant across the whole recursive call tree for one entity,
// unlike the `end` parameter which is only this particular segment's local
// end) - forking needs it because a fork's random destination is always
// biased toward the bolt's true target, not toward whatever sub-segment
// happened to spawn the fork.
static void VK_DoElectricityBoltSeg( VkCommandBuffer cmd, image_t *img,
	const float start[3], const float end[3], const float right[3], float radius,
	const float topLevelEnd[3], int renderfx, float chaosScale,
	int *rngSeed, int *forkBudget, int lodCount, int recursionDepth,
	const byte color[4], uint32_t *cursor )
{
	float fwd[3];
	VectorSubtract( end, start, fwd );
	float dis = VectorNormalize( fwd );
	if ( dis > 2000.0f )
	{
		// "freaky long" - real code's own comment, same clamp.
		dis = 2000.0f;
	}
	float rt[3], up[3];
	MakeNormalVectors( fwd, rt, up );

	float old[3];
	VectorCopy( start, old );
	float oldRadius = radius, newRadius = radius;
	float off[3] = { 10.0f, 10.0f, 10.0f };
	float oldPerc = 0.0f;

	// Defensive addition, not part of the real algorithm: real DoBoltSeg's
	// forking is already self-limiting (forkBudget only ever decreases, 3
	// per top-level RT_ELECTRICITY entity - see the real f_count), so this
	// cap on *recursion depth* specifically only matters if forkBudget were
	// ever raised without also raising this, and guards against a future
	// edit doing that by accident rather than a real observed problem.
	const int kMaxForkDepth = 8;

	for ( float i = 16.0f; i <= dis; i += 16.0f )
	{
		float perc = ( i + 16.0f > dis ) ? 1.0f : ( i / dis );

		float temp[3];
		VectorScale( fwd, Q_crandom( rngSeed ) * 3.0f, temp );
		VectorMA( temp, Q_crandom( rngSeed ) * 7.0f * chaosScale, rt, temp );
		VectorMA( temp, Q_crandom( rngSeed ) * 7.0f * chaosScale, up, temp );
		VectorAdd( off, temp, off );

		float cur[3];
		VectorAdd( start, off, cur );
		VectorScale( cur, 1.0f - perc, cur );
		VectorMA( cur, perc, end, cur );

		if ( renderfx & RF_TAPERED )
		{
			oldRadius = radius * ( 1.0f - oldPerc * oldPerc );
			newRadius = radius * ( 1.0f - perc * perc );
		}

		VK_ApplyElectricityShape( cmd, img, cur, old, right, newRadius, oldRadius,
			lodCount, 0.0f, 1.0f, color, cursor );

		if ( ( renderfx & RF_FORKED ) && *forkBudget > 0 && recursionDepth < kMaxForkDepth &&
			Q_random( rngSeed ) > 0.93f && ( 1.0f - perc ) > 0.8f )
		{
			( *forkBudget )--;

			float newDest[3];
			VectorAdd( cur, topLevelEnd, newDest );
			VectorScale( newDest, 0.5f, newDest );
			for ( int t = 0; t < 3; t++ )
			{
				newDest[t] += Q_crandom( rngSeed ) * 80.0f;
			}

			VK_DoElectricityBoltSeg( cmd, img, cur, newDest, right, newRadius,
				topLevelEnd, renderfx, chaosScale, rngSeed, forkBudget, lodCount,
				recursionDepth + 1, color, cursor );
		}

		VectorCopy( cur, old );
		oldPerc = perc;
	}
}

void VK_DrawScenePolys( const float *mvp, const refdef_t *fd )
{
	if ( ( s_scenePolys.empty() && s_sceneEntities.empty() ) || !vk.frameActive )
	{
		return;
	}

	VkCommandBuffer cmd = vk.activeCommandBuffer;
	s_polyTimeSeconds = (float)fd->time * 0.001f;

	// mvp is the same for every poly/sprite this scene (world-space
	// geometry, no per-entity model matrix like Ghoul2's) - push once
	// rather than per draw. Push constants aren't tied to whichever
	// pipeline is bound at push time, only to the layout used by the
	// eventual draw call, and every variant below shares
	// vk.polyPipelineLayout.
	{
		vkPolyPushConstants_t polyPush;
		VK_PolyPushIdentity( polyPush, mvp );
		vkCmdPushConstants( cmd, vk.polyPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof( polyPush ), &polyPush );
		s_polyMvp = mvp;
	}

	// The write position in this frame's vk.polyVertexBuffer, shared by
	// every loop below and kept across the frame's scenes: the buffer is
	// written while commands are recorded and read only when the frame is
	// submitted, so a later scene (a menu model over the game view) must not
	// start again at 0 and overwrite what an earlier draw still needs.
	static uint32_t s_polyCursor = 0;
	static uint64_t s_polyCursorFrame = 0;
	if ( s_polyCursorFrame != vk.frameSerial )
	{
		s_polyCursorFrame = vk.frameSerial;
		s_polyCursor = 0;
	}
	uint32_t &cursor = s_polyCursor;
	const uint32_t sceneFirstVertex = cursor;
	s_polyScratch.resize( POLY_VERTEX_BUFFER_CAPACITY );	// allocates once

	for ( const VulkanScenePoly &poly : s_scenePolys )
	{
		// Triangle fan (vertex 0 is the pivot) -> triangle list: (0, i+1, i+2)
		// for i in [0, numVerts-2), same convention as rd-vanilla's real
		// RB_SurfacePolychain (tr_surface.cpp) - see poly.vert's comment for
		// why this renderer expands on the CPU instead of using fan topology.
		int numTris = (int)poly.verts.size() - 2;
		int numOutVerts = numTris * 3;
		if ( numOutVerts <= 0 )
		{
			continue;
		}
		if ( cursor + (uint32_t)numOutVerts > POLY_VERTEX_BUFFER_CAPACITY )
		{
			// out of per-frame scratch space - drop the rest rather than corrupt the buffer
			break;
		}

		image_t *img = VK_GetImageByHandle( poly.hShader );
		if ( !img )
		{
			continue;
		}

		PolyVertex *out = &s_polyScratch[cursor];
		int outIdx = 0;
		for ( int i = 0; i < numTris; i++ )
		{
			const polyVert_t *fanVerts[3] = { &poly.verts[0], &poly.verts[i + 1], &poly.verts[i + 2] };
			for ( int v = 0; v < 3; v++ )
			{
				const polyVert_t &src = *fanVerts[v];
				PolyVertex &dst = out[outIdx++];
				dst.pos[0] = src.xyz[0];
				dst.pos[1] = src.xyz[1];
				dst.pos[2] = src.xyz[2];
				dst.uv[0] = src.st[0];
				dst.uv[1] = src.st[1];
				// modulate is byte 0-255 (polyVert_t, rd-common/tr_types.h) -
				// see PolyVertex's comment (tr_local.h) for why this is the
				// one place that conversion happens.
				dst.color[0] = src.modulate[0] / 255.0f;
				dst.color[1] = src.modulate[1] / 255.0f;
				dst.color[2] = src.modulate[2] / 255.0f;
				dst.color[3] = src.modulate[3] / 255.0f;
			}
		}

		vec3_t mins, maxs;
		ClearBounds( mins, maxs );
		for ( const polyVert_t &vert : poly.verts )
		{
			AddPointToBounds( vert.xyz, mins, maxs );
		}
		VK_SetPolySort( poly.hShader, nullptr );
		VK_SetPolyFog( fd, mins, maxs );
		VK_DrawPolyRange( img, cursor, (uint32_t)numOutVerts );
		cursor += (uint32_t)numOutVerts;
	}

	// RT_SPRITE (camera-facing billboard) and RT_ORIENTED_QUAD (quad facing
	// a fixed direction, ent.axis[0]) - both a single quad_stamp using the
	// entity's own hShader (here: customShader, see R_AddEntitySurfaces'
	// real dispatch in tr_main.cpp for why it's that field and not hModel),
	// radius, rotation, and shaderRGBA. Every other refEntityType_t is still
	// ignored (see s_sceneEntities' comment).
	//
	// One-time-ish diagnostic (mirrors VK_DrawGhoul2Entities' own
	// s_debugEntityLogsRemaining): confirms sprite/quad entities are
	// actually reaching this function, independent of whether the result is
	// visually obvious in any one screenshot.
	static int s_debugSpriteLogsRemaining = 3;
	int drawnSpriteCount = 0, skippedThirdPersonCount = 0;

	for ( const refEntity_t &ent : s_sceneEntities )
	{
		if ( ent.reType != RT_SPRITE && ent.reType != RT_ORIENTED_QUAD )
		{
			continue;
		}
		// Real R_AddEntitySurfaces (tr_main.cpp) skips these entities
		// entirely when the current view is third-person-only and not a
		// portal/mirror ("self blood sprites, talk balloons, etc should not
		// be drawn in the primary view"). This renderer has no portal/
		// mirror support (see README.md), so its one and only rendered view
		// is always that primary, non-portal view - the condition is
		// unconditionally true here, not situationally skipped.
		if ( ent.renderfx & RF_THIRD_PERSON )
		{
			skippedThirdPersonCount++;
			continue;
		}
		if ( cursor + 6 > POLY_VERTEX_BUFFER_CAPACITY )
		{
			break;
		}

		image_t *img = VK_GetImageByHandle( ent.customShader );
		if ( !img )
		{
			continue;
		}
		VK_SetSpriteFog( fd, ent );

		float left[3], up[3];
		float radius = ent.radius;
		if ( ent.reType == RT_SPRITE )
		{
			// Camera-facing: left/up come from the view's own axes (axis[1]/
			// axis[2] - see VK_BuildViewMatrix's comment in tr_world.cpp for
			// why fd->viewaxis uses that same [forward, left, up] layout),
			// exactly like rd-vanilla's real RB_SurfaceSprite
			// (tr_surface.cpp) uses backEnd.viewParms.ori.axis[1]/[2].
			if ( ent.rotation == 0.0f )
			{
				VectorScale( fd->viewaxis[1], radius, left );
				VectorScale( fd->viewaxis[2], radius, up );
			}
			else
			{
				float ang = (float)M_PI * ent.rotation / 180.0f;
				float s = sinf( ang ), c = cosf( ang );
				VectorScale( fd->viewaxis[1], c * radius, left );
				VectorMA( left, -s * radius, fd->viewaxis[2], left );
				VectorScale( fd->viewaxis[2], c * radius, up );
				VectorMA( up, s * radius, fd->viewaxis[1], up );
			}
		}
		else // RT_ORIENTED_QUAD
		{
			// Fixed orientation: left/up are perpendiculars of the entity's
			// own axis[0] (its facing direction), not the camera's - exactly
			// rd-vanilla's real RB_SurfaceOrientedQuad (tr_surface.cpp),
			// MakeNormalVectors and all (shared/qcommon/q_math.c - the same
			// real function, not reimplemented here).
			MakeNormalVectors( ent.axis[0], left, up );
			if ( ent.rotation == 0.0f )
			{
				VectorScale( left, radius, left );
				VectorScale( up, radius, up );
			}
			else
			{
				float ang = (float)M_PI * ent.rotation / 180.0f;
				float s = sinf( ang ), c = cosf( ang );
				float tempLeft[3], tempUp[3];
				VectorScale( left, c * radius, tempLeft );
				VectorMA( tempLeft, -s * radius, up, tempLeft );
				VectorScale( up, c * radius, tempUp );
				VectorMA( tempUp, s * radius, left, up );
				VectorCopy( tempLeft, left );
			}
		}

		uint32_t firstVertex = cursor;
		VK_EmitQuadStamp( ent.origin, left, up, ent.shaderRGBA, &cursor );
		VK_DrawPolyRange( img, firstVertex, 6, VK_NULL_HANDLE, ent.shaderTime );
		drawnSpriteCount++;
	}

	if ( s_debugSpriteLogsRemaining > 0 && ( drawnSpriteCount > 0 || skippedThirdPersonCount > 0 ) )
	{
		s_debugSpriteLogsRemaining--;
		ri.Printf( PRINT_DEVELOPER, "rd-vulkan: sprite/oriented-quad entities: %d drawn, %d skipped (third person)\n",
			drawnSpriteCount, skippedThirdPersonCount );
	}

	// RT_SABER_GLOW - every lightsaber blade's soft glow (the blade core
	// itself is the RT_LINE entity drawn below; this is only the halo
	// around it). rd-vanilla's real
	// RB_SurfaceSaberGlow (tr_surface.cpp) is a short loop of DoSprite calls
	// (itself just RB_AddQuadStamp with rotation 0, i.e. exactly
	// VK_EmitQuadStamp with left/up from the *camera's* axes, same as
	// RT_SPRITE above) marching outward along the blade's own axis[0] from
	// the tip (ent.saberLength, the same union member as ent.rotation -
	// see refEntity_t, rd-common/tr_types.h) back to the hilt, growing the
	// sprite radius slightly each step, plus one final bigger "hilt glow"
	// sprite at the entity's origin. Drawn with the entity's customShader
	// (gfx/effects/sabers/<colour>_glow: an additive glow texture), like
	// every reType in R_AddEntitySurfaces' generated-surface bucket
	// (tr_main.cpp). This used to draw plain white additive quads, which
	// went unnoticed while the player's blade wasn't drawn at all and
	// showed as a solid white bar once it was.
	static int s_debugSaberGlowLogsRemaining = 3;
	int drawnSaberGlowCount = 0;
	for ( const refEntity_t &ent : s_sceneEntities )
	{
		if ( ent.reType != RT_SABER_GLOW )
		{
			continue;
		}
		if ( ent.renderfx & RF_THIRD_PERSON )
		{
			continue;
		}
		image_t *glowImage = VK_GetImageByHandle( ent.customShader );
		if ( !glowImage )
		{
			continue;
		}
		VK_SetSpriteFog( fd, ent );

		float radius = ent.radius;
		float i = ent.saberLength;
		// Real code's step (radius * 0.65f) only shrinks as far as radius
		// grows, never reaching zero or flipping sign for any sane
		// saberLength/radius - but nothing here stops a corrupt or
		// pathological entity (radius <= 0) from making the step size
		// non-positive, which would spin i > 0 forever. This cap is a
		// defensive addition, not part of the real algorithm: real
		// saberLength/radius values need nowhere near this many segments
		// (typically a few dozen), so it never triggers in practice.
		const int kMaxSaberGlowSegments = 256;
		for ( int seg = 0; seg < kMaxSaberGlowSegments && i > 0.0f; seg++ )
		{
			if ( cursor + 6 > POLY_VERTEX_BUFFER_CAPACITY )
			{
				break;
			}
			float segOrigin[3];
			VectorMA( ent.origin, i, ent.axis[0], segOrigin );
			float left[3], up[3];
			VectorScale( fd->viewaxis[1], radius, left );
			VectorScale( fd->viewaxis[2], radius, up );
			uint32_t firstVertex = cursor;
			VK_EmitQuadStamp( segOrigin, left, up, ent.shaderRGBA, &cursor );
			VK_DrawPolyRange( glowImage, firstVertex, 6, VK_NULL_HANDLE, ent.shaderTime );
			i -= radius * 0.65f;
			radius += 0.017f;
		}

		if ( cursor + 6 <= POLY_VERTEX_BUFFER_CAPACITY )
		{
			// Big hilt sprite - real code re-rolls a small random size each
			// frame (Q_flrand(0,1)*0.25), a deliberate subtle pulse per its
			// own comment, not something to make deterministic.
			float hiltRadius = 5.5f + Q_flrand( 0.0f, 1.0f ) * 0.25f;
			float left[3], up[3];
			VectorScale( fd->viewaxis[1], hiltRadius, left );
			VectorScale( fd->viewaxis[2], hiltRadius, up );
			uint32_t firstVertex = cursor;
			VK_EmitQuadStamp( ent.origin, left, up, ent.shaderRGBA, &cursor );
			VK_DrawPolyRange( glowImage, firstVertex, 6, VK_NULL_HANDLE, ent.shaderTime );
		}
		drawnSaberGlowCount++;
	}

	if ( s_debugSaberGlowLogsRemaining > 0 && drawnSaberGlowCount > 0 )
	{
		s_debugSaberGlowLogsRemaining--;
		ri.Printf( PRINT_DEVELOPER, "rd-vulkan: RT_SABER_GLOW entities drawn: %d\n", drawnSaberGlowCount );
	}

	// RT_BEAM - a 6-sided open tube from ent.origin to ent.oldorigin,
	// flat-colored by ent.skinNum (0/1/2 = red/green/blue, the real
	// RB_SurfaceBeam switch's exact values copied verbatim) and additively
	// blended over a hardcoded white texture, same "ignore customShader"
	// pattern as RT_SABER_GLOW above. NUM_BEAM_SEGS, PerpendicularVector,
	// and RotatePointAroundVector are all copied from the real
	// RB_SurfaceBeam (tr_surface.cpp) - the latter two are the real shared
	// functions (shared/qcommon/q_math.c), not reimplemented here.
	//
	// One real quirk preserved verbatim, not "fixed": rd-vanilla's
	// RB_SurfaceEntity dispatch never applies an entity transform for any
	// non-RT_MODEL reType (R_RotateForEntity, tr_main.cpp, returns the
	// plain view/world matrix unchanged for those), and RB_SurfaceBeam's
	// start_points are never translated by ent.origin (see its own
	// commented-out `// VectorAdd( start_points[i], origin, ... )`) - so a
	// real RT_BEAM always renders anchored near world-space (0,0,0),
	// using only the *direction* from origin to oldorigin, never their
	// actual position. Surprising, but this renderer's job is to
	// reproduce rd-vanilla's real behavior, not to guess at a "more
	// correct" one it doesn't actually have.
	static int s_debugBeamLogsRemaining = 3;
	int drawnBeamCount = 0;
	const int kBeamSegs = 6;
	for ( const refEntity_t &ent : s_sceneEntities )
	{
		if ( ent.reType != RT_BEAM )
		{
			continue;
		}
		if ( ent.renderfx & RF_THIRD_PERSON )
		{
			continue;
		}

		float direction[3];
		VectorSubtract( ent.oldorigin, ent.origin, direction );
		float normalizedDirection[3];
		VectorCopy( direction, normalizedDirection );
		if ( VectorNormalize( normalizedDirection ) == 0.0f )
		{
			continue;
		}

		float perp[3];
		PerpendicularVector( perp, normalizedDirection );
		VectorScale( perp, 4.0f, perp );

		float startPoints[kBeamSegs][3], endPoints[kBeamSegs][3];
		for ( int i = 0; i < kBeamSegs; i++ )
		{
			RotatePointAroundVector( startPoints[i], normalizedDirection, perp, ( 360.0f / kBeamSegs ) * i );
			VectorAdd( startPoints[i], direction, endPoints[i] );
		}

		// Closed triangle-strip ring, i in [0, kBeamSegs] inclusive (the
		// extra iteration closes the tube back to segment 0) - matching the
		// real qglBegin(GL_TRIANGLE_STRIP) loop's vertex order exactly, just
		// re-expressed as an explicit strip-to-list expansion below since
		// this renderer's poly path has no strip topology (see poly.vert's
		// comment). Triangle winding isn't preserved from the strip's
		// alternating parity because it doesn't need to be: VK_
		// CreatePolyPipeline disables backface culling entirely for this
		// pipeline (tr_init.cpp), so both windings render identically.
		const int numStripVerts = 2 * ( kBeamSegs + 1 );
		float stripVerts[numStripVerts][3];
		for ( int i = 0; i <= kBeamSegs; i++ )
		{
			VectorCopy( startPoints[i % kBeamSegs], stripVerts[2 * i] );
			VectorCopy( endPoints[i % kBeamSegs], stripVerts[2 * i + 1] );
		}

		int numOutVerts = ( numStripVerts - 2 ) * 3;
		if ( cursor + (uint32_t)numOutVerts > POLY_VERTEX_BUFFER_CAPACITY )
		{
			break;
		}

		byte color[4];
		switch ( ent.skinNum )
		{
			case 1: color[0] = 0;   color[1] = 255; color[2] = 0;   break; // green
			case 2: color[0] = 128; color[1] = 128; color[2] = 255; break; // blue (0.5, 0.5, 1)
			case 0:
			default: color[0] = 255; color[1] = 0; color[2] = 0; break; // red
		}
		color[3] = 255;

		PolyVertex *out = &s_polyScratch[cursor];
		int outIdx = 0;
		for ( int k = 0; k + 2 < numStripVerts; k++ )
		{
			for ( int v = 0; v < 3; v++ )
			{
				PolyVertex &dst = out[outIdx++];
				dst.pos[0] = stripVerts[k + v][0];
				dst.pos[1] = stripVerts[k + v][1];
				dst.pos[2] = stripVerts[k + v][2];
				// UV doesn't matter (flat white texture) - real code never
				// specified texcoords for this immediate-mode draw either.
				dst.uv[0] = 0.0f;
				dst.uv[1] = 0.0f;
				dst.color[0] = color[0] / 255.0f;
				dst.color[1] = color[1] / 255.0f;
				dst.color[2] = color[2] / 255.0f;
				dst.color[3] = color[3] / 255.0f;
			}
		}

		VK_SetPolySort( ent.customShader, &ent );
		VK_DrawPolyRange( vk.whiteImage, cursor, (uint32_t)numOutVerts, vk.polyPipelineAdditive );
		cursor += (uint32_t)numOutVerts;
		drawnBeamCount++;
	}

	if ( s_debugBeamLogsRemaining > 0 && drawnBeamCount > 0 )
	{
		s_debugBeamLogsRemaining--;
		ri.Printf( PRINT_DEVELOPER, "rd-vulkan: RT_BEAM entities drawn: %d\n", drawnBeamCount );
	}

	// RT_LINE - a single flat quad from ent.origin to ent.oldorigin, always
	// facing the viewer edge-on (its "up"/width axis is perpendicular to
	// both the view origin and the line itself, not the view's own up
	// vector - see the cross-product below), used for tracer-like effects.
	// Unlike RT_SABER_GLOW/RT_BEAM above, this one *does* resolve and bind
	// the entity's real customShader (it's in R_AddEntitySurfaces' normal
	// "shader = R_GetShaderByHandle(...)" bucket, tr_main.cpp, not the
	// hardcoded-white-additive group), so it goes through VK_DrawPolyRange
	// the same un-forced way RT_SPRITE does. Copied from rd-vanilla's real
	// RB_SurfaceLine/DoLine (tr_surface.cpp).
	static int s_debugLineLogsRemaining = 3;
	int drawnLineCount = 0;
	for ( const refEntity_t &ent : s_sceneEntities )
	{
		if ( ent.reType != RT_LINE )
		{
			continue;
		}
		if ( ent.renderfx & RF_THIRD_PERSON )
		{
			continue;
		}
		if ( cursor + 6 > POLY_VERTEX_BUFFER_CAPACITY )
		{
			break;
		}

		image_t *img = VK_GetImageByHandle( ent.customShader );
		if ( !img )
		{
			continue;
		}
		VK_SetSpriteFog( fd, ent );

		// "right" (really the line's width axis) = normalize(cross(origin -
		// vieworg, oldorigin - vieworg)) - real RB_SurfaceLine's exact
		// construction, not an arbitrary perpendicular: it keeps the quad
		// edge-on to the viewer regardless of the line's own orientation.
		float v1[3], v2[3], right[3];
		VectorSubtract( ent.origin, fd->vieworg, v1 );
		VectorSubtract( ent.oldorigin, fd->vieworg, v2 );
		CrossProduct( v1, v2, right );
		VectorNormalize( right );

		float p0[3], p1[3], p2[3], p3[3];
		VectorMA( ent.origin, ent.radius, right, p0 );
		VectorMA( ent.origin, -ent.radius, right, p1 );
		VectorMA( ent.oldorigin, ent.radius, right, p2 );
		VectorMA( ent.oldorigin, -ent.radius, right, p3 );

		// Real DoLine's exact vertex/uv order and triangles (0,1,2),(2,1,3).
		const float *corners[6] = { p0, p1, p2, p2, p1, p3 };
		const float cornerUv[6][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 0, 1 }, { 1, 0 }, { 1, 1 } };

		PolyVertex *out = &s_polyScratch[cursor];
		for ( int i = 0; i < 6; i++ )
		{
			out[i].pos[0] = corners[i][0];
			out[i].pos[1] = corners[i][1];
			out[i].pos[2] = corners[i][2];
			out[i].uv[0] = cornerUv[i][0];
			out[i].uv[1] = cornerUv[i][1];
			out[i].color[0] = ent.shaderRGBA[0] / 255.0f;
			out[i].color[1] = ent.shaderRGBA[1] / 255.0f;
			out[i].color[2] = ent.shaderRGBA[2] / 255.0f;
			out[i].color[3] = ent.shaderRGBA[3] / 255.0f;
		}

		VK_DrawPolyRange( img, cursor, 6, VK_NULL_HANDLE, ent.shaderTime );
		cursor += 6;
		drawnLineCount++;
	}

	if ( s_debugLineLogsRemaining > 0 && drawnLineCount > 0 )
	{
		s_debugLineLogsRemaining--;
		ri.Printf( PRINT_DEVELOPER, "rd-vulkan: RT_LINE entities drawn: %d\n", drawnLineCount );
	}

	// RT_CYLINDER - a tapered tube (cone when one end's radius is small
	// enough, plain cylinder otherwise) between ent.origin (bottom) and
	// ent.oldorigin (top), radius ent.radius at the bottom and ent.backlerp
	// at the top (real code overloads backlerp - normally a frame-lerp
	// fraction - as the top radius for this reType; see refEntity_t,
	// rd-common/tr_types.h, and RB_SurfaceCylinder's own comment). Like
	// RT_LINE above, this uses the entity's real customShader (same
	// R_AddEntitySurfaces bucket), not a hardcoded texture/blend.
	//
	// Segment count is view-distance-adaptive in the real code
	// (RB_SurfaceCylinder/RB_SurfaceCone, tr_surface.cpp) - copied
	// verbatim rather than this renderer's usual "fixed subdivision"
	// simplification (see "3D world geometry" in README.md for that
	// precedent with MST_PATCH) because it's cheap per-draw-call math, not
	// an asset-time tessellation choice.
	static int s_debugCylinderLogsRemaining = 3;
	int drawnCylinderCount = 0;
	const int kMaxCylinderSegments = 40; // real NUM_CYLINDER_SEGMENTS
	for ( const refEntity_t &ent : s_sceneEntities )
	{
		if ( ent.reType != RT_CYLINDER )
		{
			continue;
		}
		if ( ent.renderfx & RF_THIRD_PERSON )
		{
			continue;
		}

		image_t *img = VK_GetImageByHandle( ent.customShader );
		if ( !img )
		{
			continue;
		}
		VK_SetSpriteFog( fd, ent );

		float midpoint[3];
		VectorAdd( ent.origin, ent.oldorigin, midpoint );
		VectorScale( midpoint, 0.5f, midpoint );
		VectorSubtract( midpoint, fd->vieworg, midpoint );
		float length = VectorNormalize( midpoint );
		length *= fd->fov_x / 90.0f;

		int segments = (int)( kMaxCylinderSegments * ( 1.0f - length / 2048.0f ) );
		if ( segments < 8 ) segments = 8;
		if ( segments > kMaxCylinderSegments ) segments = kMaxCylinderSegments;

		float vr[3], vu[3];
		MakeNormalVectors( ent.axis[0], vr, vu );
		float detail = 360.0f / (float)segments;
		float texDetail = 1.0f / (float)segments;

		// One end sufficiently tapered -> treat as a cone (half the
		// triangles, better texture mapping at the point) - same threshold
		// as the real RB_SurfaceCylinder's early-out into RB_SurfaceCone.
		bool isCone = !( ent.radius < 0.3f && ent.backlerp < 0.3f ) && ( ent.radius < 0.3f || ent.backlerp < 0.3f );

		int numOutVerts = isCone ? segments * 3 : segments * 6;
		if ( cursor + (uint32_t)numOutVerts > POLY_VERTEX_BUFFER_CAPACITY )
		{
			break;
		}

		PolyVertex *out = &s_polyScratch[cursor];
		int outIdx = 0;

		if ( isCone )
		{
			float vuScaled[3], base[3], tapered[3];
			if ( ent.radius < ent.backlerp )
			{
				VectorScale( vu, ent.backlerp, vuScaled );
				VectorCopy( ent.origin, base );
				VectorCopy( ent.oldorigin, tapered );
			}
			else
			{
				VectorScale( vu, ent.radius, vuScaled );
				VectorCopy( ent.origin, tapered );
				VectorCopy( ent.oldorigin, base );
			}

			float ring[kMaxCylinderSegments][3];
			for ( int i = 0; i < segments; i++ )
			{
				RotatePointAroundVector( ring[i], ent.axis[0], vuScaled, detail * i );
				VectorAdd( ring[i], base, ring[i] );
			}

			// Real indices reference (ring[i], tapered, ring[i+1]) per
			// segment (ring wraps to ring[0] on the last one) - one
			// triangle each, the "half as many indices as the cylinder"
			// the real comment describes.
			for ( int i = 0; i < segments; i++ )
			{
				const float *ringNext = ring[( i + 1 ) % segments];
				out[outIdx].pos[0] = ring[i][0]; out[outIdx].pos[1] = ring[i][1]; out[outIdx].pos[2] = ring[i][2];
				out[outIdx].uv[0] = texDetail * i; out[outIdx].uv[1] = 1.0f;
				outIdx++;
				out[outIdx].pos[0] = tapered[0]; out[outIdx].pos[1] = tapered[1]; out[outIdx].pos[2] = tapered[2];
				out[outIdx].uv[0] = texDetail * i + texDetail * 0.5f; out[outIdx].uv[1] = 0.0f;
				outIdx++;
				out[outIdx].pos[0] = ringNext[0]; out[outIdx].pos[1] = ringNext[1]; out[outIdx].pos[2] = ringNext[2];
				out[outIdx].uv[0] = texDetail * ( i + 1 ); out[outIdx].uv[1] = 1.0f;
				outIdx++;
			}
		}
		else
		{
			float vuTop[3], vuBottom[3];
			VectorScale( vu, ent.backlerp, vuTop );
			VectorScale( vu, ent.radius, vuBottom );

			float upper[kMaxCylinderSegments][3], lower[kMaxCylinderSegments][3];
			for ( int i = 0; i < segments; i++ )
			{
				RotatePointAroundVector( upper[i], ent.axis[0], vuTop, detail * i );
				VectorAdd( upper[i], ent.origin, upper[i] );
				RotatePointAroundVector( lower[i], ent.axis[0], vuBottom, detail * i );
				VectorAdd( lower[i], ent.oldorigin, lower[i] );
			}

			// Real indices per segment: (upper[i],lower[i],upper[i+1]) and
			// (upper[i+1],lower[i],lower[i+1]) - the same ring-quad-to-two-
			// triangles pattern as RT_BEAM above, just built directly
			// instead of via a strip.
			for ( int i = 0; i < segments; i++ )
			{
				const float *upperNext = upper[( i + 1 ) % segments];
				const float *lowerNext = lower[( i + 1 ) % segments];
				const float *quad[6] = { upper[i], lower[i], upperNext, upperNext, lower[i], lowerNext };
				float uCoord[6] = { texDetail * i, texDetail * i, texDetail * ( i + 1 ), texDetail * ( i + 1 ), texDetail * i, texDetail * ( i + 1 ) };
				float vCoord[6] = { 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f };
				for ( int v = 0; v < 6; v++ )
				{
					out[outIdx].pos[0] = quad[v][0]; out[outIdx].pos[1] = quad[v][1]; out[outIdx].pos[2] = quad[v][2];
					out[outIdx].uv[0] = uCoord[v]; out[outIdx].uv[1] = vCoord[v];
					outIdx++;
				}
			}
		}

		for ( int i = 0; i < numOutVerts; i++ )
		{
			out[i].color[0] = ent.shaderRGBA[0] / 255.0f;
			out[i].color[1] = ent.shaderRGBA[1] / 255.0f;
			out[i].color[2] = ent.shaderRGBA[2] / 255.0f;
			out[i].color[3] = ent.shaderRGBA[3] / 255.0f;
		}

		VK_DrawPolyRange( img, cursor, (uint32_t)numOutVerts, VK_NULL_HANDLE, ent.shaderTime );
		cursor += (uint32_t)numOutVerts;
		drawnCylinderCount++;
	}

	if ( s_debugCylinderLogsRemaining > 0 && drawnCylinderCount > 0 )
	{
		s_debugCylinderLogsRemaining--;
		ri.Printf( PRINT_DEVELOPER, "rd-vulkan: RT_CYLINDER entities drawn: %d\n", drawnCylinderCount );
	}

	// RT_ELECTRICITY - procedural lightning bolts. See VK_DoElectricityBoltSeg/
	// VK_ApplyElectricityShape/VK_EmitElectricityQuad above for the real
	// algorithm (copied from rd-vanilla's DoBoltSeg/ApplyShape/DoLine2,
	// tr_surface.cpp) and README.md's own section for the full explanation.
	// This top-level entry mirrors the real RB_SurfaceElectricity: compute
	// start/end (with optional RF_GROW animation shortening the visible
	// bolt over time), the view-relative "right" width axis (same
	// cross-product construction as RT_LINE above), reset the fork budget
	// to 3, and hand off to the recursive walk. Like RT_LINE/RT_CYLINDER,
	// this resolves the entity's real customShader (same
	// R_AddEntitySurfaces bucket), not a hardcoded texture.
	static int s_debugElectricityLogsRemaining = 3;
	int drawnElectricityCount = 0;
	for ( const refEntity_t &ent : s_sceneEntities )
	{
		if ( ent.reType != RT_ELECTRICITY )
		{
			continue;
		}
		if ( ent.renderfx & RF_THIRD_PERSON )
		{
			continue;
		}

		image_t *img = VK_GetImageByHandle( ent.customShader );
		if ( !img )
		{
			continue;
		}
		VK_SetSpriteFog( fd, ent );

		float start[3];
		VectorCopy( ent.origin, start );

		float fwd[3];
		VectorSubtract( ent.oldorigin, start, fwd );
		float dis = VectorNormalize( fwd );

		float perc = 1.0f;
		if ( ent.renderfx & RF_GROW )
		{
			// Real code divides by e->angles[1] (the bolt's grow duration,
			// another angles[] field reused as a scalar - see chaosScale's
			// comment above for the same pattern on angles[0]) with no
			// zero-guard; real code has this same division-by-zero
			// exposure (fd->time - e->endTime over 0), so a bolt entity
			// with angles[1] == 0 is already a malformed one in vanilla,
			// not a case this renderer needs to defend against specially.
			perc = 1.0f - ( ent.endTime - fd->time ) / ent.angles[1];
			if ( perc > 1.0f ) perc = 1.0f;
			else if ( perc < 0.0f ) perc = 0.0f;
		}

		float end[3];
		VectorMA( start, perc * dis, fwd, end );

		float v1[3], v2[3], right[3];
		VectorSubtract( start, fd->vieworg, v1 );
		VectorSubtract( end, fd->vieworg, v2 );
		CrossProduct( v1, v2, right );
		VectorNormalize( right );

		// r_lodbias isn't clamped in real code's "2 - r_lodbias->integer"
		// formula (ApplyShape's recursion depth, i.e. 3^lodCount leaf
		// quads) - a very negative r_lodbias would be a real, if
		// self-inflicted, way to hang real vanilla too. Clamped here as a
		// defensive addition (same spirit as RT_SABER_GLOW's segment cap
		// above): [0,6] still comfortably covers every real quality
		// setting (r_lodbias is normally 0-3, *reducing* detail) while
		// capping worst-case leaf count at 3^6 = 729 quads per bolt-walk
		// step instead of unbounded.
		int lodCount = 2 - r_lodbias->integer;
		if ( lodCount < 0 ) lodCount = 0;
		if ( lodCount > 6 ) lodCount = 6;

		int rngSeed = ent.frame;
		int forkBudget = 3; // real f_count's per-entity reset value

		VK_DoElectricityBoltSeg( cmd, img, start, end, right, ent.radius,
			end, ent.renderfx, ent.angles[0], &rngSeed, &forkBudget, lodCount, 0,
			ent.shaderRGBA, &cursor );
		drawnElectricityCount++;
	}

	if ( s_debugElectricityLogsRemaining > 0 && drawnElectricityCount > 0 )
	{
		s_debugElectricityLogsRemaining--;
		ri.Printf( PRINT_DEVELOPER, "rd-vulkan: RT_ELECTRICITY entities drawn: %d\n", drawnElectricityCount );
	}

	// RT_LATHE - a cubic-Bezier profile curve revolved ("lathed") a full
	// circle around a fixed world Z axis anchored at ent.origin. Copied
	// from rd-vanilla's real RB_SurfaceLathe (tr_surface.cpp). The profile
	// is a 2D (radius, height) curve with 4 control points - ent.axis[0]
	// (start), ent.axis[1]/ent.axis[2] (the two Bezier handles), and
	// ent.oldorigin (end) - only their X/Y components are used, so despite
	// the names these are curve-shape data here, not an orientation (same
	// "reused per-reType" pattern as every union/axis[]/backlerp field
	// elsewhere in this whole ref-entity series). ent.endTime optionally
	// grows the visible profile length over the real second before it
	// (real code: `d = 1 - (endTime - time)/1000`); ent.frame - here a real
	// timestamp of a recent hit, not an RNG seed like RT_ELECTRICITY's use
	// of the same field - drives a brief post-hit texture "pain" wobble
	// that decays over one second, using the entity's own floatTime
	// (`fd->time * 0.001 - ent.shaderTime`, matching the real per-entity
	// `backEnd.refdef.floatTime` computation, tr_backend.cpp - the first
	// ref-entity type in this series that actually needs it). Segment
	// counts (both along the profile and around the lathe) are LOD-scaled
	// by r_lodbias exactly like the real code - already clamped to a sane
	// [1,4] range by the real formula itself, so unlike RT_ELECTRICITY's
	// unclamped one, no extra defensive cap is needed here. Like
	// RT_LINE/RT_CYLINDER/RT_ELECTRICITY, this resolves the entity's real
	// customShader.
	static int s_debugLatheLogsRemaining = 3;
	int drawnLatheCount = 0;
	for ( const refEntity_t &ent : s_sceneEntities )
	{
		if ( ent.reType != RT_LATHE )
		{
			continue;
		}
		if ( ent.renderfx & RF_THIRD_PERSON )
		{
			continue;
		}

		image_t *img = VK_GetImageByHandle( ent.customShader );
		if ( !img )
		{
			continue;
		}
		VK_SetSpriteFog( fd, ent );

		float d = 1.0f;
		if ( ent.endTime != 0.0f && ent.endTime > (float)fd->time )
		{
			d = 1.0f - ( ent.endTime - (float)fd->time ) / 1000.0f;
		}
		float entityFloatTime = (float)fd->time * 0.001f - ent.shaderTime;
		float pain = 0.0f;
		if ( ent.frame != 0 && (float)ent.frame + 1000.0f > (float)fd->time )
		{
			pain = ( (float)fd->time - (float)ent.frame ) / 1000.0f;
			pain = ( 1.0f - pain ) * 0.08f;
		}

		int lod = r_lodbias->integer + 1;
		if ( lod > 4 ) lod = 4;
		if ( lod < 1 ) lod = 1;
		float bezierStep = 0.05f * lod;
		float latheStepDeg = 10.0f * lod;

		float lOldPt[2] = { ent.axis[0][0], ent.axis[0][1] };
		bool overflowed = false;

		for ( float mu = 0.0f; mu <= 1.01f * d && !overflowed; mu += bezierStep )
		{
			float mum1 = 1.0f - mu;
			float mum13 = mum1 * mum1 * mum1;
			float mu3 = mu * mu * mu;
			float group1 = 3.0f * mu * mum1 * mum1;
			float group2 = 3.0f * mu * mu * mum1;

			float lOldPt2[2];
			for ( int i = 0; i < 2; i++ )
			{
				lOldPt2[i] = mum13 * ent.axis[0][i] + group1 * ent.axis[1][i] + group2 * ent.axis[2][i] + mu3 * ent.oldorigin[i];
			}

			float oldPt[2] = { lOldPt[0], 0.0f };
			float oldPt2[2] = { lOldPt2[0], 0.0f };

			for ( float t = latheStepDeg; t <= 360.0f; t += latheStepDeg )
			{
				float s = sinf( DEG2RAD( t ) );
				float c = cosf( DEG2RAD( t ) );
				float pt[2] = { lOldPt[0] * c, lOldPt[0] * s };
				float pt2[2] = { lOldPt2[0] * c, lOldPt2[0] * s };

				if ( cursor + 6 > POLY_VERTEX_BUFFER_CAPACITY )
				{
					overflowed = true;
					break;
				}

				// Real code's texture-V wobble truncates this dot-product
				// to an int before adding floatTime (`int i = pt[0]*0.1f +
				// pt[1]*0.1f;`) - a real precision-losing quirk, preserved
				// rather than "fixed" (see README.md's policy on this).
				float corner[4][3] = {
					{ oldPt[0], oldPt[1], lOldPt[1] },
					{ oldPt2[0], oldPt2[1], lOldPt2[1] },
					{ pt[0], pt[1], lOldPt[1] },
					{ pt2[0], pt2[1], lOldPt2[1] },
				};
				float uv[4][2] = {
					{ ( t - latheStepDeg ) / 360.0f, mu - bezierStep + cosf( (float)(int)( oldPt[0] * 0.1f + oldPt[1] * 0.1f ) + entityFloatTime ) * pain },
					{ ( t - latheStepDeg ) / 360.0f, mu + cosf( (float)(int)( oldPt2[0] * 0.1f + oldPt2[1] * 0.1f ) + entityFloatTime ) * pain },
					{ t / 360.0f, mu - bezierStep + cosf( (float)(int)( pt[0] * 0.1f + pt[1] * 0.1f ) + entityFloatTime ) * pain },
					{ t / 360.0f, mu + cosf( (float)(int)( pt2[0] * 0.1f + pt2[1] * 0.1f ) + entityFloatTime ) * pain },
				};
				// Real indices (vbase,vbase+1,vbase+3),(vbase+3,vbase+2,vbase).
				const int order[6] = { 0, 1, 3, 3, 2, 0 };

				uint32_t firstVertex = cursor;
				PolyVertex *out = &s_polyScratch[cursor];
				for ( int v = 0; v < 6; v++ )
				{
					int c4 = order[v];
					out[v].pos[0] = ent.origin[0] + corner[c4][0];
					out[v].pos[1] = ent.origin[1] + corner[c4][1];
					out[v].pos[2] = ent.origin[2] + corner[c4][2];
					out[v].uv[0] = uv[c4][0];
					out[v].uv[1] = uv[c4][1];
					out[v].color[0] = ent.shaderRGBA[0] / 255.0f;
					out[v].color[1] = ent.shaderRGBA[1] / 255.0f;
					out[v].color[2] = ent.shaderRGBA[2] / 255.0f;
					out[v].color[3] = ent.shaderRGBA[3] / 255.0f;
				}
				cursor += 6;
				VK_DrawPolyRange( img, firstVertex, 6, VK_NULL_HANDLE, ent.shaderTime );

				oldPt[0] = pt[0]; oldPt[1] = pt[1];
				oldPt2[0] = pt2[0]; oldPt2[1] = pt2[1];
			}

			lOldPt[0] = lOldPt2[0]; lOldPt[1] = lOldPt2[1];
		}
		drawnLatheCount++;
	}

	if ( s_debugLatheLogsRemaining > 0 && drawnLatheCount > 0 )
	{
		s_debugLatheLogsRemaining--;
		ri.Printf( PRINT_DEVELOPER, "rd-vulkan: RT_LATHE entities drawn: %d\n", drawnLatheCount );
	}

	// RT_CLOUDS - a disk (default) or tube (RF_GROW) built from a small
	// fixed-size strip of (position, alpha, curve-height) keyframes lathed
	// around a full circle, 30 degrees per step. Copied from rd-vanilla's
	// real RB_SurfaceClouds (tr_surface.cpp). ent.radius/ent.rotation
	// define the outer/inner radius (`stripDef[i]*(radius-rotation) +
	// rotation`) and ent.backlerp scales the curve height - RF_GROW negates
	// backlerp ("needs to be reversed", the real comment) and switches to
	// the 6-keyframe tube table instead of the 4-keyframe disk one. Color
	// is a real, deliberate quirk worth keeping exactly as rd-vanilla has
	// it, not "fixed": RGB all come from `shaderRGBA[0]` (the red channel
	// only) times the keyframe's own alpha value, while the vertex alpha
	// itself stays constant at `shaderRGBA[3]` - the shape fades to black
	// at its edges rather than fading transparent, only reading right
	// under additive-style blending where black is already invisible.
	// Texture coords are the vertex's final world-space X/Y scaled by 0.1,
	// not a lathe-angle wraparound like RT_LATHE above. Like the rest of
	// this bucket, resolves the entity's real customShader.
	static int s_debugCloudsLogsRemaining = 3;
	int drawnCloudsCount = 0;
	for ( const refEntity_t &ent : s_sceneEntities )
	{
		if ( ent.reType != RT_CLOUDS )
		{
			continue;
		}
		if ( ent.renderfx & RF_THIRD_PERSON )
		{
			continue;
		}

		image_t *img = VK_GetImageByHandle( ent.customShader );
		if ( !img )
		{
			continue;
		}
		VK_SetSpriteFog( fd, ent );

		static const float diskStripDef[4] = { 0.0f, 0.4f, 0.7f, 1.0f };
		static const float diskAlphaDef[4] = { 1.0f, 1.0f, 0.4f, 0.0f };
		static const float diskCurveDef[4] = { 0.0f, 0.0f, 0.008f, 0.02f };
		static const float tubeStripDef[6] = { 0.0f, 0.05f, 0.1f, 0.5f, 0.7f, 1.0f };
		static const float tubeAlphaDef[6] = { 0.0f, 0.45f, 1.0f, 1.0f, 0.45f, 0.0f };
		static const float tubeCurveDef[6] = { 0.0f, 0.004f, 0.006f, 0.01f, 0.006f, 0.0f };

		const float *stripDef, *alphaDef, *curveDef;
		int count;
		float backlerp = ent.backlerp;
		if ( ent.renderfx & RF_GROW )
		{
			stripDef = tubeStripDef; alphaDef = tubeAlphaDef; curveDef = tubeCurveDef;
			count = 6;
			backlerp = -backlerp; // "needs to be reversed" - real comment
		}
		else
		{
			stripDef = diskStripDef; alphaDef = diskAlphaDef; curveDef = diskCurveDef;
			count = 4;
		}

		const float latheStepDeg = 30.0f;
		bool overflowed = false;

		for ( int i = 0; i < count - 1 && !overflowed; i++ )
		{
			float oldPt[3] = { ( stripDef[i] * ( ent.radius - ent.rotation ) ) + ent.rotation, 0.0f, curveDef[i] * ent.radius * backlerp };
			float oldPt2[3] = { ( stripDef[i + 1] * ( ent.radius - ent.rotation ) ) + ent.rotation, 0.0f, curveDef[i + 1] * ent.radius * backlerp };

			for ( float t = latheStepDeg; t <= 360.0f; t += latheStepDeg )
			{
				float pt[3], pt2[3];
				if ( t < 360.0f )
				{
					float s = sinf( DEG2RAD( latheStepDeg ) );
					float c = cosf( DEG2RAD( latheStepDeg ) );
					pt[0] = c * oldPt[0] - s * oldPt[1];
					pt[1] = s * oldPt[0] + c * oldPt[1];
					pt[2] = oldPt[2];
					pt2[0] = c * oldPt2[0] - s * oldPt2[1];
					pt2[1] = s * oldPt2[0] + c * oldPt2[1];
					pt2[2] = oldPt2[2];
				}
				else
				{
					// Last segment glues directly back to the def points
					// rather than continuing the incremental rotation, to
					// avoid a visible seam from accumulated float error -
					// same real reasoning as the comment in RB_SurfaceClouds.
					pt[0] = ( stripDef[i] * ( ent.radius - ent.rotation ) ) + ent.rotation; pt[1] = 0.0f; pt[2] = curveDef[i] * ent.radius * backlerp;
					pt2[0] = ( stripDef[i + 1] * ( ent.radius - ent.rotation ) ) + ent.rotation; pt2[1] = 0.0f; pt2[2] = curveDef[i + 1] * ent.radius * backlerp;
				}

				if ( cursor + 6 > POLY_VERTEX_BUFFER_CAPACITY )
				{
					overflowed = true;
					break;
				}

				float world[4][3];
				VectorAdd( ent.origin, oldPt, world[0] );
				VectorAdd( ent.origin, oldPt2, world[1] );
				VectorAdd( ent.origin, pt, world[2] );
				VectorAdd( ent.origin, pt2, world[3] );
				float vertexAlphaDef[4] = { alphaDef[i], alphaDef[i + 1], alphaDef[i], alphaDef[i + 1] };
				const int order[6] = { 0, 1, 3, 3, 2, 0 };

				uint32_t firstVertex = cursor;
				PolyVertex *out = &s_polyScratch[cursor];
				for ( int v = 0; v < 6; v++ )
				{
					int c4 = order[v];
					out[v].pos[0] = world[c4][0];
					out[v].pos[1] = world[c4][1];
					out[v].pos[2] = world[c4][2];
					out[v].uv[0] = world[c4][0] * 0.1f;
					out[v].uv[1] = world[c4][1] * 0.1f;
					float rgb = ( ent.shaderRGBA[0] * vertexAlphaDef[c4] ) / 255.0f;
					out[v].color[0] = rgb;
					out[v].color[1] = rgb;
					out[v].color[2] = rgb;
					out[v].color[3] = ent.shaderRGBA[3] / 255.0f;
				}
				cursor += 6;
				VK_DrawPolyRange( img, firstVertex, 6, VK_NULL_HANDLE, ent.shaderTime );

				VectorCopy( pt, oldPt );
				VectorCopy( pt2, oldPt2 );
			}
		}
		drawnCloudsCount++;
	}

	if ( s_debugCloudsLogsRemaining > 0 && drawnCloudsCount > 0 )
	{
		s_debugCloudsLogsRemaining--;
		ri.Printf( PRINT_DEVELOPER, "rd-vulkan: RT_CLOUDS entities drawn: %d\n", drawnCloudsCount );
	}
	VK_DrawSortedPolys( cmd, sceneFirstVertex, mvp, fd );
	VK_DrawLateModelDraws( LATE_FADING, mvp, fd );	// if no effect is fading
}

// Re-pushes a model draw's push constants for the next surface's own state
// (GhoulSurfaceDraw::entityLit / alphaFunc), only when that changes from
// what was last pushed - most models use one state on every surface, so
// this rarely pushes more than the one push each draw already does.
// pushed.ambientPacked/uvScale[3] hold the state last pushed.
// An entity's customShader (refEntity_t::customShader) resolved for model
// drawing: rd-vanilla draws every surface of a model with that shader
// instead of its skin when it's set - cgame's shells (force protect, the
// personal shield, electric shock) are extra copies of a character drawn
// this way. Script shaders use their stages and deforms; a plain texture
// draws as one lit pass, like an implicit shader. Empty passes = draw
// nothing (unknown shader, which rd-vanilla would show as its default).

static const CustomShaderDraw *VK_GetCustomShaderDraw( qhandle_t hShader )
{
	auto it = s_customShaderDraws.find( hShader );
	if ( it != s_customShaderDraws.end() )
	{
		return &it->second;
	}
	CustomShaderDraw draw;
	if ( hShader > 0 && (size_t)hShader < vk.images.size() && vk.images[hShader] && vk.images[hShader] != vk.transparentImage )
	{
		image_t *img = vk.images[hShader];
		VK_BuildModelStagePasses( img->name.c_str(), draw.passes, 1 );
		draw.deforms = VK_GetShaderDeforms( img->name.c_str() );
		draw.late = VK_ShaderSortsLate( img->name.c_str() );
		if ( draw.passes.empty() && !img->alias )
		{
			ModelStagePass pass;
			pass.descriptorSet = VK_GetModelStageDescriptorSet( img, false );
			pass.pipeline = VK_GetWorldStagePipeline( false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, true,
				!VK_GetShaderTwoSided( img->name.c_str() ), false, false, false );
			pass.culled = !VK_GetShaderTwoSided( img->name.c_str() );
			pass.entityLit = true;
			draw.passes.push_back( pass );
		}
	}
	return &( s_customShaderDraws[hShader] = std::move( draw ) );
}

// One entity's packed light-grid lighting (VK_SetEntityLightingPush), plain
// and tinted by its shaderRGBA for `rgbGen lightingDiffuseEntity` surfaces.
struct ModelLight
{
	uint32_t ambient, directed;
	uint32_t tintAmbient, tintDirected;
	int animIndex;			// VK_EntityAnimIndex
	uint32_t specularScale;	// for directedPacked's alpha, see world.vert
	// The entity's shaderRGBA (rgbGen/alphaGen entity) and shaderTexCoord
	// (tcMod entityTranslate).
	byte rgba[4];
	float texCoord[2];
	// The entity's renderfx overrides of its shaders' stages, as in
	// rd-vanilla's RB_IterateStagesGeneric:
	// - alphaFade (RF_ALPHA_FADE with an alpha below 255, or
	//   RF_FORCE_ENT_ALPHA): every stage is blended with the entity's alpha,
	//   without depth writes or alpha test, whatever its own blendFunc says;
	// - rgbTint (RF_RGB_TINT): every stage takes the entity's colour in place
	//   of its rgbGen (no lighting).
	bool alphaFade, rgbTint;
	// - disintegrate (RF_DISINTEGRATE1/2): the vertex colours, already
	//   written into the skin slot (VK_DisintegrateVertices), in place of
	//   every colour source; for RF_DISINTEGRATE1 also blended and tested
	//   against alpha 0.75, so the burnt part disappears;
	// - volumetric (RF_VOLUMETRIC): brightest where the surface is seen
	//   edge-on (world.vert).
	int disintegrate;	// 0, 1 or 2
	bool volumetric;
	float viewAxis[3];
};

static VkPipeline VK_ModelFadePipeline( bool culled, bool polygonOffset )
{
	return VK_GetWorldStagePipeline( true, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, false, culled,
		polygonOffset, false, false );
}

// RF_DISINTEGRATE1: blended, but writing depth, with alphaFunc GE192.
static const int DISINTEGRATE_ALPHA_FUNC = 4;
static VkPipeline VK_ModelDisintegratePipeline( bool culled, bool polygonOffset )
{
	return VK_GetWorldStagePipeline( true, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, true, culled,
		polygonOffset, false, true );
}

// uvScale[3] beyond the alphaFuncs: world.vert's RF_VOLUMETRIC colour.
static const float VOLUMETRIC_CODE = 5.0f;

// Disintegrating models take their colours from the vertices. An
// ambientPacked with alpha 0 means "no lighting"; its rgb, if any, scales the
// vertex colour (world.vert), for rgbGen lightingDiffuseEntity.
static uint32_t VK_DisintegrateTint( const ModelLight &light, bool entityColor )
{
	if ( !entityColor || light.disintegrate != 1 )
	{
		return 0;
	}
	return std::max( 1u, (uint32_t)light.rgba[0] | ( (uint32_t)light.rgba[1] << 8 ) | ( (uint32_t)light.rgba[2] << 16 ) );
}

// RB_CalcDisintegrateColors and RB_CalcDisintegrateVertDeform: the burn
// spreads from the point of impact (oldorigin, in model space), 45 units a
// second since endTime. RF_DISINTEGRATE1 blackens the model at its edge and
// removes what is inside; RF_DISINTEGRATE2 is the glowing shell outside it.
static void VK_DisintegrateVertices( const refEntity_t &ent, int time, WorldVertex *verts, int count )
{
	const float threshold = ( time - ent.endTime ) * 0.045f;
	const float burnt = threshold * threshold;
	const bool body = ( ent.renderfx & RF_DISINTEGRATE1 ) != 0;
	for ( int i = 0; i < count; i++ )
	{
		WorldVertex &v = verts[i];
		vec3_t delta;
		VectorSubtract( ent.oldorigin, v.pos, delta );
		const float dis = VectorLengthSquared( delta );
		float grey = 1.0f, alpha = 1.0f;
		if ( dis < burnt )
		{
			grey = body ? 1.0f : 0.0f;
			alpha = 0.0f;
		}
		else if ( body && dis < burnt + 60 )
		{
			grey = 0.0f;
		}
		else if ( body && dis < burnt + 150 )
		{
			grey = 0x6f / 255.0f;
		}
		else if ( body && dis < burnt + 180 )
		{
			grey = 0xaf / 255.0f;
		}
		v.color[0] = v.color[1] = v.color[2] = grey;
		v.color[3] = alpha;
		if ( !body && dis < burnt )
		{
			v.pos[0] += v.normal[0] * 2.0f;
			v.pos[1] += v.normal[1] * 2.0f;
			v.pos[2] += v.normal[2] * 0.5f;
		}
		else if ( !body && dis < burnt + 50 )
		{
			v.pos[0] += v.normal[0];
			v.pos[1] += v.normal[1];
		}
	}
}

// rd-vanilla's RB_CalcDiffuseEntityColor scales the lit colour by the
// entity's shaderRGBA and takes its alpha. Here ambient and directed light
// are scaled before world.vert adds and clamps them - the same result except
// where the lighting saturates - and the entity alpha rides in directed's
// alpha byte, which world.vert uses as the lit alpha.
static ModelLight VK_MakeModelLight( const vkWorldPushConstants_t &push, const refEntity_t &ent, const refdef_t *fd, float lightDirLength )
{
	ModelLight light;
	light.animIndex = VK_EntityAnimIndex( ent );
	light.specularScale = (uint32_t)Com_Clamp( 0.0f, 255.0f, lightDirLength * 16.0f + 0.5f ) << 24;
	light.ambient = push.ambientPacked;
	light.directed = push.directedPacked;
	auto tint = [&ent]( uint32_t packed, bool isAmbient ) -> uint32_t {
		uint32_t out = 0;
		for ( int c = 0; c < 3; c++ )
		{
			const uint32_t v = ( packed >> ( c * 8 ) ) & 0xffu;
			out |= ( ( v * ent.shaderRGBA[c] + 127u ) / 255u ) << ( c * 8 );
		}
		// Ambient keeps its alpha (lit flag and directed scale, see
		// VK_SetEntityLightingPush); directed carries the entity alpha.
		out |= isAmbient ? ( packed & 0xff000000u ) : ( (uint32_t)ent.shaderRGBA[3] << 24 );
		return out;
	};
	light.tintAmbient = tint( light.ambient, true );
	light.tintDirected = tint( light.directed, false );
	memcpy( light.rgba, ent.shaderRGBA, sizeof( light.rgba ) );
	light.texCoord[0] = ent.shaderTexCoord[0];
	light.texCoord[1] = ent.shaderTexCoord[1];
	light.alphaFade = ( ( ent.renderfx & RF_ALPHA_FADE ) && ent.shaderRGBA[3] < 255 ) || ( ent.renderfx & RF_FORCE_ENT_ALPHA );
	light.rgbTint = ( ent.renderfx & RF_RGB_TINT ) != 0;
	light.disintegrate = !ent.ghoul2 ? 0 : ( ent.renderfx & RF_DISINTEGRATE1 ) ? 1 : ( ent.renderfx & RF_DISINTEGRATE2 ) ? 2 : 0;
	light.volumetric = ( ent.renderfx & RF_VOLUMETRIC ) != 0;
	VectorCopy( fd->viewaxis[0], light.viewAxis );
	return light;
}

// r_frameStats' md3 counters: set while VK_DrawStaticModelEntity records.
static bool s_countStaticModel = false;
static inline void VK_CountModelState( uint32_t n = 1 ) { if ( s_countStaticModel ) vk.statsModelStateCmds += n; }
static inline void VK_CountModelDraw( void ) { if ( s_countStaticModel ) vk.statsModelDraws++; }

// Re-pushes a model draw's push constants for the next single-pass surface's
// own state (GhoulSurfaceDraw::entityLit/entityColor/alphaFunc), only when
// that changes from what was last pushed - push mirrors the GPU state.
// Set by VK_DrawModelStagePasses: its passes' push constants are in place of
// the entity's.
static bool s_modelPushStale = false;

static VkPipeline VK_ModelSurfacePipeline( const ModelLight &light, const GhoulSurfaceDraw &surface )
{
	return light.alphaFade ? VK_ModelFadePipeline( !surface.twoSided, false )
		: light.disintegrate == 1 ? VK_ModelDisintegratePipeline( !surface.twoSided, false )
		: VK_WorldPipelineFor( surface.twoSided ? vk.worldPipeline : vk.worldPipelineCulled, surface.alphaFunc );
}

static void VK_SetModelSurfaceState( VkCommandBuffer cmd, vkWorldPushConstants_t &push, const ModelLight &light,
	const GhoulSurfaceDraw &surface )
{
	const bool burning = light.disintegrate == 1 && !light.alphaFade;
	const int surfaceAlphaFunc = light.alphaFade ? 0 : burning ? DISINTEGRATE_ALPHA_FUNC : surface.alphaFunc;
	const VkPipeline pipeline = VK_ModelSurfacePipeline( light, surface );
	if ( pipeline != vk.lastBoundPipeline )
	{
		vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
		vk.lastBoundPipeline = pipeline;
		VK_CountModelState();
	}
	const bool lit = surface.entityLit && !light.rgbTint && !light.disintegrate;
	const uint32_t ambient = light.disintegrate ? VK_DisintegrateTint( light, surface.entityColor ) : lit ? ( surface.entityColor ? light.tintAmbient : light.ambient ) : 0;
	uint32_t directed = surface.entityColor ? light.tintDirected : light.directed;
	// Stage colour bits (world.vert): rgb, alpha from directedPacked.
	uint32_t colorFlags = 0;
	if ( light.disintegrate )
	{
		// the vertex colours
	}
	else if ( light.rgbTint )
	{
		directed = (uint32_t)light.rgba[0] | ( (uint32_t)light.rgba[1] << 8 ) | ( (uint32_t)light.rgba[2] << 16 ) | 0xff000000u;
		colorFlags = 1u | 2u;
	}
	if ( light.alphaFade && !light.disintegrate )
	{
		directed = ( directed & 0x00ffffffu ) | ( (uint32_t)light.rgba[3] << 24 );
		colorFlags |= lit ? 0u : 2u;
	}
	const uint32_t lightDir = ( push.lightDirPacked & ~( 3u << 24 ) ) | ( colorFlags << 24 );
	const float alphaFunc = (float)surfaceAlphaFunc;
	if ( !s_modelPushStale && ambient == push.ambientPacked && directed == push.directedPacked && alphaFunc == push.uvScale[3]
		&& lightDir == push.lightDirPacked )
	{
		return;
	}
	push.ambientPacked = ambient;
	push.directedPacked = directed;
	push.lightDirPacked = lightDir;
	push.uvScale[3] = alphaFunc;
	s_modelPushStale = false;
	vkCmdPushConstants( cmd, vk.worldPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
		0, sizeof( push ), &push );
	VK_CountModelState();
}

// Draws one model surface's multi-stage passes (GhoulSurfaceDraw::
// stagePasses), each with its own pipeline, image and push state built on a
// copy of the entity's push constants. A single-pass surface that follows
// puts the entity's own push state back (VK_SetModelSurfaceState).
static void VK_DrawModelStagePasses( VkCommandBuffer cmd, const vkWorldPushConstants_t &push, const ModelLight &light,
	const std::vector<ModelStagePass> &passes, uint32_t indexCount, uint32_t firstIndex, float timeSeconds )
{
	static const vkShaderStage_t s_identityStage;
	// In a fog volume (or through the goggles) a solid model's stages are
	// fogged together, by its first stage drawn once more as the fog.
	const bool fogPass = passes.size() > 1 && push.fogColor[3] < 0.0f && !vk.glowPass && !light.alphaFade && !light.disintegrate &&
		!light.volumetric && !( passes[0].stage && passes[0].stage->blend );
	for ( size_t i = 0; i < passes.size() + ( fogPass ? 1 : 0 ); i++ )
	{
		const bool isFog = i == passes.size();
		const ModelStagePass &pass = passes[isFog ? 0 : i];
		if ( vk.glowPass && !( pass.stage && pass.stage->glow ) )
		{
			continue;	// the glow pass draws `glow` stages only
		}
		vkWorldPushConstants_t p = push;
		if ( isFog )
		{
			p.fogStart[0] = 0.0f;	// the volume's fog alone
		}
		else if ( fogPass )
		{
			VK_TakeVolumeFog( p );
		}
		const vkShaderStage_t &st = pass.stage ? *pass.stage : s_identityStage;
		// Texture matrix and flags exactly as for world passes (see
		// world.vert); tcMod entityTranslate scrolls by the entity's
		// shaderTexCoord.
		float m[6];
		VK_StageTexMatrix( st, timeSeconds, light.texCoord, m );
		p.uvScale[0] = m[0];
		p.camPos[3] = m[1];
		p.fogStart[1] = m[2];
		p.uvScale[2] = m[3];
		p.uvScale[1] = m[4];
		p.fogStart[2] = m[5];
		const bool burning = light.disintegrate == 1 && !light.alphaFade;
		p.uvScale[3] = light.volumetric ? VOLUMETRIC_CODE : light.alphaFade ? 0.0f
			: burning ? (float)DISINTEGRATE_ALPHA_FUNC : (float)pass.alphaFunc;
		p.turb[0] = pass.turbAmplitude;
		p.turb[1] = pass.turbPhase + pass.turbFrequency * timeSeconds;
		uint32_t extraFlags = 0;
		if ( pass.envMap )
		{
			extraFlags |= 4u;
		}
		const bool ownColors = light.disintegrate || light.volumetric;
		if ( st.alphaGen == STAGECOLOR_SPECULAR && !light.alphaFade && !ownColors )
		{
			// Specular from the entity's light direction, which the low
			// bytes of lightDirPacked already carry (bit 5).
			extraFlags |= 16u | 32u;
		}
		if ( ownColors )
		{
			p.ambientPacked = light.disintegrate ? VK_DisintegrateTint( light, pass.entityColor ) : 0;
			p.directedPacked = light.rgba[0];
			p.lightDirPacked = ( push.lightDirPacked & 0x00ffffffu ) | ( extraFlags << 24 );
			if ( light.volumetric )
			{
				VectorCopy( light.viewAxis, p.camPos );
			}
		}
		else if ( pass.entityLit && !light.rgbTint )
		{
			p.ambientPacked = pass.entityColor ? light.tintAmbient : light.ambient;
			p.directedPacked = pass.entityColor ? light.tintDirected : light.directed;
			if ( light.alphaFade )
			{
				p.directedPacked = ( p.directedPacked & 0x00ffffffu ) | ( (uint32_t)light.rgba[3] << 24 );
			}
			p.lightDirPacked = ( push.lightDirPacked & 0x00ffffffu ) | ( extraFlags << 24 );
		}
		else
		{
			// See world.vert: stage colour bits in lightDirPacked's top
			// byte, the colour itself in directedPacked.
			float color[4] = { pass.stageColor[0], pass.stageColor[1], pass.stageColor[2], pass.stageColor[3] };
			if ( st.rgbGen == STAGECOLOR_ENTITY )
			{
				// rgbGen entity: the entity's shaderRGBA (all four
				// channels, like RB_CalcColorFromEntity).
				for ( int c = 0; c < 4; c++ )
				{
					color[c] = light.rgba[c] / 255.0f;
				}
			}
			if ( st.alphaGen == STAGECOLOR_ENTITY )
			{
				color[3] = light.rgba[3] / 255.0f;
			}
			if ( pass.rgbWave )
			{
				color[0] = color[1] = color[2] = VK_EvalStageRgbWave( pass.rgbWaveParams, timeSeconds );
			}
			if ( pass.identityLight )
			{
				VectorScale( color, VK_IdentityLightColor(), color );
			}
			if ( pass.alphaWave )
			{
				color[3] = VK_EvalStageWave( pass.alphaWaveParams, timeSeconds );
			}
			uint32_t stageFlags = pass.stageFlags;
			if ( light.rgbTint )
			{
				for ( int c = 0; c < 3; c++ )
				{
					color[c] = light.rgba[c] / 255.0f;
				}
				stageFlags |= 1u | 2u;
			}
			if ( light.alphaFade )
			{
				color[3] = light.rgba[3] / 255.0f;
				stageFlags |= 2u;
			}
			uint32_t packed = 0;
			for ( int c = 0; c < 4; c++ )
			{
				const float v = color[c] < 0.0f ? 0.0f : ( color[c] > 1.0f ? 1.0f : color[c] );
				packed |= (uint32_t)( v * 255.0f + 0.5f ) << ( c * 8 );
			}
			p.ambientPacked = 0;
			p.directedPacked = packed;
			p.lightDirPacked = ( push.lightDirPacked & 0x00ffffffu ) | ( ( stageFlags | extraFlags ) << 24 );
		}
		if ( extraFlags & 16u )
		{
			p.directedPacked = ( p.directedPacked & 0x00ffffffu ) | light.specularScale;
		}
		if ( pass.fogFade >= 0 && !light.alphaFade && !light.disintegrate )
		{
			VK_FadeByFog( p, pass.fogFade );
		}
		else if ( pass.fogOverride != 0 && p.fogColor[3] > 0.0f )
		{
			const float v = pass.fogOverride == 2 ? 1.0f : 0.0f;
			p.fogColor[0] = p.fogColor[1] = p.fogColor[2] = v;
		}

		if ( isFog )
		{
			p.lightDirPacked |= 128u << 24;
		}
		const VkPipeline pipeline = isFog ? VK_FogPassPipeline( pass.culled, pass.polygonOffset, pass.alphaFunc != 0 )
			: light.alphaFade ? VK_ModelFadePipeline( pass.culled, pass.polygonOffset )
			: burning ? VK_ModelDisintegratePipeline( pass.culled, pass.polygonOffset ) : pass.pipeline;
		if ( pipeline != vk.lastBoundPipeline )
		{
			vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
			vk.lastBoundPipeline = pipeline;
			VK_CountModelState();
		}
		vkCmdPushConstants( cmd, vk.worldPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
			0, sizeof( p ), &p );
		VK_CountModelState();
		const VkDescriptorSet *set = &pass.descriptorSet;
		if ( !pass.animFrames.empty() )
		{
			set = &pass.animFrames[VK_AnimMapFrame( pass.stage, (int)pass.animFrames.size(), pass.animFreq, timeSeconds, light.animIndex )];
		}
		vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipelineLayout, 0, 1, set, 0, nullptr );
		vkCmdDrawIndexed( cmd, indexCount, 1, firstIndex, 0, 0 );
		VK_CountModelState();
		VK_CountModelDraw();
	}
	s_modelPushStale = true;
	VK_DebugDraw( DEBUG_VERTEX_WORLD, push.mvp, firstIndex, indexCount, 0, !passes.empty() && passes[0].culled );
}

void VK_ReplayModelRegistrations( void )
{
	if ( s_replayStaticModels.empty() )
	{
		return;
	}
	int mismatches = 0;
	for ( size_t i = 0; i < s_replayStaticModels.size(); i++ )
	{
		const int expected = (int)i + 1;
		const std::string &name = s_replayStaticModels[i];
		int index = name.empty() ? 0 : VK_LoadMD3Model( name.c_str() );
		if ( index == 0 && (int)s_staticModels.size() <= expected )
		{
			// Failed this time (or an unrecorded slot): an empty model keeps
			// the following handles where they were.
			if ( s_staticModels.empty() )
			{
				s_staticModels.emplace_back();
			}
			s_staticModels.emplace_back();
			index = (int)s_staticModels.size() - 1;
		}
		mismatches += ( index != expected );
	}
	ri.Printf( mismatches ? PRINT_WARNING : PRINT_DEVELOPER, "rd-vulkan: reloaded %d MD3 model(s) after restart, %d handle mismatch(es)\n",
		(int)s_replayStaticModels.size(), mismatches );
	s_replayStaticModels.clear();
}

void VK_GetBrushEntities( std::vector<const refEntity_t *> &out )
{
	out.clear();
	for ( const refEntity_t &ent : s_sceneEntities )
	{
		// hModel's type decides, as in rd-vanilla's R_AddEntitySurfaces
		// (MOD_BRUSH wins over a Ghoul2 instance on the same entity).
		if ( ent.reType == RT_MODEL && ent.hModel > VK_BRUSH_MODEL_HANDLE_BASE )
		{
			out.push_back( &ent );
		}
	}
}

// rd-vanilla's RenderSurfaces walk (tr_ghoul2.cpp): from the instance's
// mSurfaceRoot down the hierarchy, a surface draws when its flags - the
// .glm default, or the instance's override (the last mSlist entry for it,
// like G2_FindOverrideSurface) - are 0, and NODESCENDANTS hides everything
// below it. A severed limb (G2API_SetRootSurface) draws only its subtree.
static void VK_GetGhoul2VisibleSurfaces( const VulkanGhoul2Model &model, const CGhoul2Info &ghlInfo, std::vector<char> &visible )
{
	const int numSurfaces = (int)model.surfaceFlags.size();
	visible.assign( numSurfaces, 0 );
	std::vector<int> overrides( numSurfaces, -1 );
	for ( const surfaceInfo_t &entry : ghlInfo.mSlist )
	{
		if ( entry.surface >= 0 && entry.surface < numSurfaces )
		{
			overrides[entry.surface] = entry.offFlags;
		}
	}
	const int root = ( ghlInfo.mSurfaceRoot >= 0 && ghlInfo.mSurfaceRoot < numSurfaces ) ? ghlInfo.mSurfaceRoot : 0;
	std::vector<std::pair<int, int>> stack = { { root, 0 } };
	// Depth-first in child order; the order doesn't matter for a set.
	while ( !stack.empty() )
	{
		const int surf = stack.back().first;
		const int depth = stack.back().second;
		stack.pop_back();
		if ( surf < 0 || surf >= numSurfaces || depth > 256 )
		{
			continue;
		}
		const unsigned int offFlags = overrides[surf] >= 0 ? (unsigned int)overrides[surf] : model.surfaceFlags[surf];
		if ( !offFlags )
		{
			visible[surf] = 1;
		}
		if ( offFlags & G2SURFACEFLAG_NODESCENDANTS )
		{
			continue;
		}
		if ( (size_t)surf < model.surfaceChildren.size() )
		{
			for ( int child : model.surfaceChildren[surf] )
			{
				stack.push_back( { child, depth + 1 } );
			}
		}
	}
}

// The scene viewport (RE_RenderScene sets it, tr_world.cpp), so a model
// entity's depth range can be narrowed the way rd-vanilla's
// RB_RenderDrawSurfList does with glDepthRange: RF_DEPTHHACK draws in
// [0, 0.3] (the first-person view weapon, so it never pokes into a wall
// the player stands at) and RF_NODEPTH in [0, 0] (seen through walls).
static VkViewport s_sceneViewport;
static float s_sceneViewportMaxDepth = 1.0f;

void VK_SetSceneViewport( const VkViewport &viewport )
{
	s_sceneViewport = viewport;
	s_sceneViewportMaxDepth = viewport.maxDepth;
}

static void VK_ApplyEntityDepthRange( VkCommandBuffer cmd, int renderfx )
{
	const float range = ( renderfx & RF_NODEPTH ) ? 0.0f : ( renderfx & RF_DEPTHHACK ) ? 0.3f : 1.0f;
	const float maxDepth = s_sceneViewport.minDepth + range * ( s_sceneViewport.maxDepth - s_sceneViewport.minDepth );
	if ( maxDepth == s_sceneViewportMaxDepth )
	{
		return;
	}
	VkViewport viewport = s_sceneViewport;
	viewport.maxDepth = maxDepth;
	vkCmdSetViewport( cmd, 0, 1, &viewport );
	s_sceneViewportMaxDepth = maxDepth;
}

// Per-frame space for gore surfaces (VK_DrawGhoul2Gore): blocks of
// host-visible memory per frame in flight, used from the start each frame
// and added to when a frame needs more. Vertices and indices share a block.
struct GoreStreamBlock
{
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	byte *mapped = nullptr;
	VkDeviceSize size = 0;
};
static std::vector<GoreStreamBlock> s_goreBlocks[VK_FRAMES_IN_FLIGHT];
static size_t s_goreBlock = 0;
static VkDeviceSize s_goreCursor = 0;
static uint64_t s_goreFrameSerial = 0;
static const VkDeviceSize GORE_STREAM_BLOCK_SIZE = 256 * 1024;

// bytes from this frame's gore space, 16-byte aligned: the block's buffer,
// the offset in it and the mapped pointer.
static byte *VK_AllocGoreStream( VkDeviceSize bytes, VkBuffer *buffer, VkDeviceSize *offset )
{
	std::vector<GoreStreamBlock> &blocks = s_goreBlocks[vk.currentFrame];
	if ( s_goreFrameSerial != vk.frameSerial )
	{
		s_goreFrameSerial = vk.frameSerial;
		s_goreBlock = 0;
		s_goreCursor = 0;
	}
	bytes = ( bytes + 15 ) & ~(VkDeviceSize)15;
	while ( s_goreBlock < blocks.size() && s_goreCursor + bytes > blocks[s_goreBlock].size )
	{
		s_goreBlock++;
		s_goreCursor = 0;
	}
	if ( s_goreBlock == blocks.size() )
	{
		GoreStreamBlock block;
		block.size = std::max( GORE_STREAM_BLOCK_SIZE, bytes );
		VK_CreateBuffer( block.size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			&block.buffer, &block.memory );
		void *mapped = nullptr;
		vkMapMemory( vk.device, block.memory, 0, block.size, 0, &mapped );
		block.mapped = (byte *)mapped;
		blocks.push_back( block );
		s_goreCursor = 0;
	}
	GoreStreamBlock &block = blocks[s_goreBlock];
	*buffer = block.buffer;
	*offset = s_goreCursor;
	s_goreCursor += bytes;
	return block.mapped + *offset;
}

// The vertices of an entity's MD3: the uploaded ones for frame 0, else the
// two frames blended as in vanilla's LerpMeshVertexes, in this frame's stream.
static void VK_StaticModelVertices( const VulkanStaticModel &model, const refEntity_t &ent, VkBuffer *buffer, VkDeviceSize *offset )
{
	int frame, oldframe;
	VK_StaticModelFrames( model, ent, frame, oldframe );
	const float backlerp = frame == oldframe ? 0.0f : ent.backlerp;
	const size_t numVerts = model.baseVerts.size();
	if ( !numVerts || ( frame == 0 && backlerp == 0.0f ) )
	{
		*buffer = model.vertexBuffer;
		*offset = 0;
		return;
	}
	const md3XyzNormal_t *newVerts = &model.frameVerts[frame * numVerts];
	const md3XyzNormal_t *oldVerts = &model.frameVerts[oldframe * numVerts];
	const float newScale = (float)( MD3_XYZ_SCALE * ( 1.0 - backlerp ) );
	const float oldScale = (float)( MD3_XYZ_SCALE * backlerp );
	WorldVertex *out = (WorldVertex *)VK_AllocGoreStream( numVerts * sizeof( WorldVertex ), buffer, offset );
	for ( size_t i = 0; i < numVerts; i++ )
	{
		WorldVertex v = model.baseVerts[i];
		VK_DecodeLatLong( ( newVerts[i].normal >> 8 ) & 0xff, newVerts[i].normal & 0xff, v.normal );
		for ( int k = 0; k < 3; k++ )
		{
			v.pos[k] = newVerts[i].xyz[k] * newScale;
		}
		if ( backlerp != 0.0f )
		{
			vec3_t oldNormal;
			VK_DecodeLatLong( ( oldVerts[i].normal >> 8 ) & 0xff, oldVerts[i].normal & 0xff, oldNormal );
			for ( int k = 0; k < 3; k++ )
			{
				v.pos[k] += oldVerts[i].xyz[k] * oldScale;
				v.normal[k] = oldNormal[k] * backlerp + v.normal[k] * ( 1.0f - backlerp );
			}
			VectorNormalize( v.normal );
		}
		out[i] = v;
	}
}

static void VK_ShutdownGoreStream( void )
{
	for ( std::vector<GoreStreamBlock> &blocks : s_goreBlocks )
	{
		for ( GoreStreamBlock &block : blocks )
		{
			vkDestroyBuffer( vk.device, block.buffer, nullptr );
			vkFreeMemory( vk.device, block.memory, nullptr );
		}
		blocks.clear();
	}
	s_goreBlock = 0;
	s_goreCursor = 0;
}

// Skin gore (saber wounds, blaster burns): each record's triangles, on the
// skinned vertices of its base surface and with the record's own texture
// coordinates - what vanilla's RB_SurfaceGhoul builds for a gore surface -
// drawn with the record's shader (polygonOffset decals, see marks.shader).
static void VK_DrawGhoul2Gore( VkCommandBuffer cmd, const vkWorldPushConstants_t &push, const ModelLight &light,
	const Ghoul2DrawLod &drawLod, const WorldVertex *skinned, const std::vector<G2CoreGoreDraw> &gore, float timeSeconds )
{
	for ( const G2CoreGoreDraw &g : gore )
	{
		if ( g.surfIndex < 0 || (size_t)g.surfIndex >= drawLod.surfaceVertBase.size() || drawLod.surfaceVertBase[g.surfIndex] < 0 )
		{
			continue;
		}
		const CustomShaderDraw *shader = VK_GetCustomShaderDraw( g.shader );
		if ( !shader || shader->passes.empty() )
		{
			continue;
		}
		const int numVerts = g.data[0];
		const int numIndexes = g.data[1] * 3;
		if ( numVerts <= 0 || numIndexes <= 0 )
		{
			continue;
		}
		const int *baseVerts = g.data + 2;
		const float *texCoords = (const float *)( baseVerts + numVerts ) + 8 * numVerts;
		const int *triangles = (const int *)( texCoords + 2 * numVerts );

		VkBuffer buffer;
		VkDeviceSize vertOffset, indexOffset;
		WorldVertex *verts = (WorldVertex *)VK_AllocGoreStream( sizeof( WorldVertex ) * numVerts, &buffer, &vertOffset );
		VkBuffer indexBuffer;
		uint32_t *indexes = (uint32_t *)VK_AllocGoreStream( sizeof( uint32_t ) * numIndexes, &indexBuffer, &indexOffset );
		const WorldVertex *base = skinned + drawLod.surfaceVertBase[g.surfIndex];
		for ( int v = 0; v < numVerts; v++ )
		{
			WorldVertex &out = verts[v];
			out = base[baseVerts[v]];
			out.uv[0] = texCoords[v * 2 + 0];
			out.uv[1] = texCoords[v * 2 + 1];
		}
		for ( int i = 0; i < numIndexes; i++ )
		{
			indexes[i] = (uint32_t)triangles[i];
		}
		vkCmdBindVertexBuffers( cmd, 0, 1, &buffer, &vertOffset );
		vkCmdBindIndexBuffer( cmd, indexBuffer, indexOffset, VK_INDEX_TYPE_UINT32 );
		VK_DrawModelStagePasses( cmd, push, light, shader->passes, (uint32_t)numIndexes, 0, timeSeconds );
	}
}

static std::vector<refEntity_t> s_distortionEntities;

// Model surfaces that rd-vanilla sorts behind the solid ones, in entity
// order: recorded by VK_DrawGhoul2Entities, drawn by VK_DrawLateModelDraws.
static std::vector<std::function<void( VkCommandBuffer, const float *, const refdef_t * )>> s_lateModelDraws[LATE_COUNT];

// When a late surface of ent is drawn: fading entities follow every effect
// that isn't fading itself (R_AddEntitySurfaces' highest sort bit: debris in
// front of its explosion), those with their own alpha follow everything
// (RB_RenderDrawSurfList's g_postRenders).
static vkLateModels_t VK_LateModelGroup( const refEntity_t &ent )
{
	return ( ent.renderfx & RF_FORCE_ENT_ALPHA ) ? LATE_POST : ( ent.renderfx & RF_ALPHA_FADE ) ? LATE_FADING : LATE_BLENDED;
}

static bool VK_EntityFades( const refEntity_t &ent )
{
	return ( ent.renderfx & ( RF_ALPHA_FADE | RF_FORCE_ENT_ALPHA ) ) != 0;
}

enum modelPart_t
{
	MODEL_ALL,
	MODEL_SOLID,	// the surfaces that sort with the solid ones; records the rest
	MODEL_LATE,		// the rest
};

// The static models' solid surfaces of a scene, drawn after its entities are
// gone through, by pipeline and image: a pipeline change makes the driver
// send all of its state again, and drawn model by model, a forest alternates
// between bark (opaque) and leaves (alpha-tested). The depth test decides
// what is seen, not the order; vanilla sorts by shader, too.
struct SolidModelEntity
{
	vkWorldPushConstants_t push;
	ModelLight light;
	float shaderSeconds;
	VkBuffer vertexBuffer, indexBuffer;
	VkDeviceSize vertexOffset;
};
struct SolidModelDraw
{
	VkPipeline pipeline;
	VkDescriptorSet descriptorSet;
	// In the order they first came up, for an order that doesn't depend on
	// the values of the handles.
	uint32_t pipelineRank, setRank;
	uint32_t entity;	// into s_solidModelEntities
	uint32_t firstIndex, indexCount;
	const std::vector<ModelStagePass> *passes;	// or, if null,
	const GhoulSurfaceDraw *surface;
};
static std::vector<SolidModelEntity> s_solidModelEntities;
static std::vector<SolidModelDraw> s_solidModelDraws;

static void VK_AddSolidModelDraw( VkPipeline pipeline, VkDescriptorSet descriptorSet, uint32_t entity,
	uint32_t firstIndex, uint32_t indexCount, const std::vector<ModelStagePass> *passes, const GhoulSurfaceDraw *surface )
{
	static std::unordered_map<uint64_t, uint32_t> pipelineRanks, setRanks;
	if ( s_solidModelDraws.empty() )
	{
		pipelineRanks.clear();
		setRanks.clear();
	}
	const uint32_t pipelineRank = pipelineRanks.emplace( (uint64_t)pipeline, (uint32_t)pipelineRanks.size() ).first->second;
	const uint32_t setRank = setRanks.emplace( (uint64_t)descriptorSet, (uint32_t)setRanks.size() ).first->second;
	s_solidModelDraws.push_back( { pipeline, descriptorSet, pipelineRank, setRank, entity, firstIndex, indexCount, passes, surface } );
}

static void VK_DrawSolidModels( VkCommandBuffer cmd )
{
	std::stable_sort( s_solidModelDraws.begin(), s_solidModelDraws.end(), []( const SolidModelDraw &a, const SolidModelDraw &b )
	{
		return a.pipelineRank != b.pipelineRank ? a.pipelineRank < b.pipelineRank : a.setRank < b.setRank;
	} );
	uint32_t entity = UINT32_MAX;
	VkBuffer vertexBuffer = VK_NULL_HANDLE, indexBuffer = VK_NULL_HANDLE;
	VkDeviceSize vertexOffset = 0;
	VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
	s_countStaticModel = true;
	for ( const SolidModelDraw &draw : s_solidModelDraws )
	{
		SolidModelEntity &ent = s_solidModelEntities[draw.entity];
		if ( draw.entity != entity )
		{
			entity = draw.entity;
			s_modelPushStale = true;	// another entity's are pushed
		}
		if ( ent.vertexBuffer != vertexBuffer || ent.vertexOffset != vertexOffset || ent.indexBuffer != indexBuffer )
		{
			vertexBuffer = ent.vertexBuffer;
			vertexOffset = ent.vertexOffset;
			indexBuffer = ent.indexBuffer;
			vkCmdBindVertexBuffers( cmd, 0, 1, &ent.vertexBuffer, &ent.vertexOffset );
			vkCmdBindIndexBuffer( cmd, ent.indexBuffer, 0, VK_INDEX_TYPE_UINT32 );
			VK_DebugBuffers( ent.vertexBuffer, ent.vertexOffset, ent.indexBuffer );
			VK_CountModelState( 2 );
		}
		if ( draw.passes )
		{
			VK_DrawModelStagePasses( cmd, ent.push, ent.light, *draw.passes, draw.indexCount, draw.firstIndex, ent.shaderSeconds );
			descriptorSet = VK_NULL_HANDLE;
			continue;
		}
		VK_SetModelSurfaceState( cmd, ent.push, ent.light, *draw.surface );
		if ( draw.descriptorSet != descriptorSet )
		{
			descriptorSet = draw.descriptorSet;
			vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipelineLayout, 0, 1, &draw.descriptorSet, 0, nullptr );
			VK_CountModelState();
		}
		vkCmdDrawIndexed( cmd, draw.indexCount, 1, draw.firstIndex, 0, 0 );
		VK_DebugDraw( DEBUG_VERTEX_WORLD, ent.push.mvp, draw.firstIndex, draw.indexCount, 0, !draw.surface->twoSided );
		VK_CountModelDraw();
	}
	s_countStaticModel = false;
	s_solidModelDraws.clear();
	s_solidModelEntities.clear();
}

// A static (.md3) model entity - see VulkanStaticModel's comment (this
// file) for what this is and the confirmed real-world case it fixes
// (vjun1's cockpit interior). Reuses the exact same entity-matrix/push-
// constant/world-pipeline draw shape the Ghoul2 path uses, just against one
// shared vertex/index buffer instead of a per-instance skin slot - see
// VK_LoadMD3Model's comment for why no skinning is needed here.
// stageImageOverride: replaces the custom shader's stage images (the
// RF_DISTORTION screen copy). False if there was nothing to draw.
static bool VK_DrawStaticModelEntity( VkCommandBuffer cmd, const float *mvp, const refdef_t *fd, const refEntity_t &ent,
	VkDescriptorSet stageImageOverride, modelPart_t part = MODEL_ALL )
{
	// The entity's shader time, as vanilla's backEnd.refdef.floatTime for
	// it: the scene's time less the entity's shaderTime (an effect's start).
	const float shaderSeconds = fd->time * 0.001f - ent.shaderTime;
	int modelIndex = ent.hModel - VK_STATIC_MODEL_HANDLE_BASE;
	if ( modelIndex <= 0 || (size_t)modelIndex >= s_staticModels.size() )
	{
		return false;
	}
	const VulkanStaticModel &model = VK_StaticModelLod( s_staticModels[modelIndex], ent );
	if ( model.surfaces.empty() )
	{
		return false;
	}
	// customShader: its stages on every surface (deforms aren't
	// applied - static models share one vertex buffer).
	const CustomShaderDraw *staticCustom = ent.customShader ? VK_GetCustomShaderDraw( ent.customShader ) : nullptr;
	auto isLate = [&]( const GhoulSurfaceDraw &surface )
	{
		return VK_EntityFades( ent ) || ( staticCustom ? staticCustom->late : surface.late );
	};
	float staticModel_[16] = {};
	staticModel_[0] = ent.axis[0][0]; staticModel_[4] = ent.axis[1][0]; staticModel_[8] = ent.axis[2][0]; staticModel_[12] = ent.origin[0];
	staticModel_[1] = ent.axis[0][1]; staticModel_[5] = ent.axis[1][1]; staticModel_[9] = ent.axis[2][1]; staticModel_[13] = ent.origin[1];
	staticModel_[2] = ent.axis[0][2]; staticModel_[6] = ent.axis[1][2]; staticModel_[10] = ent.axis[2][2]; staticModel_[14] = ent.origin[2];
	staticModel_[15] = 1.0f;
	float staticEntityMvp[16];
	VK_MultiplyMatrix( staticModel_, mvp, staticEntityMvp );
	if ( VK_BoxOutsideView( staticEntityMvp, model.drawMins, model.drawMaxs ) )
	{
		vk_pc.modelsCulled++;
		return false;
	}
	vk_pc.models++;

	if ( part == MODEL_SOLID )
	{
		const size_t late = std::count_if( model.surfaces.begin(), model.surfaces.end(), isLate );
		if ( late )
		{
			s_lateModelDraws[VK_LateModelGroup( ent )].push_back( [ent]( VkCommandBuffer lateCmd, const float *lateMvp, const refdef_t *lateFd )
			{
				VK_DrawStaticModelEntity( lateCmd, lateMvp, lateFd, ent, VK_NULL_HANDLE, MODEL_LATE );
			} );
		}
		if ( late == model.surfaces.size() )
		{
			return true;
		}
	}


	// Same push-constant shape/reasoning as the Ghoul2 branch below
	// (no baked lightmap, so camPos.w=1.0 not world geometry's 2.0;
	// fogged like any entity - VK_SetEntityFogPush, tr_world.cpp).
	vkWorldPushConstants_t staticPush = {};
	memcpy( staticPush.mvp, staticEntityMvp, sizeof( staticEntityMvp ) );
	staticPush.camPos[3] = 0.0f; // texture matrix m1 (see world.vert)
	// Vanilla's R_ComputeFogNum: the frame's localOrigin added to the
	// entity's origin unrotated ("FIXME: non-normalized axis issues").
	float fogCenter[3] = { ent.origin[0], ent.origin[1], ent.origin[2] };
	float fogRadius = 0.0f;
	if ( !model.frameSpheres.empty() )
	{
		int frame, oldframe;
		VK_StaticModelFrames( model, ent, frame, oldframe );
		frame = (size_t)frame < model.frameSpheres.size() ? frame : 0;
		const std::array<float, 4> &sphere = model.frameSpheres[frame];
		VectorAdd( fogCenter, sphere.data(), fogCenter );
		fogRadius = sphere[3];
	}
	VK_SetEntityFogPush( fd, ent, fogCenter, fogRadius, staticPush );
	const float lightDirLength = VK_SetEntityLightingPush( fd, ent, staticPush );
	const ModelLight staticLight = VK_MakeModelLight( staticPush, ent, fd, lightDirLength );
	// Identity, not zero-init's 0,0 - see vkWorldPushConstants_t's
	// own comment (tr_local.h). tcMod scale isn't wired up for
	// static (.md3) models, same scope as tcMod scroll.
	staticPush.uvScale[0] = 1.0f;
	staticPush.uvScale[1] = 1.0f;
	VkBuffer vertexBuffer;
	VkDeviceSize vertexOffset;
	VK_StaticModelVertices( model, ent, &vertexBuffer, &vertexOffset );
	if ( part == MODEL_SOLID && !( ent.renderfx & ( RF_DEPTHHACK | RF_NODEPTH ) ) )
	{
		// Drawn by VK_DrawSolidModels.
		const uint32_t entity = (uint32_t)s_solidModelEntities.size();
		s_solidModelEntities.push_back( { staticPush, staticLight, shaderSeconds, vertexBuffer, model.indexBuffer, vertexOffset } );
		vk.statsModelEntities++;
		if ( staticCustom )
		{
			if ( !staticCustom->passes.empty() )
			{
				const GhoulSurfaceDraw &last = model.surfaces.back();
				const uint32_t first = model.surfaces.front().firstIndex;
				VK_AddSolidModelDraw( staticCustom->passes[0].pipeline, staticCustom->passes[0].descriptorSet, entity,
					first, last.firstIndex + last.indexCount - first, &staticCustom->passes, nullptr );
			}
			return true;
		}
		for ( const GhoulSurfaceDraw &surface : model.surfaces )
		{
			if ( isLate( surface ) )
			{
				continue;
			}
			const bool passes = !surface.stagePasses.empty();
			VK_AddSolidModelDraw( passes ? surface.stagePasses[0].pipeline : VK_ModelSurfacePipeline( staticLight, surface ),
				passes ? surface.stagePasses[0].descriptorSet : surface.descriptorSet, entity,
				surface.firstIndex, surface.indexCount, passes ? &surface.stagePasses : nullptr, &surface );
		}
		return true;
	}
	vkCmdPushConstants( cmd, vk.worldPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
		0, sizeof( staticPush ), &staticPush );
	s_modelPushStale = false;
	s_countStaticModel = true;
	vk.statsModelEntities++;
	VK_CountModelState( 3 );

	vkCmdBindVertexBuffers( cmd, 0, 1, &vertexBuffer, &vertexOffset );
	vkCmdBindIndexBuffer( cmd, model.indexBuffer, 0, VK_INDEX_TYPE_UINT32 );
	VK_DebugBuffers( vertexBuffer, vertexOffset, model.indexBuffer );
	std::vector<ModelStagePass> overridden;
	if ( staticCustom && stageImageOverride )
	{
		// RF_DISTORTION: the custom shader's stages with the screen copy as
		// their image, as vanilla binds tr.screenImage over the stage's.
		overridden = staticCustom->passes;
		for ( ModelStagePass &pass : overridden )
		{
			pass.descriptorSet = stageImageOverride;
			pass.animFrames.clear();
		}
	}
	const std::vector<ModelStagePass> *customPasses = staticCustom ? ( stageImageOverride ? &overridden : &staticCustom->passes ) : nullptr;
	if ( staticCustom )
	{
		// One shader on every surface: all of the model's indexes (they
		// follow on, see VK_LoadMD3Model) in one draw per stage, as
		// rd-vanilla's one tess for them.
		const GhoulSurfaceDraw &last = model.surfaces.back();
		const uint32_t first = model.surfaces.front().firstIndex;
		VK_DrawModelStagePasses( cmd, staticPush, staticLight, *customPasses, last.firstIndex + last.indexCount - first, first,
			shaderSeconds );
		s_countStaticModel = false;
		return true;
	}
	for ( const GhoulSurfaceDraw &surface : model.surfaces )
	{
		if ( part != MODEL_ALL && isLate( surface ) != ( part == MODEL_LATE ) )
		{
			continue;
		}
		if ( !surface.stagePasses.empty() )
		{
			VK_DrawModelStagePasses( cmd, staticPush, staticLight, surface.stagePasses, surface.indexCount, surface.firstIndex,
				shaderSeconds );
			continue;
		}
		if ( vk.glowPass && !surface.glow )
		{
			continue;
		}
		VK_SetModelSurfaceState( cmd, staticPush, staticLight, surface );
		vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipelineLayout,
			0, 1, &surface.descriptorSet, 0, nullptr );
		vkCmdDrawIndexed( cmd, surface.indexCount, 1, surface.firstIndex, 0, 0 );
		VK_DebugDraw( DEBUG_VERTEX_WORLD, staticPush.mvp, surface.firstIndex, surface.indexCount, 0, !surface.twoSided );
		VK_CountModelState();
		VK_CountModelDraw();
	}
	s_countStaticModel = false;
	return true;
}

// RF_DISTORTION entities (the force push refraction, CG_ForcePushRefraction),
// after everything else in the scene, as vanilla's post-render pass in
// RB_RenderDrawSurfList: for each, the square of the screen around its
// origin (e.radius pixels, the region vanilla picks - including its x
// mirrored about the screen centre) is copied into the screen image, and the
// entity is drawn with that image in place of its shader stage's.
void VK_DrawDistortionEntities( const float *mvp, const refdef_t *fd, const VkViewport &viewport, const VkRect2D &scissor )
{
	if ( s_distortionEntities.empty() || !vk.frameActive )
	{
		s_distortionEntities.clear();
		return;
	}
	if ( !s_screenImage )
	{
		std::vector<byte> black( 256 * 256 * 4, 0 );
		image_t *img = new image_t();
		img->name = "*screen";
		VK_UploadImage( img, black.data(), 256, 256, false, true );
		vk.images.push_back( img );
		s_screenImage = img;
	}
	const VkDescriptorSet screenSet = VK_GetModelStageDescriptorSet( s_screenImage, false );
	const int vidWidth = (int)vk.swapchainExtent.width, vidHeight = (int)vk.swapchainExtent.height;
	for ( const refEntity_t &ent : s_distortionEntities )
	{
		// R_WorldCoordToScreenCoord (tr_backend.cpp).
		vec3_t local;
		VectorSubtract( ent.origin, fd->vieworg, local );
		const float tx = DotProduct( local, fd->viewaxis[1] );
		const float ty = DotProduct( local, fd->viewaxis[2] );
		const float tz = DotProduct( local, fd->viewaxis[0] );
		const int rad = (int)ent.radius;
		if ( tz >= 0.01f && rad > 0 && rad <= vidWidth && rad <= vidHeight )
		{
			const float xcenter = vidWidth / 2, ycenter = vidHeight / 2;
			const int sx = (int)( xcenter + xcenter / tz * ( 90.0f / fd->fov_x ) * tx );
			const int sy = (int)( ycenter - ycenter / tz * ( 90.0f / fd->fov_y ) * ty );
			// Vanilla's qglCopyTexImage2D rectangle, in GL's bottom-up
			// coordinates, clamped as there.
			int cX = vidWidth - sx - rad / 2;
			int cY = vidHeight - sy - rad / 2;
			if ( cX + rad > vidWidth ) cX = vidWidth - rad; else if ( cX < 0 ) cX = 0;
			if ( cY + rad > vidHeight ) cY = vidHeight - rad; else if ( cY < 0 ) cY = 0;
			VK_CaptureScreenRegion( cX, vidHeight - cY - rad, rad, rad, s_screenImage, viewport, scissor );
		}
		// Behind the view, vanilla draws with the previous capture.
		VK_ApplyEntityDepthRange( vk.activeCommandBuffer, ent.renderfx );
		VK_DrawStaticModelEntity( vk.activeCommandBuffer, mvp, fd, ent, screenSet );
	}
	VK_ApplyEntityDepthRange( vk.activeCommandBuffer, 0 );
	s_distortionEntities.clear();
}

// ---------------------------------------------------------------------------
// Stencil shadows (cg_shadows 2): rd-vanilla's RB_DoShadowTessEnd /
// R_RenderShadowEdges / RB_ShadowFinish (tr_shadows.cpp). Per shadow-casting
// (opaque) visible surface of a Ghoul2 entity with RF_SHADOW_PLANE: every
// vertex is pushed down to the ground along a mostly vertical light
// direction (the entity's horizontal light direction * 0.3, plus straight
// down), by its height above the entity's shadowPlane plus 16; for each
// triangle facing that direction, its three edges become quads between the
// vertex and its pushed copy, and the triangle and its pushed copy are the
// caps (_STENCIL_REVERSE). Interior edges come twice, in opposite
// directions, and cancel in the stencil. All of a scene's volumes are drawn
// after its entities (VK_DrawStencilShadows), then the stencil-marked pixels
// are darkened once - so overlapping shadows don't darken twice.
// ---------------------------------------------------------------------------
static std::vector<PolyVertex> s_shadowVerts;

static cvar_t *VK_ShadowsCvar( void )
{
	static cvar_t *cg_shadows = ri.Cvar_Get( "cg_shadows", "1", 0 );	// vanilla's r_shadows
	return cg_shadows;
}

static bool VK_StencilShadowsOn( void )
{
	return vk.depthHasStencil && VK_ShadowsCvar()->integer == 2;
}

// ---------------------------------------------------------------------------
// Projected shadows (cg_shadows 3): rd-vanilla's projectionShadow surfaces
// (R_AddGhoulSurfaces adds one per opaque surface of an entity with
// RF_SHADOW_PLANE) and RB_ProjectionShadowDeform: each vertex, in the
// model's space, slides along the entity's light direction (also in its
// space) down onto its shadowPlane, and the flattened surface is drawn
// solid black. The light is steepened to at least 0.5 against the ground
// so the shadow stays short. Drawn with the scene's other shadows
// (VK_DrawStencilShadows).
// ---------------------------------------------------------------------------
static std::vector<PolyVertex> s_projShadowVerts;

static bool VK_ProjectionShadowsOn( void )
{
	return VK_ShadowsCvar()->integer == 3;
}

static void VK_AddGhoul2ProjectionShadow( const Ghoul2DrawLod &drawLod, const WorldVertex *verts,
	const std::vector<char> &visibleSurfaces, const refEntity_t &ent, const float localLightDir[3] )
{
	// The entity's light direction in its own space (vanilla's
	// ent->lightDir, which R_SetupEntityLighting stores model-relative).
	vec3_t lightDir = { localLightDir[0], localLightDir[1], localLightDir[2] };
	// World up in the model's space, and the origin's height over the plane.
	const vec3_t ground = { ent.axis[0][2], ent.axis[1][2], ent.axis[2][2] };
	const float groundDist = ent.origin[2] - ent.shadowPlane;
	float d = DotProduct( lightDir, ground );
	if ( d < 0.5f )
	{
		VectorMA( lightDir, 0.5f - d, ground, lightDir );
		d = DotProduct( lightDir, ground );
	}
	d = 1.0f / d;
	const vec3_t light = { lightDir[0] * d, lightDir[1] * d, lightDir[2] * d };
	for ( const GhoulSurfaceDraw &surface : drawLod.surfaces )
	{
		if ( !surface.shadowCaster || surface.surfIndex < 0 || surface.surfIndex >= (int)visibleSurfaces.size()
			|| !visibleSurfaces[surface.surfIndex] || surface.firstIndex + surface.indexCount > drawLod.cpuIndices.size() )
		{
			continue;
		}
		for ( uint32_t t = 0; t < surface.indexCount; t++ )
		{
			const float *xyz = verts[drawLod.cpuIndices[surface.firstIndex + t]].pos;
			const float h = DotProduct( xyz, ground ) + groundDist;
			const float p[3] = { xyz[0] - light[0] * h, xyz[1] - light[1] * h, xyz[2] - light[2] * h };
			PolyVertex v = {};
			for ( int k = 0; k < 3; k++ )
			{
				v.pos[k] = ent.origin[k] + p[0] * ent.axis[0][k] + p[1] * ent.axis[1][k] + p[2] * ent.axis[2][k];
			}
			// rgbGen wave square 0 0 0 0: black.
			v.color[3] = 1.0f;
			s_projShadowVerts.push_back( v );
		}
	}
}

// rd-vanilla's bInShadowRange: an entity farther along the view than
// r_shadowRange casts no shadow (unless it's the personal model).
static bool VK_InShadowRange( const refdef_t *fd, const refEntity_t &ent )
{
	static cvar_t *r_shadowRange = ri.Cvar_Get( "r_shadowRange", "1000", CVAR_ARCHIVE_ND );
	vec3_t d;
	VectorSubtract( ent.origin, fd->vieworg, d );
	return DotProduct( d, fd->viewaxis[0] ) < r_shadowRange->value;
}

static void VK_AddGhoul2ShadowVolume( const Ghoul2DrawLod &drawLod, const WorldVertex *verts, const std::vector<char> &visibleSurfaces,
	const refEntity_t &ent, const float localLightDir[3] )
{
	vec3_t entLight = { localLightDir[0], localLightDir[1], 0.0f };
	VectorNormalize( entLight );
	const vec3_t lightDir = { entLight[0] * 0.3f, entLight[1] * 0.3f, 1.0f };
	auto shadowOf = [&]( const float *xyz, float out[3] )
	{
		// Vanilla: worldxyz = xyz + the entity origin (axes not applied).
		const float groundDist = xyz[2] + ent.origin[2] - ent.shadowPlane + 16.0f;
		VectorMA( xyz, -groundDist, lightDir, out );
	};
	auto emit = [&]( const float *p )
	{
		PolyVertex v = {};
		for ( int k = 0; k < 3; k++ )
		{
			v.pos[k] = ent.origin[k] + p[0] * ent.axis[0][k] + p[1] * ent.axis[1][k] + p[2] * ent.axis[2][k];
		}
		v.color[0] = v.color[1] = v.color[2] = v.color[3] = 1.0f;
		s_shadowVerts.push_back( v );
	};
	for ( const GhoulSurfaceDraw &surface : drawLod.surfaces )
	{
		if ( !surface.shadowCaster || surface.surfIndex < 0 || surface.surfIndex >= (int)visibleSurfaces.size()
			|| !visibleSurfaces[surface.surfIndex] || surface.firstIndex + surface.indexCount > drawLod.cpuIndices.size() )
		{
			continue;
		}
		for ( uint32_t t = 0; t + 2 < surface.indexCount; t += 3 )
		{
			const uint32_t *tri = &drawLod.cpuIndices[surface.firstIndex + t];
			const float *v[3] = { verts[tri[0]].pos, verts[tri[1]].pos, verts[tri[2]].pos };
			vec3_t d1, d2, normal;
			VectorSubtract( v[1], v[0], d1 );
			VectorSubtract( v[2], v[0], d2 );
			CrossProduct( d1, d2, normal );
			if ( DotProduct( normal, lightDir ) <= 0 )
			{
				continue;
			}
			float sv[3][3];
			for ( int k = 0; k < 3; k++ )
			{
				shadowOf( v[k], sv[k] );
			}
			for ( int e = 0; e < 3; e++ )
			{
				const int a = e, b = ( e + 1 ) % 3;
				// GL_TRIANGLE_STRIP v_a, s_a, v_b, s_b.
				emit( v[a] ); emit( sv[a] ); emit( v[b] );
				emit( v[b] ); emit( sv[a] ); emit( sv[b] );
			}
			emit( v[0] ); emit( v[1] ); emit( v[2] );
			emit( sv[2] ); emit( sv[1] ); emit( sv[0] );
		}
	}
}

static void VK_DrawProjectionShadows( const float *mvp )
{
	if ( s_projShadowVerts.empty() || !vk.frameActive )
	{
		s_projShadowVerts.clear();
		return;
	}
	VkCommandBuffer cmd = vk.activeCommandBuffer;
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceSize offset = 0;
	const VkDeviceSize bytes = sizeof( PolyVertex ) * s_projShadowVerts.size();
	byte *dst = VK_AllocGoreStream( bytes, &buffer, &offset );
	memcpy( dst, s_projShadowVerts.data(), bytes );
	vkPolyPushConstants_t push;
	VK_PolyPushIdentity( push, mvp );
	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_GetProjectionShadowPipeline() );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.polyPipelineLayout, 0, 1, &vk.whiteImage->descriptorSet, 0, nullptr );
	vkCmdBindVertexBuffers( cmd, 0, 1, &buffer, &offset );
	vkCmdPushConstants( cmd, vk.polyPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof( push ), &push );
	vkCmdDraw( cmd, (uint32_t)s_projShadowVerts.size(), 1, 0, 0 );
	vk.lastBoundPipeline = VK_NULL_HANDLE;
	s_projShadowVerts.clear();
}

void VK_DrawStencilShadows( const float *mvp )
{
	VK_DrawProjectionShadows( mvp );
	if ( s_shadowVerts.empty() || !vk.frameActive )
	{
		s_shadowVerts.clear();
		return;
	}
	VkCommandBuffer cmd = vk.activeCommandBuffer;
	// The volumes, then RB_ShadowFinish's quad over the view, in one stream
	// allocation.
	static const float quad[6][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, -1 }, { 1, 1 }, { -1, 1 } };
	const size_t volumeCount = s_shadowVerts.size();
	for ( const auto &q : quad )
	{
		PolyVertex v = {};
		v.pos[0] = q[0];
		v.pos[1] = q[1];
		v.color[3] = 0.5f;	// black at alpha 0.5
		s_shadowVerts.push_back( v );
	}
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceSize offset = 0;
	byte *dst = VK_AllocGoreStream( s_shadowVerts.size() * sizeof( PolyVertex ), &buffer, &offset );
	memcpy( dst, s_shadowVerts.data(), s_shadowVerts.size() * sizeof( PolyVertex ) );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.polyPipelineLayout, 0, 1, &vk.whiteImage->descriptorSet, 0, nullptr );
	vkCmdBindVertexBuffers( cmd, 0, 1, &buffer, &offset );

	vkPolyPushConstants_t push;
	VK_PolyPushIdentity( push, mvp );
	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_GetShadowVolumePipeline() );
	vkCmdPushConstants( cmd, vk.polyPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof( push ), &push );
	vkCmdDraw( cmd, (uint32_t)volumeCount, 1, 0, 0 );

	static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	VK_PolyPushIdentity( push, identity );
	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_GetShadowFinishPipeline() );
	vkCmdPushConstants( cmd, vk.polyPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof( push ), &push );
	vkCmdDraw( cmd, 6, 1, (uint32_t)volumeCount, 0 );
	vk.lastBoundPipeline = VK_NULL_HANDLE;
	s_shadowVerts.clear();
}

// The cloak refraction: rd-vanilla's RB_CaptureScreenImage +
// RB_DistortionFill (tr_shadows.cpp), once a scene's cloaked surfaces have
// marked the stencil. The centre of the screen - the largest power of two
// up to 2048 that fits each way, 512x512 at 800x600 - is copied, then
// drawn over the whole view where the stencil is set, its texture
// coordinates slowly stretching with time (or by vk_distortionStretch): an
// opaque pass, then (without overrides) a second one blended at alpha 0.5
// (or the "negate" blend). In vanilla's own ortho projection, which puts
// the top edge 32 pixels below the screen's.

void VK_DrawDistortionFill( const refdef_t *fd, const VkViewport &viewport, const VkRect2D &scissor )
{
	if ( !s_distortionStencilled || !vk.frameActive )
	{
		s_distortionStencilled = false;
		return;
	}
	s_distortionStencilled = false;
	const int vidWidth = (int)vk.swapchainExtent.width, vidHeight = (int)vk.swapchainExtent.height;
	int radX = std::min( 2048, vk.glConfig.maxTextureSize ), radY = radX;
	while ( vidWidth < radX ) radX /= 2;
	while ( vidHeight < radY ) radY /= 2;
	if ( !s_distortionImage || s_distortionImage->width != radX || s_distortionImage->height != radY )
	{
		// Kept in vk.images (freed with them); a new size gets a new image.
		std::vector<byte> black( (size_t)radX * radY * 4, 0 );
		if ( s_distortionImage ) s_distortionImage->retired = true;
		s_distortionImage = new image_t();
		s_distortionImage->name = "*distortion";
		VK_UploadImage( s_distortionImage, black.data(), radX, radY, false, true );
		vk.images.push_back( s_distortionImage );
	}
	// GL's bottom-up rectangle, clamped as vanilla, then top-down.
	int cX = vidWidth / 2 - radX / 2, cY = vidHeight / 2 - radY / 2;
	if ( cX + radX > vidWidth ) cX = vidWidth - radX; else if ( cX < 0 ) cX = 0;
	if ( cY + radY > vidHeight ) cY = vidHeight - radY; else if ( cY < 0 ) cY = 0;
	VK_CaptureScreenRegion( cX, vidHeight - cY - radY, radX, radY, s_distortionImage, viewport, scissor );
	VkCommandBuffer cmd = vk.activeCommandBuffer;

	const float t = (float)fd->time;
	auto quad = [&]( float alpha, float spost, float spost2, PolyVertex *v )
	{
		// glOrtho( 0, W, H, 32, -1, 1 ): x 0..W -> -1..1, y H -> -1, 32 -> 1.
		const float x[4] = { 0, 0, (float)vidWidth, (float)vidWidth };
		const float y[4] = { 0, (float)vidHeight, (float)vidHeight, 0 };
		const float s[4] = { spost2, spost2, 1 - spost2, 1 - spost2 };
		const float tc[4] = { 1 - spost, spost, spost, 1 - spost };
		PolyVertex c[4];
		for ( int i = 0; i < 4; i++ )
		{
			c[i] = {};
			c[i].pos[0] = 2.0f * x[i] / vidWidth - 1.0f;
			c[i].pos[1] = 2.0f * ( y[i] - vidHeight ) / ( 32.0f - vidHeight ) - 1.0f;
			c[i].uv[0] = s[i];
			c[i].uv[1] = tc[i];
			c[i].color[0] = c[i].color[1] = c[i].color[2] = 1.0f;
			c[i].color[3] = alpha;
		}
		const int order[6] = { 0, 1, 2, 0, 2, 3 };
		for ( int i = 0; i < 6; i++ )
		{
			v[i] = c[order[i]];
		}
	};
	PolyVertex verts[12];
	float spost, spost2;
	if ( vk_distortionStretch )
	{
		spost = spost2 = vk_distortionStretch;
	}
	else
	{
		spost = fabsf( sinf( t * 0.0005f ) ) * 0.2f;
		spost2 = fabsf( sinf( t * 0.0005f ) ) * 0.08f;
	}
	const float alpha = vk_distortionAlpha;
	quad( alpha, spost, spost2, verts );
	const bool second = vk_distortionAlpha == 1.0f && vk_distortionStretch == 0.0f;
	float alpha2 = 0.5f;
	if ( second )
	{
		alpha2 = vk_distortionNegate ? 0.8f : 0.5f;
		quad( alpha2, fabsf( sinf( t * 0.0008f ) ) * 0.08f, fabsf( sinf( t * 0.0008f ) ) * 0.2f, verts + 6 );
	}
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceSize offset = 0;
	byte *dst = VK_AllocGoreStream( sizeof( verts ), &buffer, &offset );
	memcpy( dst, verts, sizeof( verts ) );
	static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	vkPolyPushConstants_t push;
	VK_PolyPushIdentity( push, identity );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.polyPipelineLayout, 0, 1, &s_distortionImage->descriptorSet, 0, nullptr );
	vkCmdBindVertexBuffers( cmd, 0, 1, &buffer, &offset );
	vkCmdPushConstants( cmd, vk.polyPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof( push ), &push );
	// GLS_SRCBLEND_SRC_ALPHA|GLS_DSTBLEND_SRC_ALPHA, or no blending at 1.0.
	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, alpha != 1.0f
		? VK_GetStencilFillPipeline( true, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA )
		: VK_GetStencilFillPipeline( false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO ) );
	vkCmdDraw( cmd, 6, 1, 0, 0 );
	if ( second )
	{
		vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk_distortionNegate
			? VK_GetStencilFillPipeline( true, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR )
			: VK_GetStencilFillPipeline( true, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA ) );
		vkCmdDraw( cmd, 6, 1, 6, 0 );
	}
	vk.lastBoundPipeline = VK_NULL_HANDLE;
}

// ---- Dynamic glow ----------------------------------------------------------
// rd-vanilla's r_DynamicGlow (RB_DrawSurfs, tr_backend.cpp): after a scene
// with a world, the scene is copied away, the view cleared to black and the
// scene drawn again with only its `glow` stages (keeping the depth buffer,
// so walls still hide glows behind them). That is copied, then blurred at
// r_DynamicGlowWidth x Height (320x240) in r_DynamicGlowPasses passes in the
// view's bottom-left corner, each of four taps at the corners of a square
// that grows by r_DynamicGlowDelta texels per pass, weighted by
// r_DynamicGlowIntensity / 4 (so each pass also brightens by the
// intensity), and copied back. Last the scene copy is drawn back and the
// blur added over it, softly (GL_ONE, GL_ONE_MINUS_SRC_COLOR) with
// r_DynamicGlowSoft, else plainly; r_DynamicGlow 2 shows the blur alone.
// The copies are vanilla's GL convention (bottom row first,
// VK_CaptureScreenRegion), so the texture coordinates are vanilla's.
static image_t *VK_GlowImage( image_t *&img, int w, int h, const char *name )
{
	if ( !img || img->width != w || img->height != h )
	{
		// In vk.images (freed with them); a new size gets a new image.
		std::vector<byte> black( (size_t)w * h * 4, 0 );
		if ( img ) img->retired = true;
		img = new image_t();
		img->name = name;
		VK_UploadImage( img, black.data(), w, h, false, true );
		vk.images.push_back( img );
	}
	return img;
}

// A quad over the whole viewport in the poly vertex format: top-left takes
// texture (0,1), as the copies' bottom row comes first.
static void VK_GlowQuad( VkCommandBuffer cmd )
{
	static const float corners[6][4] = {
		{ -1, -1, 0, 1 }, { 1, -1, 1, 1 }, { 1, 1, 1, 0 },
		{ -1, -1, 0, 1 }, { 1, 1, 1, 0 }, { -1, 1, 0, 0 } };
	PolyVertex v[6];
	for ( int i = 0; i < 6; i++ )
	{
		v[i] = {};
		v[i].pos[0] = corners[i][0];
		v[i].pos[1] = corners[i][1];
		v[i].uv[0] = corners[i][2];
		v[i].uv[1] = corners[i][3];
		v[i].color[0] = v[i].color[1] = v[i].color[2] = v[i].color[3] = 1.0f;
	}
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceSize offset = 0;
	byte *dst = VK_AllocGoreStream( sizeof( v ), &buffer, &offset );
	memcpy( dst, v, sizeof( v ) );
	vkCmdBindVertexBuffers( cmd, 0, 1, &buffer, &offset );
	vkCmdDraw( cmd, 6, 1, 0, 0 );
}

static void VK_GlowSetViewport( VkCommandBuffer cmd, const VkRect2D &rect )
{
	const VkViewport viewport = { (float)rect.offset.x, (float)rect.offset.y, (float)rect.extent.width, (float)rect.extent.height, 0.0f, 1.0f };
	vkCmdSetViewport( cmd, 0, 1, &viewport );
	vkCmdSetScissor( cmd, 0, 1, &rect );
}

static void VK_GlowClear( VkCommandBuffer cmd, const VkRect2D &rect )
{
	VkClearAttachment clear = {};
	clear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	clear.colorAttachment = 0;
	clear.clearValue.color = { { 0.0f, 0.0f, 0.0f, 0.0f } };
	const VkClearRect clearRect = { rect, 0, 1 };
	vkCmdClearAttachments( cmd, 1, &clear, 1, &clearRect );
}

// The scene's models are plain MD3s whose solid surfaces start with an opaque
// stage: what is behind them doesn't matter, so the sky can come after them.
bool VK_SceneModelsHideSky( void )
{
	for ( const refEntity_t &ent : s_sceneEntities )
	{
		if ( ent.reType != RT_MODEL || ent.hModel > VK_BRUSH_MODEL_HANDLE_BASE )
		{
			continue;
		}
		const int index = ent.hModel - VK_STATIC_MODEL_HANDLE_BASE;
		if ( index <= 0 || (size_t)index >= s_staticModels.size() || ent.customShader || VK_EntityFades( ent ) )
		{
			return false;
		}
		for ( const GhoulSurfaceDraw &surface : s_staticModels[index].surfaces )
		{
			if ( !surface.late && !surface.stagePasses.empty() && surface.stagePasses[0].stage && surface.stagePasses[0].stage->blend )
			{
				return false;
			}
		}
	}
	return true;
}

// Nothing in the lists is drawn regardless of depth (RF_NODEPTH), reads the
// screen (RF_DISTORTION) or leaves its marks in the stencil buffer.
bool VK_SceneFitsScenery( void )
{
	const int out = RF_NODEPTH | RF_DISTORTION | ( VK_StencilShadowsOn() ? RF_SHADOW_PLANE : 0 );
	return std::none_of( s_sceneEntities.begin(), s_sceneEntities.end(),
		[out]( const refEntity_t &ent ) { return ( ent.renderfx & out ) != 0; } );
}

bool VK_DynamicGlowBegin( const VkRect2D &view, const VkViewport &viewport )
{
	if ( !vk.frameActive || !view.extent.width || !view.extent.height )
	{
		return false;
	}
	VK_GlowImage( s_glowSceneImage, (int)view.extent.width, (int)view.extent.height, "*glowScene" );
	if ( !VK_CaptureScreenRegion( view.offset.x, view.offset.y, (int)view.extent.width, (int)view.extent.height,
		s_glowSceneImage, viewport, view ) )
	{
		return false;
	}
	VK_GlowClear( vk.activeCommandBuffer, view );
	return true;
}

// rd-vanilla sets the display's gamma ramp (with the overbright bits in it),
// for the whole desktop, which
// Wayland doesn't allow; here the frame itself goes through the same table.
float VK_Gamma( void )
{
	static cvar_t *r_gamma = ri.Cvar_Get( "r_gamma", "1", CVAR_ARCHIVE_ND );
	if ( r_gamma->value < 0.5f )
	{
		ri.Cvar_Set( "r_gamma", "0.5" );
	}
	else if ( r_gamma->value > 3.0f )
	{
		ri.Cvar_Set( "r_gamma", "3.0" );
	}
	return r_gamma->value;
}

void VK_DrawGamma( float gamma )
{
	const VkRect2D full = { { 0, 0 }, vk.swapchainExtent };
	const VkViewport viewport = { 0, 0, (float)full.extent.width, (float)full.extent.height, 0.0f, 1.0f };
	VK_GlowImage( s_gammaImage, (int)full.extent.width, (int)full.extent.height, "*gamma" );
	if ( !VK_CopyScreenAndResume( 0, 0, (int)full.extent.width, (int)full.extent.height, s_gammaImage, viewport, full ) )
	{
		return;
	}
	const VkCommandBuffer cmd = vk.activeCommandBuffer;
	const float push[12] = { 1.0f / gamma, (float)( 1 << vk.overbrightBits ) };
	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_GetGlowPipeline( 4 ) );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_GetGlowBlurLayout(), 0, 1, &s_gammaImage->descriptorSet, 0, nullptr );
	vkCmdPushConstants( cmd, VK_GetGlowBlurLayout(), VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof( push ), push );
	VK_GlowQuad( cmd );
	vkCmdEndRenderPass( cmd );
}

void VK_DynamicGlowEnd( const VkRect2D &view, const VkViewport &viewport )
{
	VK_GlowImage( s_glowImage, (int)view.extent.width, (int)view.extent.height, "*glow" );
	VK_CaptureScreenRegion( view.offset.x, view.offset.y, (int)view.extent.width, (int)view.extent.height,
		s_glowImage, viewport, view );

	// The blur, in the view's bottom-left corner.
	const int gw = std::max( 1, std::min( r_DynamicGlowWidth->integer, (int)view.extent.width ) );
	const int gh = std::max( 1, std::min( r_DynamicGlowHeight->integer, (int)view.extent.height ) );
	VK_GlowImage( s_glowBlurImage, gw, gh, "*glowBlur" );
	const VkRect2D blurRect = { { view.offset.x, view.offset.y + (int)view.extent.height - gh }, { (uint32_t)gw, (uint32_t)gh } };
	const VkViewport blurViewport = { (float)blurRect.offset.x, (float)blurRect.offset.y, (float)gw, (float)gh, 0.0f, 1.0f };
	VkCommandBuffer cmd = vk.activeCommandBuffer;
	VK_GlowSetViewport( cmd, blurRect );
	const float intensity = r_DynamicGlowIntensity->value * 0.25f;
	float texel = 0.1f;
	const int passes = r_DynamicGlowPasses->integer;
	for ( int i = 0; i < passes; i++ )
	{
		// The first pass reads the full-size glow, the others the blur.
		const image_t *src = i == 0 ? s_glowImage : s_glowBlurImage;
		const float du = texel / src->width, dv = texel / src->height;
		const float push[12] = { -du, -dv, -du, dv, du, -dv, du, dv, intensity, intensity, intensity, 1.0f };
		vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_GetGlowPipeline( 3 ) );
		vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_GetGlowBlurLayout(), 0, 1, &src->descriptorSet, 0, nullptr );
		vkCmdPushConstants( cmd, VK_GetGlowBlurLayout(), VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof( push ), push );
		VK_GlowQuad( cmd );
		VK_CaptureScreenRegion( blurRect.offset.x, blurRect.offset.y, gw, gh, s_glowBlurImage, blurViewport, blurRect );
		cmd = vk.activeCommandBuffer;
		texel += r_DynamicGlowDelta->value;
	}
	if ( passes <= 0 )
	{
		VK_CaptureScreenRegion( blurRect.offset.x, blurRect.offset.y, gw, gh, s_glowBlurImage, blurViewport, blurRect );
	}

	// The scene back, and the blur over it.
	VK_GlowSetViewport( cmd, view );
	VK_GlowClear( cmd, view );
	static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	vkPolyPushConstants_t polyPush;
	VK_PolyPushIdentity( polyPush, identity );
	vkCmdPushConstants( cmd, vk.polyPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof( polyPush ), &polyPush );
	if ( r_DynamicGlow->integer != 2 )
	{
		vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_GetGlowPipeline( 0 ) );
		vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.polyPipelineLayout, 0, 1, &s_glowSceneImage->descriptorSet, 0, nullptr );
		VK_GlowQuad( cmd );
	}
	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_GetGlowPipeline( r_DynamicGlowSoft->integer ? 1 : 2 ) );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.polyPipelineLayout, 0, 1, &s_glowBlurImage->descriptorSet, 0, nullptr );
	VK_GlowQuad( cmd );
	vk.lastBoundPipeline = VK_NULL_HANDLE;
}

// ---- Screen dissolve -------------------------------------------------------
// rd-vanilla's RE_InitDissolve / RE_ProcessDissolve (tr_draw.cpp): when a
// level has loaded, an in-game cinematic ends or a script sends
// `endscreendissolve`, the last frame is kept and, over the next 0.75 s
// (real time), wiped away to the new one -
// left, right, up or down behind a fuzzy edge (textures/common/dissolve),
// or through a growing iris (gfx/2d/iris_mono); "circular extro" shrinks an
// inverse iris (iris_mono_rev). Drawn after the game's 3D view, before the
// menus (cl_scrn.cpp). Vanilla's mask is the depth buffer: cleared, then
// the edge sprite (alpha test LT_80) and black quads write depth without
// colour wherever the old screen still shows, then the old screen is drawn
// with depth EQUAL. Same here, on the 640x480 virtual screen.
enum
{
	DISSOLVE_RT_TO_LT, DISSOLVE_LT_TO_RT, DISSOLVE_TP_TO_BT, DISSOLVE_BT_TO_TP, DISSOLVE_CIRCULAR_OUT,
	DISSOLVE_RAND_LIMIT,
	DISSOLVE_CIRCULAR_IN
};
static struct
{
	image_t *sprite = nullptr;	// the fuzzy edge or the iris
	int startTime = 0;			// 0 = none running
	int type = 0;
	bool touchNeeded = false;
} s_dissolve;

qboolean RE_InitDissolve( qboolean bForceCircularExtroWipe )
{
	if ( !vk.registered )
	{
		return qfalse;
	}
	s_dissolve.startTime = 0;
	const int w = (int)vk.swapchainExtent.width, h = (int)vk.swapchainExtent.height;
	if ( !s_dissolveImage || s_dissolveImage->width != w || s_dissolveImage->height != h )
	{
		// The old screen, kept in vk.images (freed with them); alpha 1 as
		// vanilla stomps it to 255.
		std::vector<byte> black( (size_t)w * h * 4, 0 );
		if ( s_dissolveImage ) s_dissolveImage->retired = true;
		s_dissolveImage = new image_t();
		s_dissolveImage->name = "*DissolveImage";
		VK_UploadImage( s_dissolveImage, black.data(), w, h, false, true );
		vk.images.push_back( s_dissolveImage );
	}
	if ( !VK_CopyLastFrameToImage( s_dissolveImage ) )
	{
		return qfalse;
	}
	s_dissolve.type = Q_irand( 0, DISSOLVE_RAND_LIMIT - 1 );
	if ( bForceCircularExtroWipe )
	{
		s_dissolve.type = DISSOLVE_CIRCULAR_IN;
	}
	// Vanilla primes iris_mono_rev whatever the type, for the circular
	// extro at the end of the game.
	s_dissolve.sprite = VK_FindImage( "gfx/2d/iris_mono_rev", false, false );
	if ( s_dissolve.type == DISSOLVE_CIRCULAR_OUT )
	{
		s_dissolve.sprite = VK_FindImage( "gfx/2d/iris_mono", false, false );
	}
	else if ( s_dissolve.type != DISSOLVE_CIRCULAR_IN )
	{
		s_dissolve.sprite = VK_FindImage( "textures/common/dissolve", false, false );
	}
	if ( !s_dissolve.sprite )
	{
		return qfalse;
	}
	s_dissolve.startTime = ri.Milliseconds();	// restarted at the first draw
	s_dissolve.touchNeeded = true;
	return qtrue;
}

qboolean RE_ProcessDissolve( void )
{
	if ( !s_dissolve.startTime )
	{
		return qfalse;
	}
	if ( s_dissolve.touchNeeded )
	{
		// Counted from the first frame drawn, not from the (possibly slow)
		// level start that set it up.
		s_dissolve.touchNeeded = false;
		s_dissolve.startTime = ri.Milliseconds();
	}
	const int percent = (int)( ( ri.Milliseconds() - s_dissolve.startTime ) * 100 / ( 1000.0f * 0.75f ) );
	if ( percent > 100 )
	{
		s_dissolve.startTime = 0;
		return qfalse;
	}
	if ( !vk.frameActive || !s_dissolveImage )
	{
		return qfalse;
	}
	VK_InsertScenery();
	vk.depthClean = false;

	// Quads in vanilla's order (TL, TR, BR, BL; texture 0,0 1,0 1,1 0,1),
	// virtual-screen coordinates. The images' pixel sizes are vanilla's:
	// iWidth/iHeight the screen, the sprite's width its edge's thickness.
	struct DissolveQuad { float x[4], y[4]; image_t *img; int pass; };	// pass 0 sprite mask, 1 black mask, 2 old screen
	DissolveQuad quads[6];
	int numQuads = 0;
	auto add = [&]( float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3, image_t *img, int pass )
	{
		DissolveQuad &q = quads[numQuads++];
		q.x[0] = x0; q.y[0] = y0; q.x[1] = x1; q.y[1] = y1; q.x[2] = x2; q.y[2] = y2; q.x[3] = x3; q.y[3] = y3;
		q.img = img;
		q.pass = pass;
	};
	const float iWidth = (float)s_dissolveImage->width, iHeight = (float)s_dissolveImage->height;
	const float xs = (float)SCREEN_WIDTH / iWidth, ys = (float)SCREEN_HEIGHT / iHeight;
	const float spriteW = (float)s_dissolve.sprite->width;
	const float overlap = 2.0f;	// iSAFETY_SPRITE_OVERLAP
	image_t *sprite = s_dissolve.sprite;
	switch ( s_dissolve.type )
	{
	case DISSOLVE_RT_TO_LT:
	{
		const float b = iWidth - ( ( iWidth + spriteW ) * percent ) / 100.0f;
		add( xs * b, 0, xs * ( b + spriteW ), 0, xs * ( b + spriteW ), ys * iHeight, xs * b, ys * iHeight, sprite, 0 );
		add( 0, 0, xs * ( b + overlap ), 0, xs * ( b + overlap ), ys * iHeight, 0, ys * iHeight, nullptr, 1 );
		break;
	}
	case DISSOLVE_LT_TO_RT:
	{
		const float b = ( ( iWidth + 2 * spriteW ) * percent ) / 100.0f - spriteW;
		add( xs * ( b + spriteW ), 0, xs * b, 0, xs * b, ys * iHeight, xs * ( b + spriteW ), ys * iHeight, sprite, 0 );
		add( xs * ( b + spriteW - overlap ), 0, xs * iWidth, 0, xs * iWidth, ys * iHeight, xs * ( b + spriteW - overlap ), ys * iHeight, nullptr, 1 );
		break;
	}
	case DISSOLVE_TP_TO_BT:
	{
		const float b = ( ( iHeight + 2 * spriteW ) * percent ) / 100.0f - spriteW;
		add( 0, ys * ( b + spriteW ), 0, ys * b, xs * iWidth, ys * b, xs * iWidth, ys * ( b + spriteW ), sprite, 0 );
		add( 0, ys * ( b + spriteW - overlap ), xs * iWidth, ys * ( b + spriteW - overlap ), xs * iWidth, ys * iHeight, 0, ys * iHeight, nullptr, 1 );
		break;
	}
	case DISSOLVE_BT_TO_TP:
	{
		const float b = iHeight - ( ( iHeight + spriteW ) * percent ) / 100.0f;
		add( 0, ys * b, 0, ys * ( b + spriteW ), xs * iWidth, ys * ( b + spriteW ), xs * iWidth, ys * b, sprite, 0 );
		add( 0, 0, xs * iWidth, 0, xs * iWidth, ys * ( b + overlap ), 0, ys * ( b + overlap ), nullptr, 1 );
		break;
	}
	case DISSOLVE_CIRCULAR_IN:
	case DISSOLVE_CIRCULAR_OUT:
	{
		const float zoom = ( iWidth * 0.8f * ( s_dissolve.type == DISSOLVE_CIRCULAR_IN ? 100 - percent : percent ) ) / 100.0f;
		const float x0 = xs * ( (int)iWidth / 2 - zoom ), y0 = ys * ( (int)iHeight / 2 - zoom );
		const float x1 = xs * ( (int)iWidth / 2 + zoom ), y2 = ys * ( (int)iHeight / 2 + zoom );
		add( x0, y0, x1, y0, x1, y2, x0, y2, sprite, 0 );
		if ( s_dissolve.type == DISSOLVE_CIRCULAR_OUT )
		{
			// The rest of the screen round the iris: left, right, top,
			// bottom.
			const float W = xs * iWidth, H = ys * iHeight;
			add( 0, 0, x0 + overlap, 0, x0 + overlap, H, 0, H, nullptr, 1 );
			add( x1 - overlap, 0, W, 0, W, H, x1 - overlap, H, nullptr, 1 );
			add( x0 - overlap, 0, x1 + overlap, 0, x1 + overlap, y0 + overlap, x0 - overlap, y0 + overlap, nullptr, 1 );
			add( x0 - overlap, y2 - overlap, x1 + overlap, y2 - overlap, x1 + overlap, H, x0 - overlap, H, nullptr, 1 );
		}
		break;
	}
	}
	add( 0, 0, xs * iWidth, 0, xs * iWidth, ys * iHeight, 0, ys * iHeight, s_dissolveImage, 2 );

	std::vector<PolyVertex> verts( (size_t)numQuads * 6 );
	static const float quadU[4] = { 0, 1, 1, 0 }, quadV[4] = { 0, 0, 1, 1 };
	static const int order[6] = { 0, 1, 2, 0, 2, 3 };
	for ( int q = 0; q < numQuads; q++ )
	{
		for ( int i = 0; i < 6; i++ )
		{
			PolyVertex &v = verts[(size_t)q * 6 + i];
			const int c = order[i];
			v = {};
			v.pos[0] = quads[q].x[c] / ( SCREEN_WIDTH * 0.5f ) - 1.0f;
			v.pos[1] = quads[q].y[c] / ( SCREEN_HEIGHT * 0.5f ) - 1.0f;
			v.uv[0] = quadU[c];
			v.uv[1] = quadV[c];
			v.color[0] = v.color[1] = v.color[2] = v.color[3] = 1.0f;
		}
	}
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceSize offset = 0;
	byte *dst = VK_AllocGoreStream( sizeof( PolyVertex ) * verts.size(), &buffer, &offset );
	memcpy( dst, verts.data(), sizeof( PolyVertex ) * verts.size() );

	VkCommandBuffer cmd = vk.activeCommandBuffer;
	VkViewport fullViewport = { 0, 0, (float)vk.swapchainExtent.width, (float)vk.swapchainExtent.height, 0.0f, 1.0f };
	VkRect2D fullScissor = { { 0, 0 }, vk.swapchainExtent };
	vkCmdSetViewport( cmd, 0, 1, &fullViewport );
	vkCmdSetScissor( cmd, 0, 1, &fullScissor );
	VkClearAttachment depthClear = {};
	depthClear.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	depthClear.clearValue.depthStencil = { 1.0f, 0 };
	VkClearRect clearRect = { fullScissor, 0, 1 };
	vkCmdClearAttachments( cmd, 1, &depthClear, 1, &clearRect );
	vkCmdBindVertexBuffers( cmd, 0, 1, &buffer, &offset );
	static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	for ( int q = 0; q < numQuads; q++ )
	{
		image_t *img = quads[q].img ? quads[q].img : vk.whiteImage;
		vkPolyPushConstants_t push;
		VK_PolyPushIdentity( push, identity );
		push.tex0[3] = quads[q].pass == 0 ? 4.0f : 0.0f;	// GLS_ATEST_LT_80
		vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_GetDissolvePipeline( quads[q].pass == 2 ) );
		vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.polyPipelineLayout, 0, 1, &img->descriptorSet, 0, nullptr );
		vkCmdPushConstants( cmd, vk.polyPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof( push ), &push );
		vkCmdDraw( cmd, 6, 1, (uint32_t)q * 6, 0 );
	}
	vk.lastBoundPipeline = VK_NULL_HANDLE;
	return qfalse;
}

// The dynamic glow pass's Ghoul2 surfaces, recorded while the scene's own
// pass draws them (vk.glowRecord) and drawn again in the glow pass with only
// their `glow` stages. Replayed rather than set up again: transforming the
// bones a second time would advance the core's bone smoothing. The skinned
// vertices stay valid - each instance has its own slot for the frame.
struct GlowGhoulDraw
{
	VkBuffer vertexBuffer;
	VkDeviceSize vertexOffset;
	VkBuffer indexBuffer;
	vkWorldPushConstants_t push;
	ModelLight light;
	int renderfx;
	float shaderSeconds;
	const std::vector<ModelStagePass> *passes;	// null: the surface's single pass
	const GhoulSurfaceDraw *surface;
};
static std::vector<GlowGhoulDraw> s_glowGhoulDraws;

static bool VK_PassesGlow( const std::vector<ModelStagePass> &passes )
{
	for ( const ModelStagePass &pass : passes )
	{
		if ( pass.stage && pass.stage->glow )
		{
			return true;
		}
	}
	return false;
}

static void VK_DrawRecordedGhoulDraws( VkCommandBuffer cmd, const std::vector<GlowGhoulDraw> &draws )
{
	VkBuffer boundVb = VK_NULL_HANDLE, boundIb = VK_NULL_HANDLE;
	VkDeviceSize boundOffset = 0;
	for ( const GlowGhoulDraw &d : draws )
	{
		VK_ApplyEntityDepthRange( cmd, d.renderfx );
		if ( d.vertexBuffer != boundVb || d.vertexOffset != boundOffset )
		{
			vkCmdBindVertexBuffers( cmd, 0, 1, &d.vertexBuffer, &d.vertexOffset );
			boundVb = d.vertexBuffer;
			boundOffset = d.vertexOffset;
		}
		if ( d.indexBuffer != boundIb )
		{
			vkCmdBindIndexBuffer( cmd, d.indexBuffer, 0, VK_INDEX_TYPE_UINT32 );
			boundIb = d.indexBuffer;
		}
		VK_DebugBuffers( d.vertexBuffer, d.vertexOffset, d.indexBuffer );
		vkCmdPushConstants( cmd, vk.worldPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
			0, sizeof( d.push ), &d.push );
		s_modelPushStale = false;
		if ( d.passes )
		{
			VK_DrawModelStagePasses( cmd, d.push, d.light, *d.passes, d.surface->indexCount, d.surface->firstIndex,
				d.shaderSeconds );
			continue;
		}
		vkWorldPushConstants_t push = d.push;
		VK_SetModelSurfaceState( cmd, push, d.light, *d.surface );
		vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipelineLayout,
			0, 1, &d.surface->descriptorSet, 0, nullptr );
		vkCmdDrawIndexed( cmd, d.surface->indexCount, 1, d.surface->firstIndex, 0, 0 );
		VK_DebugDraw( DEBUG_VERTEX_WORLD, d.push.mvp, d.surface->firstIndex, d.surface->indexCount, 0, !d.surface->twoSided );
	}
	VK_ApplyEntityDepthRange( cmd, 0 );
}

// The burning shell of disintegrating characters (RF_DISINTEGRATE2),
// recorded by VK_DrawGhoul2Entities: added over the finished scene. Vanilla
// sorts its additive shader behind the body and the smoke; drawn in entity
// order, both would cover it.
static std::vector<GlowGhoulDraw> s_burnGhoulDraws;

void VK_DrawBurningEntities( void )
{
	if ( !s_burnGhoulDraws.empty() && vk.frameActive && !vk.glowPass )
	{
		VK_DrawRecordedGhoulDraws( vk.activeCommandBuffer, s_burnGhoulDraws );
	}
	s_burnGhoulDraws.clear();
}

void VK_DrawLateModelDraws( vkLateModels_t group, const float *mvp, const refdef_t *fd )
{
	if ( vk.frameActive && !vk.glowPass && !s_lateModelDraws[group].empty() )
	{
		for ( const auto &draw : s_lateModelDraws[group] )
		{
			draw( vk.activeCommandBuffer, mvp, fd );
		}
		VK_ApplyEntityDepthRange( vk.activeCommandBuffer, 0 );
	}
	s_lateModelDraws[group].clear();
}

void VK_DrawGhoul2Entities( const float *mvp, const refdef_t *fd )
{
	for ( auto &draws : s_lateModelDraws )
	{
		draws.clear();
	}
	s_burnGhoulDraws.clear();
	s_solidModelDraws.clear();	// a Com_Error can have left some
	s_solidModelEntities.clear();
	// rd-vanilla animates at G2API_GetTime too (RB_SurfaceGhoul's
	// currentTime), not at the refdef's own time.
	const int currentTime = G2API_GetTime( fd->time );
	s_distortionEntities.clear();
	if ( !vk.glowPass )
	{
		s_glowGhoulDraws.clear();
	}
	if ( s_sceneEntities.empty() || !vk.frameActive )
	{
		return;
	}

	VkCommandBuffer cmd = vk.activeCommandBuffer;

	// Fading entities last, as vanilla sorts them (R_AddEntitySurfaces):
	// they blend with what is drawn behind them.
	std::stable_partition( s_sceneEntities.begin(), s_sceneEntities.end(),
		[]( const refEntity_t &ent ) { return !VK_EntityFades( ent ); } );

	// The view the vanilla Ghoul2 core culls and picks LODs against.
	G2Core_SetView( *fd, VK_GetDistanceCull() );


	// Ghoul2 meshes reuse the world pipeline/vertex format wholesale (see
	// this file's header comment) rather than a dedicated model pipeline -
	// it's already bound from RE_RenderScene's world-surface pass, but bind
	// again defensively in case that ever stops being guaranteed.
	if ( vk.worldPipeline != vk.lastBoundPipeline )
	{
		vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipeline );
		vk.lastBoundPipeline = vk.worldPipeline;
	}

	// One-time-ish diagnostic (mirrors tr_world.cpp's frustum-culling debug
	// print): confirms entities are actually reaching this function and
	// being matched to a loaded model, independent of whether the result is
	// visually obvious in any one screenshot (e.g. the player's own weapon
	// viewmodel isn't drawn every frame of every scene).
	static int s_debugEntityLogsRemaining = 3;
	std::vector<char> visibleSurfaces;
	std::vector<G2CoreGoreDraw> goreDraws;
	int drawnEntityCount = 0, drawnSubModelCount = 0, drawnStaticModelCount = 0;
	int rtModelCount = 0;

	for ( const refEntity_t &ent : s_sceneEntities )
	{
		if ( ent.reType != RT_MODEL )
		{
			continue;
		}
		// rd-vanilla's R_AddEntitySurfaces dispatches on hModel's type
		// first: an MD3 handle draws the MD3 and a brush handle the brush
		// (VK_DrawBrushEntities, tr_world.cpp) even when the entity also
		// carries a Ghoul2 instance; Ghoul2 only draws for other handles.
		// Item pickups are that case: cgame sets hModel to the item's .md3
		// while the game's Ghoul2 instance names the same .md3, which
		// isn't a GLM and never loads.
		if ( ent.hModel > VK_BRUSH_MODEL_HANDLE_BASE )
		{
			continue;
		}
		VK_ApplyEntityDepthRange( cmd, ent.renderfx );
		const bool md3Handle = ent.hModel > VK_STATIC_MODEL_HANDLE_BASE;
		if ( md3Handle || !ent.ghoul2 || ent.ghoul2->size() <= 0 )
		{
			if ( ent.renderfx & RF_DISTORTION )
			{
				// Drawn last, over the finished scene (VK_DrawDistortionEntities),
				// as vanilla's post-render list.
				s_distortionEntities.push_back( ent );
				continue;
			}
			if ( VK_DrawStaticModelEntity( cmd, mvp, fd, ent, VK_NULL_HANDLE, vk.glowPass ? MODEL_ALL : MODEL_SOLID ) )
			{
				drawnStaticModelCount++;
			}
			continue;
		}
		if ( vk.glowPass )
		{
			continue;	// replayed below (VK_DrawGlowGhoulDraws)
		}
		rtModelCount++;

		// Bones: the vanilla Ghoul2 core (g2core/) culls the entity and
		// transforms every drawn model of it as R_AddGhoulSurfaces does -
		// root matrix incl. a new origin, bolt-on models in bolt order,
		// animation, bone angles, ragdoll, IK. A personal model
		// (RF_THIRD_PERSON: the player's own body in first person) is
		// transformed but, as in vanilla, not drawn.
		// Shader time as vanilla's (scene time less the entity's shaderTime),
		// not the Ghoul2 animation clock.
		const float shaderSeconds = fd->time * 0.001f - ent.shaderTime;
		int g2Time = currentTime;
		bool personalModel = false;
		if ( !G2Core_BeginEntity( ent, &g2Time, &personalModel ) )
		{
			continue;
		}
		// Stencil shadows are cast even by a personal model (the player's
		// own body in first person), which is otherwise not drawn - as
		// vanilla's R_AddGhoulSurfaces adds the shadow surfaces regardless.
		const bool inShadowRange = personalModel || VK_InShadowRange( fd, ent );
		const bool castShadow = VK_StencilShadowsOn() && inShadowRange && ( ent.renderfx & RF_SHADOW_PLANE )
			&& !( ent.renderfx & ( RF_NOSHADOW | RF_DEPTHHACK ) );
		// Projected shadows likewise, depth-hacked models too.
		const bool castProjection = !vk.glowPass && VK_ProjectionShadowsOn() && inShadowRange && ( ent.renderfx & RF_SHADOW_PLANE )
			&& !( ent.renderfx & RF_NOSHADOW );
		if ( personalModel && !castShadow && !castProjection )
		{
			continue;
		}
		float shadowLightDir[3] = { 0.0f, 0.0f, 1.0f };
		if ( castShadow || castProjection )
		{
			vkWorldPushConstants_t unused = {};
			VK_SetEntityLightingPush( fd, ent, unused, shadowLightDir );
		}

		// Object-to-world matrix from the entity's origin/axis, same
		// column-major construction as rd-vanilla's tr_main.cpp
		// R_RotateForEntity: column c is basis vector axis[c], column 3 is
		// origin - the inverse-direction transform from VK_BuildViewMatrix's
		// world-to-camera construction (tr_world.cpp), which instead stores
		// axis vectors as rows because it needs the opposite (world-to-
		// local) rotation. Same transform for every sub-model below - a
		// single entity's Ghoul2 vector can hold several (body + weapon +
		// saber blade, ...), all attached at the entity's own origin/axis.
		float model_[16] = {};
		model_[0] = ent.axis[0][0]; model_[4] = ent.axis[1][0]; model_[8] = ent.axis[2][0]; model_[12] = ent.origin[0];
		model_[1] = ent.axis[0][1]; model_[5] = ent.axis[1][1]; model_[9] = ent.axis[2][1]; model_[13] = ent.origin[1];
		model_[2] = ent.axis[0][2]; model_[6] = ent.axis[1][2]; model_[10] = ent.axis[2][2]; model_[14] = ent.origin[2];
		model_[15] = 1.0f;

		// Want: entityMvp = mvp * model (apply the entity's model matrix
		// first, then the already-computed view-projection). Per
		// VK_MultiplyMatrix's comment (tr_world.cpp), that means passing
		// (model, mvp).
		float entityMvp[16];
		VK_MultiplyMatrix( model_, mvp, entityMvp );

		bool drewAnySubModel = false;
		for ( int subModelIdx = 0; subModelIdx < ent.ghoul2->size(); subModelIdx++ )
		{
			CGhoul2Info &g2Instance = (*ent.ghoul2)[subModelIdx];
			// Free slots and GHOUL2_NOMODEL/NORENDER models - vanilla's test.
			if ( !G2Core_IsModelDrawn( g2Instance ) )
			{
				continue;
			}
			// The skin, as R_AddGhoulSurfaces picks it: the entity's
			// customSkin, else the model's mSkin (which cgame sets every
			// frame through G2API_SetGhoul2ModelIndexes, from the skin index
			// G2API_SetSkin stored). Many NPCs (tauntaun, wampa, droids)
			// only ever get a customSkin. VK_LoadGhoul2Model caches the
			// drawable model by file and skin.
			const int renderSkin = ent.customSkin ? (int)ent.customSkin : ( g2Instance.mSkin > 0 ? g2Instance.mSkin : 0 );
			int modelIndex = VK_LoadGhoul2Model( g2Instance.mFileName, renderSkin );
			if ( modelIndex <= 0 || (size_t)modelIndex >= s_ghoul2Models.size() )
			{
				continue;
			}
			VulkanGhoul2Model &model = s_ghoul2Models[modelIndex];
			// The LOD the vanilla core picked for this model (its model and
			// this drawable copy come from the same .glm, so the LOD counts
			// agree).
			const int lodIndex = std::min( G2Core_ModelLod( subModelIdx ), (int)model.lods.size() - 1 );
			Ghoul2DrawLod &drawLod = model.lods[lodIndex];
			if ( drawLod.surfaces.empty() )
			{
				continue;
			}

			const GhoulSkinSlot skinSlot = VK_AllocGhoul2SkinSlot( drawLod );

			// Visible surfaces (vanilla's RenderSurfaces walk), and the
			// skinning matrices of the bones they use (EvalRender).
			VK_GetGhoul2VisibleSurfaces( model, g2Instance, visibleSurfaces );
			std::vector<mdxaBone_t> pose;
			G2Core_EvalRenderBones( g2Instance, lodIndex, visibleSurfaces, pose );
			VK_SkinGhoul2Model( drawLod, pose, visibleSurfaces, skinSlot.verts );
			if ( castShadow )
			{
				VK_AddGhoul2ShadowVolume( drawLod, skinSlot.verts, visibleSurfaces, ent, shadowLightDir );
			}
			if ( castProjection )
			{
				VK_AddGhoul2ProjectionShadow( drawLod, skinSlot.verts, visibleSurfaces, ent, shadowLightDir );
			}
			if ( personalModel )
			{
				continue;
			}
			const CustomShaderDraw *custom = ent.customShader ? VK_GetCustomShaderDraw( ent.customShader ) : nullptr;
			if ( custom && custom->deforms )
			{
				// The shell's deforms (bulge/wave) on this instance's own
				// freshly skinned vertex slot, in model space - so the view
				// axes go into the entity's frame for autosprite.
				float localAxis[3][3];
				for ( int a = 0; a < 3; a++ )
				{
					for ( int c = 0; c < 3; c++ )
					{
						localAxis[a][c] = DotProduct( fd->viewaxis[a], ent.axis[c] );
					}
				}
				*skinSlot.ready = 0;	// autosprites write their own UVs
				for ( const GhoulSurfaceDraw &surface : drawLod.surfaces )
				{
					if ( surface.surfIndex >= 0 && (size_t)surface.surfIndex < visibleSurfaces.size() && visibleSurfaces[surface.surfIndex] )
					{
						VK_ApplyVertexDeforms( *custom->deforms, skinSlot.verts + surface.firstVertex, surface.vertexCount,
							nullptr, 0, localAxis, (int)( shaderSeconds * 1000.0f ) );
					}
				}
			}
			if ( ent.renderfx & ( RF_DISINTEGRATE1 | RF_DISINTEGRATE2 ) )
			{
				*skinSlot.ready = 0;	// writes the colours
				for ( const GhoulSurfaceDraw &surface : drawLod.surfaces )
				{
					if ( surface.surfIndex >= 0 && (size_t)surface.surfIndex < visibleSurfaces.size() && visibleSurfaces[surface.surfIndex] )
					{
						VK_DisintegrateVertices( ent, fd->time, skinSlot.verts + surface.firstVertex, (int)surface.vertexCount );
					}
				}
			}
			// Full push constant struct (mvp + camPos + fogColor), both
			// stages - matching vk.worldPipelineLayout's actual range (see
			// tr_init.cpp) exactly, not just the mvp-sized/vertex-only push
			// this used before the fog work touched that layout. Fog (and
			// camPos.xyz, in entity-local space) comes from
			// VK_SetEntityFogPush (tr_world.cpp), like real rd-vanilla's
			// R_GComputeFogNum. camPos.w is the overbright factor (world.
			// frag's comment) - 1.0, NOT world/sky's 2.0: Ghoul2 surfaces are
			// paired with a plain white placeholder in the lightmap slot
			// (VK_BuildWorldDescriptorSet's ghoul2 call site, this file),
			// not a real baked-and-overbright-compensated lightmap, so the
			// *2.0 world geometry needs would just silently render every
			// character twice as bright as its own diffuse texture - this
			// was a real, confirmed bug (a user directly noticed Vulkan's
			// screenshots reading much brighter than rd-vanilla's), not a
			// deliberate simplification.
			vkWorldPushConstants_t entityPush = {};
			memcpy( entityPush.mvp, entityMvp, sizeof( entityMvp ) );
			entityPush.camPos[3] = 0.0f; // texture matrix m1 (see world.vert)
			VK_SetEntityFogPush( fd, ent, ent.origin, ent.radius, entityPush );
			const float lightDirLength = VK_SetEntityLightingPush( fd, ent, entityPush );
			const ModelLight entityLight = VK_MakeModelLight( entityPush, ent, fd, lightDirLength );
			// Identity, not zero-init's 0,0 - see vkWorldPushConstants_t's
			// own comment (tr_local.h). tcMod scale isn't wired up for
			// Ghoul2 models, same scope as tcMod scroll.
			entityPush.uvScale[0] = 1.0f;
			entityPush.uvScale[1] = 1.0f;
			vkCmdPushConstants( cmd, vk.worldPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
				0, sizeof( entityPush ), &entityPush );
			s_modelPushStale = false;

			vkCmdBindVertexBuffers( cmd, 0, 1, &skinSlot.buffer, &skinSlot.offset );
			vkCmdBindIndexBuffer( cmd, drawLod.indexBuffer, 0, VK_INDEX_TYPE_UINT32 );
			VK_DebugBuffers( skinSlot.buffer, skinSlot.offset, drawLod.indexBuffer );

			if ( ent.customShader == VK_DISTORTION_SHADER_HANDLE )
			{
				// A cloaked character (vanilla's tr.distortionShader): its
				// visible surfaces only mark the stencil, which
				// VK_DrawDistortionFill fills with the refracted screen.
				if ( vk.depthHasStencil )
				{
					const VkDescriptorSet white = VK_GetModelStageDescriptorSet( vk.whiteImage, false );
					vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_GetStencilMarkPipeline() );
					vk.lastBoundPipeline = VK_NULL_HANDLE;
					vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipelineLayout, 0, 1, &white, 0, nullptr );
					for ( const GhoulSurfaceDraw &surface : drawLod.surfaces )
					{
						if ( surface.surfIndex >= 0 && (size_t)surface.surfIndex < visibleSurfaces.size() && visibleSurfaces[surface.surfIndex] )
						{
							vkCmdDrawIndexed( cmd, surface.indexCount, 1, surface.firstIndex, 0, 0 );
						}
					}
					s_distortionStencilled = true;
				}
				drawnSubModelCount++;
				drewAnySubModel = true;
				continue;
			}

			std::vector<GlowGhoulDraw> lateSurfaces;
			for ( const GhoulSurfaceDraw &surface : drawLod.surfaces )
			{
				// Visibility: VK_GetGhoul2VisibleSurfaces.
				if ( surface.surfIndex < 0 || (size_t)surface.surfIndex >= visibleSurfaces.size() || !visibleSurfaces[surface.surfIndex] )
				{
					continue;
				}
				if ( vk.glowRecord )
				{
					const std::vector<ModelStagePass> *passes = custom ? &custom->passes
						: !surface.stagePasses.empty() ? &surface.stagePasses : nullptr;
					if ( passes ? VK_PassesGlow( *passes ) : surface.glow )
					{
						s_glowGhoulDraws.push_back( { skinSlot.buffer, skinSlot.offset, drawLod.indexBuffer, entityPush,
							entityLight, ent.renderfx, shaderSeconds, passes, &surface } );
					}
				}
				if ( custom && entityLight.disintegrate == 2 )
				{
					s_burnGhoulDraws.push_back( { skinSlot.buffer, skinSlot.offset, drawLod.indexBuffer, entityPush,
						entityLight, ent.renderfx, shaderSeconds, &custom->passes, &surface } );
					continue;
				}
				if ( VK_EntityFades( ent ) || ( custom ? custom->late : surface.late ) )
				{
					lateSurfaces.push_back( { skinSlot.buffer, skinSlot.offset, drawLod.indexBuffer, entityPush,
						entityLight, ent.renderfx, shaderSeconds, custom ? &custom->passes
							: !surface.stagePasses.empty() ? &surface.stagePasses : nullptr, &surface } );
					continue;
				}
				if ( custom )
				{
					VK_DrawModelStagePasses( cmd, entityPush, entityLight, custom->passes, surface.indexCount, surface.firstIndex,
						shaderSeconds );
					continue;
				}
				if ( !surface.stagePasses.empty() )
				{
					VK_DrawModelStagePasses( cmd, entityPush, entityLight, surface.stagePasses, surface.indexCount, surface.firstIndex,
						shaderSeconds );
					continue;
				}
				VK_SetModelSurfaceState( cmd, entityPush, entityLight, surface );
				vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.worldPipelineLayout,
					0, 1, &surface.descriptorSet, 0, nullptr );
				vkCmdDrawIndexed( cmd, surface.indexCount, 1, surface.firstIndex, 0, 0 );
				VK_DebugDraw( DEBUG_VERTEX_WORLD, entityPush.mvp, surface.firstIndex, surface.indexCount, 0, !surface.twoSided );
			}
			if ( !lateSurfaces.empty() )
			{
				s_lateModelDraws[VK_LateModelGroup( ent )].push_back( [lateSurfaces]( VkCommandBuffer lateCmd, const float *, const refdef_t * )
				{
					VK_DrawRecordedGhoulDraws( lateCmd, lateSurfaces );
				} );
			}
			G2Core_CollectGore( g2Instance, lodIndex, visibleSurfaces, goreDraws );
			if ( !goreDraws.empty() && VK_EntityFades( ent ) )
			{
				// On the body, which is drawn late.
				const Ghoul2DrawLod *lod = &drawLod;
				const WorldVertex *skinned = skinSlot.verts;
				const int renderfx = ent.renderfx;
				s_lateModelDraws[VK_LateModelGroup( ent )].push_back( [entityPush, entityLight, lod, skinned, goreDraws, shaderSeconds, renderfx]
					( VkCommandBuffer lateCmd, const float *, const refdef_t * )
				{
					VK_ApplyEntityDepthRange( lateCmd, renderfx );
					vkWorldPushConstants_t push = entityPush;
					VK_DrawGhoul2Gore( lateCmd, push, entityLight, *lod, skinned, goreDraws, shaderSeconds );
				} );
			}
			else if ( !goreDraws.empty() )
			{
				VK_DrawGhoul2Gore( cmd, entityPush, entityLight, drawLod, skinSlot.verts, goreDraws, shaderSeconds );
			}
			drawnSubModelCount++;
			drewAnySubModel = true;
		}
		if ( drewAnySubModel )
		{
			drawnEntityCount++;
		}
	}

	VK_ApplyEntityDepthRange( cmd, 0 );
	VK_DrawSolidModels( cmd );
	if ( vk.glowPass )
	{
		VK_DrawRecordedGhoulDraws( cmd, s_glowGhoulDraws );
		return;
	}
	if ( s_debugEntityLogsRemaining > 0 )
	{
		s_debugEntityLogsRemaining--;
		ri.Printf( PRINT_DEVELOPER, "rd-vulkan: ghoul2: %d/%d scene entities drew %d sub-model(s), %d static model(s)\n",
			drawnEntityCount, rtModelCount, drawnSubModelCount, drawnStaticModelCount );
	}
}
