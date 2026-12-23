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

// The interface between rd-vulkan and the vanilla Ghoul2 core (g2core/, see
// g2core_rename.h): included by rd-vulkan's tr_local.h and by the core-side
// files that implement it (g2core_shim.cpp, g2core_tr_ghoul2.cpp), so both
// sides compile against the same declarations. Only types from the shared
// headers (tr_types.h, ghoul2_shared.h, mdx_format.h) appear here - never
// rd-vanilla's or rd-vulkan's own renderer types.
#pragma once

#include <vector>

// --- g2core_shim.cpp ------------------------------------------------------

// From R_Init: the cvars vanilla's R_Register creates for the core, and its
// model registry.
void G2Core_Init( void );
// From RE_SVModelInit (every map spawn).
void G2Core_SVModelInit( void );
// From R_ClearStuffToStopGhoul2CrashingThings (Hunk_Clear).
void G2Core_ClearStuffToStopGhoul2CrashingThings( void );
// Across vid_restart: from RE_Shutdown when restarting, and from R_Init.
void G2Core_SaveGhoul2Instances( void );
void G2Core_RestoreGhoul2Instances( void );
// Whether a model name belongs to the core's registry (.glm/.gla).
qboolean G2Core_IsCoreModelName( const char *name );
// Per scene: the view the core culls entities and picks LODs against.
void G2Core_SetView( const refdef_t &fd, float distanceCull );

// Vanilla's R_ComputeLOD for an MD3 with numLods levels, whose frame's bounds
// have this radius, against that view.
int G2Core_ComputeMD3Lod( float radius, const vec3_t origin, int numLods, int lodBias );
// The entity orientation the core's cull reads (tr.ori).
void G2Core_SetEntityOrientation( const refEntity_t &ent );

// --- the core's own registry and level-load functions (rd-vanilla's
// tr_model.cpp, renamed by g2core_rename.h) ---------------------------------
qhandle_t G2Core_RE_RegisterModel( const char *name );
void G2Core_RE_RegisterMedia_LevelLoadBegin( const char *psMapName, ForceReload_e eForceReload, qboolean bAllowScreenDissolve );
void G2Core_RE_RegisterMedia_LevelLoadEnd( void );
int G2Core_RE_RegisterMedia_GetLevel( void );
qboolean G2Core_RE_RegisterModels_LevelLoadEnd( qboolean bDeleteEverythingNotUsedThisLevel );

// --- g2core_tr_ghoul2.cpp: the skeleton and gore halves of vanilla's
// R_AddGhoulSurfaces / RenderSurfaces / RB_SurfaceGhoul ---------------------

// Culls an entity and transforms its drawn models' bones (false: draw
// nothing; a personal model is transformed but not drawn).
bool G2Core_BeginEntity( const refEntity_t &refEnt, int *outCurrentTime, bool *outPersonalModel );
// Whether BeginEntity transformed this model.
bool G2Core_IsModelDrawn( const CGhoul2Info &g );
// The LOD BeginEntity picked for model modelIndex of the entity.
int G2Core_ModelLod( int modelIndex );
// One model's skinning matrices (indexed by skeleton bone) for the bones its
// visible surfaces (indexed by surface number) use at LOD lod.
void G2Core_EvalRenderBones( CGhoul2Info &g, int lod, const std::vector<char> &visibleSurfaces, std::vector<mdxaBone_t> &out );

// One gore (wound) surface to draw on top of base surface surfIndex at the
// drawn LOD. data is the core's gore record for that LOD (laid out as
// RB_SurfaceGhoul reads it): numVerts, numTris, numVerts indices into the
// base surface's vertices, 4*numVerts floats (positions, unused here),
// 4*numVerts floats (normals, unused here), 2*numVerts texture coordinates,
// 3*numTris triangle indices into the gore vertices.
struct G2CoreGoreDraw
{
	int surfIndex;
	const int *data;
	qhandle_t shader;
};
// The gore surfaces of one model's visible surfaces at LOD lod, in vanilla's
// order; records that expired are deleted, as vanilla's RenderSurfaces does.
void G2Core_CollectGore( CGhoul2Info &g, int lod, const std::vector<char> &visibleSurfaces, std::vector<G2CoreGoreDraw> &out );
