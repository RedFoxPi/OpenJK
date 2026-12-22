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

// Registers "shaders" as plain images - this renderer does not implement
// the .shader script (multi-stage/blend-mode) system yet, so a registered
// name is just decoded (via the shared, GL-agnostic R_LoadImage) and
// uploaded as a single RGBA texture. This covers the common case of a UI
// element that references an image file directly; it does not yet produce
// correct output for a shader with multiple stages, animation, or special
// blend modes.

#include "../server/exe_headers.h"

#include "tr_local.h"
#include "s3tc_encode.h"
#include <thread>

extern void VK_CreateBuffer( VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
	VkBuffer *buffer, VkDeviceMemory *memory );
extern VkCommandBuffer VK_BeginOneShotCommands( void );
extern void VK_EndOneShotCommands( VkCommandBuffer cmd );

static void VK_TransitionImageLayout( VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout )
{
	VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	barrier.oldLayout = oldLayout;
	barrier.newLayout = newLayout;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = image;
	barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1 };

	VkPipelineStageFlags srcStage, dstStage;

	if ( oldLayout == VK_IMAGE_LAYOUT_UNDEFINED && newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL )
	{
		barrier.srcAccessMask = 0;
		barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		srcStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
		dstStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
	}
	else if ( oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL )
	{
		// Re-uploading an image already in use (cinematic frames,
		// VK_UpdateScratchImage).
		barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
		barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		srcStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		dstStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
	}
	else if ( oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL && newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL )
	{
		barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		srcStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
		dstStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	}
	else
	{
		ri.Error( ERR_FATAL, "rd-vulkan: unsupported image layout transition\n" );
		return;
	}

	vkCmdPipelineBarrier( cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier );
}

// rd-vanilla's R_MipMap with r_simpleMipMaps 1 (tr_image.cpp): the next
// level by averaging 2x2 blocks (truncating), a 1-pixel-high or -wide level
// by averaging pairs. Odd sizes drop the last row/column, as there.
static void VK_MipMapLevel( const byte *in, int width, int height, std::vector<byte> &out )
{
	const int row = width * 4;
	const int outW = width >> 1;
	const int outH = height >> 1;
	if ( outW == 0 || outH == 0 )
	{
		const int count = outW + outH;	// the larger
		out.resize( (size_t)count * 4 );
		for ( int i = 0; i < count; i++ )
		{
			for ( int c = 0; c < 4; c++ )
			{
				out[i * 4 + c] = (byte)( ( in[i * 8 + c] + in[i * 8 + 4 + c] ) >> 1 );
			}
		}
		return;
	}
	out.resize( (size_t)outW * outH * 4 );
	for ( int y = 0; y < outH; y++ )
	{
		const byte *src = in + (size_t)y * 2 * row;
		for ( int x = 0; x < outW; x++, src += 8 )
		{
			for ( int c = 0; c < 4; c++ )
			{
				out[( (size_t)y * outW + x ) * 4 + c] = (byte)( ( src[c] + src[4 + c] + src[row + c] + src[row + 4 + c] ) >> 2 );
			}
		}
	}
}

// mipmap: the full chain down to 1x1, like rd-vanilla's Upload32 for an
// image registered with mipmapping (world, model and effect textures;
// not 2D pics, fonts, lightmaps or a `nomipmaps` shader's maps). Without
// it, distant and grazing textures aliased: t2_rancor's tunnel walls
// showed grainy, high-contrast rust where vanilla shows smooth metal.
// compress: S3TC like rd-vanilla's Upload32, which makes every image DXT5
// (BC3) unless its creator or shader forbids it. An image without alpha is
// BC1 here: the same colour blocks and so the same pixels, at half the size
// (the encoder orders the colours so that BC1 reads them the way BC3 does).
void VK_UploadImage( image_t *img, const byte *pixels, int width, int height, bool mipmap, bool opaqueAlpha, bool compress )
{
	VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
	if ( compress && vk.textureCompression )
	{
		format = VK_FORMAT_BC1_RGB_UNORM_BLOCK;
		for ( size_t i = 0; i < (size_t)width * height; i++ )
		{
			if ( pixels[i * 4 + 3] != 255 )
			{
				format = VK_FORMAT_BC3_UNORM_BLOCK;
				break;
			}
		}
	}
	const int blockBytes = format == VK_FORMAT_BC1_RGB_UNORM_BLOCK ? 8 : 16;
	auto levelBytes = [&]( int w, int h ) -> VkDeviceSize
	{
		return format == VK_FORMAT_R8G8B8A8_UNORM ? (VkDeviceSize)w * h * 4
			: (VkDeviceSize)( ( w + 3 ) / 4 ) * ( ( h + 3 ) / 4 ) * blockBytes;
	};
	auto writeLevel = [&]( byte *dst, const byte *src, int w, int h )
	{
		if ( format == VK_FORMAT_R8G8B8A8_UNORM )
		{
			memcpy( dst, src, (size_t)w * h * 4 );
			return;
		}
		// Encoded in ordinary memory: the encoder reads back what it wrote,
		// and leaves an unused byte of some alpha blocks alone.
		std::vector<byte> blocks( (size_t)levelBytes( w, h ), 0 );
		auto encodeRows = [&]( int firstRow, int numRows )
		{
			const byte *rowSrc = src + (size_t)firstRow * w * 4;
			byte *rowDst = blocks.data() + levelBytes( w, firstRow );
			if ( format == VK_FORMAT_BC1_RGB_UNORM_BLOCK )
			{
				s3tc::tx_compress_dxt1( 4, w, numRows, rowSrc, rowDst, 0, 3 );
			}
			else
			{
				s3tc::tx_compress_dxt5( 4, w, numRows, rowSrc, rowDst, 0 );
			}
		};
		// Each block only depends on its own pixels: larger levels are
		// encoded in strips, one per CPU.
		const int minStrip = std::max( 4, ( 16384 / w + 3 ) & ~3 );
		const int numStrips = std::min( std::min( (int)std::thread::hardware_concurrency(), 8 ), h / minStrip );
		if ( numStrips > 1 )
		{
			const int stripRows = ( ( h + numStrips - 1 ) / numStrips + 3 ) & ~3;
			std::vector<std::thread> threads;
			for ( int row = stripRows; row < h; row += stripRows )
			{
				threads.emplace_back( encodeRows, row, std::min( stripRows, h - row ) );
			}
			encodeRows( 0, std::min( stripRows, h ) );
			for ( std::thread &thread : threads )
			{
				thread.join();
			}
		}
		else
		{
			encodeRows( 0, h );
		}
		memcpy( dst, blocks.data(), blocks.size() );
	};
	struct MipLevel { int width, height; VkDeviceSize offset; };
	std::vector<MipLevel> levels = { { width, height, 0 } };
	std::vector<std::vector<byte>> chain;
	VkDeviceSize imageSize = levelBytes( width, height );
	if ( mipmap )
	{
		const byte *prev = pixels;
		int w = width, h = height;
		while ( w > 1 || h > 1 )
		{
			chain.emplace_back();
			VK_MipMapLevel( prev, w, h, chain.back() );
			w >>= 1; h >>= 1;
			if ( w < 1 ) w = 1;
			if ( h < 1 ) h = 1;
			levels.push_back( { w, h, imageSize } );
			imageSize += levelBytes( w, h );
			prev = chain.back().data();
		}
	}

	VkBuffer staging;
	VkDeviceMemory stagingMemory;
	VK_CreateBuffer( imageSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
		&staging, &stagingMemory );

	void *mapped;
	vkMapMemory( vk.device, stagingMemory, 0, imageSize, 0, &mapped );
	writeLevel( (byte *)mapped, pixels, width, height );
	for ( size_t i = 0; i < chain.size(); i++ )
	{
		writeLevel( (byte *)mapped + levels[i + 1].offset, chain[i].data(), levels[i + 1].width, levels[i + 1].height );
	}
	vkUnmapMemory( vk.device, stagingMemory );

	VkImageCreateInfo imgInfo = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	imgInfo.imageType = VK_IMAGE_TYPE_2D;
	imgInfo.extent = { (uint32_t)width, (uint32_t)height, 1 };
	imgInfo.mipLevels = (uint32_t)levels.size();
	imgInfo.arrayLayers = 1;
	imgInfo.format = format;
	imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	imgInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;

	if ( vkCreateImage( vk.device, &imgInfo, nullptr, &img->image ) != VK_SUCCESS )
	{
		ri.Error( ERR_FATAL, "rd-vulkan: vkCreateImage failed\n" );
	}

	VkMemoryRequirements memReq;
	vkGetImageMemoryRequirements( vk.device, img->image, &memReq );

	VkPhysicalDeviceMemoryProperties memProps;
	vkGetPhysicalDeviceMemoryProperties( vk.physicalDevice, &memProps );
	uint32_t memType = 0;
	for ( uint32_t i = 0; i < memProps.memoryTypeCount; i++ )
	{
		if ( (memReq.memoryTypeBits & (1u << i)) &&
			(memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) )
		{
			memType = i;
			break;
		}
	}

	VkMemoryAllocateInfo allocInfo = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	allocInfo.allocationSize = memReq.size;
	allocInfo.memoryTypeIndex = memType;
	vkAllocateMemory( vk.device, &allocInfo, nullptr, &img->memory );
	vkBindImageMemory( vk.device, img->image, img->memory, 0 );

	VkCommandBuffer cmd = VK_BeginOneShotCommands();
	VK_TransitionImageLayout( cmd, img->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );

	std::vector<VkBufferImageCopy> regions( levels.size() );
	for ( size_t i = 0; i < levels.size(); i++ )
	{
		regions[i] = {};
		regions[i].bufferOffset = levels[i].offset;
		regions[i].imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)i, 0, 1 };
		regions[i].imageExtent = { (uint32_t)levels[i].width, (uint32_t)levels[i].height, 1 };
	}
	vkCmdCopyBufferToImage( cmd, staging, img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32_t)regions.size(), regions.data() );

	VK_TransitionImageLayout( cmd, img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL );
	VK_EndOneShotCommands( cmd );

	vkDestroyBuffer( vk.device, staging, nullptr );
	vkFreeMemory( vk.device, stagingMemory, nullptr );

	VkImageViewCreateInfo viewInfo = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	viewInfo.image = img->image;
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	viewInfo.format = format;
	viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, (uint32_t)levels.size(), 0, 1 };
	if ( opaqueAlpha )
	{
		viewInfo.components.a = VK_COMPONENT_SWIZZLE_ONE;
	}
	vkCreateImageView( vk.device, &viewInfo, nullptr, &img->view );
	img->mipLevels = (uint32_t)levels.size();

	VkDescriptorSetAllocateInfo dsAlloc = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	dsAlloc.descriptorPool = vk.uiDescriptorPool;
	dsAlloc.descriptorSetCount = 1;
	dsAlloc.pSetLayouts = &vk.uiDescriptorSetLayout;
	vkAllocateDescriptorSets( vk.device, &dsAlloc, &img->descriptorSet );

	VkDescriptorImageInfo imgDescInfo = {};
	imgDescInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	imgDescInfo.imageView = img->view;
	imgDescInfo.sampler = levels.size() > 1 ? vk.uiSamplerMip : vk.uiSampler;

	VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	write.dstSet = img->descriptorSet;
	write.dstBinding = 0;
	write.descriptorCount = 1;
	write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	write.pImageInfo = &imgDescInfo;
	vkUpdateDescriptorSets( vk.device, 1, &write, 0, nullptr );

	img->width = width;
	img->height = height;
}

VkDescriptorSet VK_GetPlainDescriptorSet( image_t *img, bool nearest )
{
	VkDescriptorSet &set = img->plainDescriptorSets[nearest ? 1 : 0];
	if ( !set )
	{
		VkDescriptorSetAllocateInfo dsAlloc = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
		dsAlloc.descriptorPool = vk.uiDescriptorPool;
		dsAlloc.descriptorSetCount = 1;
		dsAlloc.pSetLayouts = &vk.uiDescriptorSetLayout;
		if ( vkAllocateDescriptorSets( vk.device, &dsAlloc, &set ) != VK_SUCCESS )
		{
			set = VK_NULL_HANDLE;
			return img->descriptorSet;
		}
		VkDescriptorImageInfo info = {};
		info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		info.imageView = img->view;
		info.sampler = vk.plainSamplers[nearest ? 1 : 0];
		VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
		write.dstSet = set;
		write.descriptorCount = 1;
		write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		write.pImageInfo = &info;
		vkUpdateDescriptorSets( vk.device, 1, &write, 0, nullptr );
	}
	return set;
}

image_t *VK_CreateSolidImage( const char *name, byte r, byte g, byte b, byte a )
{
	image_t *img = new image_t();
	img->name = name;
	byte pixel[4] = { r, g, b, a };
	VK_UploadImage( img, pixel, 1, 1 );
	return img;
}

// allowMipmap false: a 2D registration (RE_RegisterShaderNoMip) - no
// mipmaps, like rd-vanilla's. A `nomipmaps` shader's images never get
// them either. The first registration of a name decides, as in vanilla.
image_t *VK_FindImage( const char *name, bool allowMipmap, bool allowCompress )
{
	auto it = vk.imagesByName.find( name );
	if ( it != vk.imagesByName.end() )
	{
		return vk.images[it->second];
	}

	byte *pic = nullptr;
	int width = 0, height = 0;
	R_LoadImage( name, &pic, &width, &height );
	if ( !pic )
	{
		return nullptr;
	}

	const bool mipmap = allowMipmap && !VK_IsNoMipImage( name );
	// r_picmip, as rd-vanilla's Upload32: a mipmapped image (world, model
	// and effect textures - not 2D pics, a `nomipmaps` or `nopicmip`
	// shader's maps) is halved r_picmip times before upload, with the same
	// 2x2 average as its mipmaps.
	const byte *data = pic;
	std::vector<byte> scaled, next;
	if ( mipmap && r_picmip->integer > 0 && !VK_IsNoPicMipImage( name ) )
	{
		for ( int i = 0; i < r_picmip->integer && ( width > 1 || height > 1 ); i++ )
		{
			VK_MipMapLevel( data, width, height, next );
			scaled.swap( next );
			data = scaled.data();
			width = std::max( width >> 1, 1 );
			height = std::max( height >> 1, 1 );
		}
	}

	image_t *img = new image_t();
	img->name = name;
	img->blendMode = VK_GetShaderBlendMode( name );
	VK_UploadImage( img, data, width, height, mipmap, false, allowCompress && !VK_IsNoCompressImage( name ) );
	R_Free( pic );

	qhandle_t handle = (qhandle_t)vk.images.size();
	vk.images.push_back( img );
	vk.imagesByName[name] = handle;

	return img;
}

// ---- Cinematic scratch images and videoMap shaders -------------------------
// rd-vanilla's tr.scratchImage[NUM_SCRATCH_IMAGES]: one image per cinematic
// handle, rewritten with each new frame (RE_UploadCinematic /
// RE_DrawStretchRaw). Here every slot is a fixed 512x512 image that frames
// are resampled into, so its view and every descriptor set that references
// it stay valid whatever size a video is.
static const int VK_NUM_SCRATCH_IMAGES = 16;
static const int VK_SCRATCH_SIZE = 512;
static image_t *s_scratchImages[VK_NUM_SCRATCH_IMAGES];
static qhandle_t s_scratchHandles[VK_NUM_SCRATCH_IMAGES];
static VkBuffer s_scratchStaging = VK_NULL_HANDLE;
static VkDeviceMemory s_scratchStagingMemory = VK_NULL_HANDLE;
static byte *s_scratchStagingMapped = nullptr;

image_t *VK_GetScratchImage( int client )
{
	if ( client < 0 || client >= VK_NUM_SCRATCH_IMAGES )
	{
		return nullptr;
	}
	if ( !s_scratchImages[client] )
	{
		std::vector<byte> black( (size_t)VK_SCRATCH_SIZE * VK_SCRATCH_SIZE * 4, 0 );
		for ( size_t i = 3; i < black.size(); i += 4 )
		{
			black[i] = 255;
		}
		image_t *img = new image_t();
		img->name = va( "*scratch%d", client );
		img->blendMode = BLEND_OPAQUE;	// RE_StretchRaw draws without blending
		VK_UploadImage( img, black.data(), VK_SCRATCH_SIZE, VK_SCRATCH_SIZE );
		s_scratchHandles[client] = (qhandle_t)vk.images.size();
		vk.images.push_back( img );
		vk.imagesByName[img->name] = s_scratchHandles[client];
		s_scratchImages[client] = img;
	}
	return s_scratchImages[client];
}

qhandle_t VK_GetScratchHandle( int client )
{
	return VK_GetScratchImage( client ) ? s_scratchHandles[client] : 0;
}

// Writes one cinematic frame (cols x rows RGBA, rd-vanilla's format) into a
// scratch slot, resampled (nearest) to the slot's fixed size. Uses a
// one-shot submit like VK_UploadImage, which waits for the queue - so a frame
// still in flight is done with the old contents first.
void VK_UpdateScratchImage( int client, int cols, int rows, const byte *data )
{
	image_t *img = VK_GetScratchImage( client );
	if ( !img || !data || cols <= 0 || rows <= 0 )
	{
		return;
	}
	const VkDeviceSize size = (VkDeviceSize)VK_SCRATCH_SIZE * VK_SCRATCH_SIZE * 4;
	if ( !s_scratchStaging )
	{
		VK_CreateBuffer( size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			&s_scratchStaging, &s_scratchStagingMemory );
		vkMapMemory( vk.device, s_scratchStagingMemory, 0, size, 0, (void **)&s_scratchStagingMapped );
	}
	for ( int y = 0; y < VK_SCRATCH_SIZE; y++ )
	{
		const byte *srcRow = data + (size_t)( y * rows / VK_SCRATCH_SIZE ) * cols * 4;
		uint32_t *dst = (uint32_t *)( s_scratchStagingMapped + (size_t)y * VK_SCRATCH_SIZE * 4 );
		for ( int x = 0; x < VK_SCRATCH_SIZE; x++ )
		{
			uint32_t px;
			memcpy( &px, srcRow + (size_t)( x * cols / VK_SCRATCH_SIZE ) * 4, 4 );
			dst[x] = px | 0xff000000u;	// GL_RGB8 in vanilla: no alpha
		}
	}
	VkCommandBuffer cmd = VK_BeginOneShotCommands();
	VK_TransitionImageLayout( cmd, img->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );
	VkBufferImageCopy region = {};
	region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	region.imageExtent = { (uint32_t)VK_SCRATCH_SIZE, (uint32_t)VK_SCRATCH_SIZE, 1 };
	vkCmdCopyBufferToImage( cmd, s_scratchStaging, img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region );
	VK_TransitionImageLayout( cmd, img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL );
	VK_EndOneShotCommands( cmd );
}

// Starts (or finds) the looping, silent cinematic for a `videoMap` stage,
// like rd-vanilla's ParseStage: CIN_PlayCinematic( name, 0, 0, 256, 256,
// CIN_loop | CIN_silent | CIN_shader ). Returns the handle (its scratch
// image slot) or -1.
int VK_StartShaderVideo( const char *videoName )
{
	if ( !videoName || !videoName[0] )
	{
		return -1;
	}
	const int handle = ri.CIN_PlayCinematic( videoName, 0, 0, 256, 256, ( CIN_loop | CIN_silent | CIN_shader ), nullptr );
	if ( handle < 0 || handle >= VK_NUM_SCRATCH_IMAGES )
	{
		return -1;
	}
	VK_GetScratchImage( handle );
	return handle;
}

// Advances a shader video and uploads its current frame, at most once per
// rendered frame however many surfaces show it - rd-vanilla does this when
// it binds the stage (R_BindAnimatedImage: CIN_RunCinematic +
// CIN_UploadCinematic, which calls back into RE_UploadCinematic).
void VK_RunShaderVideo( int handle )
{
	static uint32_t s_lastRunFrame[VK_NUM_SCRATCH_IMAGES];
	if ( handle < 0 || handle >= VK_NUM_SCRATCH_IMAGES || s_lastRunFrame[handle] == vk.frameSequence )
	{
		return;
	}
	s_lastRunFrame[handle] = vk.frameSequence;
	ri.CIN_RunCinematic( handle );
	ri.CIN_UploadCinematic( handle );
}

// 2D shaders whose image is a video (`gfx/menus/videologo`'s
// `videoMap video/ja01` on the main menu): their handle -> cinematic handle.
static std::unordered_map<qhandle_t, int> s_videoShaderHandles;

void VK_RunVideoForShaderHandle( qhandle_t hShader )
{
	auto it = s_videoShaderHandles.find( hShader );
	if ( it != s_videoShaderHandles.end() )
	{
		VK_RunShaderVideo( it->second );
	}
}

// Handles of single-stage script shaders registered as their stage's map
// (RE_RegisterShaderNoMip), by shader name. Kept apart from
// vk.imagesByName, which maps names to image files: the shader
// gfx/effects/sabers/yellow_glow draws yellow_glow2.jpg, while a stage
// elsewhere that maps the file yellow_glow.tga must still get that file.
static std::unordered_map<std::string, qhandle_t> s_stageMapShaderHandles;

// The image a single-stage script shader draws, when it isn't a file of the
// shader's own name: what rd-vanilla draws for such a shader whatever files
// happen to share its name. Null for anything else (several stages, video,
// generated images, environment mapping, or a stage that maps the shader's
// own name), which keeps the existing resolution.
static const char *VK_SingleStageShaderMap( const char *name )
{
	const std::vector<vkShaderStage_t> *stages = VK_GetShaderStages( name );
	if ( !stages )
	{
		return nullptr;
	}
	const vkShaderStage_t *only = nullptr;
	for ( const vkShaderStage_t &st : *stages )
	{
		if ( st.unsupported )
		{
			continue;
		}
		if ( only )
		{
			return nullptr;
		}
		only = &st;
	}
	if ( !only || only->mapType != STAGEMAP_IMAGE || only->images.size() != 1 || only->tcGenEnvironment || only->tcGenLightmap )
	{
		return nullptr;
	}
	auto stripExt = []( const std::string &path ) {
		const size_t dot = path.find_last_of( '.' );
		const size_t slash = path.find_last_of( '/' );
		return ( dot != std::string::npos && ( slash == std::string::npos || dot > slash ) ) ? path.substr( 0, dot ) : path;
	};
	if ( !Q_stricmp( stripExt( only->images[0] ).c_str(), stripExt( name ).c_str() ) )
	{
		return nullptr;
	}
	return only->images[0].c_str();
}

image_t *VK_GetImageByHandle( qhandle_t hShader )
{
	return ( hShader > 0 && (size_t)hShader < vk.images.size() ) ? vk.images[hShader] : vk.whiteImage;
}

void VK_ShutdownImages( void )
{
	if ( s_scratchStagingMemory )
	{
		vkUnmapMemory( vk.device, s_scratchStagingMemory );
		vkDestroyBuffer( vk.device, s_scratchStaging, nullptr );
		vkFreeMemory( vk.device, s_scratchStagingMemory, nullptr );
	}
	s_scratchStaging = VK_NULL_HANDLE;
	s_scratchStagingMemory = VK_NULL_HANDLE;
	s_scratchStagingMapped = nullptr;
	for ( int i = 0; i < VK_NUM_SCRATCH_IMAGES; i++ )
	{
		s_scratchImages[i] = nullptr;	// owned by vk.images, freed below
		s_scratchHandles[i] = 0;
	}
	s_videoShaderHandles.clear();
	s_stageMapShaderHandles.clear();
	for ( image_t *img : vk.images )
	{
		if ( !img ) continue;
		if ( img->alias )
		{
			delete img;
			continue;
		}
		if ( img->view ) vkDestroyImageView( vk.device, img->view, nullptr );
		if ( img->image ) vkDestroyImage( vk.device, img->image, nullptr );
		if ( img->memory ) vkFreeMemory( vk.device, img->memory, nullptr );
		delete img;
	}
	vk.images.clear();
	vk.imagesByName.clear();
}

static qhandle_t VK_RegisterShaderImage( const char *name, bool allowMipmap )
{
	if ( !name || !name[0] )
	{
		return 0;
	}
	auto known = s_stageMapShaderHandles.find( name );
	if ( known != s_stageMapShaderHandles.end() )
	{
		return known->second;
	}
	if ( const char *stageMap = VK_SingleStageShaderMap( name ) )
	{
		if ( image_t *stageImage = VK_FindImage( stageMap, allowMipmap ) )
		{
			// Shares the stage image's GPU objects; blends like the shader.
			image_t *alias = new image_t( *stageImage );
			alias->name = name;
			alias->alias = true;
			alias->blendMode = VK_GetShaderBlendMode( name );
			const qhandle_t h = (qhandle_t)vk.images.size();
			vk.images.push_back( alias );
			s_stageMapShaderHandles[name] = h;
			return h;
		}
	}
	image_t *img = VK_FindImage( name, allowMipmap );
	if ( !img )
	{
		// A shader whose first drawable stage is a `videoMap` (the main
		// menu's gfx/menus/videologo): draw its cinematic's scratch image,
		// advanced each time it's drawn (VK_RunVideoForShaderHandle).
		if ( const std::vector<vkShaderStage_t> *stages = VK_GetShaderStages( name ) )
		{
			for ( const vkShaderStage_t &st : *stages )
			{
				if ( st.mapType == STAGEMAP_VIDEO )
				{
					const int video = VK_StartShaderVideo( st.images.empty() ? nullptr : st.images[0].c_str() );
					if ( video >= 0 )
					{
						const qhandle_t h = VK_GetScratchHandle( video );
						s_videoShaderHandles[h] = video;
						return h;
					}
					break;
				}
				if ( !st.unsupported )
				{
					break;
				}
			}
		}
		// A script-only shader (entity shells like gfx/misc/forceprotect,
		// which are models' customShader): its own handle, drawn
		// transparent in 2D as before, but carrying the shader's name so
		// model drawing can use its stages (tr_model.cpp).
		if ( VK_GetShaderStages( name ) && vk.transparentImage )
		{
			auto existing = vk.imagesByName.find( name );
			if ( existing != vk.imagesByName.end() )
			{
				return existing->second;
			}
			image_t *alias = new image_t( *vk.transparentImage );
			alias->name = name;
			alias->alias = true;
			const qhandle_t h = (qhandle_t)vk.images.size();
			vk.images.push_back( alias );
			vk.imagesByName[name] = h;
			return h;
		}
		// Not "0" (draws opaque white) - a failed lookup (e.g. a videoMap or
		// other .shader-script-only reference, see tr_local.h) should be
		// invisible, not paint a solid white rectangle over the menu.
		return vk.imagesByName[vk.transparentImage->name];
	}
	return vk.imagesByName[img->name];
}

// rd-vanilla registers 2D pics and fonts without mipmaps and everything
// else (effects, models, world) with them; the handles are the same kind.
qhandle_t RE_RegisterShaderNoMip( const char *name )
{
	return VK_RegisterShaderImage( name, false );
}

qhandle_t RE_RegisterShader( const char *name )
{
	return VK_RegisterShaderImage( name, true );
}
