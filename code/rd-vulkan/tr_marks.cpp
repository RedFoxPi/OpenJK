/*
===========================================================================
Copyright (C) 1999 - 2005, Id Software, Inc.
Copyright (C) 2000 - 2013, Raven Software, Inc.
Copyright (C) 2001 - 2013, Activision, Inc.
Copyright (C) 2005 - 2015, ioquake3 contributors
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

// rd-vanilla's tr_marks.cpp: polygon projection onto the world's surfaces,
// for the game's marks (saber burns, scorch marks, ...). cgame's
// CG_CreateSaberMarks and CG_ImpactMark ask for the fragments and draw
// random numbers per fragment point, so a renderer returning none (this
// was a stub returning 0) changes the game, not only the picture.
//
// The clipping is vanilla's unchanged. The world data vanilla keeps in
// tr.world (nodes, leaf surface lists, srfSurfaceFace_t / srfGridMesh_t /
// srfTriangles_t) is built here at map load from the BSP in the same form:
// faces with their plane and points, patches as vanilla's subdivided grid
// (VK_SubdividePatchPositions), triangle soups as they are.

#include "../server/exe_headers.h"

#include "tr_local.h"
#include <cstring>
#include <vector>

#define MAX_VERTS_ON_POLY		64

#define MARKER_OFFSET			0	// 1

namespace
{
enum MarkSurfaceType
{
	MARK_SKIP,		// anything vanilla doesn't project onto (flares, SF_SKIP, ...)
	MARK_FACE,		// SF_FACE
	MARK_GRID,		// SF_GRID
	MARK_TRIANGLES	// SF_TRIANGLES
};

struct MarkSurface
{
	MarkSurfaceType type = MARK_SKIP;
	int surfaceFlags = 0;
	int contentFlags = 0;
	cplane_t plane = {};			// MARK_FACE
	int width = 0, height = 0;		// MARK_GRID
	std::vector<float> xyz;			// 3 per vertex
	std::vector<float> normals;		// MARK_GRID: 3 per vertex
	std::vector<int> indexes;		// MARK_FACE, MARK_TRIANGLES
	vec3_t mins = {}, maxs = {};	// of xyz, for R_MarkBoundsOutside
};

struct MarkNode
{
	int planeNum;
	int children[2];	// negative: -(leaf + 1)
};

struct MarkLeaf
{
	int firstSurface;
	int numSurfaces;
};

std::vector<cplane_t> s_planes;
std::vector<MarkNode> s_nodes;
std::vector<MarkLeaf> s_leafs;
std::vector<int> s_leafSurfaces;
std::vector<MarkSurface> s_surfaces;
// Vanilla's msurface_t::viewCount and tr.viewCount, for the "already
// added" check.
std::vector<int> s_surfaceViewCount;
int s_viewCount = 0;
}

void VK_ClearMarkSurfaces( void )
{
	s_planes.clear();
	s_nodes.clear();
	s_leafs.clear();
	s_leafSurfaces.clear();
	s_surfaces.clear();
	s_surfaceViewCount.clear();
}

// rd-vanilla's R_LoadPlanes, R_LoadNodesAndLeafs, R_LoadMarksurfaces and the
// surface parsers (ParseFace, ParseMesh, ParseTriSurf), as far as the marks
// use them.
void VK_LoadMarkSurfaces( const byte *base, const dheader_t *header )
{
	VK_ClearMarkSurfaces();
	auto lump = [&]( int index ) { return base + header->lumps[index].fileofs; };
	auto count = [&]( int index, size_t size ) { return (int)( (size_t)header->lumps[index].filelen / size ); };

	const dplane_t *planes = (const dplane_t *)lump( LUMP_PLANES );
	s_planes.resize( count( LUMP_PLANES, sizeof( dplane_t ) ) );
	for ( size_t i = 0; i < s_planes.size(); i++ )
	{
		cplane_t &out = s_planes[i];
		memset( &out, 0, sizeof( out ) );
		VectorCopy( planes[i].normal, out.normal );
		out.dist = planes[i].dist;
		out.type = PlaneTypeForNormal( out.normal );
		SetPlaneSignbits( &out );
	}

	const dnode_t *nodes = (const dnode_t *)lump( LUMP_NODES );
	s_nodes.resize( count( LUMP_NODES, sizeof( dnode_t ) ) );
	for ( size_t i = 0; i < s_nodes.size(); i++ )
	{
		s_nodes[i] = { nodes[i].planeNum, { nodes[i].children[0], nodes[i].children[1] } };
	}
	const dleaf_t *leafs = (const dleaf_t *)lump( LUMP_LEAFS );
	s_leafs.resize( count( LUMP_LEAFS, sizeof( dleaf_t ) ) );
	for ( size_t i = 0; i < s_leafs.size(); i++ )
	{
		s_leafs[i] = { leafs[i].firstLeafSurface, leafs[i].numLeafSurfaces };
	}
	const int *leafSurfaces = (const int *)lump( LUMP_LEAFSURFACES );
	s_leafSurfaces.assign( leafSurfaces, leafSurfaces + count( LUMP_LEAFSURFACES, sizeof( int ) ) );

	const dshader_t *shaders = (const dshader_t *)lump( LUMP_SHADERS );
	const int numShaders = count( LUMP_SHADERS, sizeof( dshader_t ) );
	const drawVert_t *verts = (const drawVert_t *)lump( LUMP_DRAWVERTS );
	const int numVerts = count( LUMP_DRAWVERTS, sizeof( drawVert_t ) );
	const int *indexes = (const int *)lump( LUMP_DRAWINDEXES );
	const int numIndexes = count( LUMP_DRAWINDEXES, sizeof( int ) );
	const dsurface_t *surfaces = (const dsurface_t *)lump( LUMP_SURFACES );
	const int numSurfaces = count( LUMP_SURFACES, sizeof( dsurface_t ) );

	s_surfaces.resize( numSurfaces );
	s_surfaceViewCount.assign( numSurfaces, 0 );
	s_viewCount = 0;
	for ( int i = 0; i < numSurfaces; i++ )
	{
		const dsurface_t &in = surfaces[i];
		MarkSurface &out = s_surfaces[i];
		if ( in.shaderNum < 0 || in.shaderNum >= numShaders ||
			in.firstVert < 0 || in.numVerts <= 0 || in.firstVert + in.numVerts > numVerts )
		{
			continue;
		}
		out.surfaceFlags = shaders[in.shaderNum].surfaceFlags;
		out.contentFlags = shaders[in.shaderNum].contentFlags;
		const drawVert_t *v = verts + in.firstVert;
		const bool haveIndexes = in.firstIndex >= 0 && in.numIndexes >= 0 && in.firstIndex + in.numIndexes <= numIndexes;

		if ( in.surfaceType == MST_PLANAR && haveIndexes )
		{
			out.type = MARK_FACE;
			out.xyz.resize( (size_t)in.numVerts * 3 );
			for ( int k = 0; k < in.numVerts; k++ )
			{
				VectorCopy( v[k].xyz, &out.xyz[k * 3] );
			}
			out.indexes.assign( indexes + in.firstIndex, indexes + in.firstIndex + in.numIndexes );
			// ParseFace: the plane through the first point.
			for ( int k = 0; k < 3; k++ )
			{
				out.plane.normal[k] = in.lightmapVecs[2][k];
			}
			out.plane.dist = DotProduct( &out.xyz[0], out.plane.normal );
			SetPlaneSignbits( &out.plane );
			out.plane.type = PlaneTypeForNormal( out.plane.normal );
		}
		else if ( in.surfaceType == MST_PATCH )
		{
			// ParseMesh: a nodraw patch is SF_SKIP.
			if ( out.surfaceFlags & SURF_NODRAW )
			{
				continue;
			}
			if ( in.patchWidth * in.patchHeight > in.numVerts ||
				!VK_SubdividePatchPositions( in.patchWidth, in.patchHeight, v, out.xyz, out.normals, out.width, out.height ) )
			{
				continue;
			}
			out.type = MARK_GRID;
		}
		else if ( in.surfaceType == MST_TRIANGLE_SOUP && haveIndexes )
		{
			out.type = MARK_TRIANGLES;
			out.xyz.resize( (size_t)in.numVerts * 3 );
			for ( int k = 0; k < in.numVerts; k++ )
			{
				VectorCopy( v[k].xyz, &out.xyz[k * 3] );
			}
			out.indexes.assign( indexes + in.firstIndex, indexes + in.firstIndex + in.numIndexes );
		}
		ClearBounds( out.mins, out.maxs );
		for ( size_t k = 0; k + 2 < out.xyz.size(); k += 3 )
		{
			AddPointToBounds( &out.xyz[k], out.mins, out.maxs );
		}
	}
}

/*
=============
R_ChopPolyBehindPlane

Out must have space for two more vertexes than in
=============
*/
#define	SIDE_FRONT	0
#define	SIDE_BACK	1
#define	SIDE_ON		2
static void R_ChopPolyBehindPlane( int numInPoints, vec3_t inPoints[MAX_VERTS_ON_POLY],
								   int *numOutPoints, vec3_t outPoints[MAX_VERTS_ON_POLY],
							vec3_t normal, vec_t dist, vec_t epsilon) {
	float		dists[MAX_VERTS_ON_POLY+4] = { 0 };
	int			sides[MAX_VERTS_ON_POLY+4] = { 0 };
	int			counts[3];
	float		dot;
	int			i, j;
	float		*p1, *p2, *clip;
	float		d;

	// don't clip if it might overflow
	if ( numInPoints >= MAX_VERTS_ON_POLY - 2 ) {
		*numOutPoints = 0;
		return;
	}

	counts[0] = counts[1] = counts[2] = 0;

	// determine sides for each point
	for ( i = 0 ; i < numInPoints ; i++ ) {
		dot = DotProduct( inPoints[i], normal );
		dot -= dist;
		dists[i] = dot;
		if ( dot > epsilon ) {
			sides[i] = SIDE_FRONT;
		} else if ( dot < -epsilon ) {
			sides[i] = SIDE_BACK;
		} else {
			sides[i] = SIDE_ON;
		}
		counts[sides[i]]++;
	}
	sides[i] = sides[0];
	dists[i] = dists[0];

	*numOutPoints = 0;

	if ( !counts[0] ) {
		return;
	}
	if ( !counts[1] ) {
		*numOutPoints = numInPoints;
		memcpy( outPoints, inPoints, numInPoints * sizeof(vec3_t) );
		return;
	}

	for ( i = 0 ; i < numInPoints ; i++ ) {
		p1 = inPoints[i];
		clip = outPoints[ *numOutPoints ];

		if ( sides[i] == SIDE_ON ) {
			VectorCopy( p1, clip );
			(*numOutPoints)++;
			continue;
		}

		if ( sides[i] == SIDE_FRONT ) {
			VectorCopy( p1, clip );
			(*numOutPoints)++;
			clip = outPoints[ *numOutPoints ];
		}

		if ( sides[i+1] == SIDE_ON || sides[i+1] == sides[i] ) {
			continue;
		}

		// generate a split point
		p2 = inPoints[ (i+1) % numInPoints ];

		d = dists[i] - dists[i+1];
		if ( d == 0 ) {
			dot = 0;
		} else {
			dot = dists[i] / d;
		}

		// clip xyz

		for (j=0 ; j<3 ; j++) {
			clip[j] = p1[j] + dot * ( p2[j] - p1[j] );
		}

		(*numOutPoints)++;
	}
}

/*
=================
R_BoxSurfaces_r

Vanilla's, over this file's nodes and surfaces. The list holds surface
numbers instead of surface pointers.
=================
*/
static void R_BoxSurfaces_r( int nodeNum, vec3_t mins, vec3_t maxs, int *list, int listsize, int *listlength, vec3_t dir ) {

	int			s, c;

	// do the tail recursion in a loop
	while ( nodeNum >= 0 ) {
		const MarkNode &node = s_nodes[nodeNum];
		s = BoxOnPlaneSide( mins, maxs, &s_planes[node.planeNum] );
		if (s == 1) {
			nodeNum = node.children[0];
		} else if (s == 2) {
			nodeNum = node.children[1];
		} else {
			R_BoxSurfaces_r(node.children[0], mins, maxs, list, listsize, listlength, dir);
			nodeNum = node.children[1];
		}
	}

	// add the individual surfaces
	const int leafNum = -( nodeNum + 1 );
	if ( leafNum < 0 || leafNum >= (int)s_leafs.size() ) {
		return;
	}
	int mark = s_leafs[leafNum].firstSurface;
	c = s_leafs[leafNum].numSurfaces;
	while (c--) {
		//
		if (*listlength >= listsize) break;
		//
		if ( mark < 0 || mark >= (int)s_leafSurfaces.size() ) break;
		const int surfNum = s_leafSurfaces[mark];
		if ( surfNum < 0 || surfNum >= (int)s_surfaces.size() ) { mark++; continue; }
		MarkSurface &surf = s_surfaces[surfNum];
		int &viewCount = s_surfaceViewCount[surfNum];

		// check if the surface has NOIMPACT or NOMARKS set
		if ( ( surf.surfaceFlags & ( SURF_NOIMPACT | SURF_NOMARKS ) )
			|| ( surf.contentFlags & CONTENTS_FOG ) ) {
			viewCount = s_viewCount;
		}
		// extra check for surfaces to avoid list overflows
		else if (surf.type == MARK_FACE) {
			// the face plane should go through the box
			s = BoxOnPlaneSide( mins, maxs, &surf.plane );
			if (s == 1 || s == 2) {
				viewCount = s_viewCount;
			} else if (DotProduct(surf.plane.normal, dir) > -0.5) {
			// don't add faces that make sharp angles with the projection direction
				viewCount = s_viewCount;
			}
		}
		else if (surf.type != MARK_GRID
			&& surf.type != MARK_TRIANGLES )
		{
			viewCount = s_viewCount;
		}
		// check the viewCount because the surface may have
		// already been added if it spans multiple leafs
		if (viewCount != s_viewCount) {
			viewCount = s_viewCount;
			list[*listlength] = surfNum;
			(*listlength)++;
		}
		mark++;
	}
}

/*
=================
R_AddMarkFragments

=================
*/
static void R_AddMarkFragments(int numClipPoints, vec3_t clipPoints[2][MAX_VERTS_ON_POLY],
				   int numPlanes, vec3_t *normals, float *dists,
				   int maxPoints, vec3_t pointBuffer,
				   int maxFragments, markFragment_t *fragmentBuffer,
				   int *returnedPoints, int *returnedFragments,
				   vec3_t mins, vec3_t maxs) {
	int pingPong, i;
	markFragment_t	*mf;

	// chop the surface by all the bounding planes of the to be projected polygon
	pingPong = 0;

	for ( i = 0 ; i < numPlanes ; i++ ) {

		R_ChopPolyBehindPlane( numClipPoints, clipPoints[pingPong],
						   &numClipPoints, clipPoints[!pingPong],
							normals[i], dists[i], 0.5 );
		pingPong ^= 1;
		if ( numClipPoints == 0 ) {
			break;
		}
	}
	// completely clipped away?
	if ( numClipPoints == 0 ) {
		return;
	}

	// add this fragment to the returned list
	if ( numClipPoints + (*returnedPoints) > maxPoints ) {
		return;	// not enough space for this polygon
	}

	mf = fragmentBuffer + (*returnedFragments);
	mf->firstPoint = (*returnedPoints);
	mf->numPoints = numClipPoints;
	memcpy( pointBuffer + (*returnedPoints) * 3, clipPoints[pingPong], numClipPoints * sizeof(vec3_t) );

	(*returnedPoints) += numClipPoints;
	(*returnedFragments)++;
}

// Not in vanilla: quick rejection of what the clipping below would cut away
// completely. R_ChopPolyBehindPlane returns nothing for a polygon without a
// point in front of the plane by more than its epsilon (0.5), and clipping
// by the other planes only shrinks a polygon - so one that lies behind any
// plane by more than that yields no fragment, whatever the other planes do.
// MARK_REJECT_DIST has some room on top, for the rounding of clipped points.
// Terrain surfaces have thousands of triangles and a blob shadow touches a
// few: this was a fifth of yavin1's frame.
#define MARK_REJECT_DIST	( 0.6f + MARKER_OFFSET )

static inline bool R_MarkTriangleOutside( const float *a, const float *b, const float *c,
	int numPlanes, const vec3_t *normals, const float *dists ) {
	for ( int i = 0 ; i < numPlanes ; i++ ) {
		const float *n = normals[i];
		const float d = dists[i] - MARK_REJECT_DIST;
		if ( a[0] * n[0] + a[1] * n[1] + a[2] * n[2] < d
			&& b[0] * n[0] + b[1] * n[1] + b[2] * n[2] < d
			&& c[0] * n[0] + c[1] * n[1] + c[2] * n[2] < d ) {
			return true;
		}
	}
	return false;
}

static bool R_MarkBoundsOutside( const vec3_t mins, const vec3_t maxs,
	int numPlanes, const vec3_t *normals, const float *dists ) {
	for ( int i = 0 ; i < numPlanes ; i++ ) {
		const float *n = normals[i];
		// the corner farthest in front of the plane
		const float d = ( n[0] >= 0 ? maxs[0] : mins[0] ) * n[0] + ( n[1] >= 0 ? maxs[1] : mins[1] ) * n[1]
			+ ( n[2] >= 0 ? maxs[2] : mins[2] ) * n[2];
		if ( d < dists[i] - MARK_REJECT_DIST ) {
			return true;
		}
	}
	return false;
}

/*
=================
R_MarkFragments

=================
*/
int R_MarkFragments( int numPoints, const vec3_t *points, const vec3_t projection,
				   int maxPoints, vec3_t pointBuffer, int maxFragments, markFragment_t *fragmentBuffer ) {
	int				numsurfaces, numPlanes;
	int				i, j, k, m, n;
	int				surfaces[64];
	vec3_t			mins, maxs;
	int				returnedFragments;
	int				returnedPoints;
	vec3_t			normals[MAX_VERTS_ON_POLY+2];
	float			dists[MAX_VERTS_ON_POLY+2];
	vec3_t			clipPoints[2][MAX_VERTS_ON_POLY];
	vec3_t			normal;
	vec3_t			projectionDir;
	vec3_t			v1, v2;

	if ( s_nodes.empty() ) {
		return 0;	// no world loaded
	}

	//increment view count for double check prevention
	s_viewCount++;

	//
	VectorNormalize2( projection, projectionDir );
	// find all the brushes that are to be considered
	ClearBounds( mins, maxs );
	for ( i = 0 ; i < numPoints ; i++ ) {
		vec3_t	temp;

		AddPointToBounds( points[i], mins, maxs );
		VectorAdd( points[i], projection, temp );
		AddPointToBounds( temp, mins, maxs );
		// make sure we get all the leafs (also the one(s) in front of the hit surface)
		VectorMA( points[i], -20, projectionDir, temp );
		AddPointToBounds( temp, mins, maxs );
	}

	if (numPoints > MAX_VERTS_ON_POLY) numPoints = MAX_VERTS_ON_POLY;
	// create the bounding planes for the to be projected polygon
	for ( i = 0 ; i < numPoints ; i++ ) {
		VectorSubtract(points[(i+1)%numPoints], points[i], v1);
		VectorAdd(points[i], projection, v2);
		VectorSubtract(points[i], v2, v2);
		CrossProduct(v1, v2, normals[i]);
		VectorNormalizeFast(normals[i]);
		dists[i] = DotProduct(normals[i], points[i]);
	}
	// add near and far clipping planes for projection
	VectorCopy(projectionDir, normals[numPoints]);
	dists[numPoints] = DotProduct(normals[numPoints], points[0]) - 32;
	VectorCopy(projectionDir, normals[numPoints+1]);
	VectorInverse(normals[numPoints+1]);
	dists[numPoints+1] = DotProduct(normals[numPoints+1], points[0]) - 20;
	numPlanes = numPoints + 2;

	numsurfaces = 0;
	R_BoxSurfaces_r(0, mins, maxs, surfaces, 64, &numsurfaces, projectionDir);
	//assert(numsurfaces <= 64);
	//assert(numsurfaces != 64);

	returnedPoints = 0;
	returnedFragments = 0;

	for ( i = 0 ; i < numsurfaces ; i++ ) {
		const MarkSurface &surf = s_surfaces[surfaces[i]];

		if ( R_MarkBoundsOutside( surf.mins, surf.maxs, numPlanes, normals, dists ) ) {
			continue;
		}

		if (surf.type == MARK_GRID) {
			for ( m = 0 ; m < surf.height - 1 ; m++ ) {
				for ( n = 0 ; n < surf.width - 1 ; n++ ) {
					// We triangulate the grid and chop all triangles within
					// the bounding planes of the to be projected polygon.
					// LOD is not taken into account, not such a big deal though.
					// (See rd-vanilla's tr_marks.cpp for the rest of this
					// comment.) The offset is added in the vertex normal
					// vector direction so all triangles will still fit
					// together.

					const int numClipPoints = 3;

					const int base = m * surf.width + n;
					const float * const p0 = &surf.xyz[base * 3];
					const float * const pW = &surf.xyz[( base + surf.width ) * 3];
					const float * const p1 = &surf.xyz[( base + 1 ) * 3];
					const float * const pW1 = &surf.xyz[( base + surf.width + 1 ) * 3];
					const float * const n0 = &surf.normals[base * 3];
					const float * const nW = &surf.normals[( base + surf.width ) * 3];
					const float * const n1 = &surf.normals[( base + 1 ) * 3];
					const float * const nW1 = &surf.normals[( base + surf.width + 1 ) * 3];

					if ( R_MarkTriangleOutside( p0, pW, p1, numPlanes, normals, dists )
						&& R_MarkTriangleOutside( p1, pW, pW1, numPlanes, normals, dists ) ) {
						continue;
					}

					VectorCopy(p0, clipPoints[0][0]);
					VectorMA(clipPoints[0][0], MARKER_OFFSET, n0, clipPoints[0][0]);
					VectorCopy(pW, clipPoints[0][1]);
					VectorMA(clipPoints[0][1], MARKER_OFFSET, nW, clipPoints[0][1]);
					VectorCopy(p1, clipPoints[0][2]);
					VectorMA(clipPoints[0][2], MARKER_OFFSET, n1, clipPoints[0][2]);
					// check the normal of this triangle
					VectorSubtract(clipPoints[0][0], clipPoints[0][1], v1);
					VectorSubtract(clipPoints[0][2], clipPoints[0][1], v2);
					CrossProduct(v1, v2, normal);
					VectorNormalizeFast(normal);
					if (DotProduct(normal, projectionDir) < -0.1) {
						// add the fragments of this triangle
						R_AddMarkFragments(numClipPoints, clipPoints,
										   numPlanes, normals, dists,
										   maxPoints, pointBuffer,
										   maxFragments, fragmentBuffer,
										   &returnedPoints, &returnedFragments, mins, maxs);

						if ( returnedFragments == maxFragments ) {
							return returnedFragments;	// not enough space for more fragments
						}
					}

					VectorCopy(p1, clipPoints[0][0]);
					VectorMA(clipPoints[0][0], MARKER_OFFSET, n1, clipPoints[0][0]);
					VectorCopy(pW, clipPoints[0][1]);
					VectorMA(clipPoints[0][1], MARKER_OFFSET, nW, clipPoints[0][1]);
					VectorCopy(pW1, clipPoints[0][2]);
					VectorMA(clipPoints[0][2], MARKER_OFFSET, nW1, clipPoints[0][2]);
					// check the normal of this triangle
					VectorSubtract(clipPoints[0][0], clipPoints[0][1], v1);
					VectorSubtract(clipPoints[0][2], clipPoints[0][1], v2);
					CrossProduct(v1, v2, normal);
					VectorNormalizeFast(normal);
					if (DotProduct(normal, projectionDir) < -0.05) {
						// add the fragments of this triangle
						R_AddMarkFragments(numClipPoints, clipPoints,
										   numPlanes, normals, dists,
										   maxPoints, pointBuffer,
										   maxFragments, fragmentBuffer,
										   &returnedPoints, &returnedFragments, mins, maxs);

						if ( returnedFragments == maxFragments ) {
							return returnedFragments;	// not enough space for more fragments
						}
					}
				}
			}
		}
		else if (surf.type == MARK_FACE) {
			// check the normal of this face
			if (DotProduct(surf.plane.normal, projectionDir) > -0.5) {
				continue;
			}

			const int numVerts = (int)surf.xyz.size() / 3;
			for ( k = 0 ; k + 2 < (int)surf.indexes.size() ; k += 3 ) {
				for ( j = 0 ; j < 3 ; j++ ) {
					const int index = surf.indexes[k+j];
					if ( index < 0 || index >= numVerts ) {
						break;
					}
					const float * const v = &surf.xyz[index * 3];
					VectorMA( v, MARKER_OFFSET, surf.plane.normal, clipPoints[0][j] );
				}
				if ( j < 3 ) {
					continue;	// a bad index (vanilla would read past the face)
				}
				// add the fragments of this face
				R_AddMarkFragments( 3 , clipPoints,
								   numPlanes, normals, dists,
								   maxPoints, pointBuffer,
								   maxFragments, fragmentBuffer,
								   &returnedPoints, &returnedFragments, mins, maxs);
				if ( returnedFragments == maxFragments ) {
					return returnedFragments;	// not enough space for more fragments
				}
			}
			continue;
		}
		else if (surf.type == MARK_TRIANGLES)
		{
			const int numVerts = (int)surf.xyz.size() / 3;
			for ( k = 0 ; k + 2 < (int)surf.indexes.size() ; k += 3 )
			{
				int i1=surf.indexes[k];
				int i2=surf.indexes[k+1];
				int i3=surf.indexes[k+2];
				if ( i1 < 0 || i2 < 0 || i3 < 0 || i1 >= numVerts || i2 >= numVerts || i3 >= numVerts ) {
					continue;
				}
				const float * const x1 = &surf.xyz[i1 * 3];
				const float * const x2 = &surf.xyz[i2 * 3];
				const float * const x3 = &surf.xyz[i3 * 3];
				if ( R_MarkTriangleOutside( x1, x2, x3, numPlanes, normals, dists ) ) {
					continue;
				}
				VectorSubtract(x1,x2, v1);
				VectorSubtract(x3,x2, v2);
				CrossProduct(v1, v2, normal);
				VectorNormalizeFast(normal);
				// check the normal of this triangle
				if (DotProduct(normal, projectionDir) < -0.1)
				{
					VectorMA(x1, MARKER_OFFSET, normal, clipPoints[0][0]);
					VectorMA(x2, MARKER_OFFSET, normal, clipPoints[0][1]);
					VectorMA(x3, MARKER_OFFSET, normal, clipPoints[0][2]);

					// add the fragments of this triangle
					R_AddMarkFragments( 3 , clipPoints,
						numPlanes, normals, dists,
						maxPoints, pointBuffer,
						maxFragments, fragmentBuffer,
						&returnedPoints, &returnedFragments, mins, maxs);
					if ( returnedFragments == maxFragments )
					{
						return returnedFragments;	// not enough space for more fragments
					}
				}
			}
		}
		else {
			// ignore all other world surfaces
			continue;
		}
	}
	return returnedFragments;
}
