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

// rd-vanilla's settings for looking at how a scene is drawn. All of them are
// off by default and need cheats (CVAR_CHEAT), as there; see README.md's
// "Debugging settings" for the list.

#include "../server/exe_headers.h"

#include "tr_local.h"
#include <algorithm>
#include <map>
#include <vector>

#include "debug_vert_spv.h"
#include "debug_frag_spv.h"
#include "normals_vert_spv.h"
#include "normals_geom_spv.h"

cvar_t *r_showtris, *r_showtriscolor, *r_shownormals, *r_lightmap, *r_fullbright, *r_singleShader, *r_colorMipLevels;
cvar_t *r_drawworld, *r_drawentities, *r_drawfog, *r_nocull, *r_nocurves, *r_novis, *r_lockpvs, *r_showcluster;
cvar_t *r_showsky, *r_showImages, *r_norefresh, *r_clear, *r_speeds;
cvar_t *r_ambientScale, *r_directedScale, *r_debugLight, *r_surfaceSprites;

bool vk_debugDraws = false;
vkSceneCounters_t vk_pc;

void VK_RegisterDebugCvars( void )
{
	r_showtris = ri.Cvar_Get( "r_showtris", "0", CVAR_CHEAT );
	r_showtriscolor = ri.Cvar_Get( "r_showtriscolor", "0", CVAR_ARCHIVE_ND );
	r_shownormals = ri.Cvar_Get( "r_shownormals", "0", CVAR_CHEAT );
	r_lightmap = ri.Cvar_Get( "r_lightmap", "0", CVAR_CHEAT );
	r_fullbright = ri.Cvar_Get( "r_fullbright", "0", CVAR_LATCH );
	r_singleShader = ri.Cvar_Get( "r_singleShader", "0", CVAR_CHEAT | CVAR_LATCH );
	r_colorMipLevels = ri.Cvar_Get( "r_colorMipLevels", "0", CVAR_LATCH );
	r_drawworld = ri.Cvar_Get( "r_drawworld", "1", CVAR_CHEAT );
	r_drawentities = ri.Cvar_Get( "r_drawentities", "1", CVAR_CHEAT );
	r_drawfog = ri.Cvar_Get( "r_drawfog", "2", CVAR_CHEAT );
	r_nocull = ri.Cvar_Get( "r_nocull", "0", CVAR_CHEAT );
	r_nocurves = ri.Cvar_Get( "r_nocurves", "0", CVAR_CHEAT );
	r_novis = ri.Cvar_Get( "r_novis", "0", CVAR_CHEAT );
	r_lockpvs = ri.Cvar_Get( "r_lockpvs", "0", CVAR_CHEAT );
	r_showcluster = ri.Cvar_Get( "r_showcluster", "0", CVAR_CHEAT );
	r_showsky = ri.Cvar_Get( "r_showsky", "0", CVAR_CHEAT );
	r_showImages = ri.Cvar_Get( "r_showImages", "0", CVAR_CHEAT );
	r_norefresh = ri.Cvar_Get( "r_norefresh", "0", CVAR_CHEAT );
	r_clear = ri.Cvar_Get( "r_clear", "0", CVAR_CHEAT );
	r_speeds = ri.Cvar_Get( "r_speeds", "0", CVAR_CHEAT );
	r_ambientScale = ri.Cvar_Get( "r_ambientScale", "0.5", CVAR_CHEAT );
	r_directedScale = ri.Cvar_Get( "r_directedScale", "1", CVAR_CHEAT );
	r_debugLight = ri.Cvar_Get( "r_debuglight", "0", CVAR_TEMP );
	r_surfaceSprites = ri.Cvar_Get( "r_surfaceSprites", "1", CVAR_ARCHIVE_ND );
}

// The colours r_showtriscolor and r_clear count through; 42 is any of them.
static void VK_DebugColor( int index, float out[4] )
{
	static const float colors[9][3] = { { 1, 1, 1 }, { 1, 0, 0 }, { 0, 1, 0 }, { 1, 1, 0 }, { 0, 0, 1 }, { 0, 1, 1 },
		{ 1, 0, 1 }, { 0.8f, 0.8f, 0.8f }, { 0, 0, 0 } };
	if ( index == 42 )
	{
		index = Q_irand( 0, 8 );
	}
	VectorCopy( colors[index >= 0 && index <= 8 ? index : 0], out );
	out[3] = 1.0f;
}

// r_clear: the colour behind a scene without a global fog (whose colour the
// frame is cleared to otherwise), to show what isn't drawn at all.
bool VK_DebugClearColor( float color[4] )
{
	if ( !r_clear->integer || VK_HasWorldFog() )
	{
		return false;
	}
	VK_DebugColor( r_clear->integer, color );
	if ( r_clear->integer == 7 )
	{
		VectorSet( color, 1.0f, 1.0f, 1.0f );
	}
	else if ( r_clear->integer != 42 && ( r_clear->integer < 0 || r_clear->integer > 8 ) )
	{
		VectorSet( color, 1.0f, 0.0f, 0.5f );
	}
	return true;
}

// ---------------------------------------------------------------------------
// r_showtris and r_shownormals: rd-vanilla draws a surface's triangles as
// lines right after the surface, at depth 0 so that they stay on top of the
// rest. Here every draw is noted and the lines follow at the end of the
// scene, or of the frame for 2D.
// ---------------------------------------------------------------------------
struct DebugDraw
{
	vkDebugVertex_t vertexType;
	VkBuffer vertexBuffer, indexBuffer;	// without an index buffer: vertices in order
	VkDeviceSize vertexBufferOffset;
	uint32_t first, count;
	int32_t vertexOffset;
	bool culled;
	float mvp[16];
};
static std::vector<DebugDraw> s_draws;
static VkBuffer s_vertexBuffer = VK_NULL_HANDLE, s_indexBuffer = VK_NULL_HANDLE;
static VkDeviceSize s_vertexBufferOffset = 0;

struct DebugPushConstants
{
	float mvp[16];
	float color[4];
};

enum debugPipeline_t { DEBUG_LINES, DEBUG_LINES_OFFSET, DEBUG_NORMALS };
static std::map<int, VkPipeline> s_pipelines;
static VkPipelineLayout s_layout = VK_NULL_HANDLE;

static VkPipeline VK_GetDebugPipeline( debugPipeline_t kind, vkDebugVertex_t vertexType, bool culled = false )
{
	VkPipeline &pipeline = s_pipelines[kind * 8 + vertexType * 2 + culled];
	if ( pipeline )
	{
		return pipeline;
	}
	if ( !s_layout )
	{
		const VkPushConstantRange range = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
			( vk.geometryShader ? VK_SHADER_STAGE_GEOMETRY_BIT : 0u ), 0, sizeof( DebugPushConstants ) };
		VkPipelineLayoutCreateInfo layoutInfo = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
		layoutInfo.pushConstantRangeCount = 1;
		layoutInfo.pPushConstantRanges = &range;
		VK_Check( vkCreatePipelineLayout( vk.device, &layoutInfo, nullptr, &s_layout ), "vkCreatePipelineLayout (debug)" );
	}

	const bool normals = kind == DEBUG_NORMALS;
	VkShaderModule modules[3] = {
		normals ? VK_CreateShaderModule( normals_vert_spv, sizeof( normals_vert_spv ) ) : VK_CreateShaderModule( debug_vert_spv, sizeof( debug_vert_spv ) ),
		VK_CreateShaderModule( debug_frag_spv, sizeof( debug_frag_spv ) ),
		normals ? VK_CreateShaderModule( normals_geom_spv, sizeof( normals_geom_spv ) ) : VK_NULL_HANDLE,
	};
	const VkShaderStageFlagBits stageBits[3] = { VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_GEOMETRY_BIT };
	VkPipelineShaderStageCreateInfo stages[3] = {};
	for ( int i = 0; i < 3; i++ )
	{
		stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stages[i].stage = stageBits[i];
		stages[i].module = modules[i];
		stages[i].pName = "main";
	}

	const uint32_t stride = vertexType == DEBUG_VERTEX_WORLD ? (uint32_t)sizeof( WorldVertex )
		: vertexType == DEBUG_VERTEX_POLY ? (uint32_t)sizeof( PolyVertex ) : 4 * (uint32_t)sizeof( float );
	const VkVertexInputBindingDescription binding = { 0, stride, VK_VERTEX_INPUT_RATE_VERTEX };
	const VkVertexInputAttributeDescription attributes[2] = {
		{ 0, 0, vertexType == DEBUG_VERTEX_UI ? VK_FORMAT_R32G32_SFLOAT : VK_FORMAT_R32G32B32_SFLOAT, 0 },
		{ 1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof( WorldVertex, normal ) },
	};
	VkPipelineVertexInputStateCreateInfo vertexInput = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	vertexInput.vertexBindingDescriptionCount = 1;
	vertexInput.pVertexBindingDescriptions = &binding;
	vertexInput.vertexAttributeDescriptionCount = normals ? 2 : 1;
	vertexInput.pVertexAttributeDescriptions = attributes;
	VkPipelineInputAssemblyStateCreateInfo inputAssembly = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	VkPipelineViewportStateCreateInfo viewportState = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	viewportState.viewportCount = 1;
	viewportState.scissorCount = 1;
	VkPipelineRasterizationStateCreateInfo raster = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	raster.polygonMode = kind == DEBUG_LINES || kind == DEBUG_LINES_OFFSET ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
	raster.cullMode = culled ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE;	// as the world pipelines
	raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	raster.lineWidth = 1.0f;
	if ( kind == DEBUG_LINES_OFFSET )
	{
		raster.depthBiasEnable = VK_TRUE;	// qglPolygonOffset( -1, -2 )
		raster.depthBiasSlopeFactor = -1.0f;
		raster.depthBiasConstantFactor = -2.0f;
	}
	VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineDepthStencilStateCreateInfo depthStencil = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	depthStencil.depthTestEnable = vertexType != DEBUG_VERTEX_UI;
	depthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
	VkPipelineColorBlendAttachmentState attachment = {};
	attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
	VkPipelineColorBlendStateCreateInfo colorBlend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	colorBlend.attachmentCount = 1;
	colorBlend.pAttachments = &attachment;
	const VkDynamicState dynamicStates[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynamicState = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	dynamicState.dynamicStateCount = 2;
	dynamicState.pDynamicStates = dynamicStates;

	VkGraphicsPipelineCreateInfo info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	info.stageCount = normals ? 3 : 2;
	info.pStages = stages;
	info.pVertexInputState = &vertexInput;
	info.pInputAssemblyState = &inputAssembly;
	info.pViewportState = &viewportState;
	info.pRasterizationState = &raster;
	info.pMultisampleState = &multisample;
	info.pDepthStencilState = &depthStencil;
	info.pColorBlendState = &colorBlend;
	info.pDynamicState = &dynamicState;
	info.layout = s_layout;
	info.renderPass = vk.renderPass;
	VK_Check( vkCreateGraphicsPipelines( vk.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline ), "vkCreateGraphicsPipelines (debug)" );
	for ( VkShaderModule module : modules )
	{
		if ( module ) vkDestroyShaderModule( vk.device, module, nullptr );
	}
	return pipeline;
}

void VK_ShutdownDebug( void )
{
	for ( const auto &entry : s_pipelines )
	{
		if ( entry.second ) vkDestroyPipeline( vk.device, entry.second, nullptr );
	}
	s_pipelines.clear();
	if ( s_layout ) vkDestroyPipelineLayout( vk.device, s_layout, nullptr );
	s_layout = VK_NULL_HANDLE;
	s_draws.clear();
}

static bool VK_ShowTris( void )
{
	static bool warned = false;
	if ( r_showtris->integer && !vk.fillModeNonSolid && !warned )
	{
		warned = true;
		ri.Printf( PRINT_WARNING, "rd-vulkan: r_showtris: this GPU can't draw triangles as lines\n" );
	}
	return r_showtris->integer && vk.fillModeNonSolid;
}

void VK_DebugBeginFrame( void )
{
	vk_debugDraws = VK_ShowTris() || ( r_shownormals->integer && vk.geometryShader ) || r_speeds->integer;
	memset( &vk_pc, 0, sizeof( vk_pc ) );
	s_draws.clear();
}

void VK_NoteBuffers( VkBuffer vertexBuffer, VkDeviceSize offset, VkBuffer indexBuffer )
{
	s_vertexBuffer = vertexBuffer;
	s_vertexBufferOffset = offset;
	s_indexBuffer = indexBuffer;
}

void VK_NoteDraw( vkDebugVertex_t vertexType, const float *mvp, uint32_t first, uint32_t count, int32_t vertexOffset, bool culled )
{
	if ( vk.glowPass )
	{
		return;	// the same again
	}
	vk_pc.draws++;
	vk_pc.indexes += count;
	if ( !r_showtris->integer && !r_shownormals->integer )
	{
		return;
	}
	DebugDraw draw = { vertexType, s_vertexBuffer, s_indexBuffer, s_vertexBufferOffset, first, count, vertexOffset, culled, {} };
	memcpy( draw.mvp, mvp, sizeof( draw.mvp ) );
	s_draws.push_back( draw );
}

static void VK_DrawDebugList( VkCommandBuffer cmd, debugPipeline_t kind, const float color[4] )
{
	VkPipeline bound = VK_NULL_HANDLE;
	for ( const DebugDraw &draw : s_draws )
	{
		if ( kind == DEBUG_NORMALS && draw.vertexType != DEBUG_VERTEX_WORLD )
		{
			continue;	// no normals
		}
		const VkPipeline pipeline = VK_GetDebugPipeline( kind, draw.vertexType, draw.culled && kind != DEBUG_NORMALS );
		if ( pipeline != bound )
		{
			vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
			bound = pipeline;
		}
		DebugPushConstants push;
		memcpy( push.mvp, draw.mvp, sizeof( push.mvp ) );
		memcpy( push.color, color, sizeof( push.color ) );
		vkCmdPushConstants( cmd, s_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
			( vk.geometryShader ? VK_SHADER_STAGE_GEOMETRY_BIT : 0u ), 0, sizeof( push ), &push );
		vkCmdBindVertexBuffers( cmd, 0, 1, &draw.vertexBuffer, &draw.vertexBufferOffset );
		if ( draw.indexBuffer )
		{
			vkCmdBindIndexBuffer( cmd, draw.indexBuffer, 0, VK_INDEX_TYPE_UINT32 );
			vkCmdDrawIndexed( cmd, draw.count, 1, draw.first, draw.vertexOffset, 0 );
		}
		else
		{
			vkCmdDraw( cmd, draw.count, 1, draw.first, 0 );
		}
	}
	vk.lastBoundPipeline = VK_NULL_HANDLE;
}

void VK_DrawDebugLines( const VkViewport *sceneViewport )
{
	const bool tris = VK_ShowTris(), normals = r_shownormals->integer && vk.geometryShader;
	if ( s_draws.empty() || ( !tris && !normals ) )
	{
		s_draws.clear();
		return;
	}
	if ( !sceneViewport )
	{
		VK_InsertScenery();
	}
	const VkCommandBuffer cmd = vk.activeCommandBuffer;
	// On top of the scene; of the sky portal's, still behind the level's.
	VkViewport onTop = {};
	if ( sceneViewport )
	{
		onTop = *sceneViewport;
		onTop.maxDepth = onTop.minDepth;
	}
	if ( tris )
	{
		float color[4];
		VK_DebugColor( r_showtriscolor->integer, color );
		const bool xray = r_showtris->integer != 2;
		if ( sceneViewport )
		{
			vkCmdSetViewport( cmd, 0, 1, xray ? &onTop : sceneViewport );
		}
		VK_DrawDebugList( cmd, xray ? DEBUG_LINES : DEBUG_LINES_OFFSET, color );
	}
	if ( normals )
	{
		static const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		if ( sceneViewport )
		{
			vkCmdSetViewport( cmd, 0, 1, &onTop );
		}
		VK_DrawDebugList( cmd, DEBUG_NORMALS, white );
	}
	if ( sceneViewport )
	{
		vkCmdSetViewport( cmd, 0, 1, sceneViewport );
	}
	s_draws.clear();
}

// ---------------------------------------------------------------------------
// r_showImages: every image, in rows of 20 (2: in proportion to its size).
// ---------------------------------------------------------------------------
void VK_DrawShowImages( void )
{
	if ( !r_showImages->integer )
	{
		return;
	}
	std::vector<const image_t *> images;
	for ( const image_t *img : vk.images )
	{
		if ( img && !img->alias && img->descriptorSet )
		{
			images.push_back( img );
		}
	}
	std::sort( images.begin(), images.end(), []( const image_t *a, const image_t *b ) { return Q_stricmp( a->name.c_str(), b->name.c_str() ) < 0; } );
	for ( size_t i = 0; i < images.size() && i < 20 * 15; i++ )
	{
		float w = 640.0f / 20.0f, h = 480.0f / 15.0f;
		const float x = ( i % 20 ) * w, y = ( i / 20 ) * h;
		if ( r_showImages->integer == 2 )
		{
			w *= images[i]->width / 512.0f;
			h *= images[i]->height / 512.0f;
		}
		VK_DrawImageQuad( images[i], x, y, w, h );
	}
}

// ---------------------------------------------------------------------------
// r_speeds. rd-vanilla's groups, with what this renderer has to count: a
// draw where vanilla counts a shader change.
// ---------------------------------------------------------------------------
void VK_PerformanceCounters( void )
{
	if ( !r_speeds->integer )
	{
		return;
	}
	float textureBytes = 0.0f;
	for ( const image_t *img : vk.images )
	{
		if ( img && !img->alias )
		{
			textureBytes += (float)img->memorySize;
		}
	}
	const float textureMB = textureBytes / 1048576.0f;
	const float pixels = (float)vk.swapchainExtent.width * vk.swapchainExtent.height;
	switch ( r_speeds->integer )
	{
	case 1:
		ri.Printf( PRINT_ALL, "%i/%i draws/srfs %i leafs %i tris %.2fMB tex\n", vk_pc.draws, vk_pc.surfaces, vk_pc.leafs,
			vk_pc.indexes / 3, textureMB );
		break;
	case 2:
		ri.Printf( PRINT_ALL, "(world) %i in %i out (md3) %i in %i out\n", vk_pc.surfaces, vk_pc.surfacesCulled,
			vk_pc.models, vk_pc.modelsCulled );
		break;
	case 3:
		ri.Printf( PRINT_ALL, "viewcluster: %i\n", vk_pc.viewCluster );
		break;
	case 4:
		if ( vk_pc.dlightSurfaces )
		{
			ri.Printf( PRINT_ALL, "dlight srf:%i  culled:%i  tris:%i\n", vk_pc.dlightSurfaces, vk_pc.dlightSurfacesCulled,
				vk_pc.dlightIndexes / 3 );
		}
		break;
	case 5:
		ri.Printf( PRINT_ALL, "zFar: %.0f\n", VK_Z_FAR );
		break;
	case 6:
		ri.Printf( PRINT_ALL, "flare adds:%i tests:%i renders:%i\n", vk_pc.flareAdds, vk_pc.flareTests, vk_pc.flareRenders );
		break;
	case 7:
	{
		// Colour is 4 bytes a pixel; depth with stencil 8, else 4.
		const float buffers = pixels * ( 4.0f * 2.0f + ( vk.depthFormat == VK_FORMAT_D32_SFLOAT_S8_UINT ? 8.0f : 4.0f ) ) / 1048576.0f;
		ri.Printf( PRINT_ALL, "Tex MB %.2f + buffers %.2f MB = Total %.2fMB\n", textureMB, buffers, textureMB + buffers );
		break;
	}
	default:
		break;
	}
}

// r_colorMipLevels: each smaller size of a texture in one of three colours
// (rd-vanilla's mipBlendColors and R_BlendOverTexture, which also halves the
// brightness).
void VK_ColorMipLevel( int level, std::vector<byte> &pixels )
{
	const int channel = ( level - 1 ) % 3;
	for ( size_t i = 0; i < pixels.size(); i++ )
	{
		const int c = (int)( i & 3 );
		if ( c != 3 )
		{
			pixels[i] = (byte)( ( pixels[i] * 127 + ( c == channel ? 255 * 128 : 0 ) ) >> 9 );
		}
	}
}
