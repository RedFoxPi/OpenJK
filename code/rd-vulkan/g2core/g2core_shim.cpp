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

// The renderer services the vanilla Ghoul2 core (rd-vanilla's G2_*.cpp,
// tr_ghoul2.cpp and tr_model.cpp, compiled unmodified next to this file -
// see g2core_rename.h) expects from rd-vanilla, provided on top of rd-vulkan.
//
// This TU sees rd-vanilla's tr_local.h types, like the core does; it must not
// include rd-vulkan's tr_local.h. What it needs from rd-vulkan is declared by
// hand below.
//
// What the core uses, and how it is served:
//  - its model registry (tr.models, R_ModelInit, RE_RegisterModel for .glm/
//    .gla): the core's own, in tr_model.cpp - rd-vulkan routes .glm/.gla
//    registration there, see RE_RegisterModel in rd-vulkan/tr_init.cpp;
//  - skins (R_GetSkinByHandle): rd-vulkan's skin registry, converted to
//    vanilla skin_t below, so G2API_SetSkin's "*off" surfaces and
//    collision's per-surface skin lookup see what vanilla sees;
//  - shaders (R_FindShader, R_GetShaderByHandle): only ever a default shader.
//    The core only reads shaders for collision's hitLocation/hitMaterial
//    (zero for every shader here, as for every shader without those
//    keywords in vanilla) and for drawing, which rd-vulkan does itself;
//  - vanilla's GL draw path (R_AddGhoulSurfaces, RB_SurfaceGhoul) is
//    compiled but never called; its few back-end dependencies are inert
//    stubs.

#include "g2core_rename.h"
#include "../../rd-vanilla/tr_local.h"
#include "g2core_bridge.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// rd-vulkan (tr_model.cpp)
const std::vector<std::pair<std::string, std::string>> *VK_GetSkinEntries( int skinHandle );

// ----------------------------------------------------------------------------
// Globals rd-vanilla defines elsewhere (tr_init.cpp, tr_backend.cpp,
// tr_shader.cpp, sv_*).
// ----------------------------------------------------------------------------
trGlobals_t			tr;
shaderCommands_t	tess;
glconfig_t			glConfig;

const int lightmapsNone[MAXLIGHTMAPS] =
{
	LIGHTMAP_NONE,
	LIGHTMAP_NONE,
	LIGHTMAP_NONE,
	LIGHTMAP_NONE
};

const byte stylesDefault[MAXLIGHTMAPS] =
{
	LS_NORMAL,
	LS_NONE,
	LS_NONE,
	LS_NONE
};

cvar_t	*r_lodscale;
cvar_t	*r_shadows;
cvar_t	*r_shadowRange;
cvar_t	*r_noGhoul2;
cvar_t	*r_Ghoul2AnimSmooth;
cvar_t	*r_Ghoul2UnSqash;
cvar_t	*r_Ghoul2TimeBase;
cvar_t	*r_Ghoul2NoLerp;
cvar_t	*r_Ghoul2NoBlend;
cvar_t	*r_Ghoul2BlendMultiplier;
cvar_t	*r_Ghoul2UnSqashAfterSmooth;
cvar_t	*r_modelpoolmegs;
cvar_t	*sv_mapname;

cvar_t	*broadsword;
cvar_t	*broadsword_kickbones;
cvar_t	*broadsword_kickorigin;
cvar_t	*broadsword_dontstopanim;
cvar_t	*broadsword_waitforshot;
cvar_t	*broadsword_playflop;
cvar_t	*broadsword_smallbbox;
cvar_t	*broadsword_extra1;
cvar_t	*broadsword_extra2;
cvar_t	*broadsword_effcorr;
cvar_t	*broadsword_ragtobase;
cvar_t	*broadsword_dircap;

// ----------------------------------------------------------------------------
// Shaders: one default shader, as tr.shaders[0] / tr.defaultShader.
// ----------------------------------------------------------------------------
static shader_t s_defaultShader;

shader_t *R_FindShader( const char *name, const int *lightmapIndex, const byte *styles, qboolean mipRawImage )
{
	(void)name; (void)lightmapIndex; (void)styles; (void)mipRawImage;
	return tr.defaultShader;
}

shader_t *R_GetShaderByHandle( qhandle_t hShader )
{
	(void)hShader;
	return tr.defaultShader;
}

// ----------------------------------------------------------------------------
// Skins: rd-vulkan's skin registry seen as vanilla skin_t. Built once per
// handle on first use (rd-vulkan never changes a registered skin).
// ----------------------------------------------------------------------------
namespace {
struct G2CoreSkin
{
	skin_t skin;
	std::vector<skinSurface_t> surfaces;
	std::vector<shader_t> shaders;
};
}
static skin_t s_defaultSkin;
static skinSurface_t s_defaultSkinSurface;
static std::unordered_map<int, std::unique_ptr<G2CoreSkin>> s_skins;

skin_t *R_GetSkinByHandle( qhandle_t hSkin )
{
	// Same fallback as vanilla: anything that isn't a registered skin is the
	// default skin (one surface with the default shader).
	const std::vector<std::pair<std::string, std::string>> *entries = VK_GetSkinEntries( hSkin );
	if ( !entries )
	{
		return &s_defaultSkin;
	}

	auto found = s_skins.find( hSkin );
	if ( found != s_skins.end() )
	{
		return &found->second->skin;
	}

	std::unique_ptr<G2CoreSkin> converted( new G2CoreSkin() );
	const size_t count = std::min( entries->size(), ARRAY_LEN( converted->skin.surfaces ) );
	converted->surfaces.resize( count );
	converted->shaders.resize( count );
	memset( &converted->skin, 0, sizeof( converted->skin ) );
	Q_strncpyz( converted->skin.name, va( "rd-vulkan skin %d", hSkin ), sizeof( converted->skin.name ) );
	for ( size_t i = 0; i < count; i++ )
	{
		skinSurface_t &surf = converted->surfaces[i];
		shader_t &shader = converted->shaders[i];
		memset( &surf, 0, sizeof( surf ) );
		memset( &shader, 0, sizeof( shader ) );
		Q_strncpyz( surf.name, (*entries)[i].first.c_str(), sizeof( surf.name ) );
		Q_strncpyz( shader.name, (*entries)[i].second.c_str(), sizeof( shader.name ) );
		surf.shader = &shader;
		converted->skin.surfaces[i] = &surf;
	}
	converted->skin.numSurfaces = (int)count;

	skin_t *result = &converted->skin;
	s_skins[hSkin] = std::move( converted );
	return result;
}

// ----------------------------------------------------------------------------
// Inert pieces of vanilla's GL draw path / registry the core references.
// ----------------------------------------------------------------------------
void R_AddDrawSurf( const surfaceType_t *surface, const shader_t *shader, int fogIndex, int dlightMap ) { (void)surface; (void)shader; (void)fogIndex; (void)dlightMap; }
void RB_CheckOverflow( int verts, int indexes ) { (void)verts; (void)indexes; }
void R_SetupEntityLighting( const trRefdef_t *refdef, trRefEntity_t *ent ) { (void)refdef; (void)ent; }
qboolean R_FogParmsMatch( int fog1, int fog2 ) { (void)fog1; (void)fog2; return qtrue; }
void R_IssuePendingRenderCommands( void ) {}
// rd-vulkan doesn't cache animation .cfg files (see RE_GetAnimationCFG).
void RE_AnimationCFGs_DeleteAll( void ) {}
// rd-vulkan reloads a map's lightmaps with the map.
void R_Images_DeleteLightMaps( void ) {}
// "#name" sub-BSP models never reach the core: rd-vulkan only routes .glm and
// .gla registration there.
void RE_LoadWorldMap_Actual( const char *name, world_t &worldData, int index )
{
	(void)worldData; (void)index;
	ri.Printf( PRINT_WARNING, "rd-vulkan: G2 core asked to load sub-BSP %s\n", name );
}

// ----------------------------------------------------------------------------
// The view, for the entity cull and LOD choice of vanilla's draw path
// (R_GCullModel, G2_ComputeLOD). These decide which models get transformed
// and which bones the draw evaluates (CBoneCache::WasRendered, which ragdoll
// reads), so they are vanilla's: R_SetupFrustum, R_CullPointAndRadius,
// R_LocalPointToWorld and ProjectRadius (tr_main.cpp, tr_mesh.cpp), and the
// parts of R_SetupProjection's matrix ProjectRadius reads.
// ----------------------------------------------------------------------------
void G2Core_SetView( const refdef_t &fd, float distanceCull )
{
	tr.refdef.time = fd.time;
	tr.refdef.rdflags = fd.rdflags;
	tr.distanceCull = distanceCull;

	viewParms_t &vp = tr.viewParms;
	vp.isPortal = qfalse;
	VectorCopy( fd.vieworg, vp.ori.origin );
	VectorCopy( fd.viewaxis[0], vp.ori.axis[0] );
	VectorCopy( fd.viewaxis[1], vp.ori.axis[1] );
	VectorCopy( fd.viewaxis[2], vp.ori.axis[2] );
	vp.fovX = fd.fov_x;
	vp.fovY = fd.fov_y;

	// R_SetupProjection: the y row and w row (symmetric frustum).
	memset( vp.projectionMatrix, 0, sizeof( vp.projectionMatrix ) );
	vp.projectionMatrix[5] = 1.0f / tan( fd.fov_y * M_PI / 360.0f );
	vp.projectionMatrix[11] = -1.0f;

	// R_SetupFrustum
	float ang = vp.fovX / 180 * M_PI * 0.5f;
	float xs = sin( ang );
	float xc = cos( ang );
	VectorScale( vp.ori.axis[0], xs, vp.frustum[0].normal );
	VectorMA( vp.frustum[0].normal, xc, vp.ori.axis[1], vp.frustum[0].normal );
	VectorScale( vp.ori.axis[0], xs, vp.frustum[1].normal );
	VectorMA( vp.frustum[1].normal, -xc, vp.ori.axis[1], vp.frustum[1].normal );
	ang = vp.fovY / 180 * M_PI * 0.5f;
	xs = sin( ang );
	xc = cos( ang );
	VectorScale( vp.ori.axis[0], xs, vp.frustum[2].normal );
	VectorMA( vp.frustum[2].normal, xc, vp.ori.axis[2], vp.frustum[2].normal );
	VectorScale( vp.ori.axis[0], xs, vp.frustum[3].normal );
	VectorMA( vp.frustum[3].normal, -xc, vp.ori.axis[2], vp.frustum[3].normal );
	// the far plane
	VectorScale( vp.ori.axis[0], -1.0f, vp.frustum[4].normal );
	for ( int i = 0; i < 5; i++ )
	{
		vp.frustum[i].type = PLANE_NON_AXIAL;
		vp.frustum[i].dist = DotProduct( vp.ori.origin, vp.frustum[i].normal );
		if ( i == 4 )
		{
			vp.frustum[i].dist -= tr.distanceCull * 1.02f;
		}
	}
}

// The entity orientation R_RotateForEntity puts in tr.ori before
// R_AddGhoulSurfaces (only origin and axis are read).
void G2Core_SetEntityOrientation( const refEntity_t &ent )
{
	VectorCopy( ent.origin, tr.ori.origin );
	VectorCopy( ent.axis[0], tr.ori.axis[0] );
	VectorCopy( ent.axis[1], tr.ori.axis[1] );
	VectorCopy( ent.axis[2], tr.ori.axis[2] );
}

static int G2Core_CullPointAndRadius( const vec3_t pt, float radius )
{
	qboolean mightBeClipped = qfalse;
	for ( int i = 0; i < 5; i++ )
	{
		const cplane_t *frust = &tr.viewParms.frustum[i];
		const float dist = DotProduct( pt, frust->normal ) - frust->dist;
		if ( dist < -radius )
		{
			return CULL_OUT;
		}
		else if ( dist <= radius )
		{
			mightBeClipped = qtrue;
		}
	}
	return mightBeClipped ? CULL_CLIP : CULL_IN;
}

int R_CullLocalPointAndRadius( const vec3_t pt, float radius )
{
	vec3_t transformed;
	transformed[0] = pt[0] * tr.ori.axis[0][0] + pt[1] * tr.ori.axis[1][0] + pt[2] * tr.ori.axis[2][0] + tr.ori.origin[0];
	transformed[1] = pt[0] * tr.ori.axis[0][1] + pt[1] * tr.ori.axis[1][1] + pt[2] * tr.ori.axis[2][1] + tr.ori.origin[1];
	transformed[2] = pt[0] * tr.ori.axis[0][2] + pt[1] * tr.ori.axis[1][2] + pt[2] * tr.ori.axis[2][2] + tr.ori.origin[2];
	return G2Core_CullPointAndRadius( transformed, radius );
}

float ProjectRadius( float r, vec3_t location )
{
	const float c = DotProduct( tr.viewParms.ori.axis[0], tr.viewParms.ori.origin );
	const float dist = DotProduct( tr.viewParms.ori.axis[0], location ) - c;
	if ( dist <= 0 )
	{
		return 0;
	}
	vec3_t p;
	p[0] = 0;
	p[1] = Q_fabs( r );
	p[2] = -dist;
	const float width = p[0] * tr.viewParms.projectionMatrix[1] + p[1] * tr.viewParms.projectionMatrix[5] +
		p[2] * tr.viewParms.projectionMatrix[9] + tr.viewParms.projectionMatrix[13];
	const float depth = p[0] * tr.viewParms.projectionMatrix[3] + p[1] * tr.viewParms.projectionMatrix[7] +
		p[2] * tr.viewParms.projectionMatrix[11] + tr.viewParms.projectionMatrix[15];
	float pr = width / depth;
	if ( pr > 1.0f )
	{
		pr = 1.0f;
	}
	return pr;
}

int G2Core_ComputeMD3Lod( float radius, const vec3_t origin, int numLods, int lodBias )
{
	vec3_t location;
	VectorCopy( origin, location );
	const float projectedRadius = ProjectRadius( radius, location );
	// 0: it meets the near plane, e.g. a view weapon
	float flod = 0.0f;
	if ( projectedRadius != 0 )
	{
		flod = 1.0f - projectedRadius * r_lodscale->value;
		flod *= numLods;
	}
	const int lod = Com_Clampi( 0, numLods - 1, Q_ftol( flod ) );
	return Com_Clampi( 0, numLods - 1, lod + lodBias );
}

// ----------------------------------------------------------------------------
// Entry points for rd-vulkan.
// ----------------------------------------------------------------------------

// tr's default shader and skin (what vanilla's R_InitShaders/R_InitSkins
// leave in tr.shaders[0]/tr.skins[0]).
static void G2Core_SetDefaults( void )
{
	memset( &s_defaultShader, 0, sizeof( s_defaultShader ) );
	Q_strncpyz( s_defaultShader.name, "<default>", sizeof( s_defaultShader.name ) );
	s_defaultShader.defaultShader = true;
	tr.shaders[0] = &s_defaultShader;
	tr.numShaders = 1;
	tr.defaultShader = &s_defaultShader;

	memset( &s_defaultSkin, 0, sizeof( s_defaultSkin ) );
	memset( &s_defaultSkinSurface, 0, sizeof( s_defaultSkinSurface ) );
	Q_strncpyz( s_defaultSkin.name, "<default skin>", sizeof( s_defaultSkin.name ) );
	s_defaultSkinSurface.shader = tr.defaultShader;
	s_defaultSkin.numSurfaces = 1;
	s_defaultSkin.surfaces[0] = &s_defaultSkinSurface;
	tr.skins[0] = &s_defaultSkin;
	// Any handle may be an rd-vulkan skin; R_GetSkinByHandle sorts out which.
	tr.numSkins = 0x7fffffff;
}

// From R_Init: the cvars vanilla's R_Register creates for the core, with
// vanilla's defaults, and the core's model registry.
void G2Core_Init( void )
{
	r_lodscale = ri.Cvar_Get( "r_lodscale", "10", CVAR_ARCHIVE_ND );
	r_shadows = ri.Cvar_Get( "cg_shadows", "1", 0 );
	r_shadowRange = ri.Cvar_Get( "r_shadowRange", "1000", CVAR_ARCHIVE_ND );
	r_noGhoul2 = ri.Cvar_Get( "r_noghoul2", "0", CVAR_CHEAT );
	r_Ghoul2AnimSmooth = ri.Cvar_Get( "r_ghoul2animsmooth", "0.25", 0 );
	r_Ghoul2UnSqash = ri.Cvar_Get( "r_ghoul2unsquash", "1", 0 );
	r_Ghoul2TimeBase = ri.Cvar_Get( "r_ghoul2timebase", "2", 0 );
	r_Ghoul2NoLerp = ri.Cvar_Get( "r_ghoul2nolerp", "0", 0 );
	r_Ghoul2NoBlend = ri.Cvar_Get( "r_ghoul2noblend", "0", 0 );
	r_Ghoul2BlendMultiplier = ri.Cvar_Get( "r_ghoul2blendmultiplier", "1", 0 );
	r_Ghoul2UnSqashAfterSmooth = ri.Cvar_Get( "r_ghoul2unsquashaftersmooth", "1", 0 );

	broadsword = ri.Cvar_Get( "broadsword", "1", 0 );
	broadsword_kickbones = ri.Cvar_Get( "broadsword_kickbones", "1", 0 );
	broadsword_kickorigin = ri.Cvar_Get( "broadsword_kickorigin", "1", 0 );
	broadsword_dontstopanim = ri.Cvar_Get( "broadsword_dontstopanim", "0", 0 );
	broadsword_waitforshot = ri.Cvar_Get( "broadsword_waitforshot", "0", 0 );
	broadsword_playflop = ri.Cvar_Get( "broadsword_playflop", "1", 0 );
	broadsword_smallbbox = ri.Cvar_Get( "broadsword_smallbbox", "0", 0 );
	broadsword_extra1 = ri.Cvar_Get( "broadsword_extra1", "0", 0 );
	broadsword_extra2 = ri.Cvar_Get( "broadsword_extra2", "0", 0 );
	broadsword_effcorr = ri.Cvar_Get( "broadsword_effcorr", "1", 0 );
	broadsword_ragtobase = ri.Cvar_Get( "broadsword_ragtobase", "2", 0 );
	broadsword_dircap = ri.Cvar_Get( "broadsword_dircap", "64", 0 );

	sv_mapname = ri.Cvar_Get( "mapname", "nomap", CVAR_SERVERINFO | CVAR_ROM );

	r_modelpoolmegs = ri.Cvar_Get( "r_modelpoolmegs", "20", CVAR_ARCHIVE );
	if ( ri.LowPhysicalMemory() )
	{
		ri.Cvar_Set( "r_modelpoolmegs", "0" );
	}

	G2Core_SetDefaults();
	R_ModelInit();
}

// From RE_SVModelInit (every map spawn): vanilla resets its model registry
// there.
void G2Core_SVModelInit( void )
{
	R_ModelInit();
}

qboolean G2Core_IsCoreModelName( const char *name )
{
	return ( name && ( COM_CompareExtension( name, ".glm" ) || COM_CompareExtension( name, ".gla" ) ) ) ? qtrue : qfalse;
}

// From R_ClearStuffToStopGhoul2CrashingThings, which the engine calls from
// Hunk_Clear right after freeing TAG_HUNKALLOC - where R_AllocModel put
// every model_t. Vanilla zeroes tr there; so does this, then puts the
// defaults back and re-creates model 0, so the core never sees a dangling
// model pointer before the next RE_SVModelInit.
void G2Core_ClearStuffToStopGhoul2CrashingThings( void )
{
	memset( &tr, 0, sizeof( tr ) );
	G2Core_SetDefaults();
	R_ModelInit();
}

// The game's Ghoul2 instances across vid_restart. The engine unloads the
// renderer module there (CL_ShutdownRef), and the game keeps every
// CGhoul2Info_v - handles into the core's TheGhoul2InfoArray - so vanilla
// saves the array into the engine's persistent data on the way down and
// restores it in R_Init (G2_API.cpp). The module isn't always really
// unloaded: GCC's unique symbols keep it mapped, and then the array simply
// survives, RestoreGhoul2InfoArray leaves the saved copy where it is, and
// each restart would take one of the engine's 16 persistent-data slots for
// good. That stale copy is dropped here.
void SaveGhoul2InfoArray();
void RestoreGhoul2InfoArray();

void G2Core_SaveGhoul2Instances( void )
{
	SaveGhoul2InfoArray();
}

void G2Core_RestoreGhoul2Instances( void )
{
	RestoreGhoul2InfoArray();
	// The key G2_API.cpp stores under (its PERSISTENT_G2DATA).
	const void *stale = ri.PD_Load( "g2infoarray", nullptr );
	if ( stale )
	{
		R_Free( (void *)stale );
	}
}
