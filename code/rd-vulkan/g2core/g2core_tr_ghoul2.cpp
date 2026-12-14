// rd-vanilla's tr_ghoul2.cpp compiled unmodified into rd-vulkan - see
// g2core_rename.h.
#include "g2core_rename.h"
#include "../../rd-vanilla/tr_ghoul2.cpp"

// ----------------------------------------------------------------------------
// The skeleton half of vanilla's R_AddGhoulSurfaces and RB_SurfaceGhoul, for
// rd-vulkan's draw path (tr_model.cpp, VK_DrawGhoul2Entities). Lives in this
// TU because it needs what tr_ghoul2.cpp keeps file-local: CBoneCache,
// RootMatrix, G2_Sort_Models, G2_ComputeLOD, R_GCullModel,
// HackadelicOnClient, R_DebugLogGhoul2Anim.
//
// Per scene rd-vulkan calls G2Core_SetView (g2core_shim.cpp); per entity
// G2Core_BeginEntity, which does what R_AddGhoulSurfaces does before
// RenderSurfaces: cull the entity, transform every drawn model's bones
// (HackadelicOnClient set) and pick each model's LOD; then per model it
// draws G2Core_EvalRenderBones, the bone matrices RB_SurfaceGhoul skins
// with. In vanilla those are evaluated lazily in the back end, after
// R_AddGhoulSurfaces has cleared HackadelicOnClient again - which matters:
// with it set, bone-angle overrides read boneInfo_t::newMatrix instead of
// ::matrix, and the two differ for ragdoll bones.
// ----------------------------------------------------------------------------

static int s_g2CoreModelLod[32];
void G2Core_SetEntityOrientation( const refEntity_t &ent );	// g2core_shim.cpp

bool G2Core_BeginEntity( const refEntity_t &refEnt, int *outCurrentTime, bool *outPersonalModel )
{
	*outPersonalModel = false;
	if ( !refEnt.ghoul2 )
	{
		return false;
	}

	// R_AddEntitySurfaces: R_RotateForEntity, then by model type. A Ghoul2
	// instance on a handle that isn't a .glm (MOD_BAD) isn't drawn as a
	// personal model.
	G2Core_SetEntityOrientation( refEnt );
	const model_t *entModel = R_GetModelByHandle( refEnt.hModel );
	if ( entModel->type != MOD_MDXM )
	{
		if ( ( refEnt.renderfx & RF_THIRD_PERSON ) && !tr.viewParms.isPortal && !( refEnt.renderfx & RF_SHADOW_ONLY ) )
		{
			return false;
		}
		if ( !G2API_HaveWeGhoul2Models( *refEnt.ghoul2 ) )
		{
			return false;
		}
	}

	// R_AddGhoulSurfaces
	if ( r_noGhoul2->integer )
	{
		return false;
	}
	CGhoul2Info_v &ghoul2 = *refEnt.ghoul2;
	if ( !G2_SetupModelPointers( ghoul2 ) )
	{
		return false;
	}

	const int currentTime = G2API_GetTime( tr.refdef.time );
	*outCurrentTime = currentTime;

	trRefEntity_t ent;
	memset( &ent, 0, sizeof( ent ) );
	ent.e = refEnt;
	R_DebugLogGhoul2Anim( &ent, ghoul2, currentTime );

	if ( R_GCullModel( &ent ) == CULL_OUT )
	{
		return false;
	}
	HackadelicOnClient = true;
	mdxaBone_t rootMatrix;
	RootMatrix( ghoul2, currentTime, refEnt.modelScale, rootMatrix );

	*outPersonalModel = ( refEnt.renderfx & RF_THIRD_PERSON ) && !tr.viewParms.isPortal;

	int modelList[32];
	int modelCount;
	assert( ghoul2.size() <= 31 );
	G2_Sort_Models( ghoul2, modelList, &modelCount );

	for ( int j = 0; j < modelCount; j++ )
	{
		const int i = modelList[j];
		if ( ghoul2[i].mValid && !( ghoul2[i].mFlags & GHOUL2_NOMODEL ) && !( ghoul2[i].mFlags & GHOUL2_NORENDER ) )
		{
			if ( j && ghoul2[i].mModelBoltLink != -1 )
			{
				const int boltMod = ( ghoul2[i].mModelBoltLink >> MODEL_SHIFT ) & MODEL_AND;
				const int boltNum = ( ghoul2[i].mModelBoltLink >> BOLT_SHIFT ) & BOLT_AND;
				mdxaBone_t bolt;
				G2_GetBoltMatrixLow( ghoul2[boltMod], boltNum, refEnt.modelScale, bolt );
				G2_TransformGhoulBones( ghoul2[i].mBlist, bolt, ghoul2[i], currentTime );
			}
			else
			{
				G2_TransformGhoulBones( ghoul2[i].mBlist, rootMatrix, ghoul2[i], currentTime );
			}
			if ( refEnt.renderfx & RF_G2MINLOD )
			{
				s_g2CoreModelLod[i] = G2_ComputeLOD( &ent, ghoul2[i].currentModel, 10 );
			}
			else
			{
				s_g2CoreModelLod[i] = G2_ComputeLOD( &ent, ghoul2[i].currentModel, ghoul2[i].mLodBias );
			}
			G2_FindOverrideSurface( -1, ghoul2[i].mSlist ); // reset the quick surface override lookup
		}
	}
	HackadelicOnClient = false;
	return true;
}

// Whether G2Core_BeginEntity transformed this model (vanilla draws exactly
// these), and the LOD it picked for it.
bool G2Core_IsModelDrawn( const CGhoul2Info &g )
{
	return g.mValid && !( g.mFlags & GHOUL2_NOMODEL ) && !( g.mFlags & GHOUL2_NORENDER ) && g.mBoneCache && g.currentModel &&
		g.currentModel->mdxm;
}

int G2Core_ModelLod( int modelIndex )
{
	return ( modelIndex >= 0 && modelIndex < 32 ) ? s_g2CoreModelLod[modelIndex] : 0;
}

// The skinning matrix of every bone a visible surface of LOD lod references,
// as RB_SurfaceGhoul reads them (CBoneCache::EvalRender), indexed by the
// skeleton's bone number. visibleSurfaces is indexed by surface number
// (mdxmSurfHierarchy_t index, which is also the LOD's surface index).
// Other bones (rd-vulkan always draws LOD 0, whose surfaces may use bones
// the chosen LOD doesn't) are evaluated unsmoothed and not marked rendered -
// vanilla doesn't evaluate them, and ragdoll reads the "rendered" mark
// (CBoneCache::WasRendered).
void G2Core_EvalRenderBones( CGhoul2Info &g, int lod, const std::vector<char> &visibleSurfaces, std::vector<mdxaBone_t> &out )
{
	CBoneCache &bones = *g.mBoneCache;
	const int numBones = bones.mNumBones;
	out.resize( numBones );
	std::vector<char> done( numBones, 0 );

	if ( lod < 0 || lod >= g.currentModel->numLods )
	{
		lod = 0;
	}
	const int numSurfaces = std::min( (int)visibleSurfaces.size(), g.currentModel->mdxm->numSurfaces );
	for ( int s = 0; s < numSurfaces; s++ )
	{
		if ( !visibleSurfaces[s] )
		{
			continue;
		}
		const mdxmSurface_t *surface = (const mdxmSurface_t *)G2_FindSurface( g.currentModel, s, lod );
		if ( !surface )
		{
			continue;
		}
		const int *boneRefs = (const int *)( (const byte *)surface + surface->ofsBoneReferences );
		for ( int b = 0; b < surface->numBoneReferences; b++ )
		{
			const int bone = boneRefs[b];
			if ( bone >= 0 && bone < numBones && !done[bone] )
			{
				out[bone] = bones.EvalRender( bone );
				done[bone] = 1;
			}
		}
	}
	for ( int bone = 0; bone < numBones; bone++ )
	{
		if ( !done[bone] )
		{
			out[bone] = bones.Eval( bone );
		}
	}
}
