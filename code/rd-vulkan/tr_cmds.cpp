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

#include "../server/exe_headers.h"

#include "tr_local.h"
#include <SDL.h>
#include <SDL_vulkan.h>
#include <vector>
#include <string>
#include <chrono>
#include <time.h>

// ============================================================================
// 2D draw path - the only thing this first pass of rd-vulkan actually draws.
// ============================================================================

struct UiVertex
{
	float pos[2];
	float uv[2];
};

static uint32_t s_uiVertexCursor = 0;

void VK_CopySwapchainImageToReadback( VkCommandBuffer cmd, VkImage swapImage );
static void VK_CopyLastFrameToSwapchainImage( VkCommandBuffer cmd, VkImage swapImage );
void VK_DestroyReadbackImage( void );

void RE_SetColor( const float *rgba )
{
	if ( !rgba )
	{
		vk.drawColor[0] = vk.drawColor[1] = vk.drawColor[2] = vk.drawColor[3] = 1.0f;
	}
	else
	{
		memcpy( vk.drawColor, rgba, sizeof( vk.drawColor ) );
	}
}

// A 2D quad's vertices for r_showtris (VK_DebugDraw).
static void VK_DebugQuad( VkDeviceSize offset )
{
	// From the 640x480 virtual screen, as ui.vert.
	static const float mvp[16] = { 2.0f / 640.0f, 0, 0, 0, 0, 2.0f / 480.0f, 0, 0, 0, 0, 1, 0, -1, -1, 0, 1 };
	VK_DebugBuffers( vk.uiVertexBuffer, offset, VK_NULL_HANDLE );
	VK_DebugDraw( DEBUG_VERTEX_UI, mvp, 0, 6 );
}

// Shared quad submission for every 2D draw path (RE_StretchPic and, below,
// RE_DrawRotatePic/RE_DrawRotatePic2 - tr_init.cpp) - the only difference
// between them is how the 4 corner positions are computed; the pipeline
// selection/descriptor/push-constant/draw-call mechanics are identical.
// Corners are wound 0-1-2-3 (the same order RE_StretchPic always used) -
// harmless regardless of actual winding, since every 2D pipeline draws with
// VK_CULL_MODE_NONE (see VK_CreateUIPipeline's comment, tr_init.cpp).
// Draws a 2D quad once per stage of a script shader. Colours follow
// rd-vanilla's 2D rules: the vertex colour is the SetColor colour, `rgbGen
// identity` (the default) ignores it, alpha is 1 unless alphaGen says
// otherwise or `rgbGen vertex` brings vertex alpha along. Affine tcMods
// are applied to the UVs here; shader time is wall-clock time, as in
// rd-vanilla's RB_SetGL2D.
static void VK_DrawQuadStages( const float corners[4][4], const std::vector<vkShaderStage_t> &stages )
{
	VK_InsertScenery();
	vk.colorClean = false;
	VkCommandBuffer cmd = vk.activeCommandBuffer;
	const float timeSeconds = ri.Milliseconds() * 0.001f;
	for ( const vkShaderStage_t &st : stages )
	{
		if ( st.unsupported || st.ss.type != SURFSPRITE_TYPE_NONE || st.mapType == STAGEMAP_VIDEO ||
			st.mapType == STAGEMAP_LIGHTMAP )
		{
			continue;
		}
		image_t *stageImage = vk.whiteImage;
		if ( st.mapType == STAGEMAP_IMAGE )
		{
			if ( st.images.empty() )
			{
				continue;
			}
			size_t frame = 0;
			if ( st.images.size() > 1 && st.animFreq > 0.0f )
			{
				frame = (size_t)( timeSeconds * st.animFreq ) % st.images.size();
			}
			stageImage = VK_FindImage( st.images[frame].c_str() );
			if ( !stageImage )
			{
				continue;
			}
		}
		if ( s_uiVertexCursor + 6 > UI_VERTEX_BUFFER_CAPACITY * 6 )
		{
			return;
		}

		float color[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		switch ( st.rgbGen )
		{
		case STAGECOLOR_VERTEX: color[0] = vk.drawColor[0]; color[1] = vk.drawColor[1]; color[2] = vk.drawColor[2]; break;
		case STAGECOLOR_CONST: color[0] = st.rgbConst[0]; color[1] = st.rgbConst[1]; color[2] = st.rgbConst[2]; break;
		case STAGECOLOR_WAVE: color[0] = color[1] = color[2] = VK_EvalStageRgbWave( st.rgbWave, timeSeconds ); break;
		default: break;
		}
		if ( st.identityLight && st.rgbGen != STAGECOLOR_WAVE )
		{
			VectorScale( color, VK_IdentityLightColor(), color );
		}
		switch ( st.alphaGen )
		{
		case STAGECOLOR_VERTEX: color[3] = vk.drawColor[3]; break;
		case STAGECOLOR_CONST: color[3] = st.alphaConst; break;
		case STAGECOLOR_WAVE: color[3] = VK_EvalStageWave( st.alphaWave, timeSeconds ); break;
		default:
			if ( !st.alphaGenExplicit && st.rgbGen == STAGECOLOR_VERTEX )
			{
				color[3] = vk.drawColor[3];
			}
			break;
		}
		for ( float &c : color )
		{
			c = c < 0.0f ? 0.0f : ( c > 1.0f ? 1.0f : c );
		}

		float m[6];
		VK_StageTexMatrix( st, timeSeconds, nullptr, m );
		UiVertex quad[4];
		for ( int i = 0; i < 4; i++ )
		{
			const float u = corners[i][2], v = corners[i][3];
			quad[i] = { { corners[i][0], corners[i][1] }, { m[0] * u + m[1] * v + m[2], m[3] * u + m[4] * v + m[5] } };
		}
		UiVertex *verts = (UiVertex *)vk.uiVertexBufferMapped + s_uiVertexCursor;
		verts[0] = quad[0]; verts[1] = quad[1]; verts[2] = quad[2];
		verts[3] = quad[0]; verts[4] = quad[2]; verts[5] = quad[3];

		VkPipeline pipeline = VK_GetUiStagePipeline( st.blend, st.srcBlend, st.dstBlend );
		if ( pipeline != vk.lastBoundPipeline )
		{
			vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
			vk.lastBoundPipeline = pipeline;
		}
		vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.uiPipelineLayout,
			0, 1, &stageImage->descriptorSet, 0, nullptr );
		vkPushConstants_t pc;
		pc.viewportSize[0] = 640.0f;
		pc.viewportSize[1] = 480.0f;
		memcpy( pc.color, color, sizeof( pc.color ) );
		vkCmdPushConstants( cmd, vk.uiPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
			0, sizeof( pc ), &pc );
		VkDeviceSize offset = s_uiVertexCursor * sizeof( UiVertex );
		vkCmdBindVertexBuffers( cmd, 0, 1, &vk.uiVertexBuffer, &offset );
		vkCmdDraw( cmd, 6, 1, 0, 0 );
		VK_DebugQuad( offset );
		s_uiVertexCursor += 6;
	}
}

void VK_DrawQuad( float x0, float y0, float u0, float v0,
	float x1, float y1, float u1, float v1,
	float x2, float y2, float u2, float v2,
	float x3, float y3, float u3, float v3,
	qhandle_t hShader )
{
	if ( !vk.frameActive )
	{
		return;
	}

	// A videoMap shader (the main menu's videologo) shows its cinematic's
	// current frame - advance and upload it first.
	VK_RunVideoForShaderHandle( hShader );
	image_t *img = VK_GetImageByHandle( hShader );
	if ( !img )
	{
		return;
	}
	// A script-only shader (no image of its own name - the menu cursor,
	// `cursor` in ui.shader: an alpha-blended arrow plus a pulsing additive
	// glow) draws its stages, like rd-vanilla's 2D tess.
	if ( img->alias )
	{
		if ( const std::vector<vkShaderStage_t> *stages = VK_GetShaderStages( img->name.c_str() ) )
		{
			const float corners[4][4] = { { x0, y0, u0, v0 }, { x1, y1, u1, v1 }, { x2, y2, u2, v2 }, { x3, y3, u3, v3 } };
			VK_DrawQuadStages( corners, *stages );
		}
		return;
	}

	if ( s_uiVertexCursor + 6 > UI_VERTEX_BUFFER_CAPACITY * 6 )
	{
		// out of per-frame scratch space - drop the draw rather than corrupt the buffer
		return;
	}

	UiVertex *verts = (UiVertex *)vk.uiVertexBufferMapped + s_uiVertexCursor;
	verts[0] = { { x0, y0 }, { u0, v0 } };
	verts[1] = { { x1, y1 }, { u1, v1 } };
	verts[2] = { { x2, y2 }, { u2, v2 } };
	verts[3] = { { x0, y0 }, { u0, v0 } };
	verts[4] = { { x2, y2 }, { u2, v2 } };
	verts[5] = { { x3, y3 }, { u3, v3 } };

	VK_InsertScenery();
	vk.colorClean = false;
	VkCommandBuffer cmd = vk.activeCommandBuffer;

	VkPipeline pipeline = vk.uiPipeline;
	if ( img->blendMode == BLEND_ADDITIVE )
	{
		pipeline = vk.uiPipelineAdditive;
	}
	else if ( img->blendMode == BLEND_OPAQUE )
	{
		pipeline = vk.uiPipelineOpaque;
	}
	if ( pipeline != vk.lastBoundPipeline )
	{
		vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
		vk.lastBoundPipeline = pipeline;
	}

	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.uiPipelineLayout,
		0, 1, &img->descriptorSet, 0, nullptr );

	// SP's 2D API is always in a 640x480 virtual screen, stretched to the
	// real framebuffer - real rd-vanilla's RB_SetGL2D is a fixed
	// qglOrtho(0, 640, 480, 0, 0, 1) regardless of vidWidth/vidHeight. Using
	// the swapchain's pixel size here instead drew every menu into a 640x480
	// corner of any larger window.
	vkPushConstants_t pc;
	pc.viewportSize[0] = 640.0f;
	pc.viewportSize[1] = 480.0f;
	memcpy( pc.color, vk.drawColor, sizeof( pc.color ) );
	if ( vk.overbrightBits )
	{
		// rgbGen vertex, as vanilla's shader for a plain picture has.
		const std::vector<vkShaderStage_t> *stages = VK_GetShaderStages( img->name.c_str() );
		if ( !stages || stages->empty() || ( *stages )[0].identityLight )
		{
			VectorScale( pc.color, VK_IdentityLightColor(), pc.color );
		}
	}
	vkCmdPushConstants( cmd, vk.uiPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
		0, sizeof( pc ), &pc );

	VkDeviceSize offset = s_uiVertexCursor * sizeof( UiVertex );
	vkCmdBindVertexBuffers( cmd, 0, 1, &vk.uiVertexBuffer, &offset );
	vkCmdDraw( cmd, 6, 1, 0, 0 );
	VK_DebugQuad( offset );

	s_uiVertexCursor += 6;
}

// One picture as it is, for r_showImages.
void VK_DrawImageQuad( const image_t *img, float x, float y, float w, float h )
{
	if ( s_uiVertexCursor + 6 > UI_VERTEX_BUFFER_CAPACITY * 6 )
	{
		return;
	}
	const UiVertex quad[4] = { { { x, y }, { 0, 0 } }, { { x + w, y }, { 1, 0 } }, { { x + w, y + h }, { 1, 1 } }, { { x, y + h }, { 0, 1 } } };
	UiVertex *verts = (UiVertex *)vk.uiVertexBufferMapped + s_uiVertexCursor;
	verts[0] = quad[0]; verts[1] = quad[1]; verts[2] = quad[2];
	verts[3] = quad[0]; verts[4] = quad[2]; verts[5] = quad[3];
	VK_InsertScenery();
	vk.colorClean = false;
	const VkCommandBuffer cmd = vk.activeCommandBuffer;
	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.uiPipeline );
	vk.lastBoundPipeline = vk.uiPipeline;
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.uiPipelineLayout, 0, 1, &img->descriptorSet, 0, nullptr );
	const vkPushConstants_t pc = { { 640.0f, 480.0f }, {}, { 1.0f, 1.0f, 1.0f, 1.0f } };
	vkCmdPushConstants( cmd, vk.uiPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof( pc ), &pc );
	const VkDeviceSize offset = s_uiVertexCursor * sizeof( UiVertex );
	vkCmdBindVertexBuffers( cmd, 0, 1, &vk.uiVertexBuffer, &offset );
	vkCmdDraw( cmd, 6, 1, 0, 0 );
	s_uiVertexCursor += 6;
}

void RE_StretchPic( float x, float y, float w, float h, float s1, float t1, float s2, float t2, qhandle_t hShader )
{
	VK_DrawQuad( x, y, s1, t1, x + w, y, s2, t1, x + w, y + h, s2, t2, x, y + h, s1, t2, hShader );
}

// r_frameStats N: every N frames, print the average wall time per frame
// and where the renderer's share of it went - waiting for the frame's
// fence in RE_BeginFrame, waiting for a swapchain image (acquire: with
// FIFO, i.e. r_swapInterval 1, the vsync wait lands here), recording
// (after the acquire to EndFrame: the scene and 2D draws, CPU skinning,
// deforms, ...) and RE_EndFrame (submit, present, queue idle). The rest of
// the frame is the engine (game, client, sound). Before acquire had its own
// column it was counted as recording: on a 60 Hz display with vsync,
// "recording" read 15.6 ms of a 16.7 ms frame.
static struct
{
	std::chrono::steady_clock::time_point frameStart, recordStart, lastPrint;
	double fenceUs = 0.0, acquireUs = 0.0, recordUs = 0.0, endUs = 0.0;
	int frames = 0;
	bool started = false;
} s_frameStats;

static double VK_ElapsedUs( std::chrono::steady_clock::time_point since )
{
	return std::chrono::duration<double, std::micro>( std::chrono::steady_clock::now() - since ).count();
}

static void VK_FrameStatsBegin( void )
{
	static cvar_t *r_frameStats = ri.Cvar_Get( "r_frameStats", "0", 0 );
	if ( r_frameStats->integer <= 0 )
	{
		s_frameStats.started = false;
		return;
	}
	const auto now = std::chrono::steady_clock::now();
	if ( !s_frameStats.started )
	{
		s_frameStats = {};
		s_frameStats.lastPrint = now;
		s_frameStats.started = true;
		vk.statsWorldBatches = vk.statsWorldDraws = 0;
		vk.statsModelEntities = vk.statsModelDraws = vk.statsModelStateCmds = 0;
	}
	else if ( s_frameStats.frames >= r_frameStats->integer )
	{
		const double n = s_frameStats.frames;
		const double totalUs = std::chrono::duration<double, std::micro>( now - s_frameStats.lastPrint ).count();
		ri.Printf( PRINT_ALL, "rd-vulkan: %d frames: %.2f ms/frame (fence wait %.2f, acquire %.2f, recording %.2f, submit/present %.2f, rest %.2f), "
			"world: %.0f batches in %.0f draws/frame, md3: %.0f entities, %.0f draws, %.0f state commands/frame\n",
			s_frameStats.frames, totalUs / n / 1000.0, s_frameStats.fenceUs / n / 1000.0, s_frameStats.acquireUs / n / 1000.0,
			s_frameStats.recordUs / n / 1000.0, s_frameStats.endUs / n / 1000.0,
			( totalUs - s_frameStats.fenceUs - s_frameStats.acquireUs - s_frameStats.recordUs - s_frameStats.endUs ) / n / 1000.0,
			vk.statsWorldBatches / n, vk.statsWorldDraws / n, vk.statsModelEntities / n, vk.statsModelDraws / n, vk.statsModelStateCmds / n );
		s_frameStats.fenceUs = s_frameStats.acquireUs = s_frameStats.recordUs = s_frameStats.endUs = 0.0;
		vk.statsWorldBatches = vk.statsWorldDraws = 0;
		vk.statsModelEntities = vk.statsModelDraws = vk.statsModelStateCmds = 0;
		s_frameStats.frames = 0;
		s_frameStats.lastPrint = now;
	}
	s_frameStats.frameStart = now;
}

void RE_BeginFrame( stereoFrame_t stereoFrame )
{
	(void)stereoFrame;

	// A frame can still be open here: a Com_Error (ERR_DROP) longjmps out of
	// SCR_UpdateScreen mid-frame, so that frame's RE_EndFrame never runs -
	// e.g. yavin1b's "CL_GetServerCommand: a reliable command was cycled
	// out" drop right after loading. Its fence was already reset and its
	// swapchain image already acquired, so waiting on the fence below would
	// block forever (a real deadlock, with every thread idle). Finishing the
	// stale frame first submits it with that fence and presents its image,
	// leaving the frame ring exactly as a normal EndFrame would. Real
	// rd-vanilla never had this problem: its BeginFrame only queues commands.
	if ( vk.frameActive )
	{
		RE_EndFrame( nullptr, nullptr );
	}
	VK_UpdateTextureSamplers();
	if ( vk.freeUnusedMedia )
	{
		vk.freeUnusedMedia = false;
		VK_FreeUnusedMedia();
	}
	vk.frameSequence++;
	VK_FrameStatsBegin();
	VK_DebugBeginFrame();

	vkFrame_t &frame = vk.frames[vk.currentFrame];
	vkWaitForFences( vk.device, 1, &frame.inFlight, VK_TRUE, UINT64_MAX );
	// The GPU is done with this frame slot's streaming buffers now.
	VK_SelectFrameStreamBuffers( vk.currentFrame );
	VK_SelectFrameDeformBuffer( vk.currentFrame );
	if ( s_frameStats.started )
	{
		s_frameStats.fenceUs += VK_ElapsedUs( s_frameStats.frameStart );
		s_frameStats.recordStart = std::chrono::steady_clock::now();
	}

	// Proactive resize check - the common real-world case (a window drag-
	// resize) reaches here before vkAcquireNextImageKHR ever has a chance
	// to complain, so catching it here means a resize is usually invisible
	// to the frame that follows it rather than causing even one dropped/
	// warned-about frame. See VK_RecreateSwapchain's own comment
	// (tr_init.cpp) for the real bug this - together with the
	// VK_ERROR_OUT_OF_DATE_KHR retry below - fixes: without either check,
	// any real resize permanently froze rendering (every later frame's
	// acquire kept failing against a swapchain still sized for the old
	// window) until a full engine restart, not just until the next resize.
	VkExtent2D target;
	if ( VK_SwapchainTargetExtent( target ) &&
		( target.width != vk.swapchainExtent.width || target.height != vk.swapchainExtent.height ) )
	{
		VK_RecreateSwapchain();
	}

	VkResult acquireResult = vkAcquireNextImageKHR( vk.device, vk.swapchain, UINT64_MAX,
		frame.imageAvailable, VK_NULL_HANDLE, &vk.currentSwapchainImage );
	if ( acquireResult == VK_ERROR_OUT_OF_DATE_KHR )
	{
		// The proactive check above missed it (e.g. a surface capability
		// change not reflected in drawable size alone) - recreate and
		// retry once. A second failure here is treated the same as any
		// other unexpected result (skip this one frame, warn) rather than
		// looping - the next frame's proactive check above is the real
		// backstop against getting stuck.
		VK_RecreateSwapchain();
		acquireResult = vkAcquireNextImageKHR( vk.device, vk.swapchain, UINT64_MAX,
			frame.imageAvailable, VK_NULL_HANDLE, &vk.currentSwapchainImage );
	}
	if ( s_frameStats.started )
	{
		s_frameStats.acquireUs += VK_ElapsedUs( s_frameStats.recordStart );
		s_frameStats.recordStart = std::chrono::steady_clock::now();
	}
	if ( acquireResult != VK_SUCCESS && acquireResult != VK_SUBOPTIMAL_KHR )
	{
		ri.Printf( PRINT_WARNING, "rd-vulkan: vkAcquireNextImageKHR returned %d\n", (int)acquireResult );
		return;
	}

	vkResetFences( vk.device, 1, &frame.inFlight );
	vkResetCommandBuffer( frame.commandBuffer, 0 );

	VkCommandBufferBeginInfo beginInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer( frame.commandBuffer, &beginInfo );
	VK_BeginFlareFrame( frame.commandBuffer );

	VkClearValue clearValues[2];
	float clearColor[4];
	const bool debugClear = VK_DebugClearColor( clearColor );
	if ( !debugClear )
	{
		memcpy( clearColor, vk.clearColor, sizeof( clearColor ) );
	}
	clearValues[0].color = { { clearColor[0], clearColor[1], clearColor[2], clearColor[3] } };
	clearValues[1].depthStencil = { 1.0f, 0 };

	VkRenderPassBeginInfo rpInfo = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
	rpInfo.renderPass = vk.renderPass;
	rpInfo.framebuffer = vk.swapchainFramebuffers[vk.currentSwapchainImage];
	rpInfo.renderArea.extent = vk.swapchainExtent;
	rpInfo.clearValueCount = 2;
	rpInfo.pClearValues = clearValues;

	vkCmdBeginRenderPass( frame.commandBuffer, &rpInfo, VK_SUBPASS_CONTENTS_INLINE );

	VkViewport viewport = { 0, 0, (float)vk.swapchainExtent.width, (float)vk.swapchainExtent.height, 0.0f, 1.0f };
	VkRect2D scissor = { { 0, 0 }, vk.swapchainExtent };
	vkCmdSetViewport( frame.commandBuffer, 0, 1, &viewport );
	vkCmdSetScissor( frame.commandBuffer, 0, 1, &scissor );

	vk.activeCommandBuffer = frame.commandBuffer;
	vk.frameActive = true;
	vk.scenery = vk.SCENERY_NONE;
	vk.sceneDrawn = false;
	vk.colorClean = !debugClear;
	vk.depthClean = true;
	s_uiVertexCursor = 0;
	// Each command buffer starts with no pipeline bound - force the first
	// draw this frame (2D or 3D) to bind one rather than trusting last
	// frame's state.
	vk.lastBoundPipeline = VK_NULL_HANDLE;
}

static bool s_lastFrameValid = false;
static bool VK_LastFrameWanted( void );
static void VK_WritePendingScreenshots( void );

void RE_EndFrame( int *frontEndMsec, int *backEndMsec )
{
	if ( frontEndMsec ) *frontEndMsec = 0;
	if ( backEndMsec ) *backEndMsec = 0;

	if ( !vk.frameActive )
	{
		return;
	}

	VK_DrawDebugLines( nullptr );
	VK_DrawShowImages();
	VK_PerformanceCounters();
	const auto endStart = std::chrono::steady_clock::now();
	if ( s_frameStats.started )
	{
		s_frameStats.recordUs += std::chrono::duration<double, std::micro>( endStart - s_frameStats.recordStart ).count();
	}

	vkFrame_t &frame = vk.frames[vk.currentFrame];
	VkImage swapImage = vk.swapchainImages[vk.currentSwapchainImage];

	VK_InsertScenery();	// if nothing was drawn after it
	VkCommandBuffer cmd = vk.activeCommandBuffer;
	vkCmdEndRenderPass( cmd );

	// The render pass finalLayout is TRANSFER_SRC_OPTIMAL (see VK_CreateRenderPass) so the
	// copy below and the present-layout transition can both use it directly.
	const bool wanted = VK_LastFrameWanted();
	if ( vk.levelLoading && vk.colorClean )
	{
		// The last frame of a level load draws nothing. rd-vanilla doesn't
		// clear, so the loading screen stays, and it dissolves from that.
		VK_CopyLastFrameToSwapchainImage( cmd, swapImage );
	}
	else if ( wanted )
	{
		VK_CopySwapchainImageToReadback( cmd, swapImage );
	}
	else
	{
		s_lastFrameValid = false; // an older frame isn't the last one
	}
	// After that copy, as vanilla reads the frame without it.
	const float gamma = VK_Gamma();
	if ( gamma != 1.0f || vk.overbrightBits )
	{
		VK_DrawGamma( gamma );
	}

	VkImageMemoryBarrier presentBarrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	presentBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	presentBarrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	presentBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	presentBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	presentBarrier.image = swapImage;
	presentBarrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	presentBarrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	presentBarrier.dstAccessMask = 0;
	vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
		0, 0, nullptr, 0, nullptr, 1, &presentBarrier );

	vkEndCommandBuffer( cmd );

	VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	VkSubmitInfo submitInfo = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	submitInfo.waitSemaphoreCount = 1;
	submitInfo.pWaitSemaphores = &frame.imageAvailable;
	submitInfo.pWaitDstStageMask = &waitStage;
	const VkCommandBuffer commandBuffers[3] = { frame.commandBuffer, frame.sceneryCommandBuffer, frame.restCommandBuffer };
	submitInfo.commandBufferCount = vk.scenery == vk.SCENERY_DONE ? 3 : 1;
	submitInfo.pCommandBuffers = commandBuffers;
	submitInfo.signalSemaphoreCount = 1;
	// Per swapchain image - see vk.swapchainRenderFinished (tr_local.h).
	VkSemaphore renderFinished = vk.swapchainRenderFinished[vk.currentSwapchainImage];
	submitInfo.pSignalSemaphores = &renderFinished;

	vkQueueSubmit( vk.graphicsQueue, 1, &submitInfo, frame.inFlight );

	VkPresentInfoKHR presentInfo = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
	presentInfo.waitSemaphoreCount = 1;
	presentInfo.pWaitSemaphores = &renderFinished;
	presentInfo.swapchainCount = 1;
	presentInfo.pSwapchains = &vk.swapchain;
	presentInfo.pImageIndices = &vk.currentSwapchainImage;

	VkResult presentResult = vkQueuePresentKHR( vk.graphicsQueue, &presentInfo );
	if ( presentResult != VK_SUCCESS && presentResult != VK_SUBOPTIMAL_KHR )
	{
		ri.Printf( PRINT_WARNING, "rd-vulkan: vkQueuePresentKHR returned %d\n", (int)presentResult );
	}

	// No vkQueueWaitIdle here: the next frame is recorded while the GPU
	// renders this one (VK_FRAMES_IN_FLIGHT; RE_BeginFrame waits on that
	// frame slot's fence). Waiting here serialized CPU and GPU every frame.

	vk.frameActive = false;
	vk.activeCommandBuffer = VK_NULL_HANDLE;
	vk.currentFrame = ( vk.currentFrame + 1 ) % VK_FRAMES_IN_FLIGHT;
	vk.frameSerial++;
	if ( s_frameStats.started )
	{
		s_frameStats.endUs += VK_ElapsedUs( endStart );
		s_frameStats.frames++;
	}
	VK_WritePendingScreenshots();
}

// ============================================================================
// Screenshot readback
//
// A presented image belongs to the presentation engine, so whatever may be
// asked for after a frame has to be copied before it is presented. Doing
// that for every frame cost 0.5 ms of a 1920x1080 one on an Intel HD 620,
// so EndFrame() copies only the frames somebody can ask for
// (VK_LastFrameWanted):
// - a screenshot command was given: the next frame drawn is written, as the
//   last one is gone;
// - the frame shows a video: when a video in the game ends, the screen
//   dissolves from its last picture (RE_InitDissolve);
// - a level is loading: the same from the loading screen;
// - r_keepLastFrame 1: every frame. A screenshot is then the last frame
//   drawn, written at once, as in rd-vanilla. The capture scripts need it:
//   they run "screenshot_png" and "quit" in the same frame.
// The copy goes into s_lastFrameImage, device-local; only a request copies
// that into s_readbackImage, host-visible and linear (VK_FetchLastFrame).
// ============================================================================

static VkImage s_readbackImage = VK_NULL_HANDLE;
static VkDeviceMemory s_readbackMemory = VK_NULL_HANDLE;
static void *s_readbackMapped = nullptr;
static VkSubresourceLayout s_readbackLayout = {};
static bool s_readbackIsBGRA = true;
static VkImage s_lastFrameImage = VK_NULL_HANDLE;
static VkDeviceMemory s_lastFrameMemory = VK_NULL_HANDLE;

static void VK_CreateReadbackImage( void )
{
	VkImageCreateInfo imgInfo = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	imgInfo.imageType = VK_IMAGE_TYPE_2D;
	imgInfo.extent = { vk.swapchainExtent.width, vk.swapchainExtent.height, 1 };
	imgInfo.mipLevels = 1;
	imgInfo.arrayLayers = 1;
	imgInfo.format = vk.swapchainFormat;
	imgInfo.tiling = VK_IMAGE_TILING_LINEAR;
	imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	imgInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	vkCreateImage( vk.device, &imgInfo, nullptr, &s_readbackImage );

	VkMemoryRequirements memReq;
	vkGetImageMemoryRequirements( vk.device, s_readbackImage, &memReq );

	VkPhysicalDeviceMemoryProperties memProps;
	vkGetPhysicalDeviceMemoryProperties( vk.physicalDevice, &memProps );
	uint32_t memType = 0;
	VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	for ( uint32_t i = 0; i < memProps.memoryTypeCount; i++ )
	{
		if ( (memReq.memoryTypeBits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & want) == want )
		{
			memType = i;
			break;
		}
	}

	VkMemoryAllocateInfo allocInfo = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	allocInfo.allocationSize = memReq.size;
	allocInfo.memoryTypeIndex = memType;
	vkAllocateMemory( vk.device, &allocInfo, nullptr, &s_readbackMemory );
	vkBindImageMemory( vk.device, s_readbackImage, s_readbackMemory, 0 );

	VkImageSubresource subres = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 };
	vkGetImageSubresourceLayout( vk.device, s_readbackImage, &subres, &s_readbackLayout );

	vkMapMemory( vk.device, s_readbackMemory, 0, VK_WHOLE_SIZE, 0, &s_readbackMapped );

	s_readbackIsBGRA = ( vk.swapchainFormat == VK_FORMAT_B8G8R8A8_UNORM || vk.swapchainFormat == VK_FORMAT_B8G8R8A8_SRGB );

	VkImageCreateInfo lastInfo = imgInfo;
	lastInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	lastInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	vkCreateImage( vk.device, &lastInfo, nullptr, &s_lastFrameImage );
	VkMemoryRequirements lastReq;
	vkGetImageMemoryRequirements( vk.device, s_lastFrameImage, &lastReq );
	VkMemoryAllocateInfo lastAlloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	lastAlloc.allocationSize = lastReq.size;
	lastAlloc.memoryTypeIndex = 0;
	for ( uint32_t i = 0; i < memProps.memoryTypeCount; i++ )
	{
		if ( ( lastReq.memoryTypeBits & ( 1u << i ) ) && ( memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ) )
		{
			lastAlloc.memoryTypeIndex = i;
			break;
		}
	}
	vkAllocateMemory( vk.device, &lastAlloc, nullptr, &s_lastFrameMemory );
	vkBindImageMemory( vk.device, s_lastFrameImage, s_lastFrameMemory, 0 );
	s_lastFrameValid = false;
}

void VK_DestroyReadbackImage( void )
{
	if ( s_readbackMapped ) { vkUnmapMemory( vk.device, s_readbackMemory ); s_readbackMapped = nullptr; }
	if ( s_readbackImage ) { vkDestroyImage( vk.device, s_readbackImage, nullptr ); s_readbackImage = VK_NULL_HANDLE; }
	if ( s_readbackMemory ) { vkFreeMemory( vk.device, s_readbackMemory, nullptr ); s_readbackMemory = VK_NULL_HANDLE; }
	if ( s_lastFrameImage ) { vkDestroyImage( vk.device, s_lastFrameImage, nullptr ); s_lastFrameImage = VK_NULL_HANDLE; }
	if ( s_lastFrameMemory ) { vkFreeMemory( vk.device, s_lastFrameMemory, nullptr ); s_lastFrameMemory = VK_NULL_HANDLE; }
	s_lastFrameValid = false;
}

void VK_CopySwapchainImageToReadback( VkCommandBuffer cmd, VkImage swapImage )
{
	if ( !s_readbackImage )
	{
		VK_CreateReadbackImage();
	}

	VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; // overwritten whole
	toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.image = s_lastFrameImage;
	toDst.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	// After the previous frame's copy into it (frames overlap).
	toDst.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 0, nullptr, 0, nullptr, 1, &toDst );

	VkImageCopy region = {};
	region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	region.extent = { vk.swapchainExtent.width, vk.swapchainExtent.height, 1 };
	vkCmdCopyImage( cmd, swapImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		s_lastFrameImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region );

	VkImageMemoryBarrier toSrc = toDst;
	toSrc.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	toSrc.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 0, nullptr, 0, nullptr, 1, &toSrc );
	s_lastFrameValid = true;
}

// Puts the last frame back on the screen, if it was kept.
static void VK_CopyLastFrameToSwapchainImage( VkCommandBuffer cmd, VkImage swapImage )
{
	if ( !s_lastFrameValid || !vk.swapchainCopyDst )
	{
		return;
	}
	VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; // overwritten whole
	barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = swapImage;
	barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 0, nullptr, 0, nullptr, 1, &barrier );
	VkImageCopy region = {};
	region.srcSubresource = region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	region.extent = { vk.swapchainExtent.width, vk.swapchainExtent.height, 1 };
	vkCmdCopyImage( cmd, s_lastFrameImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		swapImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region );
	barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;	// as a render pass leaves it
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 0, nullptr, 0, nullptr, 1, &barrier );
}

// The last frame drawn into the host-visible s_readbackImage, for reading
// with VK_ReadbackPixelRGB. False if it wasn't kept (VK_LastFrameWanted).
static bool VK_FetchLastFrame( void )
{
	if ( !s_lastFrameValid || !s_readbackMapped )
	{
		return false;
	}
	vkQueueWaitIdle( vk.graphicsQueue );
	VkCommandBuffer cmd = VK_BeginOneShotCommands();

	VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.image = s_readbackImage;
	toDst.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	toDst.srcAccessMask = 0;
	toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 0, nullptr, 0, nullptr, 1, &toDst );

	VkImageCopy region = {};
	region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	region.extent = { vk.swapchainExtent.width, vk.swapchainExtent.height, 1 };
	vkCmdCopyImage( cmd, s_lastFrameImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		s_readbackImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region );

	VkImageMemoryBarrier toHost = toDst;
	toHost.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toHost.newLayout = VK_IMAGE_LAYOUT_GENERAL;
	toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
	vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
		0, 0, nullptr, 0, nullptr, 1, &toHost );

	VK_EndOneShotCommands( cmd ); // waits for it
	return true;
}

bool VK_CopyLastFrameToImage( image_t *dst )
{
	vkQueueWaitIdle( vk.graphicsQueue );
	if ( !s_lastFrameValid || !dst || dst->width != (int)vk.swapchainExtent.width || dst->height != (int)vk.swapchainExtent.height )
	{
		return false;
	}
	VkFormatProperties props;
	vkGetPhysicalDeviceFormatProperties( vk.physicalDevice, vk.swapchainFormat, &props );
	if ( !( props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT ) )
	{
		return false;
	}
	VkCommandBuffer cmd = VK_BeginOneShotCommands();
	VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	toDst.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.image = dst->image;
	toDst.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	toDst.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
	toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 0, nullptr, 0, nullptr, 1, &toDst );
	// A blit, not a copy: it converts the swapchain's channel order.
	VkImageBlit blit = {};
	blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	blit.srcOffsets[1] = { dst->width, dst->height, 1 };
	blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	blit.dstOffsets[1] = { dst->width, dst->height, 1 };
	vkCmdBlitImage( cmd, s_lastFrameImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST );
	VkImageMemoryBarrier toRead = toDst;
	toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		0, 0, nullptr, 0, nullptr, 1, &toRead );
	VK_EndOneShotCommands( cmd );
	return true;
}

// Fetches one RGB (3 bytes/pixel) pixel from the readback image, converting
// from whatever channel order the swapchain format actually uses.
static void VK_ReadbackPixelRGB( uint32_t x, uint32_t y, byte out[3] )
{
	const byte *row = (const byte *)s_readbackMapped + s_readbackLayout.offset + (VkDeviceSize)y * s_readbackLayout.rowPitch;
	const byte *px = row + (VkDeviceSize)x * 4;
	if ( s_readbackIsBGRA )
	{
		out[0] = px[2]; out[1] = px[1]; out[2] = px[0];
	}
	else
	{
		out[0] = px[0]; out[1] = px[1]; out[2] = px[2];
	}
	// R_GammaCorrect
	static float s_tableGamma = 0.0f;
	static int s_tableBits = 0;
	static byte s_table[256];
	const float gamma = VK_Gamma();
	if ( gamma != s_tableGamma || vk.overbrightBits != s_tableBits )
	{
		s_tableGamma = gamma;
		s_tableBits = vk.overbrightBits;
		for ( int i = 0; i < 256; i++ )
		{
			const int value = gamma == 1.0f ? i : (int)( 255.0f * powf( i / 255.0f, 1.0f / gamma ) + 0.5f );
			s_table[i] = (byte)std::min( 255, value << vk.overbrightBits );
		}
	}
	for ( int k = 0; k < 3; k++ )
	{
		out[k] = s_table[out[k]];
	}
}

// Screenshot commands, as rd-vanilla's tr_init.cpp: "screenshot" (JPEG),
// "screenshot_png" and "screenshot_tga", each with an optional file name,
// "silent" or "levelshot".
enum screenshotType_t { SCREENSHOT_JPG, SCREENSHOT_PNG, SCREENSHOT_TGA, SCREENSHOT_LEVEL };
struct PendingScreenshot
{
	std::string name;
	screenshotType_t type;
	bool silent;
};
static std::vector<PendingScreenshot> s_pendingScreenshots;

static bool VK_LastFrameWanted( void )
{
	static cvar_t *r_keepLastFrame = ri.Cvar_Get( "r_keepLastFrame", "0", 0 );
	const bool video = vk.videoDrawn;
	vk.videoDrawn = false;
	return video || vk.levelLoading || r_keepLastFrame->integer || !s_pendingScreenshots.empty();
}

// An uncompressed TGA from RGB rows, bottom row first.
static void R_WriteTGA( const char *name, const byte *rgb, int w, int h )
{
	std::vector<byte> file( 18 + (size_t)w * h * 3, 0 );
	file[2] = 2; // uncompressed type
	file[12] = w & 255;
	file[13] = w >> 8;
	file[14] = h & 255;
	file[15] = h >> 8;
	file[16] = 24; // pixel size
	for ( size_t i = 0; i < (size_t)w * h * 3; i += 3 )
	{
		file[18 + i] = rgb[i + 2];
		file[19 + i] = rgb[i + 1];
		file[20 + i] = rgb[i];
	}
	ri.FS_WriteFile( name, file.data(), (int)file.size() );
}

// The last frame into a file. False if it wasn't kept.
static bool R_WriteScreenshot( const PendingScreenshot &shot )
{
	if ( !VK_FetchLastFrame() )
	{
		return false;
	}
	const uint32_t w = vk.swapchainExtent.width, h = vk.swapchainExtent.height;
	// Bottom row first, GL's order, which the file writers expect.
	std::vector<byte> rgb( (size_t)w * h * 3 );
	for ( uint32_t y = 0; y < h; y++ )
	{
		for ( uint32_t x = 0; x < w; x++ )
		{
			VK_ReadbackPixelRGB( x, h - 1 - y, &rgb[( (size_t)y * w + x ) * 3] );
		}
	}

	switch ( shot.type )
	{
	case SCREENSHOT_JPG:
	{
		cvar_t *r_screenshotJpegQuality = ri.Cvar_Get( "r_screenshotJpegQuality", "95", CVAR_ARCHIVE_ND );
		RE_SaveJPG( shot.name.c_str(), Com_Clampi( 10, 100, r_screenshotJpegQuality->integer ), w, h, rgb.data(), 0 );
		break;
	}
	case SCREENSHOT_PNG:
		RE_SavePNG( shot.name.c_str(), rgb.data(), w, h, 3 );
		break;
	case SCREENSHOT_TGA:
		R_WriteTGA( shot.name.c_str(), rgb.data(), w, h );
		break;
	case SCREENSHOT_LEVEL:
	{
		// R_LevelShot: 256x256, the average of 4x3 samples per pixel.
		const int size = 256;
		const float xScale = w / ( 4.0f * size ), yScale = h / ( 3.0f * size );
		std::vector<byte> level( size * size * 3 );
		for ( int y = 0; y < size; y++ )
		{
			for ( int x = 0; x < size; x++ )
			{
				int sum[3] = { 0, 0, 0 };
				for ( int s = 0; s < 12; s++ )
				{
					const byte *src = &rgb[3 * ( (size_t)w * (int)( ( y * 3 + s / 4 ) * yScale ) + (int)( ( x * 4 + s % 4 ) * xScale ) )];
					sum[0] += src[0];
					sum[1] += src[1];
					sum[2] += src[2];
				}
				for ( int c = 0; c < 3; c++ )
				{
					level[( y * size + x ) * 3 + c] = (byte)( sum[c] / 12 );
				}
			}
		}
		R_WriteTGA( shot.name.c_str(), level.data(), size, size );
		break;
	}
	}
	if ( !shot.silent )
	{
		Com_Printf( "Wrote %s\n", shot.name.c_str() );
	}
	return true;
}

static void VK_WritePendingScreenshots( void )
{
	if ( s_pendingScreenshots.empty() )
	{
		return;
	}
	// Emptied first: an error while writing must not repeat every frame.
	std::vector<PendingScreenshot> shots;
	shots.swap( s_pendingScreenshots );
	for ( const PendingScreenshot &shot : shots )
	{
		if ( !R_WriteScreenshot( shot ) )
		{
			Com_Printf( "ScreenShot: couldn't read the frame for %s\n", shot.name.c_str() );
		}
	}
}

static void R_ScreenShot( screenshotType_t type, const char *ext )
{
	PendingScreenshot shot;
	shot.type = type;
	shot.silent = !strcmp( ri.Cmd_Argv( 1 ), "silent" );
	if ( !strcmp( ri.Cmd_Argv( 1 ), "levelshot" ) )
	{
		const char *map = VK_GetWorldBaseName();
		if ( !map[0] )
		{
			Com_Printf( "ScreenShot: no map is loaded\n" );
			return;
		}
		shot.type = SCREENSHOT_LEVEL;
		shot.name = std::string( "levelshots/" ) + map + ".tga";
	}
	else if ( ri.Cmd_Argc() == 2 && !shot.silent )
	{
		shot.name = std::string( "screenshots/" ) + ri.Cmd_Argv( 1 ) + ext;
	}
	else
	{
		time_t rawtime;
		char timeStr[32] = { 0 };
		time( &rawtime );
		strftime( timeStr, sizeof( timeStr ), "%Y-%m-%d_%H-%M-%S", localtime( &rawtime ) );
		shot.name = std::string( "screenshots/shot" ) + timeStr + ext;
		if ( ri.FS_FileExists( shot.name.c_str() ) )
		{
			Com_Printf( "ScreenShot: Couldn't create a file\n" );
			return;
		}
	}
	// At once if the last frame was kept, otherwise with the next frame.
	if ( !R_WriteScreenshot( shot ) )
	{
		s_pendingScreenshots.push_back( shot );
	}
}

void R_ScreenShot_f( void )
{
	R_ScreenShot( SCREENSHOT_JPG, ".jpg" );
}

void R_ScreenShotPNG_f( void )
{
	R_ScreenShot( SCREENSHOT_PNG, ".png" );
}

void R_ScreenShotTGA_f( void )
{
	R_ScreenShot( SCREENSHOT_TGA, ".tga" );
}

// The client keeps this picture for Jedi Outcast's savegames and for a cgame
// call Jedi Academy doesn't use; here nothing ever shows it. Black unless
// the last frame was kept.
void RE_GetScreenShot( byte *buffer, int w, int h )
{
	if ( w <= 0 || h <= 0 )
	{
		return;
	}
	if ( !VK_FetchLastFrame() )
	{
		memset( buffer, 0, (size_t)w * h * 3 );
		return;
	}

	uint32_t srcW = vk.swapchainExtent.width, srcH = vk.swapchainExtent.height;

	for ( int y = 0; y < h; y++ )
	{
		uint32_t srcY = (uint32_t)( (float)y / h * srcH );
		if ( srcY >= srcH ) srcY = srcH - 1;
		for ( int x = 0; x < w; x++ )
		{
			uint32_t srcX = (uint32_t)( (float)x / w * srcW );
			if ( srcX >= srcW ) srcX = srcW - 1;
			VK_ReadbackPixelRGB( srcX, srcY, &buffer[(size_t)(y * w + x) * 3] );
		}
	}
}

// Starts a command buffer that goes on where another one ended its render
// pass: same attachments, contents kept.
static void VK_ContinueFrameIn( VkCommandBuffer cmd )
{
	VkCommandBufferBeginInfo beginInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer( cmd, &beginInfo );

	VkImageMemoryBarrier toAttachment = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	toAttachment.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;	// the pass's final layout
	toAttachment.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	toAttachment.srcQueueFamilyIndex = toAttachment.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toAttachment.image = vk.swapchainImages[vk.currentSwapchainImage];
	toAttachment.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	toAttachment.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	toAttachment.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	VkMemoryBarrier depthVisible = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
	depthVisible.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	depthVisible.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	const VkPipelineStageFlags attachmentStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
		VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	vkCmdPipelineBarrier( cmd, attachmentStages | VK_PIPELINE_STAGE_TRANSFER_BIT, attachmentStages,
		0, 1, &depthVisible, 0, nullptr, 1, &toAttachment );

	VkRenderPassBeginInfo rpInfo = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
	rpInfo.renderPass = vk.renderPassResume;
	rpInfo.framebuffer = vk.swapchainFramebuffers[vk.currentSwapchainImage];
	rpInfo.renderArea.extent = vk.swapchainExtent;
	vkCmdBeginRenderPass( cmd, &rpInfo, VK_SUBPASS_CONTENTS_INLINE );

	vk.activeCommandBuffer = cmd;
	vk.lastBoundPipeline = VK_NULL_HANDLE;
}

void VK_BeginScenery( void )
{
	VK_ContinueFrameIn( vk.frames[vk.currentFrame].sceneryCommandBuffer );
	vk.scenery = vk.SCENERY_RECORDING;
}

void VK_EndScenery( void )
{
	vkFrame_t &frame = vk.frames[vk.currentFrame];
	vkCmdEndRenderPass( frame.sceneryCommandBuffer );
	vkEndCommandBuffer( frame.sceneryCommandBuffer );
	vk.activeCommandBuffer = frame.commandBuffer;
	vk.lastBoundPipeline = VK_NULL_HANDLE;
	vk.scenery = vk.SCENERY_WAITING;
	vk.depthClean = true;	// so far: the scenery comes later
}

void VK_InsertScenery( const VkViewport *viewport, const VkRect2D *scissor )
{
	if ( vk.scenery == vk.SCENERY_RECORDING )
	{
		VK_EndScenery();	// a Com_Error jumped out of it
	}
	if ( vk.scenery != vk.SCENERY_WAITING )
	{
		return;
	}
	vkFrame_t &frame = vk.frames[vk.currentFrame];
	vkCmdEndRenderPass( frame.commandBuffer );
	vkEndCommandBuffer( frame.commandBuffer );
	// RE_EndFrame submits the three in this order.
	VK_ContinueFrameIn( frame.restCommandBuffer );
	const VkViewport fullViewport = { 0, 0, (float)vk.swapchainExtent.width, (float)vk.swapchainExtent.height, 0.0f, 1.0f };
	const VkRect2D fullScissor = { { 0, 0 }, vk.swapchainExtent };
	vkCmdSetViewport( vk.activeCommandBuffer, 0, 1, viewport ? viewport : &fullViewport );
	vkCmdSetScissor( vk.activeCommandBuffer, 0, 1, scissor ? scissor : &fullScissor );
	vk.scenery = vk.SCENERY_DONE;
	vk.depthClean = false;
}

// Copies a rectangle of the frame drawn so far into dst (scaled to dst's
// size, rows bottom-up as GL's qglCopyTexImage2D gives them), mid-frame:
// ends the render pass, blits, and resumes in vk.renderPassResume with
// color and depth kept, then restores viewport and scissor. For vanilla's
// tr.screenImage capture before an RF_DISTORTION entity. x, y: top-left in
// pixels, top-down. False (and nothing done) if the swapchain format can't
// be blitted from.
static bool VK_CanCopyScreen( void )
{
	static int s_blitSupport = -1;
	if ( s_blitSupport < 0 )
	{
		VkFormatProperties src, dstProps;
		vkGetPhysicalDeviceFormatProperties( vk.physicalDevice, vk.swapchainFormat, &src );
		vkGetPhysicalDeviceFormatProperties( vk.physicalDevice, VK_FORMAT_R8G8B8A8_UNORM, &dstProps );
		s_blitSupport = ( src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT )
			&& ( dstProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT ) ? 1 : 0;
		if ( !s_blitSupport )
		{
			ri.Printf( PRINT_WARNING, "rd-vulkan: no blit from the swapchain format; RF_DISTORTION draws without the screen copy\n" );
		}
	}
	return s_blitSupport != 0;
}

bool VK_CaptureScreenRegion( int x, int y, int w, int h, image_t *dst, const VkViewport &viewport, const VkRect2D &scissor )
{
	if ( !VK_CanCopyScreen() || !vk.frameActive || vk.scenery == vk.SCENERY_RECORDING || !dst || w <= 0 || h <= 0 )
	{
		return false;
	}
	vkCmdEndRenderPass( vk.activeCommandBuffer ); // color image now TRANSFER_SRC_OPTIMAL
	return VK_CopyScreenAndResume( x, y, w, h, dst, viewport, scissor );
}

bool VK_CopyScreenAndResume( int x, int y, int w, int h, image_t *dst, const VkViewport &viewport, const VkRect2D &scissor )
{
	if ( !VK_CanCopyScreen() )
	{
		return false;
	}
	VkCommandBuffer cmd = vk.activeCommandBuffer;
	VkImage swapImage = vk.swapchainImages[vk.currentSwapchainImage];

	VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	toDst.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.image = dst->image;
	toDst.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	toDst.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
	toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 0, nullptr, 0, nullptr, 1, &toDst );

	VkImageBlit blit = {};
	blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	blit.srcOffsets[0] = { x, y, 0 };
	blit.srcOffsets[1] = { x + w, y + h, 1 };
	blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	blit.dstOffsets[0] = { 0, dst->height, 0 };	// flipped: row 0 = bottom
	blit.dstOffsets[1] = { dst->width, 0, 1 };
	vkCmdBlitImage( cmd, swapImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR );

	VkImageMemoryBarrier toRead = toDst;
	toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		0, 0, nullptr, 0, nullptr, 1, &toRead );

	// The swapchain image back to an attachment after the blit read it, and
	// the depth written before the pass ended visible to the resumed pass.
	VkImageMemoryBarrier toAttachment = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	toAttachment.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	toAttachment.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	toAttachment.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toAttachment.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toAttachment.image = swapImage;
	toAttachment.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	toAttachment.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	toAttachment.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	VkMemoryBarrier depthVisible = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
	depthVisible.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	depthVisible.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	vkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
		0, 1, &depthVisible, 0, nullptr, 1, &toAttachment );

	VkRenderPassBeginInfo rpInfo = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
	rpInfo.renderPass = vk.renderPassResume;
	rpInfo.framebuffer = vk.swapchainFramebuffers[vk.currentSwapchainImage];
	rpInfo.renderArea.extent = vk.swapchainExtent;
	vkCmdBeginRenderPass( cmd, &rpInfo, VK_SUBPASS_CONTENTS_INLINE );
	vkCmdSetViewport( cmd, 0, 1, &viewport );
	vkCmdSetScissor( cmd, 0, 1, &scissor );
	vk.lastBoundPipeline = VK_NULL_HANDLE;
	return true;
}
