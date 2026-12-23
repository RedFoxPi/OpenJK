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

// Minimal .shader script support - see tr_local.h's declaration of
// VK_GetShaderBlendMode() for what this does and does not do. This is not
// a port of rd-vanilla's tr_shader.cpp (see rd-vulkan/README.md for why
// files aren't reused directly): it's a small brace-depth-tracking scan
// that only extracts one fact - the first stage's blendFunc - using the
// shared, GL-agnostic COM_ParseExt() tokenizer from qcommon/q_shared.cpp.

#include "../server/exe_headers.h"

#include "tr_local.h"
#include <unordered_set>
#include <unordered_map>
#include <string>

static std::unordered_map<std::string, vkBlendMode_t> s_shaderBlendModes;
static bool s_shadersLoaded = false;

struct vkShaderFogParms_t
{
	float color[3];
	float opaqueDist;
};
static std::unordered_map<std::string, vkShaderFogParms_t> s_shaderFogParms;

// First stage's `tcMod scroll <sSpeed> <tSpeed>` and `tcMod scale <sx>
// <sy>`, keyed by shader name - see VK_GetShaderTcModScroll's own comment
// for what this drives. Every other tcMod type (`rotate`/`stretch`/`turb`/
// `transform`/`entityTranslate`) and every rgbGen/alphaGen wave are still
// unread - see rd-vulkan/README.md.
//
// sSpeed/tSpeed are stored already corrected for declaration order against
// `tcMod scale` on the same stage, not the raw per-second speed a bare
// `tcMod scroll` line would suggest - real Quake3 composes a stage's tcMod
// keywords as an ordered matrix stack (each one transforms the *output* of
// whichever came before it), so `tcMod scale` then `tcMod scroll` leaves
// the scroll offset unscaled (scale applies to the base UV only), while
// `tcMod scroll` then `tcMod scale` scales the scroll offset too (scale
// applies to everything after it, including the moving part). Baking that
// distinction into this stored speed once, at parse time, means the
// render-time formula stays the same simple `uv*scale + speed*time` in
// both cases - see ParseShaderFile's own comment at the `tcMod` parsing
// site for the actual order-tracking logic, and VK_GetShaderTcModScroll's
// comment for real confirmed examples of both orderings.
struct vkShaderTcModScroll_t
{
	float sSpeed, tSpeed;
	float scaleS = 1.0f, scaleT = 1.0f; // identity (no visible change) when no `tcMod scale` was declared
};
static std::unordered_map<std::string, vkShaderTcModScroll_t> s_shaderTcModScroll;

// First stage's `tcMod turb <base> <amplitude> <phase> <frequency>`, keyed
// by shader name - `base` is parsed but never stored/used, matching real
// rd-vanilla's own RB_CalcTurbulentTexCoords (tr_shade_calc.cpp), which
// only ever reads amplitude/phase/frequency. Confirmed real, substantial
// usage on this renderer's own test maps after correcting a duplicate-
// shader-name resolution-order bug in the cross-reference methodology
// (two different assets*.pk3 shader files - imp_mine.shader and
// test.shader - both define `textures/impdetention/deathcon1a`; only a
// runtime check of which one this renderer's own real `ri.FS_ListFiles`
// order actually resolves settled it - test.shader's version, the one
// with real tcMod scroll/scale/turb, matching this project's own already-
// shipped tcMod-scroll work for this exact shader): vjun1's
// `textures/impdetention/deathcon1a`/`deathcon1` (the level's electric
// containment field - scroll/scale already real, this closes the
// remaining wobble), `textures/common/water2_water1_vjun1` (a real water
// surface), and `textures/skies/cloudlayer_yavin` (a real yavin1 world
// surface, not the skybox itself). `now = phase + time*frequency` is
// precomputed on the CPU side per distinct value (RE_RenderScene,
// tr_world.cpp), same "compute once per frame, not per vertex" approach
// already used for tcMod scroll's own offset - only `amplitude` and that
// precomputed `now` need to reach world.vert, which does the actual real
// per-vertex sin() evaluation.
struct vkShaderTcModTurb_t
{
	float amplitude = 0.0f, phase = 0.0f, frequency = 0.0f;
};
static std::unordered_map<std::string, vkShaderTcModTurb_t> s_shaderTcModTurb;

// First stage's `alphaGen portal <range>` numeric argument, keyed by shader
// name - the only alphaGen this renderer reads. It exists purely to drive
// VK_GetShaderPortalRange's flare-quad radius (see that function's comment
// and RB_SurfaceFlare in rd-vanilla's real tr_surface.cpp, which this
// mirrors: `radius = tess.shader->portalRange ? tess.shader->portalRange :
// 30`) - every other alphaGen type (`vertex`, `wave`, `lightingSpecular`,
// plain `portal` with no numeric argument, ...) is still unread.
static std::unordered_map<std::string, float> s_shaderPortalRange;

// First stage's `rgbGen const ( r g b )` colour, keyed by shader name - the
// only rgbGen this renderer reads (every other type - `identityLighting`,
// `vertex`, `wave`, ... - is still unread, matching whatever this renderer's
// existing default colour path already does for that surface). Exists to
// drive RE_LoadWorldMap's per-vertex colour overwrite (tr_world.cpp) for a
// small, real, verified family of additive "dust cloud" decal shaders -
// see VK_GetShaderRgbGenConst's own comment.
struct vkShaderRgbConst_t
{
	float color[3];
};
static std::unordered_map<std::string, vkShaderRgbConst_t> s_shaderRgbConst;

// First stage's `rgbGen wave sin <base> <amp> <phase> <freq>`, keyed by
// shader name - `sin` only (see VK_GetShaderRgbWave's own comment for why:
// the only real wave function this checkout's own flare shaders use).
// Unlike `rgbGen const`, this needs to be a real live per-frame value
// (real rd-vanilla's own EvalWaveForm/RB_CalcWaveColor re-evaluate it every
// draw, not a fixed colour baked once), so this only stores the raw wave
// parameters - VK_DrawWorldFlares (tr_world.cpp) evaluates the actual
// formula at draw time.
struct vkShaderRgbWave_t
{
	float base, amp, phase, freq;
};
static std::unordered_map<std::string, vkShaderRgbWave_t> s_shaderRgbWave;

// Shaders whose first stage declares `rgbGen lightingDiffuse` or
// `rgbGen lightingDiffuseEntity` - see VK_ShaderUsesEntityLighting.
static std::unordered_map<std::string, bool> s_shaderRgbLighting;

// Whether the first stage declares ANY `tcGen` keyword at all, keyed by
// shader name - not which kind. Exists purely as a safety gate for
// RE_LoadWorldMap's map-image fallback (tr_world.cpp): `tcGen environment`
// (reflection-vector UV generation this renderer doesn't implement) would
// render an actively wrong static texture if a shader using it were ever
// allowed through that fallback, so the fallback needs to know "does this
// shader use *some* non-default UV generation" without needing to actually
// implement any of them - see that fallback's own comment for the real
// env_glass/glass_security_* shaders this excludes.
static std::unordered_map<std::string, bool> s_shaderHasTcGen;

// Whether the first stage's `tcGen` is specifically `environment` (real
// per-vertex reflection-vector UV generation, RB_CalcEnvironmentTexCoords in
// rd-vanilla's tr_shade_calc.cpp), keyed by shader name. Confirmed real,
// substantial usage on this renderer's own test maps' actual world BSP
// surfaces (not just present somewhere in the broader shader library): 22
// hoth2 surfaces (shiny metal walls, blast panels, doors, the exit beam) and
// 6 vjun1 surfaces (security glass, env_glass, the imperial square trim) all
// declare `tcGen environment` on their first stage. See
// VK_GetShaderTcGenEnvironment and world.vert/RE_LoadWorldMap for the actual
// implementation - this map only records which shaders need it.
static std::unordered_map<std::string, bool> s_shaderTcGenEnvironment;

// First stage's `map <path>` argument, keyed by shader name - see
// VK_GetShaderMapImage's comment for why this exists: a shader's own name is
// NOT reliably the same path as its actual base texture (e.g. hoth2's
// `textures/hoth/metal_lg_lt_vertex`, whose first stage is actually `map
// textures/impgarrison/metal_lg_lt` - a vertex-lit variant shader reusing an
// existing texture under a different name, not a special case - see
// rd-vulkan/README.md). Only real file paths are recorded here - `$whiteimage`/
// `$lightmap`/`$lightmapgrid` (generated images, no file to find) are left
// unrecorded, same "nothing to resolve" outcome as a shader with no `map` at
// all in its first stage.
static std::unordered_map<std::string, std::string> s_shaderMapImage;

// Whether the first stage's base image keyword was specifically `clampmap`
// (real GL_CLAMP(_TO_EDGE) addressing) rather than plain `map` (GL_REPEAT),
// keyed by shader name. This renderer's world sampler was hardcoded to
// REPEAT addressing for every surface regardless of this distinction until
// now - a real, confirmed-exercised bug: `textures/common/dark_dust` and
// its siblings (`tan_gradient`/`dark_orange`/`blue_gradient`, all `clampmap
// textures/common/gradient` - see "World geometry blend modes"/"`rgbGen
// const`..." above for how these additive light-shaft/dust-cloud surfaces
// were found) declare real UVs that range far outside 0..1 on academy1's
// actual BSP data (checked directly: U -5.6..6.5, V -10.25..11.75 across
// all 71 real `dark_dust` surfaces there) - with REPEAT addressing, that
// tiles the gradient texture 5-11 times across each surface instead of
// stretching its edge pixel the one time real Quake3's CLAMP addressing
// would. See VK_ShaderUsesClampMap and RE_LoadWorldMap/
// VK_BuildWorldDescriptorSet (tr_world.cpp) for the actual fix.
static std::unordered_map<std::string, bool> s_shaderClampMap;

// First stage's `alphaFunc` mode, keyed by shader name - 0 = none (the
// common case), 1 = GT0, 2 = LT128, 3 = GE128, 4 = GE192 (real rd-vanilla
// threshold values, checked directly against tr_backend.cpp's own
// qglAlphaFunc calls: GT0 discards alpha<=0, LT128 discards alpha>=0.5,
// GE128 discards alpha<0.5, GE192 discards alpha<0.75). This renderer
// previously ignored `alphaFunc` entirely - a real, confirmed-substantial
// bug: yavin1 alone has 7 real world surfaces using it with NO `blendFunc`
// at all (`models/map_objects/yavin/grass_b`/`plant`/`vines`/`tree09a`/
// `tree09b`/`tree09d`, `textures/yavin/ground_grasssprite_phong_vertex`),
// meaning they were drawn through this renderer's default BLEND_OPAQUE
// path with no alpha handling whatsoever - solid rectangular sprites
// instead of alpha-tested cutout grass/vines/tree foliage. hoth2/vjun1 add
// several real grate shaders (`textures/imperial/grate02_broke`, `textures/
// vjun/grate`/`grate1`/`grate2`) that combine `alphaFunc` with a real
// `blendFunc GL_ONE GL_ZERO` (already classified BLEND_OPAQUE, since that
// exact pair is real Quake3's own "blending explicitly disabled" spelling -
// see BlendFactorsToMode's comment) - same underlying gap, just already
// correctly opaque-classified rather than needing a blend-mode fix too.
// See VK_GetShaderAlphaFunc and world.frag's real discard logic (gated on
// the shared `uvScale.w` push-constant slot, previously unused padding -
// see vkWorldPushConstants_t's own comment, tr_local.h) for the actual fix.
static std::unordered_map<std::string, int> s_shaderAlphaFunc;

// First stage declares `depthWrite` together with a real (non-`GL_ONE
// GL_ZERO`) `blendFunc` - real rd-vanilla's own default is to turn depth
// writing OFF the moment a stage blends, unless this keyword forces it back
// on (see tr_shader.cpp's real ParseStage: `depthMaskBits = 0` right after
// parsing `blendFunc`, unless `depthMaskExplicit` was already set by an
// earlier `depthWrite` line). Real, confirmed-substantial matches on this
// checkout's test maps, first-stage-only (same discipline as every other
// keyword here), confirmed by a temporary debug print (removed before
// committing) of exactly which shaders this renderer's own RE_LoadWorldMap
// resolves `depthWrite=true` for at real map-load time: hoth2's `textures/
// imperial/grate02` (alpha-tested AND alpha-blended, but still needs to
// write depth so it occludes geometry behind it - without this it would
// depth-sort incorrectly against other translucent surfaces and never
// occlude opaque geometry drawn after it), yavin1's `textures/bounty/flag2`,
// `models/map_objects/danger/ship_item01` (a real BSP-compiled surface, not
// just an entity-instanced prop - confirmed by that same debug print firing
// from inside RE_LoadWorldMap's own surface loop), and `models/map_objects/
// yavin/plant` (one of three real definitions of this shader name across
// `models.shader`/`yavin.shader` - the debug print confirms this renderer's
// own real `ri.FS_ListFiles` file-enumeration order resolves it to
// `yavin.shader`'s `blendFunc`+`depthWrite` version, not either of
// `models.shader`'s alphaFunc-only ones, matching real rd-vanilla's own
// same-mechanism resolution). One shader with a real `depthWrite`+
// `blendFunc` combo, yavin1's `textures/factory/T2_Wedge_floorgrate`, is a
// documented no-op here for an unrelated, pre-existing reason: its first
// stage's `map` doesn't match its own shader name (`textures/imperial/
// floorgrate` instead), and the existing map-image-fallback safety gate
// (RE_LoadWorldMap) only covers BLEND_OPAQUE/BLEND_ADDITIVE, not
// BLEND_ALPHA at the time -
// so this surface is currently skipped outright (confirmed absent from the
// same debug print) regardless of this fix. Several other real `depthWrite`
// hits (`textures/imperial/grate02_broke`, `textures/vjun/grate`/`grate1`)
// turned out to be false positives once checked: they combine `depthWrite`
// with `blendFunc GL_ONE GL_ZERO`, which - per BlendFactorsToMode's own
// comment above - already collapses to BLEND_OPAQUE, where depth write is
// already the true default with no override needed at all. Only stored when
// the shader is actually BLEND_ALPHA/BLEND_ADDITIVE for that reason - see
// the `blendMode != BLEND_OPAQUE` guard below. No real BLEND_ADDITIVE +
// depthWrite match exists on any of the 4 test maps, so there's no
// worldPipelineAdditiveDepthWrite variant - see
// vkGlobals_t::worldPipelineAlphaDepthWrite's own comment (tr_local.h).
static std::unordered_map<std::string, bool> s_shaderDepthWrite;

// Shaders whose shader-level `cull` keyword turns face culling off
// (`cull none`/`twosided`/`disable`) - see VK_GetShaderTwoSided.
static std::unordered_map<std::string, bool> s_shaderTwoSided;

// Shader-level `skyParms <farbox> <cloudheight> <innerbox>`: the farbox
// basename ("-" for none) - see VK_GetShaderSkyBox.
static std::unordered_map<std::string, std::string> s_shaderSkyBox;

// Shaders with the shader-level `polygonOffset` keyword (decals, wall
// symbols) - see VK_GetShaderPolygonOffset.
static std::unordered_map<std::string, bool> s_shaderPolygonOffset;

// Shaders with an explicit shader-level `sort`: its value on rd-vanilla's
// shaderSort_t scale - see VK_ShaderSort.
static std::unordered_map<std::string, float> s_shaderSort;

// The values of rd-vanilla's shaderSort_t (tr_local.h) used by name here.
enum
{
	VK_SORT_OPAQUE = 3,
	VK_SORT_DECAL = 4,
	VK_SORT_SEE_THROUGH = 5,
	VK_SORT_BLEND0 = 14,	// alpha blending, filters
	VK_SORT_BLEND1 = 15,	// additive
};

// ParseSort: a name or a number; 0 (also for an unknown word) means none.
static float VK_ParseSort( const char *tok )
{
	static const struct { const char *name; float value; } names[] =
	{
		{ "portal", 1 }, { "sky", 2 }, { "opaque", VK_SORT_OPAQUE }, { "decal", VK_SORT_DECAL },
		{ "seeThrough", VK_SORT_SEE_THROUGH }, { "banner", 6 }, { "inside", 7 }, { "mid_inside", 8 },
		{ "middle", 9 }, { "mid_outside", 10 }, { "outside", 11 }, { "underwater", 13 },
		{ "additive", VK_SORT_BLEND1 }, { "nearest", 21 },
	};
	for ( const auto &n : names )
	{
		if ( !Q_stricmp( tok, n.name ) )
		{
			return n.value;
		}
	}
	return (float)atof( tok );
}

static vkBlendMode_t BlendFactorsToMode( const char *src, const char *dst )
{
	if ( !Q_stricmp( src, "GL_ONE" ) && !Q_stricmp( dst, "GL_ONE" ) )
	{
		return BLEND_ADDITIVE;
	}
	// rd-vanilla special-cases exactly this pair as "blending implicitly
	// disabled" (see tr_shader.cpp ParseStage) - an explicit way of saying
	// the same thing a missing blendFunc keyword says.
	if ( !Q_stricmp( src, "GL_ONE" ) && !Q_stricmp( dst, "GL_ZERO" ) )
	{
		return BLEND_OPAQUE;
	}
	return BLEND_ALPHA;
}

// Full per-stage parse of every shader script (see vkShaderStage_t,
// tr_local.h), keyed by lower-case name. Kept separate from ParseShaderFile's
// first-stage tables below, which models, flares and the 2D path still use.
static std::unordered_map<std::string, std::vector<vkShaderStage_t>> s_shaderStages;
// Names (lower case) of the definitions ParseShaderFile and
// ParseShaderFileStages have already taken. A name defined again is skipped
// whole, so no table takes a property from a definition that lost: several
// are written only when a definition has that property (fogParms, deforms,
// ...), so a later duplicate used to fill in what the winner lacks.
static std::unordered_set<std::string> s_shaderDefined, s_shaderStagesDefined;
static std::unordered_map<std::string, std::vector<vkDeform_t>> s_shaderDeforms;

static std::string VK_LowerShaderKey( const char *name )
{
	char stripped[MAX_QPATH];
	COM_StripExtension( name, stripped, sizeof( stripped ) );
	std::string key = stripped;
	for ( char &c : key )
	{
		c = (char)tolower( (unsigned char)c );
	}
	return key;
}

static VkBlendFactor VK_ParseGLBlendFactor( const char *name, bool *ok )
{
	static const struct { const char *gl; VkBlendFactor vk; } table[] = {
		{ "GL_ONE", VK_BLEND_FACTOR_ONE },
		{ "GL_ZERO", VK_BLEND_FACTOR_ZERO },
		{ "GL_DST_COLOR", VK_BLEND_FACTOR_DST_COLOR },
		{ "GL_ONE_MINUS_DST_COLOR", VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR },
		{ "GL_SRC_COLOR", VK_BLEND_FACTOR_SRC_COLOR },
		{ "GL_ONE_MINUS_SRC_COLOR", VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR },
		{ "GL_SRC_ALPHA", VK_BLEND_FACTOR_SRC_ALPHA },
		{ "GL_ONE_MINUS_SRC_ALPHA", VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA },
		{ "GL_DST_ALPHA", VK_BLEND_FACTOR_DST_ALPHA },
		{ "GL_ONE_MINUS_DST_ALPHA", VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA },
		{ "GL_SRC_ALPHA_SATURATE", VK_BLEND_FACTOR_SRC_ALPHA_SATURATE },
	};
	for ( const auto &e : table )
	{
		if ( !Q_stricmp( name, e.gl ) )
		{
			return e.vk;
		}
	}
	*ok = false;
	return VK_BLEND_FACTOR_ONE;
}

static int VK_ParseWaveFunc( const char *name )
{
	if ( !Q_stricmp( name, "sin" ) ) return 0;
	if ( !Q_stricmp( name, "square" ) ) return 1;
	if ( !Q_stricmp( name, "triangle" ) ) return 2;
	if ( !Q_stricmp( name, "sawtooth" ) ) return 3;
	if ( !Q_stricmp( name, "inversesawtooth" ) ) return 4;
	if ( !Q_stricmp( name, "noise" ) ) return 5;
	return -1;
}

static bool VK_ParseStageWave( const char **p, vkStageWave_t &wave )
{
	wave.func = VK_ParseWaveFunc( COM_ParseExt( p, qfalse ) );
	wave.base = (float)atof( COM_ParseExt( p, qfalse ) );
	wave.amp = (float)atof( COM_ParseExt( p, qfalse ) );
	wave.phase = (float)atof( COM_ParseExt( p, qfalse ) );
	wave.freq = (float)atof( COM_ParseExt( p, qfalse ) );
	return wave.func >= 0;
}

// Parses one stage's body; *p is just past its opening brace and is left
// just past its closing brace. Mirrors the keywords rd-vanilla's ParseStage
// (tr_shader.cpp) understands; anything it doesn't know is skipped.
// Skips the rest of the current line's tokens. Returns true if one of them
// was a closing brace (e.g. `rgbGen identity }` on one line), which then
// ends the block the caller is reading - plain SkipRestOfLine would swallow
// it and desynchronize the rest of the file.
static bool VK_SkipLineTokens( const char **p )
{
	for ( ;; )
	{
		const char *tok = COM_ParseExt( p, qfalse );
		if ( !tok[0] )
		{
			return false;
		}
		if ( !strcmp( tok, "}" ) )
		{
			return true;
		}
	}
}

static void VK_ParseStageBody( const char **p, vkShaderStage_t &stage )
{
	bool haveScale = false, scaleBeforeScroll = false, haveScroll = false, haveRgbGen = false;
	for ( ;; )
	{
		const char *tok = COM_ParseExt( p, qtrue );
		if ( !tok[0] )
		{
			return;
		}
		if ( !strcmp( tok, "}" ) )
		{
			break;
		}
		if ( !Q_stricmp( tok, "detail" ) )
		{
			stage.detail = true;
		}
		else if ( !Q_stricmp( tok, "map" ) || !Q_stricmp( tok, "clampmap" ) )
		{
			stage.clamp = !Q_stricmp( tok, "clampmap" );
			const char *path = COM_ParseExt( p, qfalse );
			if ( !Q_stricmp( path, "$lightmap" ) )
			{
				stage.mapType = STAGEMAP_LIGHTMAP;
			}
			else if ( !Q_stricmp( path, "$whiteimage" ) || !Q_stricmp( path, "$white" ) || !Q_stricmp( path, "*white" ) )
			{
				stage.mapType = STAGEMAP_WHITE;
			}
			else if ( path[0] == '$' || path[0] == '*' || !path[0] )
			{
				stage.unsupported = true;
			}
			else
			{
				stage.images.assign( 1, path );
			}
		}
		else if ( !Q_stricmp( tok, "animMap" ) || !Q_stricmp( tok, "clampanimMap" ) || !Q_stricmp( tok, "oneshotanimMap" ) )
		{
			stage.clamp = Q_stricmp( tok, "animMap" ) != 0;
			stage.oneShotAnim = !Q_stricmp( tok, "oneshotanimMap" );
			stage.animFreq = (float)atof( COM_ParseExt( p, qfalse ) );
			stage.images.clear();
			for ( ;; )
			{
				const char *frame = COM_ParseExt( p, qfalse );
				if ( !frame[0] )
				{
					break;
				}
				if ( stage.images.size() < 8 )
				{
					stage.images.push_back( frame );
				}
			}
		}
		else if ( !Q_stricmp( tok, "surfaceSprites" ) )
		{
			// rd-vanilla's ParseSurfaceSprites: type, width, height,
			// density, fade distance, then the defaults its optional ss*
			// keywords below can override.
			const char *type = COM_ParseExt( p, qfalse );
			vkSurfaceSprite_t &ss = stage.ss;
			ss.type = !Q_stricmp( type, "vertical" ) ? SURFSPRITE_TYPE_VERTICAL :
				!Q_stricmp( type, "oriented" ) ? SURFSPRITE_TYPE_ORIENTED :
				!Q_stricmp( type, "effect" ) ? SURFSPRITE_TYPE_EFFECT :
				!Q_stricmp( type, "flattened" ) ? SURFSPRITE_TYPE_FLATTENED : SURFSPRITE_TYPE_NONE;
			ss.width = (float)atof( COM_ParseExt( p, qfalse ) );
			ss.height = (float)atof( COM_ParseExt( p, qfalse ) );
			ss.density = (float)atof( COM_ParseExt( p, qfalse ) );
			ss.fadeDist = (float)atof( COM_ParseExt( p, qfalse ) );
			if ( ss.width <= 0.0f || ss.height <= 0.0f || ss.density <= 0.0f || ss.fadeDist < 32.0f )
			{
				ss.type = SURFSPRITE_TYPE_NONE;
				stage.unsupported = true;
			}
			ss.fadeMax = ss.fadeDist * 1.33f;
			if ( VK_SkipLineTokens( p ) ) break;
		}
		else if ( !Q_stricmp( tok, "ssFademax" ) )
		{
			stage.ss.fadeMax = (float)atof( COM_ParseExt( p, qfalse ) );
		}
		else if ( !Q_stricmp( tok, "ssFadescale" ) )
		{
			stage.ss.fadeScale = (float)atof( COM_ParseExt( p, qfalse ) );
		}
		else if ( !Q_stricmp( tok, "ssVariance" ) )
		{
			stage.ss.variance[0] = (float)atof( COM_ParseExt( p, qfalse ) );
			stage.ss.variance[1] = (float)atof( COM_ParseExt( p, qfalse ) );
		}
		else if ( !Q_stricmp( tok, "ssHangdown" ) )
		{
			stage.ss.facing = 2;
		}
		else if ( !Q_stricmp( tok, "ssAnyangle" ) )
		{
			stage.ss.facing = 3;
		}
		else if ( !Q_stricmp( tok, "ssFaceup" ) )
		{
			stage.ss.facing = 1;
		}
		else if ( !Q_stricmp( tok, "ssWind" ) )
		{
			COM_ParseExt( p, qfalse );	// wind response isn't implemented (only ssWindidle sway is)
		}
		else if ( !Q_stricmp( tok, "ssWindidle" ) )
		{
			stage.ss.windIdle = (float)atof( COM_ParseExt( p, qfalse ) );
		}
		else if ( !Q_stricmp( tok, "ssVertskew" ) )
		{
			stage.ss.vertSkew = (float)atof( COM_ParseExt( p, qfalse ) );
		}
		else if ( !Q_stricmp( tok, "videoMap" ) )
		{
			// A RoQ cinematic as the stage image (VK_StartShaderVideo).
			const char *video = COM_ParseExt( p, qfalse );
			if ( video[0] )
			{
				stage.mapType = STAGEMAP_VIDEO;
				stage.images.assign( 1, video );
			}
			else
			{
				stage.unsupported = true;
			}
		}
		else if ( !Q_stricmp( tok, "alphaFunc" ) )
		{
			const char *func = COM_ParseExt( p, qfalse );
			stage.alphaFunc = !Q_stricmp( func, "GT0" ) ? 1 : !Q_stricmp( func, "LT128" ) ? 2 :
				!Q_stricmp( func, "GE128" ) ? 3 : !Q_stricmp( func, "GE192" ) ? 4 : 0;
		}
		else if ( !Q_stricmp( tok, "depthWrite" ) )
		{
			stage.depthWrite = true;
		}
		else if ( !Q_stricmp( tok, "depthFunc" ) )
		{
			const char *func = COM_ParseExt( p, qfalse );
			stage.depthFunc = !Q_stricmp( func, "equal" ) ? STAGEDEPTH_EQUAL :
				!Q_stricmp( func, "disable" ) ? STAGEDEPTH_DISABLE : STAGEDEPTH_LEQUAL;
		}
		else if ( !Q_stricmp( tok, "glow" ) )
		{
			stage.glow = true;
		}
		else if ( !Q_stricmp( tok, "blendFunc" ) )
		{
			const char *a = COM_ParseExt( p, qfalse );
			if ( !Q_stricmp( a, "add" ) || !Q_stricmp( a, "GL_add" ) )
			{
				stage.srcBlend = VK_BLEND_FACTOR_ONE;
				stage.dstBlend = VK_BLEND_FACTOR_ONE;
			}
			else if ( !Q_stricmp( a, "filter" ) )
			{
				stage.srcBlend = VK_BLEND_FACTOR_DST_COLOR;
				stage.dstBlend = VK_BLEND_FACTOR_ZERO;
			}
			else if ( !Q_stricmp( a, "blend" ) )
			{
				stage.srcBlend = VK_BLEND_FACTOR_SRC_ALPHA;
				stage.dstBlend = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
			}
			else
			{
				std::string src = a;
				const char *b = COM_ParseExt( p, qfalse );
				bool ok = true;
				stage.srcBlend = VK_ParseGLBlendFactor( src.c_str(), &ok );
				stage.dstBlend = VK_ParseGLBlendFactor( b, &ok );
				if ( !ok )
				{
					stage.srcBlend = VK_BLEND_FACTOR_ONE;
					stage.dstBlend = VK_BLEND_FACTOR_ZERO;
				}
			}
			// rd-vanilla treats GL_ONE GL_ZERO as "no blending".
			stage.blend = !( stage.srcBlend == VK_BLEND_FACTOR_ONE && stage.dstBlend == VK_BLEND_FACTOR_ZERO );
		}
		else if ( !Q_stricmp( tok, "rgbGen" ) )
		{
			const char *a = COM_ParseExt( p, qfalse );
			haveRgbGen = true;
			stage.identityLight = !Q_stricmp( a, "vertex" ) || !Q_stricmp( a, "oneMinusVertex" ) ||
				!Q_stricmp( a, "wave" ) || !Q_stricmp( a, "identityLighting" );
			if ( !Q_stricmp( a, "vertex" ) || !Q_stricmp( a, "exactVertex" ) )
			{
				stage.rgbGen = STAGECOLOR_VERTEX;
			}
			else if ( !Q_stricmp( a, "entity" ) )
			{
				stage.rgbGen = STAGECOLOR_ENTITY;
			}
			else if ( !Q_stricmp( a, "const" ) || !Q_stricmp( a, "constant" ) )
			{
				COM_ParseExt( p, qfalse ); // "("
				stage.rgbConst[0] = (float)atof( COM_ParseExt( p, qfalse ) );
				stage.rgbConst[1] = (float)atof( COM_ParseExt( p, qfalse ) );
				stage.rgbConst[2] = (float)atof( COM_ParseExt( p, qfalse ) );
				COM_ParseExt( p, qfalse ); // ")"
				stage.rgbGen = STAGECOLOR_CONST;
			}
			else if ( !Q_stricmp( a, "wave" ) )
			{
				stage.rgbGen = VK_ParseStageWave( p, stage.rgbWave ) ? STAGECOLOR_WAVE : STAGECOLOR_IDENTITY;
			}
			else
			{
				// identity, identityLighting, lightingDiffuse (on world
				// geometry), entity, oneMinusVertex, ... - all drawn as
				// identity here. See README.md for the lightingDiffuse case.
				stage.rgbGen = STAGECOLOR_IDENTITY;
				stage.rgbLightingDiffuse = !Q_stricmp( a, "lightingDiffuse" ) || !Q_stricmp( a, "lightingDiffuseEntity" );
				stage.rgbEntityColor = !Q_stricmp( a, "lightingDiffuseEntity" );
			}
			if ( VK_SkipLineTokens( p ) ) break;
		}
		else if ( !Q_stricmp( tok, "alphaGen" ) )
		{
			const char *a = COM_ParseExt( p, qfalse );
			stage.alphaGenExplicit = true;
			if ( !Q_stricmp( a, "vertex" ) )
			{
				stage.alphaGen = STAGECOLOR_VERTEX;
			}
			else if ( !Q_stricmp( a, "const" ) || !Q_stricmp( a, "constant" ) )
			{
				stage.alphaConst = (float)atof( COM_ParseExt( p, qfalse ) );
				stage.alphaGen = STAGECOLOR_CONST;
			}
			else if ( !Q_stricmp( a, "wave" ) )
			{
				stage.alphaGen = VK_ParseStageWave( p, stage.alphaWave ) ? STAGECOLOR_WAVE : STAGECOLOR_IDENTITY;
			}
			else if ( !Q_stricmp( a, "lightingSpecular" ) )
			{
				// Computed per vertex in world.vert (RB_CalcSpecularAlpha).
				stage.alphaGen = STAGECOLOR_SPECULAR;
			}
			else if ( !Q_stricmp( a, "entity" ) )
			{
				stage.alphaGen = STAGECOLOR_ENTITY;
			}
			else if ( !Q_stricmp( a, "dot" ) || !Q_stricmp( a, "oneMinusDot" ) )
			{
				// Unused by this game's shaders (0 matches) - skipped.
				stage.unsupported = true;
			}
			else
			{
				// identity, portal, entity, ... - alpha 1.
				stage.alphaGen = STAGECOLOR_IDENTITY;
			}
			if ( VK_SkipLineTokens( p ) ) break;
		}
		else if ( !Q_stricmp( tok, "tcGen" ) || !Q_stricmp( tok, "texGen" ) )
		{
			const char *a = COM_ParseExt( p, qfalse );
			if ( !Q_stricmp( a, "environment" ) )
			{
				stage.tcGenEnvironment = true;
			}
			else if ( !Q_stricmp( a, "lightmap" ) )
			{
				stage.tcGenLightmap = true;
			}
			else if ( Q_stricmp( a, "base" ) && Q_stricmp( a, "texture" ) )
			{
				// vector (unused by this game's shaders) - skipped.
				stage.unsupported = true;
			}
			if ( VK_SkipLineTokens( p ) ) break;
		}
		else if ( !Q_stricmp( tok, "tcMod" ) )
		{
			const char *a = COM_ParseExt( p, qfalse );
			vkTexMod_t mod = {};
			if ( !Q_stricmp( a, "scroll" ) )
			{
				stage.scrollS = (float)atof( COM_ParseExt( p, qfalse ) );
				stage.scrollT = (float)atof( COM_ParseExt( p, qfalse ) );
				haveScroll = true;
				scaleBeforeScroll = haveScale;
				mod.type = TEXMOD_SCROLL;
				mod.p[0] = stage.scrollS;
				mod.p[1] = stage.scrollT;
				stage.texMods.push_back( mod );
			}
			else if ( !Q_stricmp( a, "scale" ) )
			{
				stage.scaleS = (float)atof( COM_ParseExt( p, qfalse ) );
				stage.scaleT = (float)atof( COM_ParseExt( p, qfalse ) );
				haveScale = true;
				mod.type = TEXMOD_SCALE;
				mod.p[0] = stage.scaleS;
				mod.p[1] = stage.scaleT;
				stage.texMods.push_back( mod );
			}
			else if ( !Q_stricmp( a, "rotate" ) )
			{
				mod.type = TEXMOD_ROTATE;
				mod.p[0] = (float)atof( COM_ParseExt( p, qfalse ) );
				stage.texMods.push_back( mod );
			}
			else if ( !Q_stricmp( a, "stretch" ) )
			{
				mod.type = TEXMOD_STRETCH;
				if ( VK_ParseStageWave( p, mod.wave ) )
				{
					stage.texMods.push_back( mod );
				}
			}
			else if ( !Q_stricmp( a, "transform" ) )
			{
				mod.type = TEXMOD_TRANSFORM;
				for ( int k = 0; k < 6; k++ )
				{
					mod.p[k] = (float)atof( COM_ParseExt( p, qfalse ) );
				}
				stage.texMods.push_back( mod );
			}
			else if ( !Q_stricmp( a, "entityTranslate" ) )
			{
				mod.type = TEXMOD_ENTITY_TRANSLATE;
				stage.texMods.push_back( mod );
			}
			else if ( !Q_stricmp( a, "turb" ) )
			{
				(void)COM_ParseExt( p, qfalse ); // base, unused by vanilla's turb
				stage.turbAmplitude = (float)atof( COM_ParseExt( p, qfalse ) );
				stage.turbPhase = (float)atof( COM_ParseExt( p, qfalse ) );
				stage.turbFrequency = (float)atof( COM_ParseExt( p, qfalse ) );
			}
			if ( VK_SkipLineTokens( p ) ) break;
		}
		else
		{
			if ( VK_SkipLineTokens( p ) ) break;
		}
	}
	// Same scroll/scale order baking as the first-stage table
	// (vkShaderTcModScroll_t's comment): scroll then scale scales the
	// scroll too.
	if ( haveScroll && haveScale && !scaleBeforeScroll )
	{
		stage.scrollS *= stage.scaleS;
		stage.scrollT *= stage.scaleT;
	}
	if ( !haveRgbGen )
	{
		// ParseStage's default: identityLighting for these, else identity.
		stage.identityLight = stage.blend &&
			( stage.srcBlend == VK_BLEND_FACTOR_ONE || stage.srcBlend == VK_BLEND_FACTOR_SRC_ALPHA );
	}
	if ( stage.mapType == STAGEMAP_IMAGE && stage.images.empty() )
	{
		stage.unsupported = true;
	}
}

static void ParseShaderFileStages( const char *text )
{
	const char *p = text;
	COM_BeginParseSession();
	for ( ;; )
	{
		const char *shaderName = COM_ParseExt( &p, qtrue );
		if ( !shaderName[0] )
		{
			break;
		}
		std::string key = VK_LowerShaderKey( shaderName );
		const char *tok = COM_ParseExt( &p, qtrue );
		if ( strcmp( tok, "{" ) )
		{
			continue;
		}
		std::vector<vkShaderStage_t> stages;
		std::vector<vkDeform_t> deforms;
		for ( ;; )
		{
			tok = COM_ParseExt( &p, qtrue );
			if ( !tok[0] || !strcmp( tok, "}" ) )
			{
				break;
			}
			if ( !strcmp( tok, "{" ) )
			{
				vkShaderStage_t stage;
				VK_ParseStageBody( &p, stage );
				static const cvar_t *r_detailTextures = ri.Cvar_Get( "r_detailtextures", "1", CVAR_ARCHIVE_ND | CVAR_LATCH );
				if ( !stage.detail || r_detailTextures->integer )
				{
					stages.push_back( stage );
				}
				continue;
			}
			if ( !Q_stricmp( tok, "deformVertexes" ) )
			{
				// rd-vanilla's ParseDeform (tr_shader.cpp). text and
				// projectionShadow aren't world geometry effects - skipped.
				const char *kind = COM_ParseExt( &p, qfalse );
				vkDeform_t d = {};
				bool ok = true;
				if ( !Q_stricmp( kind, "wave" ) )
				{
					d.type = DEFORMV_WAVE;
					const float div = (float)atof( COM_ParseExt( &p, qfalse ) );
					d.spread = div != 0.0f ? 1.0f / div : 100.0f;
					ok = VK_ParseStageWave( &p, d.wave );
				}
				else if ( !Q_stricmp( kind, "bulge" ) )
				{
					d.type = DEFORMV_BULGE;
					d.bulgeWidth = (float)atof( COM_ParseExt( &p, qfalse ) );
					d.bulgeHeight = (float)atof( COM_ParseExt( &p, qfalse ) );
					d.bulgeSpeed = (float)atof( COM_ParseExt( &p, qfalse ) );
				}
				else if ( !Q_stricmp( kind, "move" ) )
				{
					d.type = DEFORMV_MOVE;
					for ( int k = 0; k < 3; k++ )
					{
						d.move[k] = (float)atof( COM_ParseExt( &p, qfalse ) );
					}
					ok = VK_ParseStageWave( &p, d.wave );
				}
				else if ( !Q_stricmp( kind, "normal" ) )
				{
					d.type = DEFORMV_NORMAL;
					d.wave.amp = (float)atof( COM_ParseExt( &p, qfalse ) );
					d.wave.freq = (float)atof( COM_ParseExt( &p, qfalse ) );
				}
				else if ( !Q_stricmp( kind, "autosprite" ) )
				{
					d.type = DEFORMV_AUTOSPRITE;
				}
				else if ( !Q_stricmp( kind, "autosprite2" ) )
				{
					d.type = DEFORMV_AUTOSPRITE2;
				}
				else
				{
					ok = false;
				}
				if ( ok && deforms.size() < 3 )	// MAX_SHADER_DEFORMS
				{
					deforms.push_back( d );
				}
				if ( VK_SkipLineTokens( &p ) ) break;
				continue;
			}
			if ( VK_SkipLineTokens( &p ) ) break;
		}
		// First definition wins, like every other table in this file.
		if ( !s_shaderStagesDefined.insert( key ).second )
		{
			continue;
		}
		if ( !deforms.empty() )
		{
			s_shaderDeforms[key] = deforms;
		}
		s_shaderStages[key] = std::move( stages );
	}
	COM_EndParseSession();
}

const std::vector<vkDeform_t> *VK_GetShaderDeforms( const char *name )
{
	VK_LoadShaderScripts();

	auto it = s_shaderDeforms.find( VK_LowerShaderKey( name ) );
	return it == s_shaderDeforms.end() ? nullptr : &it->second;
}

const std::vector<vkShaderStage_t> *VK_GetShaderStages( const char *name )
{
	VK_LoadShaderScripts();

	auto it = s_shaderStages.find( VK_LowerShaderKey( name ) );
	return it == s_shaderStages.end() ? nullptr : &it->second;
}

// Whether any of the shader's stages is a `glow` stage (rd-vanilla's
// shader->hasGlow) - for surfaces drawn in one pass.
bool VK_ShaderHasGlow( const char *name )
{
	const std::vector<vkShaderStage_t> *stages = VK_GetShaderStages( name );
	if ( stages )
	{
		for ( const vkShaderStage_t &st : *stages )
		{
			if ( st.glow )
			{
				return true;
			}
		}
	}
	return false;
}

// rd-vanilla's EvalWaveForm (tr_shade_calc.cpp): base + table(phase +
// time * freq) * amp, with its sin/square/triangle/sawtooth tables. noise
// is approximated by sin (no random table here).
float VK_EvalStageWave( const vkStageWave_t &wave, float timeSeconds )
{
	float x = wave.phase + timeSeconds * wave.freq;
	x -= floorf( x );
	float t;
	switch ( wave.func )
	{
	case 1: t = x < 0.5f ? 1.0f : -1.0f; break;
	case 2: t = x < 0.25f ? x * 4.0f : ( x < 0.75f ? 2.0f - x * 4.0f : x * 4.0f - 4.0f ); break;
	case 3: t = x; break;
	case 4: t = 1.0f - x; break;
	case 5:
		// rd-vanilla's GEN_NOISE: R_NoiseGet4f( 0, 0, 0, (time + phase) * freq ).
		return wave.base + R_NoiseGet4f( 0, 0, 0, ( timeSeconds + wave.phase ) * wave.freq ) * wave.amp;
	default: t = sinf( x * 2.0f * (float)M_PI ); break;
	}
	return wave.base + t * wave.amp;
}

float VK_EvalStageRgbWave( const vkStageWave_t &wave, float timeSeconds )
{
	// RB_CalcWaveColor: tr.identityLight for all but noise.
	return VK_EvalStageWave( wave, timeSeconds ) * ( wave.func == 5 ? 1.0f : VK_IdentityLight() );
}

// Composes "apply T after the current matrix".
static void VK_ApplyTexTransform( float m[6], float a, float b, float c, float d, float e, float f )
{
	const float n0 = a * m[0] + b * m[3];
	const float n1 = a * m[1] + b * m[4];
	const float n2 = a * m[2] + b * m[5] + c;
	const float n3 = d * m[0] + e * m[3];
	const float n4 = d * m[1] + e * m[4];
	const float n5 = d * m[2] + e * m[5] + f;
	m[0] = n0; m[1] = n1; m[2] = n2; m[3] = n3; m[4] = n4; m[5] = n5;
}

void VK_StageTexMatrix( const vkShaderStage_t &stage, float timeSeconds, const float *entityTexCoord, float m[6] )
{
	m[0] = 1.0f; m[1] = 0.0f; m[2] = 0.0f;
	m[3] = 0.0f; m[4] = 1.0f; m[5] = 0.0f;
	for ( const vkTexMod_t &mod : stage.texMods )
	{
		switch ( mod.type )
		{
		case TEXMOD_SCROLL:
		case TEXMOD_ENTITY_TRANSLATE:
		{
			// RB_CalcScrollTexCoords: only the fractional offset matters,
			// and keeping it small keeps float precision.
			float ss, st;
			if ( mod.type == TEXMOD_SCROLL )
			{
				ss = mod.p[0] * timeSeconds;
				st = mod.p[1] * timeSeconds;
			}
			else
			{
				ss = entityTexCoord ? entityTexCoord[0] * timeSeconds : 0.0f;
				st = entityTexCoord ? entityTexCoord[1] * timeSeconds : 0.0f;
			}
			ss -= floorf( ss );
			st -= floorf( st );
			VK_ApplyTexTransform( m, 1.0f, 0.0f, ss, 0.0f, 1.0f, st );
			break;
		}
		case TEXMOD_SCALE:
			VK_ApplyTexTransform( m, mod.p[0], 0.0f, 0.0f, 0.0f, mod.p[1], 0.0f );
			break;
		case TEXMOD_ROTATE:
		{
			// RB_CalcRotateTexCoords: rotate about (0.5, 0.5).
			const float rad = -mod.p[0] * timeSeconds * ( (float)M_PI / 180.0f );
			const float sv = sinf( rad ), cv = cosf( rad );
			VK_ApplyTexTransform( m, cv, -sv, 0.5f - 0.5f * cv + 0.5f * sv,
				sv, cv, 0.5f - 0.5f * sv - 0.5f * cv );
			break;
		}
		case TEXMOD_STRETCH:
		{
			// RB_CalcStretchTexCoords: scale about (0.5, 0.5) by 1/wave.
			const float w = VK_EvalStageWave( mod.wave, timeSeconds );
			const float pp = fabsf( w ) > 1e-4f ? 1.0f / w : 1e4f;
			VK_ApplyTexTransform( m, pp, 0.0f, 0.5f - 0.5f * pp, 0.0f, pp, 0.5f - 0.5f * pp );
			break;
		}
		case TEXMOD_TRANSFORM:
			// RB_CalcTransformTexCoords: s' = s*m00 + t*m10 + t0,
			// t' = s*m01 + t*m11 + t1.
			VK_ApplyTexTransform( m, mod.p[0], mod.p[2], mod.p[4], mod.p[1], mod.p[3], mod.p[5] );
			break;
		}
	}
}

// Scans one already-loaded .shader file's text for "<name> { <stages...> }"
// blocks and records each name's first stage's blendFunc. Everything else
// (tcMod, rgbGen, sky/fog params, later stages...) is skipped over via
// brace-depth tracking, not understood.
// Images a `nomipmaps` shader uses: its stage maps (map, clampmap and the
// animMap frames) and its own name (an implicit image). rd-vanilla uploads
// a shader's stage images without mipmaps when the shader says so
// (R_FindImageFile's mipmap = !shader.noMipMaps); VK_FindImage consults
// this. Keys are lowercased and extension-less, like VK_IsNoMipImage's.
static std::unordered_set<std::string> s_noMipImages;
// Likewise for `nopicmip` (and `nomipmaps`, which implies it): images
// r_picmip doesn't scale down (R_FindImageFile's allowPicmip =
// !shader.noPicMip).
static std::unordered_set<std::string> s_noPicMipImages;
static std::unordered_set<std::string> s_noCompressImages;	// `noTC`

static std::string VK_NoMipImageKey( const char *name )
{
	std::string key = name;
	for ( char &c : key ) c = (char)tolower( (unsigned char)c );
	const size_t dot = key.find_last_of( '.' );
	const size_t slash = key.find_last_of( '/' );
	if ( dot != std::string::npos && ( slash == std::string::npos || dot > slash ) )
	{
		key.resize( dot );
	}
	return key;
}

static void VK_RecordNoMipShaderImages( std::unordered_set<std::string> &set, const char *shaderName,
	const char *bodyStart, const char *bodyEnd )
{
	set.insert( VK_NoMipImageKey( shaderName ) );
	std::string body( bodyStart, bodyEnd > bodyStart ? (size_t)( bodyEnd - bodyStart ) : 0 );
	const char *q = body.c_str();
	for ( ;; )
	{
		const char *tok = COM_ParseExt( &q, qtrue );
		if ( !tok[0] )
		{
			break;
		}
		if ( !Q_stricmp( tok, "map" ) || !Q_stricmp( tok, "clampmap" ) )
		{
			const char *img = COM_ParseExt( &q, qfalse );
			if ( img[0] && img[0] != '$' )
			{
				set.insert( VK_NoMipImageKey( img ) );
			}
		}
		else if ( !Q_stricmp( tok, "animMap" ) || !Q_stricmp( tok, "clampanimmap" ) || !Q_stricmp( tok, "oneshotanimmap" ) )
		{
			COM_ParseExt( &q, qfalse );	// frequency
			for ( ;; )
			{
				const char *img = COM_ParseExt( &q, qfalse );
				if ( !img[0] )
				{
					break;
				}
				set.insert( VK_NoMipImageKey( img ) );
			}
		}
	}
}

bool VK_IsNoMipImage( const char *name )
{
	return name && s_noMipImages.count( VK_NoMipImageKey( name ) ) > 0;
}

// Vanilla's `noTC` keyword: the shader's images aren't compressed.
bool VK_IsNoCompressImage( const char *name )
{
	return name && s_noCompressImages.count( VK_NoMipImageKey( name ) ) > 0;
}

bool VK_IsNoPicMipImage( const char *name )
{
	return name && s_noPicMipImages.count( VK_NoMipImageKey( name ) ) > 0;
}

static void ParseShaderFile( const char *text )
{
	const char *p = text;

	COM_BeginParseSession();

	for ( ;; )
	{
		const char *shaderName = COM_ParseExt( &p, qtrue );
		if ( !shaderName[0] )
		{
			break;
		}
		std::string name = shaderName;

		const char *tok = COM_ParseExt( &p, qtrue );
		if ( strcmp( tok, "{" ) )
		{
			// Not a shader block opener where one was expected - drop both
			// tokens and try to resync on the next one.
			continue;
		}

		const char *bodyStart = p;
		bool noMipMaps = false;
		bool noPicMip = false;
		bool noCompress = false;
		int depth = 1;
		bool inFirstStage = false;
		bool sawFirstStage = false;
		// A defined shader's first stage defaults to opaque (no blendFunc
		// keyword = blending disabled, see BLEND_OPAQUE) unless a blendFunc
		// keyword says otherwise below.
		vkBlendMode_t blendMode = BLEND_OPAQUE;
		bool haveFogParms = false;
		vkShaderFogParms_t fogParms = {};
		bool haveTcModScroll = false;
		bool haveTcModScale = false;
		// True only if `tcMod scale` was seen before `tcMod scroll` on this
		// stage - see vkShaderTcModScroll_t's own comment for why this
		// changes what gets stored. Meaningless (never read) when only one
		// of the two is present.
		bool tcModScaleBeforeScroll = false;
		vkShaderTcModScroll_t tcModScroll = {};
		bool haveTcModTurb = false;
		vkShaderTcModTurb_t tcModTurb = {};
		bool havePortalRange = false;
		float portalRange = 0.0f;
		bool haveRgbConst = false;
		vkShaderRgbConst_t rgbConst = {};
		bool haveRgbWave = false;
		vkShaderRgbWave_t rgbWave = {};
		bool rgbLighting = false;
		bool hasTcGen = false;
		bool tcGenEnvironment = false;
		std::string mapImage;
		bool clampMap = false;
		int alphaFuncMode = 0;
		bool depthWriteKeyword = false;
		bool twoSided = false;
		bool polygonOffset = false;
		float sort = 0.0f;	// no `sort` keyword
		std::string skyBox;
		bool haveSkyBox = false;

		while ( depth > 0 )
		{
			tok = COM_ParseExt( &p, qtrue );
			if ( !tok[0] )
			{
				// Unexpected EOF mid-shader - abandon this entry.
				break;
			}

			if ( !strcmp( tok, "{" ) )
			{
				depth++;
				if ( depth == 2 && !sawFirstStage )
				{
					inFirstStage = true;
				}
				continue;
			}

			if ( !strcmp( tok, "}" ) )
			{
				depth--;
				if ( depth == 1 && inFirstStage )
				{
					inFirstStage = false;
					sawFirstStage = true;
				}
				continue;
			}

			// Shader-level `cull`, same values as rd-vanilla's ParseShader
			// (tr_shader.cpp): none/twosided/disable draw both sides.
			// back/backside/backsided (CT_BACK_SIDED, culls the other way)
			// is treated as two-sided too, since only one culled pipeline
			// direction exists here - drawing an extra side is the safe
			// failure, culling the visible one is not.
			if ( depth == 1 && !Q_stricmp( tok, "polygonOffset" ) )
			{
				polygonOffset = true;
				continue;
			}

			if ( depth == 1 && !Q_stricmp( tok, "sort" ) )
			{
				// rd-vanilla's ParseSort; SS_SEE_THROUGH is 5, a value of 0
				// counts as no sort at all.
				tok = COM_ParseExt( &p, qfalse );
				sort = VK_ParseSort( tok );
				continue;
			}

			if ( depth == 1 && !Q_stricmp( tok, "nomipmaps" ) )
			{
				noMipMaps = true;
				noPicMip = true;
				continue;
			}

			if ( depth == 1 && !Q_stricmp( tok, "noTC" ) )
			{
				noCompress = true;
				continue;
			}

			if ( depth == 1 && !Q_stricmp( tok, "nopicmip" ) )
			{
				noPicMip = true;
				continue;
			}

			if ( depth == 1 && !Q_stricmp( tok, "skyParms" ) )
			{
				skyBox = COM_ParseExt( &p, qfalse );
				haveSkyBox = true;
				COM_ParseExt( &p, qfalse );	// cloud height
				COM_ParseExt( &p, qfalse );	// inner box
				continue;
			}

			if ( depth == 1 && !Q_stricmp( tok, "cull" ) )
			{
				const char *mode = COM_ParseExt( &p, qfalse );
				if ( !Q_stricmp( mode, "none" ) || !Q_stricmp( mode, "twosided" ) || !Q_stricmp( mode, "disable" ) ||
					!Q_stricmp( mode, "back" ) || !Q_stricmp( mode, "backside" ) || !Q_stricmp( mode, "backsided" ) )
				{
					twoSided = true;
				}
				continue;
			}

			// fogparms is a top-level shader keyword (depth 1, same level
			// as a stage's own opening brace), not something inside a
			// stage - unlike blendFunc below. Syntax: `fogparms ( r g b )
			// opaqueDistance` (a literal parenthesized triple, then a
			// plain number - see fogs.shader for real examples).
			if ( depth == 1 && !Q_stricmp( tok, "fogparms" ) )
			{
				const char *paren = COM_ParseExt( &p, qfalse );
				if ( !strcmp( paren, "(" ) )
				{
					fogParms.color[0] = (float)atof( COM_ParseExt( &p, qfalse ) );
					fogParms.color[1] = (float)atof( COM_ParseExt( &p, qfalse ) );
					fogParms.color[2] = (float)atof( COM_ParseExt( &p, qfalse ) );
					COM_ParseExt( &p, qfalse ); // closing ")"
					fogParms.opaqueDist = (float)atof( COM_ParseExt( &p, qfalse ) );
					haveFogParms = true;
				}
				continue;
			}

			// `map <path>` or `clampmap <path>` is the stage's base image -
			// only the first stage's, and only its first `map`/`clampmap`
			// keyword if a stage somehow has more than one (real shaders
			// don't). `$whiteimage`/`$lightmap`/`$lightmapgrid` are
			// generated placeholders, not files - see mapImage's own
			// comment (s_shaderMapImage) for why those are deliberately left
			// unrecorded rather than treated as a (nonexistent) file path.
			// `clampmap` is NOT just a spelling variant of `map` - real
			// Quake3 gives it GL_CLAMP(_TO_EDGE) texture addressing instead
			// of the default GL_REPEAT (see s_shaderClampMap's own comment
			// for the real, confirmed-visible bug this distinction fixes).
			if ( depth == 2 && inFirstStage && mapImage.empty() &&
				( !Q_stricmp( tok, "map" ) || !Q_stricmp( tok, "clampmap" ) ) )
			{
				bool isClampMap = !Q_stricmp( tok, "clampmap" );
				const char *path = COM_ParseExt( &p, qfalse );
				if ( path[0] && path[0] != '$' )
				{
					mapImage = path;
					clampMap = isClampMap;
				}
				continue;
			}

			// tcMod is a per-stage keyword with a type-specific argument
			// count (`scroll <s> <t>`, `scale <sx> <sy>`, `rotate <deg/sec>`,
			// `stretch <func> <base> <amp> <phase> <freq>`, ...) - only
			// `scroll`'s and `scale`'s own numeric arguments are understood
			// and recorded here (see VK_GetShaderTcModScroll's comment for
			// why just these two). Every other tcMod type's numeric
			// arguments are deliberately left unconsumed after their type
			// keyword is read - they fall through to the bottom of this
			// loop as ordinary unmatched tokens and are silently skipped,
			// exactly like any other unrecognized keyword already is
			// (blendFunc/map's own specific handling works the same way:
			// anything not specifically intercepted is just ignored, not an
			// error).
			if ( depth == 2 && inFirstStage && !Q_stricmp( tok, "tcMod" ) )
			{
				std::string modType = COM_ParseExt( &p, qfalse );
				if ( !Q_stricmp( modType.c_str(), "scroll" ) )
				{
					tcModScroll.sSpeed = (float)atof( COM_ParseExt( &p, qfalse ) );
					tcModScroll.tSpeed = (float)atof( COM_ParseExt( &p, qfalse ) );
					haveTcModScroll = true;
					// See vkShaderTcModScroll_t's own comment - scale was
					// already seen on this stage means scale came first.
					if ( haveTcModScale )
					{
						tcModScaleBeforeScroll = true;
					}
				}
				else if ( !Q_stricmp( modType.c_str(), "scale" ) )
				{
					tcModScroll.scaleS = (float)atof( COM_ParseExt( &p, qfalse ) );
					tcModScroll.scaleT = (float)atof( COM_ParseExt( &p, qfalse ) );
					haveTcModScale = true;
				}
				else if ( !Q_stricmp( modType.c_str(), "turb" ) )
				{
					// `tcMod turb <base> <amplitude> <phase> <frequency>` -
					// base is parsed (to advance past it correctly) but never
					// used, matching real rd-vanilla's own
					// RB_CalcTurbulentTexCoords (tr_shade_calc.cpp), which
					// only ever reads wf->amplitude/phase/frequency - see
					// s_shaderTcModTurb's own comment for the real formula.
					(void)COM_ParseExt( &p, qfalse );
					tcModTurb.amplitude = (float)atof( COM_ParseExt( &p, qfalse ) );
					tcModTurb.phase = (float)atof( COM_ParseExt( &p, qfalse ) );
					tcModTurb.frequency = (float)atof( COM_ParseExt( &p, qfalse ) );
					haveTcModTurb = true;
				}
				continue;
			}

			// `alphaGen portal <range>` - only the numeric range argument is
			// recorded (see s_shaderPortalRange's own comment); every other
			// alphaGen keyword/argument falls through unconsumed like any
			// other unrecognized token.
			if ( depth == 2 && inFirstStage && !Q_stricmp( tok, "alphaGen" ) )
			{
				std::string a = COM_ParseExt( &p, qfalse );
				if ( !Q_stricmp( a.c_str(), "portal" ) )
				{
					const char *rangeTok = COM_ParseExt( &p, qfalse );
					if ( rangeTok[0] )
					{
						portalRange = (float)atof( rangeTok );
						havePortalRange = true;
					}
				}
				continue;
			}

			// `rgbGen const ( r g b )` and `rgbGen wave <func> <base> <amp>
			// <phase> <freq>` (sin only - see s_shaderRgbWave's own
			// comment) are recorded (see s_shaderRgbConst's own comment for
			// const); every other rgbGen keyword (`identityLighting`,
			// `vertex`, non-sin wave functions, ...) falls through
			// unconsumed like any other unrecognized token, same "not
			// specifically intercepted" pattern as alphaGen above.
			if ( depth == 2 && inFirstStage && !Q_stricmp( tok, "rgbGen" ) )
			{
				std::string a = COM_ParseExt( &p, qfalse );
				if ( !Q_stricmp( a.c_str(), "lightingDiffuse" ) || !Q_stricmp( a.c_str(), "lightingDiffuseEntity" ) )
				{
					rgbLighting = true;
				}
				else if ( !Q_stricmp( a.c_str(), "const" ) )
				{
					const char *paren = COM_ParseExt( &p, qfalse );
					if ( !strcmp( paren, "(" ) )
					{
						rgbConst.color[0] = (float)atof( COM_ParseExt( &p, qfalse ) );
						rgbConst.color[1] = (float)atof( COM_ParseExt( &p, qfalse ) );
						rgbConst.color[2] = (float)atof( COM_ParseExt( &p, qfalse ) );
						COM_ParseExt( &p, qfalse ); // closing ")"
						haveRgbConst = true;
					}
				}
				else if ( !Q_stricmp( a.c_str(), "wave" ) )
				{
					std::string func = COM_ParseExt( &p, qfalse );
					float base = (float)atof( COM_ParseExt( &p, qfalse ) );
					float amp = (float)atof( COM_ParseExt( &p, qfalse ) );
					float phase = (float)atof( COM_ParseExt( &p, qfalse ) );
					float freq = (float)atof( COM_ParseExt( &p, qfalse ) );
					if ( !Q_stricmp( func.c_str(), "sin" ) )
					{
						rgbWave.base = base;
						rgbWave.amp = amp;
						rgbWave.phase = phase;
						rgbWave.freq = freq;
						haveRgbWave = true;
					}
				}
				continue;
			}

			// `tcGen <type>` - whether the keyword appears at all is recorded
			// (see s_shaderHasTcGen's own comment) and the type itself is
			// checked for `environment` specifically (see
			// s_shaderTcGenEnvironment's comment - the one tcGen mode this
			// renderer actually implements). Any further arguments a type
			// might take (`tcGen vector` takes two extra vec3s) are
			// deliberately left unconsumed, same as tcMod's own unhandled
			// types above - harmless, since they don't match any recognized
			// keyword on the next iterations either.
			if ( depth == 2 && inFirstStage && !Q_stricmp( tok, "tcGen" ) )
			{
				hasTcGen = true;
				const char *type = COM_ParseExt( &p, qfalse );
				if ( !Q_stricmp( type, "environment" ) )
				{
					tcGenEnvironment = true;
				}
				continue;
			}

			// `alphaFunc <GT0|LT128|GE128|GE192>` - real per-pixel alpha
			// testing (a hard discard, not blending) real Quake3 uses for
			// cutout foliage/grates. See s_shaderAlphaFunc's own comment for
			// the real, confirmed-visible bug this fixes and the exact
			// threshold values (matched against rd-vanilla's own
			// NameToAFunc/qglAlphaFunc calls, not guessed).
			if ( depth == 2 && inFirstStage && !Q_stricmp( tok, "alphaFunc" ) )
			{
				const char *func = COM_ParseExt( &p, qfalse );
				if ( !Q_stricmp( func, "GT0" ) )
				{
					alphaFuncMode = 1;
				}
				else if ( !Q_stricmp( func, "LT128" ) )
				{
					alphaFuncMode = 2;
				}
				else if ( !Q_stricmp( func, "GE128" ) )
				{
					alphaFuncMode = 3;
				}
				else if ( !Q_stricmp( func, "GE192" ) )
				{
					alphaFuncMode = 4;
				}
				continue;
			}

			// `depthWrite` - see s_shaderDepthWrite's own comment for what
			// real gap this closes and why it only matters combined with a
			// real (non-`GL_ONE GL_ZERO`) `blendFunc`.
			if ( depth == 2 && inFirstStage && !Q_stricmp( tok, "depthWrite" ) )
			{
				depthWriteKeyword = true;
				continue;
			}

			if ( depth == 2 && inFirstStage && !Q_stricmp( tok, "blendFunc" ) )
			{
				// COM_ParseExt returns a pointer into its own single static
				// buffer (com_token) - reused on every call. Copying the
				// first token into a local std::string before parsing the
				// second is not just tidiness: without it, parsing `b`
				// silently overwrites the very buffer `a` still points at,
				// so BlendFactorsToMode ends up comparing (b, b) instead of
				// (a, b). Confirmed the hard way - this exact aliasing bug
				// classified every explicit two-token `blendFunc GL_ONE
				// GL_ZERO` shader (the standard "opaque" spelling, used
				// throughout shaders/players.shader) as BLEND_ALPHA instead
				// of BLEND_OPAQUE, which silently defeated
				// RE_LoadWorldMap's/VK_LoadGhoul2Model's BLEND_OPAQUE-gated
				// shader-script fallback for every shader that took this
				// branch - e.g. vjun1's jedi_tf NPC, whose torso skin
				// resolves through exactly such a shader (models/players/
				// jedi_tf/torso_01_clothes) and rendered invisible as a
				// result. A shader with no blendFunc keyword at all (the
				// default-OPAQUE path just below, never entering this
				// block) was never affected, which is why this went
				// unnoticed through hoth2's earlier, similar-looking fix.
				std::string a = COM_ParseExt( &p, qfalse );
				if ( !Q_stricmp( a.c_str(), "add" ) )
				{
					blendMode = BLEND_ADDITIVE;
				}
				else if ( !Q_stricmp( a.c_str(), "blend" ) )
				{
					blendMode = BLEND_ALPHA;
				}
				else if ( !Q_stricmp( a.c_str(), "filter" ) )
				{
					// GL_DST_COLOR/GL_ZERO (multiply) - no matching pipeline
					// yet, alpha blend is the closest approximation we have.
					blendMode = BLEND_ALPHA;
				}
				else if ( !a.empty() )
				{
					const char *b = COM_ParseExt( &p, qfalse );
					blendMode = BlendFactorsToMode( a.c_str(), b );
				}
			}
		}

		// First definition wins (VK_LoadShaderScripts reads the files in
		// rd-vanilla's order for that), and wins whole.
		if ( !s_shaderDefined.insert( VK_LowerShaderKey( name.c_str() ) ).second )
		{
			continue;
		}
		if ( s_shaderBlendModes.find( name ) == s_shaderBlendModes.end() )
		{
			s_shaderBlendModes[name] = blendMode;
		}
		if ( haveFogParms && s_shaderFogParms.find( name ) == s_shaderFogParms.end() )
		{
			s_shaderFogParms[name] = fogParms;
		}
		if ( !mapImage.empty() && s_shaderMapImage.find( name ) == s_shaderMapImage.end() )
		{
			s_shaderMapImage[name] = mapImage;
			s_shaderClampMap[name] = clampMap;
		}
		if ( ( haveTcModScroll || haveTcModScale ) && s_shaderTcModScroll.find( name ) == s_shaderTcModScroll.end() )
		{
			// `tcMod scroll` then `tcMod scale` (scaleBeforeScroll false,
			// the default) scales the moving part too - see
			// vkShaderTcModScroll_t's own comment for the full reasoning.
			// Baking that into the stored speed here, once, keeps the
			// render-time formula (world.vert) the same simple
			// `uv*scale + speed*time` regardless of which order a given
			// shader actually declared them in.
			if ( haveTcModScroll && haveTcModScale && !tcModScaleBeforeScroll )
			{
				tcModScroll.sSpeed *= tcModScroll.scaleS;
				tcModScroll.tSpeed *= tcModScroll.scaleT;
			}
			s_shaderTcModScroll[name] = tcModScroll;
		}
		if ( haveTcModTurb && s_shaderTcModTurb.find( name ) == s_shaderTcModTurb.end() )
		{
			s_shaderTcModTurb[name] = tcModTurb;
		}
		if ( havePortalRange && s_shaderPortalRange.find( name ) == s_shaderPortalRange.end() )
		{
			s_shaderPortalRange[name] = portalRange;
		}
		if ( haveRgbConst && s_shaderRgbConst.find( name ) == s_shaderRgbConst.end() )
		{
			s_shaderRgbConst[name] = rgbConst;
		}
		if ( haveRgbWave && s_shaderRgbWave.find( name ) == s_shaderRgbWave.end() )
		{
			s_shaderRgbWave[name] = rgbWave;
		}
		if ( twoSided && s_shaderTwoSided.find( name ) == s_shaderTwoSided.end() )
		{
			s_shaderTwoSided[name] = true;
		}
		if ( polygonOffset && s_shaderPolygonOffset.find( name ) == s_shaderPolygonOffset.end() )
		{
			s_shaderPolygonOffset[name] = true;
		}
		if ( sort != 0.0f && s_shaderSort.find( name ) == s_shaderSort.end() )
		{
			s_shaderSort[name] = sort;
		}
		if ( haveSkyBox && s_shaderSkyBox.find( name ) == s_shaderSkyBox.end() )
		{
			s_shaderSkyBox[name] = skyBox;
		}
		if ( s_shaderRgbLighting.find( name ) == s_shaderRgbLighting.end() )
		{
			// Recorded for every parsed shader (not just lit ones) so the
			// first definition wins, like every other table here.
			s_shaderRgbLighting[name] = rgbLighting;
		}
		if ( hasTcGen && s_shaderHasTcGen.find( name ) == s_shaderHasTcGen.end() )
		{
			s_shaderHasTcGen[name] = true;
		}
		if ( tcGenEnvironment && s_shaderTcGenEnvironment.find( name ) == s_shaderTcGenEnvironment.end() )
		{
			s_shaderTcGenEnvironment[name] = true;
		}
		if ( alphaFuncMode != 0 && s_shaderAlphaFunc.find( name ) == s_shaderAlphaFunc.end() )
		{
			s_shaderAlphaFunc[name] = alphaFuncMode;
		}
		// Only meaningful when the shader is actually blended - see
		// s_shaderDepthWrite's own comment for why BLEND_OPAQUE (including
		// the `blendFunc GL_ONE GL_ZERO` idiom) is deliberately excluded
		// here: it already writes depth by default, with nothing to
		// override.
		if ( depthWriteKeyword && blendMode != BLEND_OPAQUE && s_shaderDepthWrite.find( name ) == s_shaderDepthWrite.end() )
		{
			s_shaderDepthWrite[name] = true;
		}
		if ( noMipMaps )
		{
			VK_RecordNoMipShaderImages( s_noMipImages, name.c_str(), bodyStart, p );
		}
		if ( noCompress )
		{
			VK_RecordNoMipShaderImages( s_noCompressImages, name.c_str(), bodyStart, p );
		}
		if ( noPicMip )
		{
			VK_RecordNoMipShaderImages( s_noPicMipImages, name.c_str(), bodyStart, p );
		}
	}

	COM_EndParseSession();
}

void VK_LoadShaderScripts( void )
{
	if ( s_shadersLoaded )
	{
		return;
	}
	s_shadersLoaded = true;

	int numShaderFiles = 0;
	char **shaderFiles = ri.FS_ListFiles( "shaders", ".shader", &numShaderFiles );
	if ( !shaderFiles || !numShaderFiles )
	{
		if ( shaderFiles )
		{
			ri.FS_FreeFileList( shaderFiles );
		}
		return;
	}

	// Last file first: rd-vanilla's ScanAndLoadShaderFiles joins the files in
	// reverse order and takes a name's first definition in that text, so of
	// a shader defined in two files the later-listed file's wins. hoth2's
	// terrain_0to1 is one: hoth.shader's has an unlit first stage,
	// hoth_test_terrain.shader's (the one vanilla draws) a vertex-lit one -
	// reading forward drew the blend strips on hoth2 too light.
	for ( int i = numShaderFiles - 1; i >= 0; i-- )
	{
		char filename[MAX_QPATH];
		Com_sprintf( filename, sizeof( filename ), "shaders/%s", shaderFiles[i] );

		char *buffer = nullptr;
		long len = ri.FS_ReadFile( filename, (void **)&buffer );
		if ( !buffer || len <= 0 )
		{
			continue;
		}

		// FS_ReadFile's buffer isn't guaranteed null-terminated - copy into a
		// null-terminated std::string before handing it to COM_ParseExt,
		// which expects a plain C string.
		std::string text( buffer, (size_t)len );
		ri.FS_FreeFile( buffer );

		ParseShaderFile( text.c_str() );
		ParseShaderFileStages( text.c_str() );
	}

	ri.FS_FreeFileList( shaderFiles );

	ri.Printf( PRINT_ALL, "rd-vulkan: parsed %d .shader file(s), %d blend mode(s) recorded\n",
		numShaderFiles, (int)s_shaderBlendModes.size() );
}

// A .shader block's own name never carries a file extension, but callers
// routinely look one up by a name that does - most commonly a .skin file's
// own surface-override lines, which are free to write a shader reference
// exactly like a texture path complete with extension (e.g. jedi_tf's real
// torso_a1.skin: `torsoa,models/players/jedi_tf/torso_01_clothes.tga`) even
// when that "shader" is actually a .shader script block named without one
// (`models/players/jedi_tf/torso_01_clothes { ... }`, shaders/
// players.shader). rd-vanilla's real R_FindShader/R_FindShaderByName both
// unconditionally COM_StripExtension the incoming name before comparing
// against defined shader names for exactly this reason - confirmed the hard
// way here: without this, VK_GetShaderBlendMode/VK_GetShaderMapImage below
// looked up "...torso_01_clothes.tga" against a map keyed by
// "...torso_01_clothes", missed every time, and silently dropped that NPC's
// torso (and every other surface sharing this same extension-on-a-shader-
// name skin convention) - not a hoth2-style missing-fallback gap, this one
// had the right fallback already, just never actually matched anything.
static std::string VK_StripShaderNameExtension( const char *name )
{
	char stripped[MAX_QPATH];
	COM_StripExtension( name, stripped, sizeof( stripped ) );
	return stripped;
}

vkBlendMode_t VK_GetShaderBlendMode( const char *name, vkBlendMode_t notFoundDefault )
{
	VK_LoadShaderScripts();

	auto it = s_shaderBlendModes.find( VK_StripShaderNameExtension( name ) );
	if ( it != s_shaderBlendModes.end() )
	{
		return it->second;
	}
	return notFoundDefault;
}

// Looks up a fog shader's `fogparms` (see VK_LoadWorldFog, tr_world.cpp,
// the only caller - BSP LUMP_FOGS entries reference a shader by name for
// its color/opaque-distance, not a texture). Returns false (color/dist
// left untouched) if the shader wasn't found or never declared fogparms.
bool VK_GetShaderFogParms( const char *name, float color[3], float *opaqueDist )
{
	VK_LoadShaderScripts();

	auto it = s_shaderFogParms.find( VK_StripShaderNameExtension( name ) );
	if ( it == s_shaderFogParms.end() )
	{
		return false;
	}
	color[0] = it->second.color[0];
	color[1] = it->second.color[1];
	color[2] = it->second.color[2];
	*opaqueDist = it->second.opaqueDist;
	return true;
}

// Looks up a shader's first stage's `tcMod scroll <sSpeed> <tSpeed>` (units
// per second, added directly to the diffuse UV after scaleS/scaleT below is
// applied - see RE_LoadWorldMap/RE_RenderScene, tr_world.cpp, the only
// caller) and `tcMod scale <sx> <sy>` (a constant multiplier on the diffuse
// UV - real Quake3 recomputes this every frame via its tcMod matrix stack,
// but since it never varies with time, baking it in once here produces
// pixel-identical output). Returns false (both left untouched) if the
// shader wasn't found or its first stage declared neither - the common
// case, and the caller's defaults (no scroll, scaleS/T = 1.0 identity) are
// exactly correct for it. Real, visible test cases confirmed by direct
// BSP/.shader parsing, not assumed: vjun1's
// `textures/impdetention/deathcon1a` (scroll, 51 real world surfaces) and
// hoth2's `textures/hoth/rock_huge_snow`/`textures/hoth/at_at_leg` (scale
// only, `tcMod scale 0.5 0.5`/`tcMod scale 4 4`).
bool VK_GetShaderTcModScroll( const char *name, float *sSpeed, float *tSpeed, float *scaleS, float *scaleT )
{
	VK_LoadShaderScripts();

	auto it = s_shaderTcModScroll.find( VK_StripShaderNameExtension( name ) );
	if ( it == s_shaderTcModScroll.end() )
	{
		return false;
	}
	*sSpeed = it->second.sSpeed;
	*tSpeed = it->second.tSpeed;
	*scaleS = it->second.scaleS;
	*scaleT = it->second.scaleT;
	return true;
}

// A shader's first stage's `tcMod turb` amplitude/phase/frequency (see
// s_shaderTcModTurb's own comment for the real formula and confirmed real
// users) - RE_LoadWorldMap (tr_world.cpp), the only caller, stores these
// per-batch for RE_RenderScene to precompute `now` from each frame.
bool VK_GetShaderTcModTurb( const char *name, float *amplitude, float *phase, float *frequency )
{
	VK_LoadShaderScripts();

	auto it = s_shaderTcModTurb.find( VK_StripShaderNameExtension( name ) );
	if ( it == s_shaderTcModTurb.end() )
	{
		return false;
	}
	*amplitude = it->second.amplitude;
	*phase = it->second.phase;
	*frequency = it->second.frequency;
	return true;
}

// Looks up a flare shader's `alphaGen portal <range>` numeric argument (see
// RE_LoadWorldMap's MST_FLARE handling, tr_world.cpp, the only caller).
// Returns rd-vanilla's own RB_SurfaceFlare default (30) if the shader wasn't
// found or never declared it - exactly matching real behavior for a flare
// shader with no alphaGen at all (the common case: only flare_blue_pulse of
// this checkout's 3 real flare shaders declares one, at 50).
float VK_GetShaderPortalRange( const char *name )
{
	VK_LoadShaderScripts();

	auto it = s_shaderPortalRange.find( VK_StripShaderNameExtension( name ) );
	if ( it == s_shaderPortalRange.end() )
	{
		return 30.0f;
	}
	return it->second;
}

// Looks up a shader's first stage's `rgbGen const ( r g b )` colour - two
// real callers now: RE_LoadWorldMap's per-vertex colour overwrite for
// ordinary world surfaces (tr_world.cpp), and VK_DrawWorldFlares
// (tr_world.cpp) for flares, confirmed real via vjun1's own
// `textures/flares/flare_bluehue` (29 of 45 real flare surfaces on that
// map - see rd-vulkan/README.md). Returns false (color left untouched) if
// the shader wasn't found or never declared one - the common case,
// matching each caller's own default (whatever colour the surface already
// had - white/baked vertex colour for ordinary surfaces, the flare's own
// view-angle fade for flares) exactly.
bool VK_GetShaderRgbGenConst( const char *name, float color[3] )
{
	VK_LoadShaderScripts();

	auto it = s_shaderRgbConst.find( VK_StripShaderNameExtension( name ) );
	if ( it == s_shaderRgbConst.end() )
	{
		return false;
	}
	color[0] = it->second.color[0];
	color[1] = it->second.color[1];
	color[2] = it->second.color[2];
	return true;
}

// Looks up a shader's first stage's `rgbGen wave sin <base> <amp> <phase>
// <freq>` (VK_DrawWorldFlares, tr_world.cpp, the only caller) - `sin` only:
// a grep across every real flare shader in this checkout's own game data
// found exactly one wave function ever used on a first-stage rgbGen wave
// (`square`/`triangle`/`sawtooth`/`inverseSawtooth`/`noise` are all real
// rd-vanilla features - G2_bones.cpp... no, tr_shade_calc.cpp's
// TableForFunc - with zero exercised callers found here), so only that one
// is implemented, matching this renderer's usual evidence-scoped approach.
// Confirmed real and heavily exercised: hoth2's own
// `textures/flares/flare_blue_pulse` (55 of 98 real flare surfaces on that
// map, more than half - see rd-vulkan/README.md), `rgbGen wave sin 0.5 1
// 0.2 0.5`. Returns false (all four out-params left untouched) if the
// shader wasn't found or never declared a sine wave - the common case.
// The caller evaluates the actual time-varying formula itself (this just
// returns the raw parameters) - see VK_DrawWorldFlares's own comment for
// why, unlike `rgbGen const`, this can't be resolved to a single fixed
// value once here.
bool VK_GetShaderRgbWave( const char *name, float *base, float *amp, float *phase, float *freq )
{
	VK_LoadShaderScripts();

	auto it = s_shaderRgbWave.find( VK_StripShaderNameExtension( name ) );
	if ( it == s_shaderRgbWave.end() )
	{
		return false;
	}
	*base = it->second.base;
	*amp = it->second.amp;
	*phase = it->second.phase;
	*freq = it->second.freq;
	return true;
}

// Whether a shader's first stage declares any `tcGen` keyword at all (see
// RE_LoadWorldMap's map-image-fallback safety gate, tr_world.cpp, the only
// caller, and s_shaderHasTcGen's own comment for why).
// Whether a model surface drawn with this shader gets the entity's light
// grid lighting, matching rd-vanilla (tr_shader.cpp): a shader with no
// script definition becomes an implicit default whose single stage is
// `rgbGen lightingDiffuse` (models are LIGHTMAP_NONE); a scripted shader is
// lit only if its stage says `rgbGen lightingDiffuse(Entity)` - otherwise
// its rgbGen defaults to identity (fullbright). Only the first stage is
// considered, like every lookup in this file. lightingDiffuseEntity's
// extra entity-colour multiply is not applied.
bool VK_ShaderUsesEntityLighting( const char *name )
{
	VK_LoadShaderScripts();

	auto it = s_shaderRgbLighting.find( VK_StripShaderNameExtension( name ) );
	return it == s_shaderRgbLighting.end() || it->second;
}

bool VK_ShaderHasTcGen( const char *name )
{
	VK_LoadShaderScripts();

	return s_shaderHasTcGen.find( VK_StripShaderNameExtension( name ) ) != s_shaderHasTcGen.end();
}

// Whether a shader's first stage declares `tcGen environment` specifically
// (see s_shaderTcGenEnvironment's own comment). RE_LoadWorldMap uses this to
// flag matching WorldSurfaceBatch entries for the real per-vertex reflection
// UV generation (world.vert) instead of ordinary baked/scrolled/scaled UVs.
bool VK_GetShaderTcGenEnvironment( const char *name )
{
	VK_LoadShaderScripts();

	return s_shaderTcGenEnvironment.find( VK_StripShaderNameExtension( name ) ) != s_shaderTcGenEnvironment.end();
}

// Looks up a shader's first stage's `map`/`clampmap` path - the only
// caller, RE_LoadWorldMap's opaque-world-surface loop (tr_world.cpp), uses
// this as a *fallback* when a shader's own name doesn't directly resolve to
// a texture file (VK_FindImage(shaders[surf.shaderNum].shader) failed):
// plenty of real shaders, not just stages-only effect shaders, reuse an
// existing texture under a differently-named shader (e.g. a `_vertex`
// variant for `rgbGen exactVertex` terrain blending - hoth2's
// `textures/hoth/metal_lg_lt_vertex`, whose first stage is actually `map
// textures/impgarrison/metal_lg_lt`). Treating every such shader-name lookup
// failure as "no direct image, presumably a translucent effect shader, skip
// this surface" (the assumption RE_LoadWorldMap otherwise makes) was
// silently discarding ~40% of hoth2's opaque terrain surfaces - a real,
// confirmed bug (a user reported the character's own torso and the whole
// level reading as flat grey), not a deliberate simplification like the
// genuine effect-shader skip is. Returns nullptr if the shader was never
// seen, or was seen but its first stage has no real file `map` (a bare
// stages-only effect shader, or one using a generated `$whiteimage`/
// `$lightmap` image - see s_shaderMapImage's own comment for why those
// aren't recorded) - RE_LoadWorldMap's existing "skip the surface" handling
// is still exactly correct for that case, this fallback only helps the
// cases where a real file exists under a different name than the shader.
const char *VK_GetShaderMapImage( const char *name )
{
	VK_LoadShaderScripts();

	auto it = s_shaderMapImage.find( VK_StripShaderNameExtension( name ) );
	if ( it == s_shaderMapImage.end() )
	{
		return nullptr;
	}
	return it->second.c_str();
}

// Whether a shader's first stage used `clampmap` (real GL_CLAMP(_TO_EDGE)
// addressing) rather than plain `map` (GL_REPEAT) - see s_shaderClampMap's
// own comment for the real, confirmed-visible bug this drives the fix for.
// Deliberately independent of whether the shader's own name happens to
// resolve directly to a texture file or needs VK_GetShaderMapImage's
// fallback above - the addressing mode is a property of the *shader*,
// regardless of which path resolved its actual image.
bool VK_GetShaderClampMap( const char *name )
{
	VK_LoadShaderScripts();

	auto it = s_shaderClampMap.find( VK_StripShaderNameExtension( name ) );
	return it != s_shaderClampMap.end() && it->second;
}

// A shader's first stage's `alphaFunc` mode (0 = none) - see
// s_shaderAlphaFunc's own comment for what each nonzero value means and the
// real bug this fixes. RE_LoadWorldMap (tr_world.cpp), the only caller,
// stores this per-batch for world.frag's real discard logic.
int VK_GetShaderAlphaFunc( const char *name )
{
	VK_LoadShaderScripts();

	auto it = s_shaderAlphaFunc.find( VK_StripShaderNameExtension( name ) );
	return it != s_shaderAlphaFunc.end() ? it->second : 0;
}

// A shader's first stage's real `depthWrite` override (false = none, the
// common case - see s_shaderDepthWrite's own comment for what real gap this
// closes). RE_LoadWorldMap (tr_world.cpp), the only caller, stores this
// per-batch to pick vk.worldPipelineAlphaDepthWrite over the default
// vk.worldPipelineAlpha.
// Whether a shader draws both faces (shader-level `cull none` and friends).
// false - rd-vanilla's default CT_FRONT_SIDED - for every other shader,
// including names with no script definition at all (an implicit default
// shader is front-sided too).
// rd-vanilla draws these with glPolygonOffset( r_offsetfactor -1,
// r_offsetunits -2 ), pulling them in front of the coplanar surface they
// decorate (VK_GetWorldStagePipeline's polygonOffset variant).
// The `skyParms` farbox basename of a sky shader ("-" when it has none), or
// nullptr when the shader has no skyParms line. Like rd-vanilla's
// ParseSkyParms, the six faces are <farbox>_rt, _lf, _bk, _ft, _up, _dn -
// t2_rancor's textures/skies/NarKreeta uses textures/skies/korb, so the
// shader's own name doesn't find them.
const char *VK_GetShaderSkyBox( const char *name )
{
	VK_LoadShaderScripts();

	auto it = s_shaderSkyBox.find( VK_StripShaderNameExtension( name ) );
	return it != s_shaderSkyBox.end() ? it->second.c_str() : nullptr;
}

bool VK_GetShaderPolygonOffset( const char *name )
{
	VK_LoadShaderScripts();

	auto it = s_shaderPolygonOffset.find( VK_StripShaderNameExtension( name ) );
	return it != s_shaderPolygonOffset.end() && it->second;
}

// FinishShader's sort: an explicit one, else SS_DECAL for polygonOffset,
// else by the stages - the first stage's blending makes it a blended shader,
// and the first blended stage without depthWrite sorts it after the fogged
// ones.
bool VK_ShaderHasFogPass( const char *name )
{
	VK_LoadShaderScripts();

	auto it = s_shaderSort.find( VK_StripShaderNameExtension( name ) );
	if ( it != s_shaderSort.end() )
	{
		return it->second <= (float)VK_SORT_SEE_THROUGH;
	}
	if ( VK_GetShaderPolygonOffset( name ) )
	{
		return true;
	}
	const std::vector<vkShaderStage_t> *stages = VK_GetShaderStages( name );
	return stages && ( stages->empty() || !( *stages )[0].blend || ( *stages )[0].depthWrite );
}

// Whether the shader sorts behind rd-vanilla's SS_SEE_THROUGH, by the same
// rules: such surfaces are drawn once everything solid is down. Unlike
// VK_ShaderHasFogPass, a name without a script counts as solid.
bool VK_ShaderSortsLate( const char *name )
{
	VK_LoadShaderScripts();

	auto it = s_shaderSort.find( VK_StripShaderNameExtension( name ) );
	if ( it != s_shaderSort.end() )
	{
		return it->second > (float)VK_SORT_SEE_THROUGH;
	}
	if ( VK_GetShaderPolygonOffset( name ) )
	{
		return false;
	}
	const std::vector<vkShaderStage_t> *stages = VK_GetShaderStages( name );
	return stages && !stages->empty() && ( *stages )[0].blend && !( *stages )[0].depthWrite;
}

// The shader's place in rd-vanilla's drawing order (shader.sort, the same
// rules as above). blendMode is how a name without a script is drawn.
float VK_ShaderSort( const char *name, vkBlendMode_t blendMode )
{
	VK_LoadShaderScripts();

	auto it = s_shaderSort.find( VK_StripShaderNameExtension( name ) );
	if ( it != s_shaderSort.end() )
	{
		return it->second;
	}
	if ( VK_GetShaderPolygonOffset( name ) )
	{
		return VK_SORT_DECAL;
	}
	const std::vector<vkShaderStage_t> *stages = VK_GetShaderStages( name );
	if ( !stages )
	{
		return blendMode == BLEND_OPAQUE ? VK_SORT_OPAQUE : blendMode == BLEND_ADDITIVE ? VK_SORT_BLEND1 : VK_SORT_BLEND0;
	}
	if ( stages->empty() || !( *stages )[0].blend )
	{
		return VK_SORT_OPAQUE;
	}
	const vkShaderStage_t &first = ( *stages )[0];
	if ( first.depthWrite )
	{
		return VK_SORT_SEE_THROUGH;
	}
	return first.srcBlend == VK_BLEND_FACTOR_ONE && first.dstBlend == VK_BLEND_FACTOR_ONE ? VK_SORT_BLEND1 : VK_SORT_BLEND0;
}

bool VK_GetShaderTwoSided( const char *name )
{
	VK_LoadShaderScripts();

	auto it = s_shaderTwoSided.find( VK_StripShaderNameExtension( name ) );
	return it != s_shaderTwoSided.end() && it->second;
}

bool VK_GetShaderDepthWrite( const char *name )
{
	VK_LoadShaderScripts();

	auto it = s_shaderDepthWrite.find( VK_StripShaderNameExtension( name ) );
	return it != s_shaderDepthWrite.end() && it->second;
}
