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

#include <SDL.h>
#include <SDL_vulkan.h>

#include "tr_local.h"
#include <vector>
#include <cstring>
#include <cstdio>

refimport_t ri;
vkGlobals_t vk;

// Referenced (extern) by the reused rd-common/tr_font.cpp.
cvar_t *r_verbose = nullptr;
cvar_t *se_language = nullptr;
cvar_t *com_buildScript = nullptr;
cvar_t *r_lodbias = nullptr;
cvar_t *r_ghoul2AnimDebug = nullptr;
cvar_t *r_mapOverBrightBits = nullptr;
cvar_t *r_intensity = nullptr;
cvar_t *r_dynamiclight = nullptr;
cvar_t *r_picmip = nullptr;
cvar_t *r_DynamicGlow = nullptr;
cvar_t *r_lodCurveError = nullptr;
cvar_t *r_DynamicGlowPasses = nullptr;
cvar_t *r_DynamicGlowDelta = nullptr;
cvar_t *r_DynamicGlowIntensity = nullptr;
cvar_t *r_DynamicGlowSoft = nullptr;
cvar_t *r_DynamicGlowWidth = nullptr;
cvar_t *r_DynamicGlowHeight = nullptr;

// The samplers of the mipmapped textures, by rd-vanilla's r_textureMode and
// r_ext_texture_filter_anisotropic (GL_TextureMode, which leaves everything
// else linear too).
static cvar_t *r_textureMode, *r_ext_texture_filter_anisotropic;
static void VK_CreateTextureSamplers( void )
{
	static const struct { const char *name; VkFilter filter; VkSamplerMipmapMode mipmap; bool mipmaps; } modes[] = {
		{ "GL_NEAREST", VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST, false },
		{ "GL_LINEAR", VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, false },
		{ "GL_NEAREST_MIPMAP_NEAREST", VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST, true },
		{ "GL_LINEAR_MIPMAP_NEAREST", VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, true },
		{ "GL_NEAREST_MIPMAP_LINEAR", VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_LINEAR, true },
		{ "GL_LINEAR_MIPMAP_LINEAR", VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_LINEAR, true },
	};
	r_textureMode = ri.Cvar_Get( "r_textureMode", "GL_LINEAR_MIPMAP_LINEAR", CVAR_ARCHIVE );
	r_ext_texture_filter_anisotropic = ri.Cvar_Get( "r_ext_texture_filter_anisotropic", "16", CVAR_ARCHIVE_ND );
	r_textureMode->modified = r_ext_texture_filter_anisotropic->modified = qfalse;
	static int s_mode = 5;	// an unknown name keeps the last one, as in vanilla
	int mode = 0;
	while ( mode < 6 && Q_stricmp( modes[mode].name, r_textureMode->string ) )
	{
		mode++;
	}
	if ( mode < 6 )
	{
		s_mode = mode;
	}
	else
	{
		ri.Printf( PRINT_ALL, "bad filter name\n" );
		for ( const auto &m : modes )
		{
			ri.Printf( PRINT_ALL, "%s\n", m.name );
		}
	}

	VkSamplerCreateInfo info = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	info.magFilter = info.minFilter = modes[s_mode].filter;
	info.mipmapMode = modes[s_mode].mipmap;
	info.maxLod = modes[s_mode].mipmaps ? VK_LOD_CLAMP_NONE : 0.0f;
	const float anisotropy = std::min( r_ext_texture_filter_anisotropic->integer > 1 ? r_ext_texture_filter_anisotropic->value : 1.0f, vk.maxAnisotropy );
	info.anisotropyEnable = anisotropy > 1.0f ? VK_TRUE : VK_FALSE;
	info.maxAnisotropy = anisotropy > 1.0f ? anisotropy : 1.0f;
	info.addressModeU = info.addressModeV = info.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	VK_Check( vkCreateSampler( vk.device, &info, nullptr, &vk.worldSampler ), "vkCreateSampler (world)" );
	info.addressModeU = info.addressModeV = info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	VK_Check( vkCreateSampler( vk.device, &info, nullptr, &vk.worldSamplerClamp ), "vkCreateSampler (world clamp)" );
	VK_Check( vkCreateSampler( vk.device, &info, nullptr, &vk.uiSamplerMip ), "vkCreateSampler (ui mip)" );
}

// The cvars take effect at once, as in rd-vanilla (RE_BeginFrame): new
// samplers, and every descriptor set with one of the old ones written again.
// Between two frames.
void VK_UpdateTextureSamplers( void )
{
	if ( !r_textureMode->modified && !r_ext_texture_filter_anisotropic->modified )
	{
		return;
	}
	vkDeviceWaitIdle( vk.device );
	vkDestroySampler( vk.device, vk.worldSampler, nullptr );
	vkDestroySampler( vk.device, vk.worldSamplerClamp, nullptr );
	vkDestroySampler( vk.device, vk.uiSamplerMip, nullptr );
	VK_CreateTextureSamplers();
	for ( const image_t *img : vk.images )
	{
		if ( img && !img->alias && img->mipLevels > 1 )
		{
			VK_WriteImageDescriptorSet( img );
		}
	}
	VK_RewriteWorldDescriptorSets();
	VK_RewriteModelDescriptorSets();
}

extern void R_InitFonts( void );
extern void R_ShutdownFonts( void );
extern void R_ImageLoader_Init();

// Small common-function wrappers the reused rd-common/ files (and any future
// reused rd-vanilla code) call directly rather than through ri.* - copied
// from rd-vanilla/tr_subs.cpp, which is otherwise not reusable as a whole
// file for the same quote-include reason as G2_*.cpp (see CMakeLists.txt).
void QDECL Com_Printf( const char *msg, ... )
{
	va_list argptr;
	char text[1024];
	va_start( argptr, msg );
	Q_vsnprintf( text, sizeof( text ), msg, argptr );
	va_end( argptr );
	ri.Printf( PRINT_ALL, "%s", text );
}

void QDECL Com_Error( int level, const char *error, ... )
{
	va_list argptr;
	char text[1024];
	va_start( argptr, error );
	Q_vsnprintf( text, sizeof( text ), error, argptr );
	va_end( argptr );
	ri.Error( level, "%s", text );
}

void Com_DPrintf( const char *format, ... )
{
	va_list argptr;
	char text[1024];
	va_start( argptr, format );
	Q_vsnprintf( text, sizeof( text ), format, argptr );
	va_end( argptr );
	ri.Printf( PRINT_DEVELOPER, "%s", text );
}

void *R_Malloc( int iSize, memtag_t eTag, qboolean bZeroit ) { return ri.Malloc( iSize, eTag, bZeroit, 4 ); }
void R_Free( void *ptr ) { ri.Z_Free( ptr ); }
int R_MemSize( memtag_t eTag ) { return ri.Z_MemSize( eTag ); }
void R_MorphMallocTag( void *pvBuffer, memtag_t eDesiredTag ) { ri.Z_MorphMallocTag( pvBuffer, eDesiredTag ); }
void *R_Hunk_Alloc( int iSize, qboolean bZeroit ) { return ri.Malloc( iSize, TAG_HUNKALLOC, bZeroit, 4 ); }

// ============================================================================
// Small helpers
// ============================================================================

void VK_Check( VkResult r, const char *what )
{
	if ( r != VK_SUCCESS )
	{
		ri.Error( ERR_FATAL, "rd-vulkan: %s failed (VkResult %d)\n", what, (int)r );
	}
}

static uint32_t VK_FindMemoryType( uint32_t typeFilter, VkMemoryPropertyFlags properties )
{
	VkPhysicalDeviceMemoryProperties memProps;
	vkGetPhysicalDeviceMemoryProperties( vk.physicalDevice, &memProps );

	for ( uint32_t i = 0; i < memProps.memoryTypeCount; i++ )
	{
		if ( (typeFilter & (1u << i)) &&
			(memProps.memoryTypes[i].propertyFlags & properties) == properties )
		{
			return i;
		}
	}
	ri.Error( ERR_FATAL, "rd-vulkan: no suitable memory type\n" );
	return 0;
}

void VK_CreateBuffer( VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
	VkBuffer *buffer, VkDeviceMemory *memory )
{
	VkBufferCreateInfo bufferInfo = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	bufferInfo.size = size;
	bufferInfo.usage = usage;
	bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VK_Check( vkCreateBuffer( vk.device, &bufferInfo, nullptr, buffer ), "vkCreateBuffer" );

	VkMemoryRequirements memReq;
	vkGetBufferMemoryRequirements( vk.device, *buffer, &memReq );

	VkMemoryAllocateInfo allocInfo = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	allocInfo.allocationSize = memReq.size;
	allocInfo.memoryTypeIndex = VK_FindMemoryType( memReq.memoryTypeBits, properties );
	VK_Check( vkAllocateMemory( vk.device, &allocInfo, nullptr, memory ), "vkAllocateMemory (buffer)" );

	vkBindBufferMemory( vk.device, *buffer, *memory, 0 );
}

VkCommandBuffer VK_BeginOneShotCommands( void )
{
	VkCommandBufferAllocateInfo allocInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
	allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	allocInfo.commandPool = vk.frames[0].commandPool;
	allocInfo.commandBufferCount = 1;

	VkCommandBuffer cmd;
	vkAllocateCommandBuffers( vk.device, &allocInfo, &cmd );

	VkCommandBufferBeginInfo beginInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer( cmd, &beginInfo );
	return cmd;
}

void VK_EndOneShotCommands( VkCommandBuffer cmd )
{
	vkEndCommandBuffer( cmd );

	VkSubmitInfo submitInfo = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	submitInfo.commandBufferCount = 1;
	submitInfo.pCommandBuffers = &cmd;
	vkQueueSubmit( vk.graphicsQueue, 1, &submitInfo, VK_NULL_HANDLE );
	vkQueueWaitIdle( vk.graphicsQueue );

	vkFreeCommandBuffers( vk.device, vk.frames[0].commandPool, 1, &cmd );
}

VkShaderModule VK_CreateShaderModule( const uint32_t *code, size_t codeSize )
{
	VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
	ci.codeSize = codeSize;
	ci.pCode = code;
	VkShaderModule module;
	VK_Check( vkCreateShaderModule( vk.device, &ci, nullptr, &module ), "vkCreateShaderModule" );
	return module;
}

// ============================================================================
// Instance / device / swapchain bring-up
// ============================================================================

static VKAPI_ATTR VkBool32 VKAPI_CALL VK_DebugCallback(
	VkDebugUtilsMessageSeverityFlagBitsEXT severity,
	VkDebugUtilsMessageTypeFlagsEXT type,
	const VkDebugUtilsMessengerCallbackDataEXT *pCallbackData,
	void *userData )
{
	(void)type; (void)userData;
	if ( severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT )
	{
		ri.Printf( PRINT_WARNING, "rd-vulkan (validation): %s\n", pCallbackData->pMessage );
	}
	return VK_FALSE;
}

static void VK_CreateInstance( void )
{
	unsigned int extCount = 0;
	SDL_Vulkan_GetInstanceExtensions( vk.window, &extCount, nullptr );
	std::vector<const char *> extensions( extCount );
	SDL_Vulkan_GetInstanceExtensions( vk.window, &extCount, extensions.data() );

	// The Khronos validation layer, only when asked for (r_vkValidation 1)
	// and installed. It used to be enabled whenever it was installed, which
	// on a machine with the Vulkan SDK roughly halved the frame rate: over
	// half the CPU time went into the layer.
	static cvar_t *r_vkValidation = ri.Cvar_Get( "r_vkValidation", "0", CVAR_ARCHIVE_ND | CVAR_LATCH );
	bool wantValidation = false;
	if ( r_vkValidation->integer )
	{
		uint32_t layerCount = 0;
		vkEnumerateInstanceLayerProperties( &layerCount, nullptr );
		std::vector<VkLayerProperties> layers( layerCount );
		vkEnumerateInstanceLayerProperties( &layerCount, layers.data() );
		for ( const auto &l : layers )
		{
			if ( !strcmp( l.layerName, "VK_LAYER_KHRONOS_validation" ) )
			{
				wantValidation = true;
			}
		}
		if ( !wantValidation )
		{
			ri.Printf( PRINT_WARNING, "rd-vulkan: r_vkValidation is set, but VK_LAYER_KHRONOS_validation isn't installed\n" );
		}
	}

	if ( wantValidation )
	{
		extensions.push_back( VK_EXT_DEBUG_UTILS_EXTENSION_NAME );
	}

#ifdef __APPLE__
	extensions.push_back( VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME );
#endif

	VkApplicationInfo appInfo = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
	appInfo.pApplicationName = "OpenJK";
	appInfo.applicationVersion = VK_MAKE_VERSION( 1, 0, 0 );
	appInfo.pEngineName = "rd-vulkan";
	appInfo.apiVersion = VK_API_VERSION_1_1;

	VkInstanceCreateInfo ci = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
	ci.pApplicationInfo = &appInfo;
	ci.enabledExtensionCount = (uint32_t)extensions.size();
	ci.ppEnabledExtensionNames = extensions.data();

	const char *validationLayer = "VK_LAYER_KHRONOS_validation";
	if ( wantValidation )
	{
		ci.enabledLayerCount = 1;
		ci.ppEnabledLayerNames = &validationLayer;
	}

#ifdef __APPLE__
	ci.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
#endif

	VK_Check( vkCreateInstance( &ci, nullptr, &vk.instance ), "vkCreateInstance" );

	if ( wantValidation )
	{
		auto createDebugUtils = (PFN_vkCreateDebugUtilsMessengerEXT)
			vkGetInstanceProcAddr( vk.instance, "vkCreateDebugUtilsMessengerEXT" );
		if ( createDebugUtils )
		{
			VkDebugUtilsMessengerCreateInfoEXT dbgInfo = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
			dbgInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT
				| VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
			dbgInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT
				| VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT
				| VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
			dbgInfo.pfnUserCallback = VK_DebugCallback;
			createDebugUtils( vk.instance, &dbgInfo, nullptr, &vk.debugMessenger );
		}
	}
}

static void VK_PickPhysicalDevice( void )
{
	uint32_t count = 0;
	vkEnumeratePhysicalDevices( vk.instance, &count, nullptr );
	if ( count == 0 )
	{
		ri.Error( ERR_FATAL, "rd-vulkan: no Vulkan-capable devices found\n" );
	}
	std::vector<VkPhysicalDevice> devices( count );
	vkEnumeratePhysicalDevices( vk.instance, &count, devices.data() );

	// Prefer a discrete GPU, but happily fall back to whatever's available
	// (integrated, or a software rasterizer like lavapipe for headless testing).
	VkPhysicalDevice fallback = devices[0];
	for ( auto dev : devices )
	{
		VkPhysicalDeviceProperties props;
		vkGetPhysicalDeviceProperties( dev, &props );
		if ( props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU )
		{
			vk.physicalDevice = dev;
			vk.physicalDeviceProps = props;
			return;
		}
	}
	vk.physicalDevice = fallback;
	vkGetPhysicalDeviceProperties( fallback, &vk.physicalDeviceProps );
}

static uint32_t VK_FindGraphicsPresentQueueFamily( void )
{
	uint32_t count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties( vk.physicalDevice, &count, nullptr );
	std::vector<VkQueueFamilyProperties> families( count );
	vkGetPhysicalDeviceQueueFamilyProperties( vk.physicalDevice, &count, families.data() );

	for ( uint32_t i = 0; i < count; i++ )
	{
		if ( !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) )
			continue;
		VkBool32 presentSupport = VK_FALSE;
		vkGetPhysicalDeviceSurfaceSupportKHR( vk.physicalDevice, i, vk.surface, &presentSupport );
		if ( presentSupport )
			return i;
	}
	ri.Error( ERR_FATAL, "rd-vulkan: no queue family supports both graphics and present\n" );
	return 0;
}

static void VK_CreateLogicalDevice( void )
{
	vk.graphicsQueueFamily = VK_FindGraphicsPresentQueueFamily();

	float priority = 1.0f;
	VkDeviceQueueCreateInfo queueInfo = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
	queueInfo.queueFamilyIndex = vk.graphicsQueueFamily;
	queueInfo.queueCount = 1;
	queueInfo.pQueuePriorities = &priority;

	std::vector<const char *> deviceExtensions = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };

#ifdef __APPLE__
	// MoltenVK requires this to be enabled explicitly on the device as well.
	deviceExtensions.push_back( "VK_KHR_portability_subset" );
#endif

	VkPhysicalDeviceFeatures features = {};
	// Anisotropic filtering: VK_CreateTextureSamplers.
	VkPhysicalDeviceFeatures supported = {};
	vkGetPhysicalDeviceFeatures( vk.physicalDevice, &supported );
	vk.maxAnisotropy = 0.0f;
	if ( supported.samplerAnisotropy )
	{
		features.samplerAnisotropy = VK_TRUE;
		VkPhysicalDeviceProperties props;
		vkGetPhysicalDeviceProperties( vk.physicalDevice, &props );
		vk.maxAnisotropy = props.limits.maxSamplerAnisotropy;
	}
	// The menu shows its slider only with this.
	ri.Cvar_SetValue( "r_ext_texture_filter_anisotropic_avail", vk.maxAnisotropy );

	// Compressed textures, by rd-vanilla's cvar and default.
	const cvar_t *compress = ri.Cvar_Get( "r_ext_compress_textures", "1", CVAR_ARCHIVE_ND | CVAR_LATCH );
	vk.textureCompression = supported.textureCompressionBC && compress->integer;
	features.textureCompressionBC = vk.textureCompression ? VK_TRUE : VK_FALSE;

	features.fillModeNonSolid = supported.fillModeNonSolid;
	features.geometryShader = supported.geometryShader;
	vk.fillModeNonSolid = supported.fillModeNonSolid;
	vk.geometryShader = supported.geometryShader;

	VkDeviceCreateInfo ci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
	ci.queueCreateInfoCount = 1;
	ci.pQueueCreateInfos = &queueInfo;
	ci.pEnabledFeatures = &features;
	ci.enabledExtensionCount = (uint32_t)deviceExtensions.size();
	ci.ppEnabledExtensionNames = deviceExtensions.data();

	VK_Check( vkCreateDevice( vk.physicalDevice, &ci, nullptr, &vk.device ), "vkCreateDevice" );
	vkGetDeviceQueue( vk.device, vk.graphicsQueueFamily, 0, &vk.graphicsQueue );
}

// r_swapInterval, the engine's vsync cvar (sdl_window.cpp, default 0): 0
// presents without waiting for vertical blank, as rd-vanilla's
// SDL_GL_SetSwapInterval( 0 ) - IMMEDIATE, else MAILBOX (no tearing, no
// wait). Anything else, or neither mode supported, is FIFO, which every
// device has. Read when the swapchain is created (renderer start,
// vid_restart, window resize).
static VkPresentModeKHR VK_ChoosePresentMode( void )
{
	const cvar_t *swapInterval = ri.Cvar_Get( "r_swapInterval", "0", CVAR_ARCHIVE_ND );
	if ( swapInterval->integer != 0 )
	{
		return VK_PRESENT_MODE_FIFO_KHR;
	}
	uint32_t count = 0;
	vkGetPhysicalDeviceSurfacePresentModesKHR( vk.physicalDevice, vk.surface, &count, nullptr );
	std::vector<VkPresentModeKHR> modes( count );
	vkGetPhysicalDeviceSurfacePresentModesKHR( vk.physicalDevice, vk.surface, &count, modes.data() );
	for ( VkPresentModeKHR want : { VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR } )
	{
		for ( VkPresentModeKHR mode : modes )
		{
			if ( mode == want )
			{
				return mode;
			}
		}
	}
	return VK_PRESENT_MODE_FIFO_KHR;
}

static void VK_CreateSwapchain( void )
{
	VkSurfaceCapabilitiesKHR caps;
	vkGetPhysicalDeviceSurfaceCapabilitiesKHR( vk.physicalDevice, vk.surface, &caps );

	uint32_t formatCount = 0;
	vkGetPhysicalDeviceSurfaceFormatsKHR( vk.physicalDevice, vk.surface, &formatCount, nullptr );
	std::vector<VkSurfaceFormatKHR> formats( formatCount );
	vkGetPhysicalDeviceSurfaceFormatsKHR( vk.physicalDevice, vk.surface, &formatCount, formats.data() );

	VkSurfaceFormatKHR chosen = formats[0];
	for ( const auto &f : formats )
	{
		if ( f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR )
		{
			chosen = f;
			break;
		}
	}
	vk.swapchainFormat = chosen.format;

	vk.swapchainExtent = caps.currentExtent;
	if ( vk.swapchainExtent.width == UINT32_MAX )
	{
		int w, h;
		SDL_Vulkan_GetDrawableSize( vk.window, &w, &h );
		vk.swapchainExtent.width = (uint32_t)w;
		vk.swapchainExtent.height = (uint32_t)h;
	}

	uint32_t imageCount = caps.minImageCount + 1;
	if ( caps.maxImageCount > 0 && imageCount > caps.maxImageCount )
		imageCount = caps.maxImageCount;

	VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
	ci.surface = vk.surface;
	ci.minImageCount = imageCount;
	ci.imageFormat = chosen.format;
	ci.imageColorSpace = chosen.colorSpace;
	ci.imageExtent = vk.swapchainExtent;
	ci.imageArrayLayers = 1;
	ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	vk.swapchainCopyDst = ( caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT ) != 0;
	if ( vk.swapchainCopyDst )
	{
		ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	}
	ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ci.preTransform = caps.currentTransform;
	ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	ci.presentMode = VK_ChoosePresentMode();
	ci.clipped = VK_TRUE;

	VK_Check( vkCreateSwapchainKHR( vk.device, &ci, nullptr, &vk.swapchain ), "vkCreateSwapchainKHR" );

	uint32_t count = 0;
	vkGetSwapchainImagesKHR( vk.device, vk.swapchain, &count, nullptr );
	vk.swapchainImages.resize( count );
	vkGetSwapchainImagesKHR( vk.device, vk.swapchain, &count, vk.swapchainImages.data() );

	vk.swapchainImageViews.resize( count );
	for ( uint32_t i = 0; i < count; i++ )
	{
		VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
		vci.image = vk.swapchainImages[i];
		vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vci.format = vk.swapchainFormat;
		vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		VK_Check( vkCreateImageView( vk.device, &vci, nullptr, &vk.swapchainImageViews[i] ), "vkCreateImageView (swapchain)" );
	}

	VkSemaphoreCreateInfo semInfo = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
	vk.swapchainRenderFinished.resize( count );
	for ( uint32_t i = 0; i < count; i++ )
	{
		VK_Check( vkCreateSemaphore( vk.device, &semInfo, nullptr, &vk.swapchainRenderFinished[i] ), "vkCreateSemaphore (render finished)" );
	}
}

static VkFormat VK_FindDepthFormat( void )
{
	// With a stencil part first: stencil shadows (cg_shadows 2) need it.
	// D32_SFLOAT_S8_UINT keeps the depth precision; D24S8 is what some
	// devices offer instead; a device with neither draws no stencil shadows.
	VkFormat candidates[] = { VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT };
	for ( VkFormat format : candidates )
	{
		VkFormatProperties props;
		vkGetPhysicalDeviceFormatProperties( vk.physicalDevice, format, &props );
		if ( props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT )
		{
			return format;
		}
	}
	ri.Error( ERR_FATAL, "rd-vulkan: no supported depth format\n" );
	return VK_FORMAT_UNDEFINED;
}

// One persistent depth image sized to the swapchain, reused every frame -
// see the comment on vkGlobals_t::depthImage in tr_local.h for why that's
// safe with this renderer's current (fully-serialized) frame pacing.
static void VK_CreateDepthResources( void )
{
	vk.depthFormat = VK_FindDepthFormat();

	VkImageCreateInfo imgInfo = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	imgInfo.imageType = VK_IMAGE_TYPE_2D;
	imgInfo.extent = { vk.swapchainExtent.width, vk.swapchainExtent.height, 1 };
	imgInfo.mipLevels = 1;
	imgInfo.arrayLayers = 1;
	imgInfo.format = vk.depthFormat;
	imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	imgInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VK_Check( vkCreateImage( vk.device, &imgInfo, nullptr, &vk.depthImage ), "vkCreateImage (depth)" );

	VkMemoryRequirements memReq;
	vkGetImageMemoryRequirements( vk.device, vk.depthImage, &memReq );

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
	VK_Check( vkAllocateMemory( vk.device, &allocInfo, nullptr, &vk.depthImageMemory ), "vkAllocateMemory (depth)" );
	vkBindImageMemory( vk.device, vk.depthImage, vk.depthImageMemory, 0 );

	VkImageViewCreateInfo viewInfo = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	viewInfo.image = vk.depthImage;
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	viewInfo.format = vk.depthFormat;
	vk.depthHasStencil = vk.depthFormat != VK_FORMAT_D32_SFLOAT;
	// An attachment view of a depth/stencil format covers both aspects.
	viewInfo.subresourceRange = { (VkImageAspectFlags)( VK_IMAGE_ASPECT_DEPTH_BIT | ( vk.depthHasStencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0 ) ), 0, 1, 0, 1 };
	VK_Check( vkCreateImageView( vk.device, &viewInfo, nullptr, &vk.depthImageView ), "vkCreateImageView (depth)" );
}

static void VK_CreateRenderPass( void )
{
	VkAttachmentDescription colorAttachment = {};
	colorAttachment.format = vk.swapchainFormat;
	colorAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
	colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	colorAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	colorAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	colorAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	colorAttachment.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

	VkAttachmentDescription depthAttachment = {};
	depthAttachment.format = vk.depthFormat;
	depthAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
	depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	// Stored: a screen copy mid-scene (VK_CaptureScreenRegion) ends the pass
	// and resumes in vk.renderPassResume with the depth kept.
	depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	depthAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	depthAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
	depthAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	depthAttachment.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

	VkAttachmentReference colorRef = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
	VkAttachmentReference depthRef = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };

	VkSubpassDescription subpass = {};
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = 1;
	subpass.pColorAttachments = &colorRef;
	subpass.pDepthStencilAttachment = &depthRef;

	// Two dependencies: one governing entry into the subpass (a fresh
	// swapchain image may still be in use by a previous present), and -
	// critically - one governing exit, since RE_EndFrame's readback copy
	// (VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL read) and the present transition
	// both happen right after vkCmdEndRenderPass in the same command buffer;
	// without an explicit EXTERNAL dependency here, nothing guarantees the
	// color attachment writes are visible to that read (Vulkan does not
	// order-of-submission-implies-visibility the way command order suggests).
	// Both dependencies also cover the depth attachment's read/write stages
	// so the depth image's load-clear-at-entry and write-during-subpass are
	// correctly synchronized the same way the color attachment is.
	VkSubpassDependency dependencies[2] = {};
	dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
	dependencies[0].dstSubpass = 0;
	dependencies[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
	dependencies[0].srcAccessMask = 0;
	dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
	dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

	dependencies[1].srcSubpass = 0;
	dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
	dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	dependencies[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
	dependencies[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

	VkAttachmentDescription attachments[] = { colorAttachment, depthAttachment };

	VkRenderPassCreateInfo ci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
	ci.attachmentCount = 2;
	ci.pAttachments = attachments;
	ci.subpassCount = 1;
	ci.pSubpasses = &subpass;
	ci.dependencyCount = 2;
	ci.pDependencies = dependencies;

	VK_Check( vkCreateRenderPass( vk.device, &ci, nullptr, &vk.renderPass ), "vkCreateRenderPass" );

	// The same pass resumed after a screen copy (VK_CaptureScreenRegion,
	// tr_cmds.cpp): color and depth loaded, not cleared; the color image
	// is put back into attachment layout after the copy. Compatible with vk.renderPass, so
	// the same framebuffers and pipelines serve both.
	// Only load ops and layouts may differ for the two to be compatible
	// (subpass dependencies must match), so the copy's synchronisation and
	// the colour image's way back to an attachment are an explicit barrier
	// in VK_CaptureScreenRegion.
	attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	attachments[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	attachments[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	VK_Check( vkCreateRenderPass( vk.device, &ci, nullptr, &vk.renderPassResume ), "vkCreateRenderPass (resume)" );
}

static void VK_CreateFramebuffers( void )
{
	vk.swapchainFramebuffers.resize( vk.swapchainImageViews.size() );
	for ( size_t i = 0; i < vk.swapchainImageViews.size(); i++ )
	{
		VkImageView attachments[] = { vk.swapchainImageViews[i], vk.depthImageView };
		VkFramebufferCreateInfo ci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
		ci.renderPass = vk.renderPass;
		ci.attachmentCount = 2;
		ci.pAttachments = attachments;
		ci.width = vk.swapchainExtent.width;
		ci.height = vk.swapchainExtent.height;
		ci.layers = 1;
		VK_Check( vkCreateFramebuffer( vk.device, &ci, nullptr, &vk.swapchainFramebuffers[i] ), "vkCreateFramebuffer" );
	}
}

// Tears down every swapchain-*sized* resource (not the render pass, which
// only depends on format - stable across a resize, not extent - and not
// the device/instance/surface/pipelines, none of which need to change
// either: every pipeline already uses VK_DYNAMIC_STATE_VIEWPORT/SCISSOR,
// set fresh per frame from vk.swapchainExtent, precisely so a resize never
// needs to rebuild any of them). See VK_RecreateSwapchain's own comment
// for why this exists as a separate step from VK_Shutdown's full teardown.
static void VK_DestroySwapchainResources( void )
{
	for ( auto fb : vk.swapchainFramebuffers ) vkDestroyFramebuffer( vk.device, fb, nullptr );
	vk.swapchainFramebuffers.clear();
	if ( vk.depthImageView ) { vkDestroyImageView( vk.device, vk.depthImageView, nullptr ); vk.depthImageView = VK_NULL_HANDLE; }
	if ( vk.depthImage ) { vkDestroyImage( vk.device, vk.depthImage, nullptr ); vk.depthImage = VK_NULL_HANDLE; }
	if ( vk.depthImageMemory ) { vkFreeMemory( vk.device, vk.depthImageMemory, nullptr ); vk.depthImageMemory = VK_NULL_HANDLE; }
	for ( auto view : vk.swapchainImageViews ) vkDestroyImageView( vk.device, view, nullptr );
	vk.swapchainImageViews.clear();
	for ( auto sem : vk.swapchainRenderFinished ) vkDestroySemaphore( vk.device, sem, nullptr );
	vk.swapchainRenderFinished.clear();
	if ( vk.swapchain ) { vkDestroySwapchainKHR( vk.device, vk.swapchain, nullptr ); vk.swapchain = VK_NULL_HANDLE; }
}

// Real swapchain recreation - a genuine gap this renderer had since its
// first pass (see RE_BeginFrame's own comment, tr_cmds.cpp, for the exact
// symptom this fixes): before this, any real window resize made
// vkAcquireNextImageKHR return VK_ERROR_OUT_OF_DATE_KHR every single frame
// from then on (the swapchain was still sized for the *old* window), and
// RE_BeginFrame's response was just to log a warning and skip the frame -
// forever, since nothing ever rebuilt the swapchain, permanently freezing
// rendering until a full engine restart. Called two ways: proactively from
// RE_BeginFrame when the window's actual drawable size no longer matches
// vk.swapchainExtent (the common real-world case, catches a resize before
// even trying to acquire), and reactively if vkAcquireNextImageKHR itself
// still returns VK_ERROR_OUT_OF_DATE_KHR despite that check (a surface
// capability change not reflected in drawable size alone, or a race
// between the check and the acquire call).
//
// Deliberately NOT a port of rd-vanilla's own resize handling - that
// renderer's GL context has no equivalent "swapchain" concept at all (GL
// just renders into whatever size the window currently is, no explicit
// recreation step exists to port) - this is a from-scratch implementation
// of what Vulkan's own swapchain model requires, same "reuse strategy"
// this renderer applies throughout (see README.md).
// The size the swapchain has to have: the surface's current extent, which
// is what vkCreateSwapchainKHR must be given wherever it's defined (X11,
// Windows); only where the surface leaves it to the application (Wayland:
// 0xFFFFFFFF) the window's drawable size. These two can disagree in
// fullscreen - SDL reports the requested display mode while the surface
// keeps another size when the display doesn't switch modes - and comparing
// the swapchain against the drawable size then asked for a new swapchain on
// every frame, forever.
bool VK_SwapchainTargetExtent( VkExtent2D &out )
{
	VkSurfaceCapabilitiesKHR caps;
	if ( vkGetPhysicalDeviceSurfaceCapabilitiesKHR( vk.physicalDevice, vk.surface, &caps ) != VK_SUCCESS )
	{
		return false;
	}
	if ( caps.currentExtent.width != UINT32_MAX )
	{
		out = caps.currentExtent;
	}
	else
	{
		int w = 0, h = 0;
		SDL_Vulkan_GetDrawableSize( vk.window, &w, &h );
		out.width = (uint32_t)std::max( w, 0 );
		out.height = (uint32_t)std::max( h, 0 );
	}
	return out.width > 0 && out.height > 0;
}

void VK_RecreateSwapchain( void )
{
	VkExtent2D target;
	if ( !VK_SwapchainTargetExtent( target ) )
	{
		// Minimized (or otherwise zero-area) - nothing to recreate yet;
		// the caller's own per-frame size check will retry once the
		// window has a real size again.
		return;
	}

	vkDeviceWaitIdle( vk.device );

	VK_DestroySwapchainResources();
	// Forces a fresh readback image at the new size on the very next
	// screenshot/GetScreenShot - it's a lazily-created singleton sized to
	// whatever vk.swapchainExtent was at its own creation time (see
	// VK_CreateReadbackImage, tr_cmds.cpp) and, unlike everything else
	// here, was never being invalidated on a size change at all before
	// this fix - a real second bug alongside the frozen-swapchain one,
	// just silent instead of loud: a stale-sized readback image would
	// still successfully copy (Vulkan doesn't require matching src/dst
	// extents for vkCmdCopyImage's *region*, only that the region fits
	// both), quietly producing a screenshot cropped/misaligned to the old
	// window size instead of an error.
	VK_DestroyReadbackImage();

	VK_CreateSwapchain();
	VK_CreateDepthResources();
	VK_CreateFramebuffers();

	vk.glConfig.vidWidth = vk.swapchainExtent.width;
	vk.glConfig.vidHeight = vk.swapchainExtent.height;
}

static void VK_CreateCommandPoolsAndSync( void )
{
	VkCommandPoolCreateInfo poolInfo = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
	poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	poolInfo.queueFamilyIndex = vk.graphicsQueueFamily;

	VkSemaphoreCreateInfo semInfo = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
	VkFenceCreateInfo fenceInfo = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

	for ( int i = 0; i < VK_FRAMES_IN_FLIGHT; i++ )
	{
		VK_Check( vkCreateCommandPool( vk.device, &poolInfo, nullptr, &vk.frames[i].commandPool ), "vkCreateCommandPool" );

		VkCommandBufferAllocateInfo allocInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
		allocInfo.commandPool = vk.frames[i].commandPool;
		allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		allocInfo.commandBufferCount = 1;
		VK_Check( vkAllocateCommandBuffers( vk.device, &allocInfo, &vk.frames[i].commandBuffer ), "vkAllocateCommandBuffers" );
		VK_Check( vkAllocateCommandBuffers( vk.device, &allocInfo, &vk.frames[i].sceneryCommandBuffer ), "vkAllocateCommandBuffers" );
		VK_Check( vkAllocateCommandBuffers( vk.device, &allocInfo, &vk.frames[i].restCommandBuffer ), "vkAllocateCommandBuffers" );

		VK_Check( vkCreateSemaphore( vk.device, &semInfo, nullptr, &vk.frames[i].imageAvailable ), "vkCreateSemaphore" );
		VK_Check( vkCreateFence( vk.device, &fenceInfo, nullptr, &vk.frames[i].inFlight ), "vkCreateFence" );
	}
}


static void VK_CreateStreamBuffers( vkGlobals_t::vkStreamBuffer *streams, VkDeviceSize size )
{
	for ( int i = 0; i < VK_FRAMES_IN_FLIGHT; i++ )
	{
		VK_CreateBuffer( size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			&streams[i].buffer, &streams[i].memory );
		vkMapMemory( vk.device, streams[i].memory, 0, VK_WHOLE_SIZE, 0, &streams[i].mapped );
	}
}

static void VK_DestroyStreamBuffers( vkGlobals_t::vkStreamBuffer *streams )
{
	for ( int i = 0; i < VK_FRAMES_IN_FLIGHT; i++ )
	{
		if ( streams[i].memory ) vkUnmapMemory( vk.device, streams[i].memory );
		if ( streams[i].buffer ) vkDestroyBuffer( vk.device, streams[i].buffer, nullptr );
		if ( streams[i].memory ) vkFreeMemory( vk.device, streams[i].memory, nullptr );
		streams[i] = vkGlobals_t::vkStreamBuffer();
	}
}

void VK_SelectFrameStreamBuffers( int frame )
{
	vk.uiVertexBuffer = vk.uiStream[frame].buffer;
	vk.uiVertexBufferMapped = vk.uiStream[frame].mapped;
	vk.polyVertexBuffer = vk.polyStream[frame].buffer;
	vk.polyVertexBufferMapped = vk.polyStream[frame].mapped;
	vk.weatherVertexBuffer = vk.weatherStream[frame].buffer;
	vk.weatherVertexBufferMapped = vk.weatherStream[frame].mapped;
	vk.spriteVertexBuffer = vk.spriteStream[frame].buffer;
	vk.spriteVertexBufferMapped = vk.spriteStream[frame].mapped;
	vk.flareVertexBuffer = vk.flareStream[frame].buffer;
	vk.flareVertexBufferMapped = vk.flareStream[frame].mapped;
}

// Embedded SPIR-V (generated at build time from shaders/ui.vert, shaders/ui.frag)
#include "ui_vert_spv.h"
#include "ui_frag_spv.h"

struct UiVertex
{
	float pos[2];
	float uv[2];
};

static VkShaderModule s_uiVertModule = VK_NULL_HANDLE, s_uiFragModule = VK_NULL_HANDLE;
static std::map<std::pair<VkBlendFactor, VkBlendFactor>, VkPipeline> s_uiStagePipelines;

// A 2D pipeline for one shader stage's blend factors, created on first use
// and cached - script shaders drawn in 2D (the menu cursor) have stages
// with any blendFunc, not just the three fixed UI pipelines' modes.
VkPipeline VK_GetUiStagePipeline( bool blend, VkBlendFactor src, VkBlendFactor dst )
{
	if ( !blend )
	{
		return vk.uiPipelineOpaque;
	}
	const auto key = std::make_pair( src, dst );
	auto it = s_uiStagePipelines.find( key );
	if ( it != s_uiStagePipelines.end() )
	{
		return it->second;
	}

	VkPipelineShaderStageCreateInfo stages[2] = {};
	stages[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = s_uiVertModule;
	stages[0].pName = "main";
	stages[1] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = s_uiFragModule;
	stages[1].pName = "main";

	VkVertexInputBindingDescription binding = { 0, sizeof( float ) * 4, VK_VERTEX_INPUT_RATE_VERTEX };
	VkVertexInputAttributeDescription attrs[2] = {
		{ 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 },
		{ 1, 0, VK_FORMAT_R32G32_SFLOAT, sizeof( float ) * 2 },
	};
	VkPipelineVertexInputStateCreateInfo vertexInput = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	vertexInput.vertexBindingDescriptionCount = 1;
	vertexInput.pVertexBindingDescriptions = &binding;
	vertexInput.vertexAttributeDescriptionCount = 2;
	vertexInput.pVertexAttributeDescriptions = attrs;

	VkPipelineInputAssemblyStateCreateInfo inputAssembly = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	VkPipelineViewportStateCreateInfo viewportState = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	viewportState.viewportCount = 1;
	viewportState.scissorCount = 1;
	VkPipelineRasterizationStateCreateInfo raster = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	raster.polygonMode = VK_POLYGON_MODE_FILL;
	raster.cullMode = VK_CULL_MODE_NONE;
	raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	raster.lineWidth = 1.0f;
	VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	VkPipelineColorBlendAttachmentState blendAttachment = {};
	blendAttachment.blendEnable = VK_TRUE;
	blendAttachment.srcColorBlendFactor = src;
	blendAttachment.dstColorBlendFactor = dst;
	blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
	blendAttachment.srcAlphaBlendFactor = src;
	blendAttachment.dstAlphaBlendFactor = dst;
	blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
	blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
		| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	VkPipelineColorBlendStateCreateInfo colorBlend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	colorBlend.attachmentCount = 1;
	colorBlend.pAttachments = &blendAttachment;

	VkDynamicState dynStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynState = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	dynState.dynamicStateCount = 2;
	dynState.pDynamicStates = dynStates;

	VkGraphicsPipelineCreateInfo info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	info.stageCount = 2;
	info.pStages = stages;
	info.pVertexInputState = &vertexInput;
	info.pInputAssemblyState = &inputAssembly;
	info.pViewportState = &viewportState;
	info.pRasterizationState = &raster;
	info.pMultisampleState = &multisample;
	info.pColorBlendState = &colorBlend;
	info.pDynamicState = &dynState;
	// 2D: no depth test or write, stated explicitly (the render pass has a
	// depth attachment, so a null depth state is invalid).
	VkPipelineDepthStencilStateCreateInfo noDepth = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	info.pDepthStencilState = &noDepth;
	info.layout = vk.uiPipelineLayout;
	info.renderPass = vk.renderPass;
	info.subpass = 0;

	VkPipeline pipeline = VK_NULL_HANDLE;
	VK_Check( vkCreateGraphicsPipelines( vk.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline ), "vkCreateGraphicsPipelines" );
	s_uiStagePipelines[key] = pipeline;
	return pipeline;
}

static void VK_CreateUiPipeline( void )
{
	VkDescriptorSetLayoutBinding samplerBinding = {};
	samplerBinding.binding = 0;
	samplerBinding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	samplerBinding.descriptorCount = 1;
	samplerBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

	VkDescriptorSetLayoutCreateInfo dslInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	dslInfo.bindingCount = 1;
	dslInfo.pBindings = &samplerBinding;
	VK_Check( vkCreateDescriptorSetLayout( vk.device, &dslInfo, nullptr, &vk.uiDescriptorSetLayout ), "vkCreateDescriptorSetLayout" );

	VkDescriptorPoolSize poolSize = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, MAX_VK_IMAGES };
	VkDescriptorPoolCreateInfo dpInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
	dpInfo.poolSizeCount = 1;
	dpInfo.pPoolSizes = &poolSize;
	dpInfo.maxSets = MAX_VK_IMAGES;
	dpInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;	// VK_DestroyImage
	VK_Check( vkCreateDescriptorPool( vk.device, &dpInfo, nullptr, &vk.uiDescriptorPool ), "vkCreateDescriptorPool" );

	VkPushConstantRange pushRange = {};
	pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	pushRange.offset = 0;
	pushRange.size = sizeof( vkPushConstants_t );

	VkPipelineLayoutCreateInfo plInfo = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	plInfo.setLayoutCount = 1;
	plInfo.pSetLayouts = &vk.uiDescriptorSetLayout;
	plInfo.pushConstantRangeCount = 1;
	plInfo.pPushConstantRanges = &pushRange;
	VK_Check( vkCreatePipelineLayout( vk.device, &plInfo, nullptr, &vk.uiPipelineLayout ), "vkCreatePipelineLayout" );

	VkShaderModule vertModule = VK_CreateShaderModule( ui_vert_spv, sizeof( ui_vert_spv ) );
	VkShaderModule fragModule = VK_CreateShaderModule( ui_frag_spv, sizeof( ui_frag_spv ) );

	VkPipelineShaderStageCreateInfo stages[2] = {};
	stages[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = vertModule;
	stages[0].pName = "main";
	stages[1] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = fragModule;
	stages[1].pName = "main";

	VkVertexInputBindingDescription binding = { 0, sizeof( UiVertex ), VK_VERTEX_INPUT_RATE_VERTEX };
	VkVertexInputAttributeDescription attrs[2] = {
		{ 0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof( UiVertex, pos ) },
		{ 1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof( UiVertex, uv ) },
	};

	VkPipelineVertexInputStateCreateInfo vertexInput = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	vertexInput.vertexBindingDescriptionCount = 1;
	vertexInput.pVertexBindingDescriptions = &binding;
	vertexInput.vertexAttributeDescriptionCount = 2;
	vertexInput.pVertexAttributeDescriptions = attrs;

	VkPipelineInputAssemblyStateCreateInfo inputAssembly = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

	VkPipelineViewportStateCreateInfo viewportState = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	viewportState.viewportCount = 1;
	viewportState.scissorCount = 1;

	VkPipelineRasterizationStateCreateInfo raster = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	raster.polygonMode = VK_POLYGON_MODE_FILL;
	raster.cullMode = VK_CULL_MODE_NONE;
	raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	raster.lineWidth = 1.0f;

	VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	// Three blend-mode variants (BLEND_ALPHA / BLEND_ADDITIVE / BLEND_OPAQUE
	// - see vkBlendMode_t in tr_local.h). Vulkan bakes blend factors into the
	// pipeline, unlike GL's dynamic glBlendFunc, so a distinct .shader
	// blendFunc means a distinct VkPipeline, selected per draw in
	// RE_StretchPic (tr_cmds.cpp) based on the image's parsed blend mode.
	VkPipelineColorBlendAttachmentState blendAttachment = {};
	blendAttachment.blendEnable = VK_TRUE;
	blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
	blendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
	blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	blendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
	blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
	blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
		| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

	VkPipelineColorBlendAttachmentState blendAttachmentAdditive = blendAttachment;
	blendAttachmentAdditive.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
	blendAttachmentAdditive.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
	blendAttachmentAdditive.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	blendAttachmentAdditive.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;

	VkPipelineColorBlendAttachmentState blendAttachmentOpaque = blendAttachment;
	blendAttachmentOpaque.blendEnable = VK_FALSE;

	VkPipelineColorBlendStateCreateInfo colorBlend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	colorBlend.attachmentCount = 1;
	colorBlend.pAttachments = &blendAttachment;

	VkPipelineColorBlendStateCreateInfo colorBlendAdditive = colorBlend;
	colorBlendAdditive.pAttachments = &blendAttachmentAdditive;

	VkPipelineColorBlendStateCreateInfo colorBlendOpaque = colorBlend;
	colorBlendOpaque.pAttachments = &blendAttachmentOpaque;

	VkDynamicState dynStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynState = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	dynState.dynamicStateCount = 2;
	dynState.pDynamicStates = dynStates;

	VkGraphicsPipelineCreateInfo pipeInfos[3] = {};
	pipeInfos[0] = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	pipeInfos[0].stageCount = 2;
	pipeInfos[0].pStages = stages;
	pipeInfos[0].pVertexInputState = &vertexInput;
	pipeInfos[0].pInputAssemblyState = &inputAssembly;
	pipeInfos[0].pViewportState = &viewportState;
	pipeInfos[0].pRasterizationState = &raster;
	pipeInfos[0].pMultisampleState = &multisample;
	pipeInfos[0].pColorBlendState = &colorBlend;
	pipeInfos[0].pDynamicState = &dynState;
	// 2D: no depth test or write (see VK_GetUiStagePipeline).
	VkPipelineDepthStencilStateCreateInfo noDepth = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	pipeInfos[0].pDepthStencilState = &noDepth;
	pipeInfos[0].layout = vk.uiPipelineLayout;
	pipeInfos[0].renderPass = vk.renderPass;
	pipeInfos[0].subpass = 0;

	pipeInfos[1] = pipeInfos[0];
	pipeInfos[1].pColorBlendState = &colorBlendAdditive;

	pipeInfos[2] = pipeInfos[0];
	pipeInfos[2].pColorBlendState = &colorBlendOpaque;

	VkPipeline pipelines[3] = {};
	VK_Check( vkCreateGraphicsPipelines( vk.device, VK_NULL_HANDLE, 3, pipeInfos, nullptr, pipelines ), "vkCreateGraphicsPipelines" );
	vk.uiPipeline = pipelines[0];
	vk.uiPipelineOpaque = pipelines[2];
	vk.uiPipelineAdditive = pipelines[1];

	// Kept for VK_GetUiStagePipeline; destroyed in the shutdown path.
	s_uiVertModule = vertModule;
	s_uiFragModule = fragModule;

	VkSamplerCreateInfo samplerInfo = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	samplerInfo.magFilter = VK_FILTER_LINEAR;
	samplerInfo.minFilter = VK_FILTER_LINEAR;
	samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
	VK_Check( vkCreateSampler( vk.device, &samplerInfo, nullptr, &vk.uiSampler ), "vkCreateSampler" );
	VK_CreateTextureSamplers();
	samplerInfo.maxLod = 0.0f;
	for ( int nearest = 0; nearest < 2; nearest++ )
	{
		samplerInfo.magFilter = samplerInfo.minFilter = nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
		VK_Check( vkCreateSampler( vk.device, &samplerInfo, nullptr, &vk.plainSamplers[nearest] ), "vkCreateSampler (plain)" );
	}

	VK_CreateStreamBuffers( vk.uiStream, sizeof( UiVertex ) * UI_VERTEX_BUFFER_CAPACITY * 6 );
	VK_SelectFrameStreamBuffers( vk.currentFrame );
}

// Embedded SPIR-V for the 3D world pipeline (tr_world.cpp - static, opaque,
// unlit BSP geometry only, see README.md).
#include "world_vert_spv.h"
#include "dlight_vert_spv.h"
#include "dlight_frag_spv.h"
#include "world_styles_vert_spv.h"
#include "world_styles_frag_spv.h"
#include "world_frag_spv.h"

static void VK_CreateWorldPipeline( void )
{
	// World draws need two bound textures per surface (diffuse + lightmap -
	// see tr_world.cpp's VK_LoadLightmaps), unlike the UI path's one, so
	// this gets its own descriptor set layout/pool rather than reusing
	// vk.uiDescriptorSetLayout. One set is built per surface batch at map
	// load (VK_BuildWorldDescriptorSet in tr_world.cpp), not per texture.
	VkDescriptorSetLayoutBinding bindings[2] = {};
	bindings[0].binding = 0;
	bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	bindings[0].descriptorCount = 1;
	bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	bindings[1].binding = 1;
	bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	bindings[1].descriptorCount = 1;
	bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

	VkDescriptorSetLayoutCreateInfo dslInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	dslInfo.bindingCount = 2;
	dslInfo.pBindings = bindings;
	VK_Check( vkCreateDescriptorSetLayout( vk.device, &dslInfo, nullptr, &vk.worldDescriptorSetLayout ), "vkCreateDescriptorSetLayout (world)" );

	VkDescriptorSetLayoutBinding styleBindings[MAXLIGHTMAPS - 1];
	for ( int k = 0; k < MAXLIGHTMAPS - 1; k++ )
	{
		styleBindings[k] = bindings[0];
		styleBindings[k].binding = k;
	}
	dslInfo.bindingCount = MAXLIGHTMAPS - 1;
	dslInfo.pBindings = styleBindings;
	VK_Check( vkCreateDescriptorSetLayout( vk.device, &dslInfo, nullptr, &vk.styleDescriptorSetLayout ), "vkCreateDescriptorSetLayout (light styles)" );

	// maxSets is MAX_VK_WORLD_DESCRIPTOR_SETS, NOT MAX_VK_IMAGES - see that
	// constant's own comment (tr_local.h) for why reusing the UI pool's
	// "number of unique images" cap here silently broke large levels
	// (one set per surface *batch*, not per unique image - a real map can
	// have far more batches than distinct textures).
	VkDescriptorPoolSize poolSize = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, MAX_VK_WORLD_DESCRIPTOR_SETS * 2 };
	VkDescriptorPoolCreateInfo dpInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
	dpInfo.poolSizeCount = 1;
	dpInfo.pPoolSizes = &poolSize;
	dpInfo.maxSets = MAX_VK_WORLD_DESCRIPTOR_SETS;
	VK_Check( vkCreateDescriptorPool( vk.device, &dpInfo, nullptr, &vk.worldDescriptorPool ), "vkCreateDescriptorPool (world)" );

	// Ghoul2 models' own pool - see vkGlobals_t::ghoul2DescriptorPool's
	// comment for why it can't share vk.worldDescriptorPool. Same layout/
	// binding shape, so no separate VkDescriptorPoolSize/layout needed.
	dpInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;	// VK_FreeUnusedMedia
	VK_Check( vkCreateDescriptorPool( vk.device, &dpInfo, nullptr, &vk.ghoul2DescriptorPool ), "vkCreateDescriptorPool (ghoul2)" );

	VkSamplerCreateInfo worldSamplerInfo = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	worldSamplerInfo.magFilter = VK_FILTER_LINEAR;
	worldSamplerInfo.minFilter = VK_FILTER_LINEAR;
	worldSamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	worldSamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	worldSamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	worldSamplerInfo.maxLod = VK_LOD_CLAMP_NONE;
	VK_Check( vkCreateSampler( vk.device, &worldSamplerInfo, nullptr, &vk.worldSamplerNoMip ), "vkCreateSampler (world, no mip)" );
	// Mipmapped textures: VK_CreateTextureSamplers.

	// Real `clampmap` addressing (VK_GetShaderClampMap, tr_shader.cpp) - see
	// that map's own comment for the real, confirmed-visible bug this fixes
	// (academy1's dark_dust light-shaft/dust-cloud family tiling their
	// gradient texture 5-11 times instead of clamping it once). Same
	// filtering/LOD settings as vk.worldSampler, only the addressing mode
	// differs - VK_BuildWorldDescriptorSet (tr_world.cpp) picks between the
	// two per-surface based on that shader lookup.
	VkSamplerCreateInfo worldSamplerClampInfo = worldSamplerInfo;
	worldSamplerClampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	worldSamplerClampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	worldSamplerClampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	VK_Check( vkCreateSampler( vk.device, &worldSamplerClampInfo, nullptr, &vk.worldSamplerClampNoMip ), "vkCreateSampler (world clamp, no mip)" );

	VkPushConstantRange pushRange = {};
	// Fragment stage needs camPos/fogColor too (world.frag does the actual
	// fog mix), not just mvp - vertex and fragment share this one range
	// rather than needing two, since both stages' SPIR-V just read the
	// fields they care about out of the same layout.
	pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	pushRange.offset = 0;
	pushRange.size = sizeof( vkWorldPushConstants_t );

	VkPipelineLayoutCreateInfo plInfo = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	const VkDescriptorSetLayout setLayouts[2] = { vk.worldDescriptorSetLayout, vk.styleDescriptorSetLayout };
	plInfo.setLayoutCount = 2;
	plInfo.pSetLayouts = setLayouts;
	plInfo.pushConstantRangeCount = 1;
	plInfo.pPushConstantRanges = &pushRange;
	VK_Check( vkCreatePipelineLayout( vk.device, &plInfo, nullptr, &vk.worldPipelineLayout ), "vkCreatePipelineLayout (world)" );

	VkShaderModule vertModule = VK_CreateShaderModule( world_vert_spv, sizeof( world_vert_spv ) );
	VkShaderModule fragModule = VK_CreateShaderModule( world_frag_spv, sizeof( world_frag_spv ) );

	VkPipelineShaderStageCreateInfo stages[2] = {};
	stages[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = vertModule;
	stages[0].pName = "main";
	stages[1] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = fragModule;
	stages[1].pName = "main";

	VkVertexInputBindingDescription binding = { 0, sizeof( WorldVertex ), VK_VERTEX_INPUT_RATE_VERTEX };
	VkVertexInputAttributeDescription attrs[5] = {
		{ 0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof( WorldVertex, pos ) },
		{ 1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof( WorldVertex, uv ) },
		{ 2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof( WorldVertex, lightmapUV ) },
		{ 3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof( WorldVertex, color ) },
		{ 4, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof( WorldVertex, normal ) },
	};

	VkPipelineVertexInputStateCreateInfo vertexInput = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	vertexInput.vertexBindingDescriptionCount = 1;
	vertexInput.pVertexBindingDescriptions = &binding;
	vertexInput.vertexAttributeDescriptionCount = 5;
	vertexInput.pVertexAttributeDescriptions = attrs;

	VkPipelineInputAssemblyStateCreateInfo inputAssembly = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

	VkPipelineViewportStateCreateInfo viewportState = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	viewportState.viewportCount = 1;
	viewportState.scissorCount = 1;

	VkPipelineRasterizationStateCreateInfo raster = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	raster.polygonMode = VK_POLYGON_MODE_FILL;
	// No culling: this first pass doesn't know/trust winding order across
	// every BSP surface type (planar polygons vs triangle soups), and a
	// wrong cull direction silently drops geometry rather than erroring -
	// worse than the minor overdraw cost of drawing both faces. Revisit once
	// winding is verified surface-type by surface-type.
	raster.cullMode = VK_CULL_MODE_NONE;
	raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	raster.lineWidth = 1.0f;

	VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	VkPipelineDepthStencilStateCreateInfo depthStencil = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	depthStencil.depthTestEnable = VK_TRUE;
	depthStencil.depthWriteEnable = VK_TRUE;
	// LEQUAL, rd-vanilla's depth function (GL_LEQUAL) - also what lets a
	// multi-stage shader's later passes (VK_GetWorldStagePipeline) land on
	// the depth its first pass wrote.
	depthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

	// Sky variant: no depth write (see vk.skyPipeline's comment in
	// tr_local.h) - otherwise identical, same layout/shaders/vertex format.
	VkPipelineDepthStencilStateCreateInfo skyDepthStencil = depthStencil;
	skyDepthStencil.depthWriteEnable = VK_FALSE;

	VkPipelineColorBlendAttachmentState blendAttachment = {};
	blendAttachment.blendEnable = VK_FALSE;
	blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
		| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

	// Alpha/additive variants for WorldSurfaceBatch::blendMode - same
	// factors as vk.polyPipeline/polyPipelineAdditive and
	// vk.uiPipeline/uiPipelineAdditive, kept consistent across every blend
	// pipeline this renderer has rather than re-deriving them.
	VkPipelineColorBlendAttachmentState blendAttachmentAlpha = blendAttachment;
	blendAttachmentAlpha.blendEnable = VK_TRUE;
	blendAttachmentAlpha.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
	blendAttachmentAlpha.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	blendAttachmentAlpha.colorBlendOp = VK_BLEND_OP_ADD;
	blendAttachmentAlpha.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	blendAttachmentAlpha.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
	blendAttachmentAlpha.alphaBlendOp = VK_BLEND_OP_ADD;

	VkPipelineColorBlendAttachmentState blendAttachmentAdditive = blendAttachmentAlpha;
	blendAttachmentAdditive.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
	blendAttachmentAdditive.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
	blendAttachmentAdditive.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	blendAttachmentAdditive.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;

	VkPipelineColorBlendStateCreateInfo colorBlend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	colorBlend.attachmentCount = 1;
	colorBlend.pAttachments = &blendAttachment;

	VkPipelineColorBlendStateCreateInfo colorBlendAlpha = colorBlend;
	colorBlendAlpha.pAttachments = &blendAttachmentAlpha;

	VkPipelineColorBlendStateCreateInfo colorBlendAdditive = colorBlend;
	colorBlendAdditive.pAttachments = &blendAttachmentAdditive;

	// Translucent world geometry depth-tests against opaque geometry (so a
	// wall in front of it still occludes it) but doesn't write depth itself
	// - see vkGlobals_t::worldPipelineAlpha's own comment for why that's an
	// accepted simplification rather than real per-shader depth-write
	// control or a full translucency sort.
	VkPipelineDepthStencilStateCreateInfo blendDepthStencil = depthStencil;
	blendDepthStencil.depthWriteEnable = VK_FALSE;

	VkDynamicState dynStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynState = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	dynState.dynamicStateCount = 2;
	dynState.pDynamicStates = dynStates;

	VkGraphicsPipelineCreateInfo pipeInfos[9] = {};
	pipeInfos[0] = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	pipeInfos[0].stageCount = 2;
	pipeInfos[0].pStages = stages;
	pipeInfos[0].pVertexInputState = &vertexInput;
	pipeInfos[0].pInputAssemblyState = &inputAssembly;
	pipeInfos[0].pViewportState = &viewportState;
	pipeInfos[0].pRasterizationState = &raster;
	pipeInfos[0].pMultisampleState = &multisample;
	pipeInfos[0].pDepthStencilState = &depthStencil;
	pipeInfos[0].pColorBlendState = &colorBlend;
	pipeInfos[0].pDynamicState = &dynState;
	pipeInfos[0].layout = vk.worldPipelineLayout;
	pipeInfos[0].renderPass = vk.renderPass;
	pipeInfos[0].subpass = 0;

	pipeInfos[1] = pipeInfos[0];
	pipeInfos[1].pDepthStencilState = &skyDepthStencil;

	pipeInfos[2] = pipeInfos[0];
	pipeInfos[2].pDepthStencilState = &blendDepthStencil;
	pipeInfos[2].pColorBlendState = &colorBlendAlpha;

	pipeInfos[3] = pipeInfos[0];
	pipeInfos[3].pDepthStencilState = &blendDepthStencil;
	pipeInfos[3].pColorBlendState = &colorBlendAdditive;

	// Real `depthWrite` keyword override (see vkGlobals_t::worldPipelineAlphaDepthWrite's
	// own comment) - same alpha blend factors as pipeInfos[2], but reuses the
	// opaque pipeline's own `depthStencil` (test AND write both on) instead
	// of `blendDepthStencil`.
	pipeInfos[4] = pipeInfos[0];
	pipeInfos[4].pDepthStencilState = &depthStencil;
	pipeInfos[4].pColorBlendState = &colorBlendAlpha;

	// Face-culled copies of the four world pipelines above (not the sky's),
	// for batches whose shader is front-sided - rd-vanilla's default
	// CT_FRONT_SIDED, i.e. every shader without `cull none`/`twosided`. See
	// vkGlobals_t::worldPipelineCulled's comment (tr_local.h).
	// VK_CULL_MODE_FRONT_BIT with this pipeline's CCW frontFace: like
	// rd-vanilla's glCullFace(GL_FRONT) under GL's default CCW front face
	// (GL_Cull, tr_backend.cpp) - Quake 3 BSP and model triangles are wound
	// clockwise as seen from their visible side. Checked on academy1: BACK
	// culled the visible faces (inside-out room), FRONT matches vanilla.
	VkPipelineRasterizationStateCreateInfo rasterCulled = raster;
	rasterCulled.cullMode = VK_CULL_MODE_FRONT_BIT;
	const int culledSource[4] = { 0, 2, 3, 4 };
	for ( int i = 0; i < 4; i++ )
	{
		pipeInfos[5 + i] = pipeInfos[culledSource[i]];
		pipeInfos[5 + i].pRasterizationState = &rasterCulled;
	}

	VkPipeline pipelines[9] = {};
	VK_Check( vkCreateGraphicsPipelines( vk.device, VK_NULL_HANDLE, 9, pipeInfos, nullptr, pipelines ), "vkCreateGraphicsPipelines (world)" );
	vk.worldPipeline = pipelines[0];
	vk.skyPipeline = pipelines[1];
	vk.worldPipelineAlpha = pipelines[2];
	vk.worldPipelineAdditive = pipelines[3];
	vk.worldPipelineAlphaDepthWrite = pipelines[4];
	vk.worldPipelineCulled = pipelines[5];
	vk.worldPipelineAlphaCulled = pipelines[6];
	vk.worldPipelineAdditiveCulled = pipelines[7];
	vk.worldPipelineAlphaDepthWriteCulled = pipelines[8];

	// The same without alpha test (the sky never has one).
	VkPipeline untested[9] = {};
	const VkBool32 alphaTest = VK_FALSE;
	const VkSpecializationMapEntry alphaTestEntry = { 0, 0, sizeof( alphaTest ) };
	const VkSpecializationInfo noAlphaTest = { 1, &alphaTestEntry, sizeof( alphaTest ), &alphaTest };
	stages[1].pSpecializationInfo = &noAlphaTest;
	const int untestedSource[8] = { 0, 2, 3, 4, 5, 6, 7, 8 };
	VkGraphicsPipelineCreateInfo untestedInfos[9];
	untestedInfos[8] = pipeInfos[1];
	for ( int i = 0; i < 8; i++ )
	{
		untestedInfos[i] = pipeInfos[untestedSource[i]];
		vk.worldPipelinesTested[i] = pipelines[untestedSource[i]];
	}
	VK_Check( vkCreateGraphicsPipelines( vk.device, VK_NULL_HANDLE, 9, untestedInfos, nullptr, untested ), "vkCreateGraphicsPipelines (world, no alpha test)" );
	std::copy( untested, untested + 8, vk.worldPipelinesUntested );
	vkDestroyPipeline( vk.device, vk.skyPipeline, nullptr );
	vk.skyPipeline = untested[8];

	// The depth pre-pass: worldPipeline and worldPipelineCulled without the
	// fragment stage.
	VkPipelineColorBlendAttachmentState noColor = {};
	VkPipelineColorBlendStateCreateInfo noColorBlend = colorBlend;
	noColorBlend.pAttachments = &noColor;
	VkGraphicsPipelineCreateInfo depthInfos[2] = { pipeInfos[0], pipeInfos[5] };
	for ( VkGraphicsPipelineCreateInfo &depthInfo : depthInfos )
	{
		depthInfo.stageCount = 1;
		depthInfo.pColorBlendState = &noColorBlend;
	}
	VK_Check( vkCreateGraphicsPipelines( vk.device, VK_NULL_HANDLE, 2, depthInfos, nullptr, vk.worldPipelineDepth ), "vkCreateGraphicsPipelines (world depth)" );

	// Kept for VK_GetWorldStagePipeline; destroyed in the shutdown path.
	vk.worldVertModule = vertModule;
	vk.worldFragModule = fragModule;
	vk.dlightVertModule = VK_CreateShaderModule( dlight_vert_spv, sizeof( dlight_vert_spv ) );
	vk.dlightFragModule = VK_CreateShaderModule( dlight_frag_spv, sizeof( dlight_frag_spv ) );
	vk.stylesVertModule = VK_CreateShaderModule( world_styles_vert_spv, sizeof( world_styles_vert_spv ) );
	vk.stylesFragModule = VK_CreateShaderModule( world_styles_frag_spv, sizeof( world_styles_frag_spv ) );
}

VkPipeline VK_WorldPipelineFor( VkPipeline pipeline, int alphaFunc )
{
	for ( int i = 0; alphaFunc == 0 && i < 8; i++ )
	{
		if ( vk.worldPipelinesTested[i] == pipeline )
		{
			return vk.worldPipelinesUntested[i];
		}
	}
	return pipeline;
}

// Per-stage world pipelines (multi-stage shaders, RE_LoadWorldMap), keyed by
// blend factors / blend on / depth write / culled. Same fixed state as
// VK_CreateWorldPipeline's pipelines above; created on first use (at map
// load) and kept until shutdown, since the set of combinations real shaders
// use is small.
static std::unordered_map<uint32_t, VkPipeline> s_worldStagePipelines;

static VkPipeline VK_BuildWorldStagePipeline( bool blend, VkBlendFactor src, VkBlendFactor dst, bool depthWrite, bool culled,
	bool polygonOffset, bool dlight, bool stencilMark, bool alphaTest, bool styles = false, int depthFunc = STAGEDEPTH_LEQUAL );

// The cloak's distortion marker surfaces (customShader 2, vanilla's
// tr.distortionShader with stencil): no colour, depth tested but not
// written, two-sided (GL_Cull( CT_TWO_SIDED )), setting the stencil's
// distortion bit where they're drawn (vanilla: GL_INCR).
VkPipeline VK_GetStencilMarkPipeline( void )
{
	const uint32_t key = 0x80000000u;
	auto it = s_worldStagePipelines.find( key );
	if ( it != s_worldStagePipelines.end() )
	{
		return it->second;
	}
	VkPipeline pipeline = VK_BuildWorldStagePipeline( false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, false, false, false, false, true, true );
	s_worldStagePipelines[key] = pipeline;
	return pipeline;
}

VkPipeline VK_GetWorldStagePipeline( bool blend, VkBlendFactor src, VkBlendFactor dst, bool depthWrite, bool culled,
	bool polygonOffset, bool dlight, bool alphaTest, int depthFunc )
{
	if ( !blend )
	{
		src = VK_BLEND_FACTOR_ONE;
		dst = VK_BLEND_FACTOR_ZERO;
	}
	const uint32_t key = ( blend ? 1u : 0u ) | ( depthWrite ? 2u : 0u ) | ( culled ? 4u : 0u ) | ( polygonOffset ? 8u : 0u ) | ( dlight ? 16u : 0u ) | ( alphaTest ? 32u : 0u ) | ( (uint32_t)depthFunc << 24 ) |
		( (uint32_t)src << 8 ) | ( (uint32_t)dst << 16 );
	auto it = s_worldStagePipelines.find( key );
	if ( it != s_worldStagePipelines.end() )
	{
		return it->second;
	}
	VkPipeline pipeline = VK_BuildWorldStagePipeline( blend, src, dst, depthWrite, culled, polygonOffset, dlight, false, alphaTest, false, depthFunc );
	s_worldStagePipelines[key] = pipeline;
	return pipeline;
}

VkPipeline VK_GetWorldStylesPipeline( bool culled, bool polygonOffset )
{
	// Bit 6: in no key above.
	const uint32_t key = 64u | ( culled ? 4u : 0u ) | ( polygonOffset ? 8u : 0u );
	auto it = s_worldStagePipelines.find( key );
	if ( it != s_worldStagePipelines.end() )
	{
		return it->second;
	}
	VkPipeline pipeline = VK_BuildWorldStagePipeline( false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, true, culled, polygonOffset,
		false, false, false, true );
	s_worldStagePipelines[key] = pipeline;
	return pipeline;
}

static VkPipeline VK_BuildWorldStagePipeline( bool blend, VkBlendFactor src, VkBlendFactor dst, bool depthWrite, bool culled,
	bool polygonOffset, bool dlight, bool stencilMark, bool alphaTest, bool styles, int depthFunc )
{
	VkPipelineShaderStageCreateInfo stages[2] = {};
	stages[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = dlight ? vk.dlightVertModule : styles ? vk.stylesVertModule : vk.worldVertModule;
	stages[0].pName = "main";
	stages[1] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = dlight ? vk.dlightFragModule : styles ? vk.stylesFragModule : vk.worldFragModule;
	stages[1].pName = "main";
	const VkBool32 alphaTestValue = VK_FALSE;
	const VkSpecializationMapEntry alphaTestEntry = { 0, 0, sizeof( alphaTestValue ) };
	const VkSpecializationInfo noAlphaTest = { 1, &alphaTestEntry, sizeof( alphaTestValue ), &alphaTestValue };
	if ( !alphaTest && !dlight && !styles )
	{
		stages[1].pSpecializationInfo = &noAlphaTest;
	}

	// Light styles: bindings 1-3 are the same buffer at the vertices' copies
	// with the further lightmaps' coordinates.
	const VkVertexInputBindingDescription binding[MAXLIGHTMAPS] = {
		{ 0, sizeof( WorldVertex ), VK_VERTEX_INPUT_RATE_VERTEX },
		{ 1, sizeof( WorldVertex ), VK_VERTEX_INPUT_RATE_VERTEX },
		{ 2, sizeof( WorldVertex ), VK_VERTEX_INPUT_RATE_VERTEX },
		{ 3, sizeof( WorldVertex ), VK_VERTEX_INPUT_RATE_VERTEX },
	};
	VkVertexInputAttributeDescription attrs[8] = {
		{ 0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof( WorldVertex, pos ) },
		{ 1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof( WorldVertex, uv ) },
		{ 2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof( WorldVertex, lightmapUV ) },
		{ 3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof( WorldVertex, color ) },
		{ 4, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof( WorldVertex, normal ) },
		{ 5, 1, VK_FORMAT_R32G32_SFLOAT, offsetof( WorldVertex, lightmapUV ) },
		{ 6, 2, VK_FORMAT_R32G32_SFLOAT, offsetof( WorldVertex, lightmapUV ) },
		{ 7, 3, VK_FORMAT_R32G32_SFLOAT, offsetof( WorldVertex, lightmapUV ) },
	};
	if ( styles )
	{
		// world_styles.vert has no colour or normal.
		std::copy( attrs + 5, attrs + 8, attrs + 3 );
	}
	VkPipelineVertexInputStateCreateInfo vertexInput = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	vertexInput.vertexBindingDescriptionCount = styles ? MAXLIGHTMAPS : 1;
	vertexInput.pVertexBindingDescriptions = binding;
	vertexInput.vertexAttributeDescriptionCount = styles ? 6 : 5;
	vertexInput.pVertexAttributeDescriptions = attrs;

	VkPipelineInputAssemblyStateCreateInfo inputAssembly = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

	VkPipelineViewportStateCreateInfo viewportState = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	viewportState.viewportCount = 1;
	viewportState.scissorCount = 1;

	VkPipelineRasterizationStateCreateInfo raster = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	raster.polygonMode = VK_POLYGON_MODE_FILL;
	// Same direction as vk.worldPipelineCulled - see its comment.
	raster.cullMode = culled ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE;
	raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	raster.lineWidth = 1.0f;
	if ( polygonOffset )
	{
		// rd-vanilla's r_offsetfactor / r_offsetunits defaults.
		raster.depthBiasEnable = VK_TRUE;
		raster.depthBiasSlopeFactor = -1.0f;
		raster.depthBiasConstantFactor = -2.0f;
	}

	VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	VkPipelineDepthStencilStateCreateInfo depthStencil = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	depthStencil.depthTestEnable = VK_TRUE;
	depthStencil.depthWriteEnable = depthWrite ? VK_TRUE : VK_FALSE;
	// LEQUAL like rd-vanilla: a shader's later stages redraw the same
	// triangles and must pass against the depth the first stage wrote. The
	// dlight pass is GLS_DEPTHFUNC_EQUAL, so alpha-tested holes stay unlit.
	// So are the later stages of a grate (`depthFunc equal`).
	depthStencil.depthCompareOp = dlight || depthFunc == STAGEDEPTH_EQUAL ? VK_COMPARE_OP_EQUAL :
		depthFunc == STAGEDEPTH_DISABLE ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_LESS_OR_EQUAL;
	if ( stencilMark )
	{
		depthStencil.stencilTestEnable = VK_TRUE;
		depthStencil.front = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0, VK_STENCIL_DISTORTION_BIT, VK_STENCIL_DISTORTION_BIT };
		depthStencil.back = depthStencil.front;
	}

	// glBlendFunc's factors apply to colour and alpha alike.
	VkPipelineColorBlendAttachmentState blendAttachment = {};
	blendAttachment.blendEnable = blend ? VK_TRUE : VK_FALSE;
	blendAttachment.srcColorBlendFactor = src;
	blendAttachment.dstColorBlendFactor = dst;
	blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
	blendAttachment.srcAlphaBlendFactor = src;
	blendAttachment.dstAlphaBlendFactor = dst;
	blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
	blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
		| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	if ( stencilMark )
	{
		blendAttachment.colorWriteMask = 0;
	}
	VkPipelineColorBlendStateCreateInfo colorBlend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	colorBlend.attachmentCount = 1;
	colorBlend.pAttachments = &blendAttachment;

	VkDynamicState dynStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynState = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	dynState.dynamicStateCount = 2;
	dynState.pDynamicStates = dynStates;

	VkGraphicsPipelineCreateInfo info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	info.stageCount = 2;
	info.pStages = stages;
	info.pVertexInputState = &vertexInput;
	info.pInputAssemblyState = &inputAssembly;
	info.pViewportState = &viewportState;
	info.pRasterizationState = &raster;
	info.pMultisampleState = &multisample;
	info.pDepthStencilState = &depthStencil;
	info.pColorBlendState = &colorBlend;
	info.pDynamicState = &dynState;
	info.layout = vk.worldPipelineLayout;
	info.renderPass = vk.renderPass;
	info.subpass = 0;

	VkPipeline pipeline = VK_NULL_HANDLE;
	VK_Check( vkCreateGraphicsPipelines( vk.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline ), "vkCreateGraphicsPipelines (world stage)" );
	return pipeline;
}

// Embedded SPIR-V for runtime polys (RE_AddPolyToScene) - see
// shaders/poly.vert/poly.frag and VulkanGlobals_t::polyPipeline's comment.
#include "poly_vert_spv.h"
#include "glowblur_vert_spv.h"
#include "glowblur_frag_spv.h"
#include "gamma_frag_spv.h"
#include "poly_frag_spv.h"

// Poly pipelines (runtime polys, sprites and other generated entity
// surfaces, weather, flares): one fixed state, varying only in blending.
// The shader modules stay alive for VK_GetPolyStagePipeline.
static VkShaderModule s_polyVertModule = VK_NULL_HANDLE, s_polyFragModule = VK_NULL_HANDLE;
static std::unordered_map<uint32_t, VkPipeline> s_polyStagePipelines;

static VkPipeline VK_BuildPolyPipeline( const VkPipelineColorBlendAttachmentState &blendAttachment,
	const VkPipelineDepthStencilStateCreateInfo *depthStencilOverride = nullptr,
	VkShaderModule vertModule = VK_NULL_HANDLE, VkShaderModule fragModule = VK_NULL_HANDLE,
	VkPipelineLayout layout = VK_NULL_HANDLE, bool polygonOffset = false )
{
	VkPipelineShaderStageCreateInfo stages[2] = {};
	stages[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = vertModule ? vertModule : s_polyVertModule;
	stages[0].pName = "main";
	stages[1] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = fragModule ? fragModule : s_polyFragModule;
	stages[1].pName = "main";

	VkVertexInputBindingDescription binding = { 0, sizeof( PolyVertex ), VK_VERTEX_INPUT_RATE_VERTEX };
	VkVertexInputAttributeDescription attrs[3] = {
		{ 0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof( PolyVertex, pos ) },
		{ 1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof( PolyVertex, uv ) },
		{ 2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof( PolyVertex, color ) },
	};

	VkPipelineVertexInputStateCreateInfo vertexInput = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	vertexInput.vertexBindingDescriptionCount = 1;
	vertexInput.pVertexBindingDescriptions = &binding;
	vertexInput.vertexAttributeDescriptionCount = 3;
	vertexInput.pVertexAttributeDescriptions = attrs;

	VkPipelineInputAssemblyStateCreateInfo inputAssembly = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

	VkPipelineViewportStateCreateInfo viewportState = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	viewportState.viewportCount = 1;
	viewportState.scissorCount = 1;

	VkPipelineRasterizationStateCreateInfo raster = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	raster.polygonMode = VK_POLYGON_MODE_FILL;
	// No culling - particle/effect polys are usually meant to be visible
	// from both sides (billboards, fans with no guaranteed winding).
	raster.cullMode = VK_CULL_MODE_NONE;
	raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	raster.lineWidth = 1.0f;
	if ( polygonOffset )
	{
		// As the world pipelines' polygonOffset (vanilla's
		// qglPolygonOffset( -1, -2 )).
		raster.depthBiasEnable = VK_TRUE;
		raster.depthBiasSlopeFactor = -1.0f;
		raster.depthBiasConstantFactor = -2.0f;
	}

	VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	// Test against world/Ghoul2 depth so a poly behind a wall is correctly
	// hidden; no write, for all three blend variants uniformly - see
	// vkGlobals_t::polyPipeline's comment for why.
	VkPipelineDepthStencilStateCreateInfo depthStencil = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	depthStencil.depthTestEnable = VK_TRUE;
	depthStencil.depthWriteEnable = VK_FALSE;
	depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;

	VkPipelineColorBlendStateCreateInfo colorBlend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	colorBlend.attachmentCount = 1;
	colorBlend.pAttachments = &blendAttachment;

	VkDynamicState dynStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynState = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	dynState.dynamicStateCount = 2;
	dynState.pDynamicStates = dynStates;

	VkGraphicsPipelineCreateInfo info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	info.stageCount = 2;
	info.pStages = stages;
	info.pVertexInputState = &vertexInput;
	info.pInputAssemblyState = &inputAssembly;
	info.pViewportState = &viewportState;
	info.pRasterizationState = &raster;
	info.pMultisampleState = &multisample;
	info.pDepthStencilState = depthStencilOverride ? depthStencilOverride : &depthStencil;
	info.pColorBlendState = &colorBlend;
	info.pDynamicState = &dynState;
	info.layout = layout ? layout : vk.polyPipelineLayout;
	info.renderPass = vk.renderPass;
	info.subpass = 0;

	VkPipeline pipeline = VK_NULL_HANDLE;
	VK_Check( vkCreateGraphicsPipelines( vk.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline ), "vkCreateGraphicsPipelines (poly)" );
	return pipeline;
}

// Stencil shadows (cg_shadows 2), rd-vanilla's tr_shadows.cpp, on the poly
// pipeline's vertex format and shaders. The volumes: no colour, depth
// tested (LESS, as vanilla's _STENCIL_REVERSE) but not written, both faces,
// depth-fail incrementing on front faces and decrementing on back faces
// (vanilla's one-draw-call variant; z-fail). Cached with the poly stage
// pipelines (destroyed with them) under keys no blend key reaches.
VkPipeline VK_GetShadowVolumePipeline( void )
{
	const uint32_t key = 0x40000000u;
	auto it = s_polyStagePipelines.find( key );
	if ( it != s_polyStagePipelines.end() )
	{
		return it->second;
	}
	VkPipelineColorBlendAttachmentState blendAttachment = {};
	blendAttachment.colorWriteMask = 0;
	VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	ds.depthTestEnable = VK_TRUE;
	ds.depthWriteEnable = VK_FALSE;
	ds.depthCompareOp = VK_COMPARE_OP_LESS;
	ds.stencilTestEnable = VK_TRUE;
	ds.front = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_COMPARE_OP_ALWAYS, 0, VK_STENCIL_SHADOW_BITS, 1 };
	ds.back = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_DECREMENT_AND_WRAP, VK_COMPARE_OP_ALWAYS, 0, VK_STENCIL_SHADOW_BITS, 1 };
	VkPipeline pipeline = VK_BuildPolyPipeline( blendAttachment, &ds );
	s_polyStagePipelines[key] = pipeline;
	return pipeline;
}

// The cloak refraction's fill (RB_DistortionFill): where the stencil isn't
// 0, no depth test, blended (or not) as given.
VkPipeline VK_GetStencilFillPipeline( bool blend, VkBlendFactor src, VkBlendFactor dst )
{
	const uint32_t key = 0x40000010u | ( blend ? 1u : 0u ) | ( (uint32_t)src << 8 ) | ( (uint32_t)dst << 16 );
	auto it = s_polyStagePipelines.find( key );
	if ( it != s_polyStagePipelines.end() )
	{
		return it->second;
	}
	VkPipelineColorBlendAttachmentState blendAttachment = {};
	blendAttachment.blendEnable = blend ? VK_TRUE : VK_FALSE;
	blendAttachment.srcColorBlendFactor = src;
	blendAttachment.dstColorBlendFactor = dst;
	blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
	blendAttachment.srcAlphaBlendFactor = src;
	blendAttachment.dstAlphaBlendFactor = dst;
	blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
	blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
		| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	ds.depthTestEnable = VK_FALSE;
	ds.stencilTestEnable = VK_TRUE;
	ds.front = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_NOT_EQUAL, VK_STENCIL_DISTORTION_BIT, 0, 0 };
	ds.back = ds.front;
	VkPipeline pipeline = VK_BuildPolyPipeline( blendAttachment, &ds );
	s_polyStagePipelines[key] = pipeline;
	return pipeline;
}

// The screen dissolve (RE_ProcessDissolve, tr_model.cpp), which uses the
// depth buffer as a mask like vanilla: the mask pass writes depth (0, the
// quads' z) and no colour wherever the old screen is still to show, the
// image pass draws the old screen opaque where the depth equals it.
VkPipeline VK_GetDissolvePipeline( bool imagePass )
{
	const uint32_t key = imagePass ? 0x40000003u : 0x40000002u;
	auto it = s_polyStagePipelines.find( key );
	if ( it != s_polyStagePipelines.end() )
	{
		return it->second;
	}
	VkPipelineColorBlendAttachmentState blendAttachment = {};
	blendAttachment.colorWriteMask = imagePass ? ( VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
		| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT ) : 0;
	VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	ds.depthTestEnable = VK_TRUE;
	ds.depthWriteEnable = imagePass ? VK_FALSE : VK_TRUE;
	ds.depthCompareOp = imagePass ? VK_COMPARE_OP_EQUAL : VK_COMPARE_OP_LESS_OR_EQUAL;
	VkPipeline pipeline = VK_BuildPolyPipeline( blendAttachment, &ds );
	s_polyStagePipelines[key] = pipeline;
	return pipeline;
}

// The dynamic glow (VK_DrawDynamicGlow, tr_model.cpp). The blur passes'
// pipeline has its own shaders and layout (push constants for the
// fragment stage), created on first use; the overlay is the poly pipeline:
// mode 0 the scene copy, opaque; 1 the blur added softly (r_DynamicGlowSoft,
// GL_ONE, GL_ONE_MINUS_SRC_COLOR); 2 added (GL_ONE, GL_ONE). No depth test.
static VkShaderModule s_gammaFragModule = VK_NULL_HANDLE;
static VkShaderModule s_glowBlurVertModule = VK_NULL_HANDLE, s_glowBlurFragModule = VK_NULL_HANDLE;
static VkPipelineLayout s_glowBlurLayout = VK_NULL_HANDLE;

VkPipelineLayout VK_GetGlowBlurLayout( void )
{
	if ( !s_glowBlurLayout )
	{
		VkPushConstantRange pushRange = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof( float ) * 12 };
		VkPipelineLayoutCreateInfo plInfo = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
		plInfo.setLayoutCount = 1;
		plInfo.pSetLayouts = &vk.uiDescriptorSetLayout;
		plInfo.pushConstantRangeCount = 1;
		plInfo.pPushConstantRanges = &pushRange;
		VK_Check( vkCreatePipelineLayout( vk.device, &plInfo, nullptr, &s_glowBlurLayout ), "vkCreatePipelineLayout (glow blur)" );
	}
	return s_glowBlurLayout;
}

VkPipeline VK_GetGlowPipeline( int mode )
{
	const uint32_t key = 0x40000020u | (uint32_t)mode;
	auto it = s_polyStagePipelines.find( key );
	if ( it != s_polyStagePipelines.end() )
	{
		return it->second;
	}
	VkPipelineColorBlendAttachmentState blendAttachment = {};
	blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
		| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	if ( mode == 1 || mode == 2 )
	{
		blendAttachment.blendEnable = VK_TRUE;
		blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
		blendAttachment.dstColorBlendFactor = mode == 1 ? VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR : VK_BLEND_FACTOR_ONE;
		blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
		blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		blendAttachment.dstAlphaBlendFactor = mode == 1 ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE;
		blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
	}
	VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	ds.depthTestEnable = VK_FALSE;
	VkPipeline pipeline;
	if ( mode == 3 || mode == 4 )
	{
		// The blur, or r_gamma.
		if ( !s_glowBlurVertModule )
		{
			s_glowBlurVertModule = VK_CreateShaderModule( glowblur_vert_spv, sizeof( glowblur_vert_spv ) );
			s_glowBlurFragModule = VK_CreateShaderModule( glowblur_frag_spv, sizeof( glowblur_frag_spv ) );
			s_gammaFragModule = VK_CreateShaderModule( gamma_frag_spv, sizeof( gamma_frag_spv ) );
		}
		pipeline = VK_BuildPolyPipeline( blendAttachment, &ds, s_glowBlurVertModule, mode == 4 ? s_gammaFragModule : s_glowBlurFragModule, VK_GetGlowBlurLayout() );
	}
	else
	{
		pipeline = VK_BuildPolyPipeline( blendAttachment, &ds );
	}
	s_polyStagePipelines[key] = pipeline;
	return pipeline;
}

// Projected shadows (cg_shadows 3, rd-vanilla's projectionShadow shader):
// the flattened models drawn opaque black (blendFunc GL_ONE GL_ZERO, a
// black colour), depth tested and written, with polygonOffset.
VkPipeline VK_GetProjectionShadowPipeline( void )
{
	const uint32_t key = 0x40000030u;
	auto it = s_polyStagePipelines.find( key );
	if ( it != s_polyStagePipelines.end() )
	{
		return it->second;
	}
	VkPipelineColorBlendAttachmentState blendAttachment = {};
	blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
		| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	ds.depthTestEnable = VK_TRUE;
	ds.depthWriteEnable = VK_TRUE;
	ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
	VkPipeline pipeline = VK_BuildPolyPipeline( blendAttachment, &ds, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, true );
	s_polyStagePipelines[key] = pipeline;
	return pipeline;
}

// RB_ShadowFinish: where the stencil isn't 0, blend black at alpha 0.5 over
// the scene - no depth test.
VkPipeline VK_GetShadowFinishPipeline( void )
{
	const uint32_t key = 0x40000001u;
	auto it = s_polyStagePipelines.find( key );
	if ( it != s_polyStagePipelines.end() )
	{
		return it->second;
	}
	VkPipelineColorBlendAttachmentState blendAttachment = {};
	blendAttachment.blendEnable = VK_TRUE;
	blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
	blendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
	blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
	blendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
	blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
		| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	ds.depthTestEnable = VK_FALSE;
	ds.stencilTestEnable = VK_TRUE;
	ds.front = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_NOT_EQUAL, VK_STENCIL_SHADOW_BITS, 0, 0 };
	ds.back = ds.front;
	VkPipeline pipeline = VK_BuildPolyPipeline( blendAttachment, &ds );
	s_polyStagePipelines[key] = pipeline;
	return pipeline;
}

// A poly pipeline for one shader stage's blend factors (glBlendFunc's apply
// to colour and alpha alike), created on first use and cached - for
// entity surfaces drawn stage by stage (VK_DrawPolyRange, tr_model.cpp).
// polygonOffset: the shader's keyword (marks), as VK_GetWorldStagePipeline's -
// without it a mark z-fights with the surface it lies on.
VkPipeline VK_GetPolyStagePipeline( bool blend, VkBlendFactor src, VkBlendFactor dst, bool polygonOffset, int depthFunc )
{
	if ( !blend )
	{
		src = VK_BLEND_FACTOR_ONE;
		dst = VK_BLEND_FACTOR_ZERO;
	}
	const uint32_t key = ( blend ? 1u : 0u ) | ( polygonOffset ? 2u : 0u ) | ( (uint32_t)depthFunc << 24 ) | ( (uint32_t)src << 8 ) | ( (uint32_t)dst << 16 );
	auto it = s_polyStagePipelines.find( key );
	if ( it != s_polyStagePipelines.end() )
	{
		return it->second;
	}
	VkPipelineColorBlendAttachmentState blendAttachment = {};
	blendAttachment.blendEnable = blend ? VK_TRUE : VK_FALSE;
	blendAttachment.srcColorBlendFactor = src;
	blendAttachment.dstColorBlendFactor = dst;
	blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
	blendAttachment.srcAlphaBlendFactor = src;
	blendAttachment.dstAlphaBlendFactor = dst;
	blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
	blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
		| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	ds.depthTestEnable = VK_TRUE;
	ds.depthWriteEnable = VK_FALSE;
	ds.depthCompareOp = depthFunc == STAGEDEPTH_EQUAL ? VK_COMPARE_OP_EQUAL :
		depthFunc == STAGEDEPTH_DISABLE ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_LESS_OR_EQUAL;
	VkPipeline pipeline = polygonOffset || depthFunc != STAGEDEPTH_LEQUAL
		? VK_BuildPolyPipeline( blendAttachment, &ds, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, polygonOffset )
		: VK_BuildPolyPipeline( blendAttachment );
	s_polyStagePipelines[key] = pipeline;
	return pipeline;
}

static void VK_CreatePolyPipeline( void )
{
	// Reuses vk.uiDescriptorSetLayout/vk.uiSampler (one plain texture, no
	// lightmap) rather than allocating a third descriptor set layout/pool -
	// see vkGlobals_t::polyPipelineLayout's comment. Must run after
	// VK_CreateUiPipeline, which is where that layout is actually created.
	VkPushConstantRange pushRange = {};
	pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
	pushRange.offset = 0;
	pushRange.size = sizeof( vkPolyPushConstants_t ); // see poly.vert

	VkPipelineLayoutCreateInfo plInfo = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	plInfo.setLayoutCount = 1;
	plInfo.pSetLayouts = &vk.uiDescriptorSetLayout;
	plInfo.pushConstantRangeCount = 1;
	plInfo.pPushConstantRanges = &pushRange;
	VK_Check( vkCreatePipelineLayout( vk.device, &plInfo, nullptr, &vk.polyPipelineLayout ), "vkCreatePipelineLayout (poly)" );

	s_polyVertModule = VK_CreateShaderModule( poly_vert_spv, sizeof( poly_vert_spv ) );
	s_polyFragModule = VK_CreateShaderModule( poly_frag_spv, sizeof( poly_frag_spv ) );

	// Same three blend-mode variants as VK_CreateUiPipeline (vkBlendMode_t) -
	// see that function for the real blend-factor values, copied verbatim
	// rather than rederived.
	VkPipelineColorBlendAttachmentState blendAlpha = {};
	blendAlpha.blendEnable = VK_TRUE;
	blendAlpha.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
	blendAlpha.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	blendAlpha.colorBlendOp = VK_BLEND_OP_ADD;
	blendAlpha.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	blendAlpha.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
	blendAlpha.alphaBlendOp = VK_BLEND_OP_ADD;
	blendAlpha.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
		| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

	VkPipelineColorBlendAttachmentState blendAdditive = blendAlpha;
	blendAdditive.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
	blendAdditive.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
	blendAdditive.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	blendAdditive.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;

	VkPipelineColorBlendAttachmentState blendOpaque = blendAlpha;
	blendOpaque.blendEnable = VK_FALSE;

	vk.polyPipeline = VK_BuildPolyPipeline( blendAlpha );
	vk.polyPipelineAdditive = VK_BuildPolyPipeline( blendAdditive );
	vk.polyPipelineOpaque = VK_BuildPolyPipeline( blendOpaque );

	VK_CreateStreamBuffers( vk.polyStream, sizeof( PolyVertex ) * POLY_VERTEX_BUFFER_CAPACITY );

	// Weather particles (tr_weather.cpp) - own buffer, same PolyVertex
	// layout, reuses this same pipeline/layout - see vkGlobals_t::
	// weatherVertexBuffer's comment (tr_local.h) for why it needs its own
	// buffer despite sharing everything else with polyVertexBuffer above.
	VK_CreateStreamBuffers( vk.weatherStream, sizeof( PolyVertex ) * WEATHER_VERTEX_BUFFER_CAPACITY );

	// Surface sprites - WorldVertex quads for the world pipelines (see
	// vkGlobals_t::spriteVertexBuffer).
	VK_CreateStreamBuffers( vk.spriteStream, sizeof( WorldVertex ) * SPRITE_VERTEX_BUFFER_CAPACITY );

	// Static-geometry flares (tr_world.cpp's VK_DrawWorldFlares) - own
	// buffer, same reasoning as weather's above.
	VK_CreateStreamBuffers( vk.flareStream, sizeof( PolyVertex ) * FLARE_VERTEX_BUFFER_CAPACITY );
	VK_SelectFrameStreamBuffers( vk.currentFrame );
}

// ============================================================================
// Public entry points
// ============================================================================

void R_Init( void )
{
	windowDesc_t windowDesc = {};
	windowDesc.api = GRAPHICS_API_VULKAN;

	vk.window = nullptr;
	window_t win = ri.WIN_Init( &windowDesc, &vk.glConfig );
	vk.window = (SDL_Window *)win.handle;

	if ( !vk.window )
	{
		ri.Error( ERR_FATAL, "rd-vulkan: WIN_Init did not return an SDL_Window handle\n" );
	}

	VK_CreateInstance();

	if ( !SDL_Vulkan_CreateSurface( vk.window, vk.instance, &vk.surface ) )
	{
		ri.Error( ERR_FATAL, "rd-vulkan: SDL_Vulkan_CreateSurface failed: %s\n", SDL_GetError() );
	}

	VK_PickPhysicalDevice();
	VK_CreateLogicalDevice();
	VK_CreateSwapchain();
	// The game lays its views out in glConfig's size (the client copies it
	// at RE_BeginRegistration), so it has to be the size actually drawn: in
	// fullscreen on a display that doesn't switch to r_mode's size, the
	// surface is the desktop's size and the 3D view would otherwise fill
	// only r_mode's corner of it.
	if ( vk.swapchainExtent.width != (uint32_t)vk.glConfig.vidWidth || vk.swapchainExtent.height != (uint32_t)vk.glConfig.vidHeight )
	{
		ri.Printf( PRINT_ALL, "rd-vulkan: drawing at %ux%u, not the mode's %dx%d\n",
			vk.swapchainExtent.width, vk.swapchainExtent.height, vk.glConfig.vidWidth, vk.glConfig.vidHeight );
		vk.glConfig.vidWidth = (int)vk.swapchainExtent.width;
		vk.glConfig.vidHeight = (int)vk.swapchainExtent.height;
	}
	VK_CreateDepthResources();
	VK_CreateRenderPass();
	VK_CreateFramebuffers();
	VK_CreateCommandPoolsAndSync();
	VK_CreateUiPipeline();
	VK_CreateWorldPipeline();
	VK_CreatePolyPipeline();

	vk.glConfig.renderer_string = vk.physicalDeviceProps.deviceName;
	vk.glConfig.vendor_string = "rd-vulkan";
	vk.glConfig.version_string = "1.1";
	vk.glConfig.extensions_string = "";
	vk.glConfig.maxTextureSize = (int)vk.physicalDeviceProps.limits.maxImageDimension2D;
	vk.glConfig.maxActiveTextures = 1;
	vk.glConfig.colorBits = 32;
	vk.glConfig.depthBits = 0;
	// cgame checks this for the cloak refraction (stencilBits >= 4,
	// cg_players.cpp), which VK_DrawDistortionFill implements.
	vk.glConfig.stencilBits = vk.depthHasStencil ? 8 : 0;
	vk.glConfig.vidWidth = vk.swapchainExtent.width;
	vk.glConfig.vidHeight = vk.swapchainExtent.height;
	// isFullscreen: as WIN_Init left it.

	r_verbose = ri.Cvar_Get( "r_verbose", "0", CVAR_CHEAT );
	VK_RegisterDebugCvars();
	se_language = ri.Cvar_Get( "se_language", "english", CVAR_ARCHIVE | CVAR_NORESTART );
	com_buildScript = ri.Cvar_Get( "com_buildScript", "0", 0 );
	// Same name/default/flags as rd-vanilla's real registration (tr_init.cpp)
	// - only RT_ELECTRICITY (tr_model.cpp) reads it in this renderer so far.
	r_lodbias = ri.Cvar_Get( "r_lodbias", "0", CVAR_ARCHIVE_ND );
	// Same name/flags as rd-vanilla's own registration (tr_init.cpp) - see
	// tr_local.h's comment for why this exists in both renderers with a
	// matching name and output format.
	r_ghoul2AnimDebug = ri.Cvar_Get( "r_ghoul2animdebug", "0", 0 );
	// Same name/default/flags as rd-vanilla's registration (tr_init.cpp).
	// Read by VK_ColorShiftLightingBytes (tr_world.cpp) when a map loads.
	r_mapOverBrightBits = ri.Cvar_Get( "r_mapOverBrightBits", "0", CVAR_ARCHIVE_ND | CVAR_LATCH );
	// rd-vanilla's switch for dynamic lights (RE_RenderScene drops the
	// scene's dlights when it is 0).
	r_dynamiclight = ri.Cvar_Get( "r_dynamiclight", "1", CVAR_ARCHIVE );
	// R_SetColorMappings: at most one bit, and never in a window.
	const cvar_t *r_overBrightBits = ri.Cvar_Get( "r_overBrightBits", "0", CVAR_ARCHIVE_ND | CVAR_LATCH );
	vk.overbrightBits = vk.glConfig.isFullscreen && r_overBrightBits->integer > 0 ? 1 : 0;
	r_intensity = ri.Cvar_Get( "r_intensity", "1", CVAR_ARCHIVE_ND | CVAR_LATCH );
	if ( r_intensity->value < 1.0f )
	{
		ri.Cvar_Set( "r_intensity", "1.0" );
	}
	// rd-vanilla's: halve 3D textures this many times (tr_image.cpp).
	r_picmip = ri.Cvar_Get( "r_picmip", "0", CVAR_ARCHIVE | CVAR_LATCH );
	ri.Cvar_CheckRange( r_picmip, 0, 16, qtrue );
	// Dynamic glow, rd-vanilla's cvars and defaults (off by default).
	r_DynamicGlow = ri.Cvar_Get( "r_DynamicGlow", "0", CVAR_ARCHIVE_ND );
	r_lodCurveError = ri.Cvar_Get( "r_lodCurveError", "250", CVAR_ARCHIVE_ND );
	r_DynamicGlowPasses = ri.Cvar_Get( "r_DynamicGlowPasses", "5", CVAR_ARCHIVE_ND );
	r_DynamicGlowDelta = ri.Cvar_Get( "r_DynamicGlowDelta", "0.8f", CVAR_ARCHIVE_ND );
	r_DynamicGlowIntensity = ri.Cvar_Get( "r_DynamicGlowIntensity", "1.13f", CVAR_ARCHIVE_ND );
	r_DynamicGlowSoft = ri.Cvar_Get( "r_DynamicGlowSoft", "1", CVAR_ARCHIVE_ND );
	r_DynamicGlowWidth = ri.Cvar_Get( "r_DynamicGlowWidth", "320", CVAR_ARCHIVE_ND | CVAR_LATCH );
	r_DynamicGlowHeight = ri.Cvar_Get( "r_DynamicGlowHeight", "240", CVAR_ARCHIVE_ND | CVAR_LATCH );

	// The vanilla Ghoul2 core's cvars (vanilla names/defaults) and model
	// registry.
	G2Core_Init();
	G2Core_RestoreGhoul2Instances();

	R_ImageLoader_Init();
	R_InitFonts();
	// rd-common's noise table, for `rgbGen/alphaGen wave noise` (VK_EvalStageWave).
	R_NoiseInit();
	// Same one-time-at-startup call site as rd-vanilla's real R_Init
	// (tr_init.cpp) - see VK_InitWorldEffects' own declaration comment
	// (tr_local.h) for why this isn't tied to map load/unload instead.
	VK_InitWorldEffects();

	vk.whiteImage = VK_CreateSolidImage( "*white", 255, 255, 255, 255 );
	vk.images.push_back( vk.whiteImage );
	vk.imagesByName[vk.whiteImage->name] = 0;

	vk.transparentImage = VK_CreateSolidImage( "*transparent", 0, 0, 0, 0 );
	vk.images.push_back( vk.transparentImage );
	vk.imagesByName[vk.transparentImage->name] = (qhandle_t)( vk.images.size() - 1 );

	// Handle 2 is vanilla's internal distortion marker shader
	// (tr.distortionShader, CreateInternalShaders), and cgame uses the
	// number itself: a cloaked character gets customShader = 2
	// (cg_players.cpp). Its surfaces only mark the stencil; see
	// VK_DrawDistortionFill.
	image_t *distortionMarker = new image_t( *vk.transparentImage );
	distortionMarker->name = "internal_distortion";
	distortionMarker->alias = true;
	vk.images.push_back( distortionMarker );
	assert( vk.images.size() - 1 == VK_DISTORTION_SHADER_HANDLE );

	ri.Printf( PRINT_ALL, "rd-vulkan: initialized on %s (%dx%d)\n",
		vk.physicalDeviceProps.deviceName, vk.glConfig.vidWidth, vk.glConfig.vidHeight );

	// After a vid_restart: the game's Ghoul2 instances still hold the
	// previous renderer's model handles.
	VK_ReplayModelRegistrations();
}

void VK_Shutdown( qboolean destroyWindow, qboolean restarting )
{
	// CL_FlushMemory() (client/cl_main.cpp) calls re.Shutdown(qfalse, qfalse)
	// - "don't destroy window or context" - on every map load, expecting a
	// GL-style soft restart where the window/context survive and
	// RE_BeginRegistration's later R_Init() (rd-vanilla) or no-op
	// (rd-vulkan) call cheaply rebuilds internal state. This renderer has no
	// equivalent notion of "recreate everything except the window" - tearing
	// down the VkDevice/VkInstance here when destroyWindow is false would
	// invalidate them with nothing to recreate them (RE_BeginRegistration
	// doesn't call R_Init again), crashing on the next texture registration.
	// So: only do a real teardown when the window itself is going away.
	if ( !destroyWindow )
	{
		return;
	}

	if ( vk.device )
	{
		vkDeviceWaitIdle( vk.device );
	}

	VK_ShutdownImages();
	VK_DestroyReadbackImage();
	VK_ShutdownGhoul2Models( restarting != qfalse );
	VK_ShutdownWorld();
	VK_ShutdownWorldEffects();

	if ( vk.worldPipeline ) vkDestroyPipeline( vk.device, vk.worldPipeline, nullptr );
	if ( vk.skyPipeline ) vkDestroyPipeline( vk.device, vk.skyPipeline, nullptr );
	if ( vk.worldPipelineAlpha ) vkDestroyPipeline( vk.device, vk.worldPipelineAlpha, nullptr );
	if ( vk.worldPipelineAdditive ) vkDestroyPipeline( vk.device, vk.worldPipelineAdditive, nullptr );
	if ( vk.worldPipelineAlphaDepthWrite ) vkDestroyPipeline( vk.device, vk.worldPipelineAlphaDepthWrite, nullptr );
	if ( vk.worldPipelineCulled ) vkDestroyPipeline( vk.device, vk.worldPipelineCulled, nullptr );
	for ( auto &entry : s_worldStagePipelines )
	{
		vkDestroyPipeline( vk.device, entry.second, nullptr );
	}
	s_worldStagePipelines.clear();
	if ( vk.worldVertModule ) vkDestroyShaderModule( vk.device, vk.worldVertModule, nullptr );
	if ( vk.worldFragModule ) vkDestroyShaderModule( vk.device, vk.worldFragModule, nullptr );
	vk.worldVertModule = VK_NULL_HANDLE;
	vk.worldFragModule = VK_NULL_HANDLE;
	if ( vk.dlightVertModule ) vkDestroyShaderModule( vk.device, vk.dlightVertModule, nullptr );
	if ( vk.dlightFragModule ) vkDestroyShaderModule( vk.device, vk.dlightFragModule, nullptr );
	vk.dlightVertModule = VK_NULL_HANDLE;
	vk.dlightFragModule = VK_NULL_HANDLE;
	if ( vk.stylesVertModule ) vkDestroyShaderModule( vk.device, vk.stylesVertModule, nullptr );
	if ( vk.stylesFragModule ) vkDestroyShaderModule( vk.device, vk.stylesFragModule, nullptr );
	vk.stylesVertModule = VK_NULL_HANDLE;
	vk.stylesFragModule = VK_NULL_HANDLE;
	if ( vk.worldPipelineAlphaCulled ) vkDestroyPipeline( vk.device, vk.worldPipelineAlphaCulled, nullptr );
	if ( vk.worldPipelineAdditiveCulled ) vkDestroyPipeline( vk.device, vk.worldPipelineAdditiveCulled, nullptr );
	if ( vk.worldPipelineAlphaDepthWriteCulled ) vkDestroyPipeline( vk.device, vk.worldPipelineAlphaDepthWriteCulled, nullptr );
	for ( VkPipeline pipeline : vk.worldPipelineDepth )
	{
		if ( pipeline ) vkDestroyPipeline( vk.device, pipeline, nullptr );
	}
	for ( VkPipeline pipeline : vk.worldPipelinesUntested )
	{
		if ( pipeline ) vkDestroyPipeline( vk.device, pipeline, nullptr );
	}
	if ( vk.worldPipelineLayout ) vkDestroyPipelineLayout( vk.device, vk.worldPipelineLayout, nullptr );
	if ( vk.worldSampler ) vkDestroySampler( vk.device, vk.worldSampler, nullptr );
	if ( vk.worldSamplerClamp ) vkDestroySampler( vk.device, vk.worldSamplerClamp, nullptr );
	if ( vk.worldSamplerNoMip ) vkDestroySampler( vk.device, vk.worldSamplerNoMip, nullptr );
	if ( vk.worldSamplerClampNoMip ) vkDestroySampler( vk.device, vk.worldSamplerClampNoMip, nullptr );
	if ( vk.ghoul2DescriptorPool ) vkDestroyDescriptorPool( vk.device, vk.ghoul2DescriptorPool, nullptr );
	if ( vk.worldDescriptorPool ) vkDestroyDescriptorPool( vk.device, vk.worldDescriptorPool, nullptr );
	if ( vk.worldDescriptorSetLayout ) vkDestroyDescriptorSetLayout( vk.device, vk.worldDescriptorSetLayout, nullptr );
	if ( vk.styleDescriptorSetLayout ) vkDestroyDescriptorSetLayout( vk.device, vk.styleDescriptorSetLayout, nullptr );
	vk.styleDescriptorSetLayout = VK_NULL_HANDLE;

	VK_ShutdownDebug();
	if ( vk.polyPipeline ) vkDestroyPipeline( vk.device, vk.polyPipeline, nullptr );
	if ( vk.polyPipelineAdditive ) vkDestroyPipeline( vk.device, vk.polyPipelineAdditive, nullptr );
	if ( vk.polyPipelineOpaque ) vkDestroyPipeline( vk.device, vk.polyPipelineOpaque, nullptr );
	for ( auto &entry : s_polyStagePipelines )
	{
		vkDestroyPipeline( vk.device, entry.second, nullptr );
	}
	s_polyStagePipelines.clear();
	if ( s_polyVertModule ) { vkDestroyShaderModule( vk.device, s_polyVertModule, nullptr ); s_polyVertModule = VK_NULL_HANDLE; }
	if ( s_glowBlurVertModule ) { vkDestroyShaderModule( vk.device, s_glowBlurVertModule, nullptr ); s_glowBlurVertModule = VK_NULL_HANDLE; }
	if ( s_glowBlurFragModule ) { vkDestroyShaderModule( vk.device, s_glowBlurFragModule, nullptr ); s_glowBlurFragModule = VK_NULL_HANDLE; }
	if ( s_gammaFragModule ) { vkDestroyShaderModule( vk.device, s_gammaFragModule, nullptr ); s_gammaFragModule = VK_NULL_HANDLE; }
	if ( s_glowBlurLayout ) { vkDestroyPipelineLayout( vk.device, s_glowBlurLayout, nullptr ); s_glowBlurLayout = VK_NULL_HANDLE; }
	if ( s_polyFragModule ) { vkDestroyShaderModule( vk.device, s_polyFragModule, nullptr ); s_polyFragModule = VK_NULL_HANDLE; }
	if ( vk.polyPipelineLayout ) vkDestroyPipelineLayout( vk.device, vk.polyPipelineLayout, nullptr );
	VK_DestroyStreamBuffers( vk.polyStream );
	VK_DestroyStreamBuffers( vk.weatherStream );
	VK_DestroyStreamBuffers( vk.spriteStream );
	VK_DestroyStreamBuffers( vk.flareStream );
	VK_ShutdownFlareQueries();

	if ( vk.depthImageView ) vkDestroyImageView( vk.device, vk.depthImageView, nullptr );
	if ( vk.depthImage ) vkDestroyImage( vk.device, vk.depthImage, nullptr );
	if ( vk.depthImageMemory ) vkFreeMemory( vk.device, vk.depthImageMemory, nullptr );

	VK_DestroyStreamBuffers( vk.uiStream );
	VK_SelectFrameStreamBuffers( 0 );
	if ( vk.uiSampler ) vkDestroySampler( vk.device, vk.uiSampler, nullptr );
	if ( vk.uiSamplerMip ) vkDestroySampler( vk.device, vk.uiSamplerMip, nullptr );
	for ( VkSampler sampler : vk.plainSamplers )
	{
		if ( sampler ) vkDestroySampler( vk.device, sampler, nullptr );
	}
	if ( vk.uiPipeline ) vkDestroyPipeline( vk.device, vk.uiPipeline, nullptr );
	for ( auto &entry : s_uiStagePipelines )
	{
		vkDestroyPipeline( vk.device, entry.second, nullptr );
	}
	s_uiStagePipelines.clear();
	if ( s_uiVertModule ) { vkDestroyShaderModule( vk.device, s_uiVertModule, nullptr ); s_uiVertModule = VK_NULL_HANDLE; }
	if ( s_uiFragModule ) { vkDestroyShaderModule( vk.device, s_uiFragModule, nullptr ); s_uiFragModule = VK_NULL_HANDLE; }
	if ( vk.uiPipelineAdditive ) vkDestroyPipeline( vk.device, vk.uiPipelineAdditive, nullptr );
	if ( vk.uiPipelineOpaque ) vkDestroyPipeline( vk.device, vk.uiPipelineOpaque, nullptr );
	if ( vk.uiPipelineLayout ) vkDestroyPipelineLayout( vk.device, vk.uiPipelineLayout, nullptr );
	if ( vk.uiDescriptorPool ) vkDestroyDescriptorPool( vk.device, vk.uiDescriptorPool, nullptr );
	if ( vk.uiDescriptorSetLayout ) vkDestroyDescriptorSetLayout( vk.device, vk.uiDescriptorSetLayout, nullptr );

	for ( int i = 0; i < VK_FRAMES_IN_FLIGHT; i++ )
	{
		if ( vk.frames[i].inFlight ) vkDestroyFence( vk.device, vk.frames[i].inFlight, nullptr );
		if ( vk.frames[i].imageAvailable ) vkDestroySemaphore( vk.device, vk.frames[i].imageAvailable, nullptr );
		if ( vk.frames[i].commandPool ) vkDestroyCommandPool( vk.device, vk.frames[i].commandPool, nullptr );
	}

	for ( auto fb : vk.swapchainFramebuffers ) vkDestroyFramebuffer( vk.device, fb, nullptr );
	if ( vk.renderPass ) vkDestroyRenderPass( vk.device, vk.renderPass, nullptr );
	if ( vk.renderPassResume ) vkDestroyRenderPass( vk.device, vk.renderPassResume, nullptr );
	for ( auto view : vk.swapchainImageViews ) vkDestroyImageView( vk.device, view, nullptr );
	for ( auto sem : vk.swapchainRenderFinished ) vkDestroySemaphore( vk.device, sem, nullptr );
	vk.swapchainRenderFinished.clear();
	if ( vk.swapchain ) vkDestroySwapchainKHR( vk.device, vk.swapchain, nullptr );
	if ( vk.device ) vkDestroyDevice( vk.device, nullptr );
	if ( vk.surface ) vkDestroySurfaceKHR( vk.instance, vk.surface, nullptr );

	if ( vk.debugMessenger )
	{
		auto destroyDebugUtils = (PFN_vkDestroyDebugUtilsMessengerEXT)
			vkGetInstanceProcAddr( vk.instance, "vkDestroyDebugUtilsMessengerEXT" );
		if ( destroyDebugUtils ) destroyDebugUtils( vk.instance, vk.debugMessenger, nullptr );
	}
	if ( vk.instance ) vkDestroyInstance( vk.instance, nullptr );

	R_ShutdownFonts();

	if ( destroyWindow )
	{
		ri.WIN_Shutdown();
	}

	// frameSerial survives: per-frame bookkeeping (stream write positions,
	// skin slots) compares against the serial it last saw, and a renderer
	// library that stays loaded across vid_restart keeps that old value -
	// restarting the count at 0 could match it and reuse a stale position.
	const uint64_t frameSerial = vk.frameSerial;
	vk = vkGlobals_t();
	vk.frameSerial = frameSerial;
}

void RE_Shutdown( qboolean destroyWindow, qboolean restarting )
{
	// As rd-vanilla's RE_Shutdown: the game keeps its Ghoul2 instances
	// across a vid_restart, which unloads this module.
	if ( vk.registered && destroyWindow && restarting )
	{
		G2Core_SaveGhoul2Instances();
	}
	VK_Shutdown( destroyWindow, restarting );
}

void RE_BeginRegistration( glconfig_t *config )
{
	// Once per level load, after the server spawned it and before cgame
	// starts. rd-vanilla runs its whole R_Init here; this renderer keeps
	// everything but the last level's weather and scene. Without this it
	// went on snowing on every level after hoth2.
	VK_InitWorldEffects();
	RE_ClearScene();

	*config = vk.glConfig;
	vk.gameWidth = vk.glConfig.vidWidth;
	vk.gameHeight = vk.glConfig.vidHeight;
	vk.registered = qtrue;
}

// Everything below this point is 3D world/model rendering (tr_world.cpp,
// tr_model.cpp, the Ghoul2 core in g2core/). Entry points that are still
// stubs are safe no-ops rather than NULL; README.md lists them.

// Returning 0 ("failed to register") here isn't just "no model renders" -
// some game-side code (e.g. cg_main.cpp's misc_model_static spawning) treats
// a failed model registration as fatal (Com_Error(ERR_DROP, ...)), which
// aborts map loading entirely before RE_RenderScene ever gets a chance to
// draw the world. So a .md3 that fails to actually load (VK_LoadMD3Model
// returns 0 - bad ident/version, unreadable file, no drawable surfaces)
// still gets a fake non-zero handle, rather than propagating that failure -
// "never renders" is an acceptable outcome here, aborting map load over it
// is not. A file that doesn't exist at all is 0, as in vanilla (below).
//
// Real .md3 loading (VK_LoadMD3Model, tr_model.cpp) was added after this
// always-fake-handle stub turned out to be hiding an actual, confirmed
// rendering bug rather than just an intentionally-unimplemented one: vjun1's
// opening cutscene cockpit interior
// (models/map_objects/cinematics/raven_cockpit.md3) is exactly this kind of
// entity, and with every non-Ghoul2 RT_MODEL entity unconditionally skipped
// at draw time (see VK_DrawGhoul2Entities, tr_model.cpp), it silently never
// rendered at all - see README.md.
qhandle_t RE_RegisterModel( const char *name ) {
	// Inline BSP models, like rd-vanilla's R_LoadSubmodels "*N" model_t's.
	// A name that looks inline but isn't one of the map's (e.g. misc_bsp's
	// "*1-2" sub-instances) fails like vanilla's unknown model, which is
	// also what ends cgame's registration loop for them.
	if ( name && name[0] == '*' )
	{
		const int index = VK_BrushModelIndex( name );
		return index > 0 ? VK_BRUSH_MODEL_HANDLE_BASE + index : 0;
	}
	if ( !name || !name[0] )
	{
		return 0;
	}
	// Ghoul2 meshes and skeletons belong to the vanilla Ghoul2 core's own
	// registry (rd-vanilla's tr_model.cpp, g2core/): the handle is a real
	// vanilla model handle, which is what CGhoul2Info::mModel and
	// G2API_SetGhoul2ModelIndexes's model lists hold.
	if ( G2Core_IsCoreModelName( name ) )
	{
		return G2Core_RE_RegisterModel( name );
	}
	// Anything else is drawn here if it's an MD3 - vanilla goes by the
	// file's header, not its extension. A model file that doesn't exist, or
	// isn't a kind vanilla loads, is 0 as in vanilla, and cgame relies on
	// that: it registers a non-Ghoul2 character's "lower.mdr" first and
	// only falls back to "lower.md3" when that fails
	// (CG_RegisterClientModelname) - the training remote,
	// models/players/remote_sp. A fake non-zero handle here left the remote
	// with no model at all: invisible.
	if ( ri.FS_ReadFile( name, nullptr ) <= 0 )
	{
		return 0;
	}
	if ( !COM_CompareExtension( name, ".md3" ) )
	{
		void *buffer = nullptr;
		const long len = ri.FS_ReadFile( name, &buffer );
		const bool isMD3 = buffer && len >= 4 && *(const int *)buffer == MD3_IDENT;
		if ( buffer )
		{
			ri.FS_FreeFile( buffer );
		}
		if ( !isMD3 )
		{
			return 0;
		}
	}
	// An MD3 that exists but this renderer can't draw (no surface with a
	// usable shader) still gets the fake handle: vanilla would load it, and
	// cgame treats some failed registrations as fatal (see above).
	const int idx = VK_LoadMD3Model( name );
	return idx > 0 ? VK_STATIC_MODEL_HANDLE_BASE + idx : 1;
}
// Real implementation (tr_model.cpp: VK_RegisterSkin) - Ghoul2 humanoid
// models need it to resolve any texture at all, see VulkanSkin's comment in
// tr_model.cpp.
qhandle_t RE_RegisterSkin( const char *name ) { return (qhandle_t)VK_RegisterSkin( name ); }
// Real implementation (rd-vanilla's RE_GetAnimationCFG, tr_skin.cpp): reads
// a *.cfg file (a skeleton's own <name>.cfg, or its animation.cfg fallback)
// via the filesystem and copies its text into psDest. This was previously a
// stub that unconditionally reported "file not found" (returned 0 with no
// filesystem access at all) - which meant NPC_stats.cpp's
// G_ParseAnimationFile ALWAYS failed to parse every model's animation.cfg,
// so every animation_t entry in every knownAnimFileSets slot stayed at its
// zeroed-out init state (numFrames == 0) for the entire life of the process.
// bg_panimate.cpp's PM_SetAnimFinal checks exactly that
// (`animations[anim].numFrames==0`) before doing anything else and silently
// returns if it's true - so this one stub meant NPC_SetAnim's calls into
// PM_SetAnimFinal were a no-op for every character, every time, with no
// exceptions - the real root cause of "every character shows the same
// strange, non-gameplay pose in every screenshot" (see README.md's
// character-animation investigation section). rd-vanilla caches file contents by
// filename as a documented dev-mode hot-reload convenience, not something
// correctness depends on - not reproduced here since the caller
// (G_ParseAnimationFile) already only calls this once per distinct
// skeletonName per level via its own knownAnimFileSets lookup.
int RE_GetAnimationCFG( const char *psCFGFilename, char *psDest, int iDestSize )
{
	fileHandle_t f;
	long len = ri.FS_FOpenFileRead( psCFGFilename, &f, qfalse );
	if ( len <= 0 || !f )
	{
		return 0;
	}

	std::vector<char> buffer( (size_t)len + 1 );
	ri.FS_Read( buffer.data(), (int)len, f );
	buffer[(size_t)len] = '\0';
	ri.FS_FCloseFile( f );

	if ( psDest && iDestSize > 0 )
	{
		Q_strncpyz( psDest, buffer.data(), iDestSize );
	}
	return (int)strlen( buffer.data() );
}
// RE_LoadWorldMap/RE_RenderScene are real implementations in tr_world.cpp,
// RE_ClearScene/RE_AddRefEntityToScene in tr_model.cpp - not stubs, see
// README.md for exactly what they draw.
// Level-load bookkeeping is the vanilla Ghoul2 core's (rd-vanilla's
// tr_model.cpp): the level counter its model cache ages entries by, freeing
// Ghoul2 model binaries not used this level, and the end-of-load engine
// notifications (audio level-load end, music restart, clearing the engine's
// "already loading" flag).
void RE_RegisterMedia_LevelLoadBegin( const char *psMapName, ForceReload_e eForceReload, qboolean bAllowScreenDissolve )
{
	G2Core_RE_RegisterMedia_LevelLoadBegin( psMapName, eForceReload, bAllowScreenDissolve );
	vk.levelLoading = true;
}
void RE_RegisterMedia_LevelLoadEnd( void )
{
	G2Core_RE_RegisterMedia_LevelLoadEnd();	// dissolves from the last frame
	vk.levelLoading = false;
	vk.freeUnusedMedia = true;	// between two frames: RE_BeginFrame
}
int RE_RegisterMedia_GetLevel( void ) { return G2Core_RE_RegisterMedia_GetLevel(); }
qboolean RE_RegisterModels_LevelLoadEnd( qboolean bDeleteEverythingNotUsedThisLevel ) { return G2Core_RE_RegisterModels_LevelLoadEnd( bDeleteEverythingNotUsedThisLevel ); }
qboolean RE_RegisterImages_LevelLoadEnd( void ) { return qfalse; }
void RE_SetWorldVisData( const byte *vis ) { (void)vis; }
void RE_EndRegistration( void ) {}
// RE_AddLightToScene: tr_model.cpp, with the rest of the scene queue.
// RE_GetLighting: tr_world.cpp, with the light grid.
// Real formula ported directly from rd-vanilla's RB_RotatePic (tr_backend.cpp),
// not a guess: rotates a w*h quad by `a1` degrees around the pivot (x+w, y) -
// the same "one corner of the unrotated rect stays fixed" convention real
// vanilla uses (a1=0 reproduces RE_StretchPic's own 4 corners exactly, since
// vertex1 always lands on the pivot itself). Real callers: the seeker-missile
// lock-on warning wedges (cg_draw.cpp, CG_DrawRotatePic - 8 wedges stepped 45
// degrees apart) - only active while an actual seeker missile is tracking the
// player, a transient gameplay condition this renderer's fixed spawn-screenshot
// regression scenes never trigger, so this couldn't be verified via that
// harness; verified instead by exact formula match against the real source
// plus a clean warning-free build and full regression suite pass (no crashes,
// no visible change to any of the 4 fixed scenes, none of which call this).
void RE_DrawRotatePic( float x, float y, float w, float h, float s1, float t1, float s2, float t2, float a1, qhandle_t hShader )
{
	float angle = DEG2RAD( a1 );
	float c = cosf( angle );
	float s = sinf( angle );
	float tx = x + w;
	float ty = y;

	float v0x = c * -w + tx, v0y = s * -w + ty;
	float v1x = tx, v1y = ty;
	float v2x = -s * h + tx, v2y = c * h + ty;
	float v3x = c * -w - s * h + tx, v3y = s * -w + c * h + ty;

	VK_DrawQuad( v0x, v0y, s1, t1, v1x, v1y, s2, t1, v2x, v2y, s2, t2, v3x, v3y, s1, t2, hShader );
}
// Real formula ported directly from rd-vanilla's RB_RotatePic2
// (tr_backend.cpp) - rotates a w*h quad by `a1` degrees around its own
// *center* (x, y), unlike RE_DrawRotatePic's corner pivot above. Real
// callers: the Disruptor rifle's zoomed-scope overlay (cg_draw.cpp - the
// full-screen `disruptorInsert` reticle graphic, rotated by the current zoom
// level, plus a ring of small `disruptorInsertTick` ammo marks each rotated
// to face outward) - only active while actually zoomed in with that specific
// weapon equipped, again a transient gameplay state this renderer's fixed
// spawn-screenshot scenes never reach, so not directly screenshot-verified -
// same verification basis as RE_DrawRotatePic above (exact formula match,
// clean build, full regression suite unaffected).
void RE_DrawRotatePic2( float x, float y, float w, float h, float s1, float t1, float s2, float t2, float a1, qhandle_t hShader )
{
	float angle = DEG2RAD( a1 );
	float c = cosf( angle );
	float s = sinf( angle );
	float halfW = w * 0.5f;
	float halfH = h * 0.5f;

	float v0x = c * -halfW + -s * -halfH + x, v0y = s * -halfW + c * -halfH + y;
	float v1x = c * halfW + -s * -halfH + x, v1y = s * halfW + c * -halfH + y;
	float v2x = c * halfW + -s * halfH + x, v2y = s * halfW + c * halfH + y;
	float v3x = c * -halfW + -s * halfH + x, v3y = s * -halfW + c * halfH + y;

	VK_DrawQuad( v0x, v0y, s1, t1, v1x, v1y, s2, t1, v2x, v2y, s2, t2, v3x, v3y, s1, t2, hShader );
}
void RE_LAGoggles( void ) { VK_SetLAGoggles(); }
// Not ported: rd-vanilla's queues an RC_SCISSOR for later 2D draws, but
// its only SP caller, cgame's CG_Scissor, is never called itself.
void RE_Scissor( float x, float y, float w, float h ) { (void)x; (void)y; (void)w; (void)h; }
// rd-vanilla's RE_UploadCinematic (tr_draw.cpp): a cinematic's new frame
// into its scratch image - only when it changed, except for the first frame.
void RE_UploadCinematic( int cols, int rows, const byte *data, int client, qboolean dirty )
{
	static bool s_uploaded[16];
	if ( client < 0 || client >= 16 )
	{
		return;
	}
	if ( dirty || !s_uploaded[client] )
	{
		VK_UpdateScratchImage( client, cols, rows, data );
		s_uploaded[client] = true;
	}
}

// rd-vanilla's RE_StretchRaw (tr_draw.cpp): full-screen cinematics (intro
// logos, cutscene videos) - upload the frame, then draw it as an opaque 2D
// quad in the 640x480 virtual screen, untinted.
void RE_DrawStretchRaw( int x, int y, int w, int h, int cols, int rows, const byte *data, int client, qboolean dirty )
{
	if ( client < 0 || client >= 16 )
	{
		return;
	}
	vk.videoDrawn = true; // see VK_LastFrameWanted
	RE_UploadCinematic( cols, rows, data, client, dirty );
	const qhandle_t handle = VK_GetScratchHandle( client );
	float savedColor[4];
	memcpy( savedColor, vk.drawColor, sizeof( savedColor ) );
	vk.drawColor[0] = vk.drawColor[1] = vk.drawColor[2] = vk.drawColor[3] = 1.0f;
	VK_DrawQuad( (float)x, (float)y, 0.0f, 0.0f, (float)( x + w ), (float)y, 1.0f, 0.0f,
		(float)( x + w ), (float)( y + h ), 1.0f, 1.0f, (float)x, (float)( y + h ), 0.0f, 1.0f, handle );
	memcpy( vk.drawColor, savedColor, sizeof( savedColor ) );
}
// rd-vanilla's RE_TempRawImage_ReadFromFile (tr_draw.cpp): raw pixels of an
// image file, box-filtered to *piWidth x *piHeight when pbReSampleBuffer is
// given. The server uses it for a savegame's screenshot when there is none
// to take yet (an auto-save before the level is drawn): levelshots/<map>.
// RE_TempRawImage_CleanUp frees the loaded picture afterwards.
static byte *s_tempRawPic = nullptr;

static byte *VK_ReSampleRawImage( byte *pbLoadedPic, int iLoadedWidth, int iLoadedHeight,
	byte *pbReSampleBuffer, int *piWidth, int *piHeight )
{
	if ( pbReSampleBuffer == NULL || ( iLoadedWidth == *piWidth && iLoadedHeight == *piHeight ) )
	{
		*piWidth = iLoadedWidth;
		*piHeight = iLoadedHeight;
		return pbLoadedPic;
	}
	const float fXStep = (float)iLoadedWidth / (float)*piWidth;
	const float fYStep = (float)iLoadedHeight / (float)*piHeight;
	const int iTotPixelsPerDownSample = (int)ceil( fXStep ) * (int)ceil( fYStep );
	byte *pbDst = pbReSampleBuffer;
	for ( int y = 0; y < *piHeight; y++ )
	{
		for ( int x = 0; x < *piWidth; x++ )
		{
			int r = 0, g = 0, b = 0;
			for ( float yy = (float)y * fYStep; yy < (float)( y + 1 ) * fYStep; yy += 1 )
			{
				for ( float xx = (float)x * fXStep; xx < (float)( x + 1 ) * fXStep; xx += 1 )
				{
					const byte *pbSrc = pbLoadedPic + 4 * ( ( (int)yy * iLoadedWidth ) + (int)xx );
					r += pbSrc[0];
					g += pbSrc[1];
					b += pbSrc[2];
				}
			}
			pbDst[0] = r / iTotPixelsPerDownSample;
			pbDst[1] = g / iTotPixelsPerDownSample;
			pbDst[2] = b / iTotPixelsPerDownSample;
			pbDst[3] = 255;
			pbDst += 4;
		}
	}
	return pbReSampleBuffer;
}

void RE_TempRawImage_CleanUp( void )
{
	if ( s_tempRawPic )
	{
		R_Free( s_tempRawPic );
		s_tempRawPic = nullptr;
	}
}

byte *RE_TempRawImage_ReadFromFile( const char *psLocalFilename, int *piWidth, int *piHeight, byte *pbReSampleBuffer, qboolean qbVertFlip )
{
	RE_TempRawImage_CleanUp();

	byte *pbReturn = NULL;
	if ( psLocalFilename && piWidth && piHeight )
	{
		int iLoadedWidth, iLoadedHeight;
		R_LoadImage( psLocalFilename, &s_tempRawPic, &iLoadedWidth, &iLoadedHeight );
		if ( s_tempRawPic )
		{
			pbReturn = VK_ReSampleRawImage( s_tempRawPic, iLoadedWidth, iLoadedHeight, pbReSampleBuffer, piWidth, piHeight );
		}
	}
	if ( pbReturn && qbVertFlip )
	{
		unsigned int *pSrcLine = (unsigned int *)pbReturn;
		unsigned int *pDstLine = (unsigned int *)pbReturn + ( *piHeight * *piWidth ) - *piWidth;
		for ( int iLineCount = 0; iLineCount < *piHeight / 2; iLineCount++ )
		{
			for ( int x = 0; x < *piWidth; x++ )
			{
				const unsigned int l = pSrcLine[x];
				pSrcLine[x] = pDstLine[x];
				pDstLine[x] = l;
			}
			pSrcLine += *piWidth;
			pDstLine -= *piWidth;
		}
	}
	return pbReturn;
}
void R_LerpTag( orientation_t *tag, qhandle_t model, int startFrame, int endFrame, float frac, const char *tagName )
{
	if ( !VK_LerpModelTag( model, startFrame, endFrame, frac, tagName, tag ) )
	{
		AxisClear( tag->axis );
		VectorClear( tag->origin );
	}
}
void R_ModelBounds( qhandle_t model, vec3_t mins, vec3_t maxs )
{
	if ( VK_ModelBounds( model, mins, maxs ) || VK_BrushModelBounds( model, mins, maxs ) )
	{
		return;
	}
	// Real vanilla's own fallback for anything it can't resolve either
	// (a genuine Ghoul2 handle, the generic "1" placeholder, ...) - see
	// VK_ModelBounds's own comment for why zero is correct here, not just
	// convenient.
	VectorClear( mins );
	VectorClear( maxs );
}
void RE_GetLightStyle( int style, color4ub_t color ) { VK_GetLightStyle( style, color ); }
// Stored for light grid sampling (VK_SetEntityLightingPush, tr_world.cpp),
// like rd-vanilla's styleColors.
void RE_SetLightStyle( int style, int color ) { VK_SetLightStyle( style, color ); }
// Real implementation - tr_weather.cpp. See that file's own header comment
// and tr_local.h's declarations for the full picture (a scoped port of
// rd-vanilla's real tr_WorldEffects.cpp).
void R_WorldEffectCommand( const char *command ) { VK_WorldEffectCommand( command ); }
void RE_GetModelBounds( refEntity_t *refEnt, vec3_t bounds1, vec3_t bounds2 )
{
	if ( !refEnt || !VK_ModelFrameBounds( refEnt->hModel, refEnt->frame, bounds1, bounds2 ) )
	{
		VectorClear( bounds1 );
		VectorClear( bounds2 );
	}
}
// Real rd-vanilla's RE_SVModelInit resets tr.numModels - the shared handle
// space G_ParseAnimFileSet's cineGLAIndex == normalGLAIndex+1 check relies
// on - and SV_SpawnServer calls it once per level, after the previous level
// is torn down and before SV_InitGameProgs runs the new level's GLA
// precache. That's exactly when this renderer's separate anim-handle
// numbering must restart too: resetting any later (e.g. from the client's
// RE_LoadWorldMap) wipes handles the game already registered for this map.
void RE_SVModelInit( void ) { G2Core_SVModelInit(); }
void R_InitWorldEffects( void ) { VK_InitWorldEffects(); }
void R_ClearStuffToStopGhoul2CrashingThings( void ) { G2Core_ClearStuffToStopGhoul2CrashingThings(); }
// cgame's cgi_R_SetRefractProp writes these (vanilla's tr_shadows.cpp
// values and defaults); VK_DrawDistortionFill reads them.
float vk_distortionAlpha = 1.0f;		// opaque
float vk_distortionStretch = 0.0f;		// no stretch override
qboolean vk_distortionPrePost = qfalse;	// capture before the post-render phase
qboolean vk_distortionNegate = qfalse;	// negative blend mode
float *get_tr_distortionAlpha( void ) { return &vk_distortionAlpha; }
float *get_tr_distortionStretch( void ) { return &vk_distortionStretch; }
qboolean *get_tr_distortionPrePost( void ) { return &vk_distortionPrePost; }
qboolean *get_tr_distortionNegate( void ) { return &vk_distortionNegate; }
bool R_GetWindVector( vec3_t windVector, vec3_t atPoint ) { return VK_GetWindVector( windVector, atPoint ); }
bool R_GetWindGusting( vec3_t atpoint ) { return VK_GetWindGusting( atpoint ); }
bool R_IsOutside( vec3_t pos ) { return VK_IsOutside( pos ); }
float R_IsOutsideCausingPain( vec3_t pos ) { return VK_IsOutsideCausingPain( pos ); }
float R_GetChanceOfSaberFizz( void ) { return VK_GetChanceOfSaberFizz(); }
bool R_IsShaking( vec3_t pos ) { return VK_IsShaking( pos ); }
void R_AddWeatherZone( vec3_t mins, vec3_t maxs ) { VK_AddWeatherZone( mins, maxs ); }
bool R_SetTempGlobalFogColor( vec3_t color ) { return VK_SetTempGlobalFogColor( color ); }
// Real implementation - tr_world.cpp's VK_SetRangedFog. See that function's
// own declaration comment (tr_local.h) for what "ranged fog" is and why
// it's implemented but unverified against this renderer's own test maps.
void RE_SetRangedFog( float dist ) { VK_SetRangedFog( dist ); }

void R_ScreenShot_f( void );
void R_ScreenShotPNG_f( void );
void R_ScreenShotTGA_f( void );

// ============================================================================
// Ghoul2 - every G2API_* entry point, and TheGhoul2InfoArray, is rd-vanilla's
// own code, compiled unmodified into this renderer (g2core/, see
// rd-vulkan/README.md "The vanilla Ghoul2 core"). The declarations below are
// the ones rd-vanilla's tr_init.cpp uses for its export table too.
// ============================================================================
#include "../ghoul2/G2.h"
extern void G2API_AnimateG2Models(CGhoul2Info_v &ghoul2, int AcurrentTime,CRagDollUpdateParams *params);
extern qboolean G2API_GetRagBonePos(CGhoul2Info_v &ghoul2, const char *boneName, vec3_t pos, vec3_t entAngles, vec3_t entPos, vec3_t entScale);
extern qboolean G2API_RagEffectorKick(CGhoul2Info_v &ghoul2, const char *boneName, vec3_t velocity);
extern qboolean G2API_RagForceSolve(CGhoul2Info_v &ghoul2, qboolean force);
extern qboolean G2API_SetBoneIKState(CGhoul2Info_v &ghoul2, int time, const char *boneName, int ikState, sharedSetBoneIKStateParams_t *params);
extern qboolean G2API_IKMove(CGhoul2Info_v &ghoul2, int time, sharedIKMoveParams_t *params);
extern qboolean G2API_RagEffectorGoal(CGhoul2Info_v &ghoul2, const char *boneName, vec3_t pos);
extern qboolean G2API_RagPCJGradientSpeed(CGhoul2Info_v &ghoul2, const char *boneName, const float speed);
extern qboolean G2API_RagPCJConstraint(CGhoul2Info_v &ghoul2, const char *boneName, vec3_t min, vec3_t max);
extern void G2API_SetRagDoll(CGhoul2Info_v &ghoul2,CRagDollParams *parms);
extern IGhoul2InfoArray &TheGhoul2InfoArray();

typedef struct
{
	const char *cmd;
	xcommand_t func;
} consoleCommand_t;

static consoleCommand_t commands[] = {
	{ "screenshot", R_ScreenShot_f },
	{ "screenshot_png", R_ScreenShotPNG_f },
	{ "screenshot_tga", R_ScreenShotTGA_f },
};
static const size_t numCommands = ARRAY_LEN( commands );

extern "C" Q_EXPORT refexport_t *QDECL GetRefAPI( int apiVersion, refimport_t *refimp )
{
	static refexport_t re;

	ri = *refimp;
	memset( &re, 0, sizeof( re ) );

	if ( apiVersion != REF_API_VERSION )
	{
		ri.Printf( PRINT_ALL, "rd-vulkan: Mismatched REF_API_VERSION: expected %i, got %i\n", REF_API_VERSION, apiVersion );
		return NULL;
	}

	R_Init();

	for ( size_t i = 0; i < numCommands; i++ )
	{
		ri.Cmd_AddCommand( commands[i].cmd, commands[i].func );
	}

	re.Shutdown = RE_Shutdown;
	re.BeginRegistration = RE_BeginRegistration;
	re.RegisterModel = RE_RegisterModel;
	re.RegisterSkin = RE_RegisterSkin;
	re.GetAnimationCFG = RE_GetAnimationCFG;
	re.RegisterShader = RE_RegisterShader;
	re.RegisterShaderNoMip = RE_RegisterShaderNoMip;
	re.LoadWorld = RE_LoadWorldMap;
	re.R_LoadImage = R_LoadImage;
	re.RegisterMedia_LevelLoadBegin = RE_RegisterMedia_LevelLoadBegin;
	re.RegisterMedia_LevelLoadEnd = RE_RegisterMedia_LevelLoadEnd;
	re.RegisterMedia_GetLevel = RE_RegisterMedia_GetLevel;
	re.RegisterModels_LevelLoadEnd = RE_RegisterModels_LevelLoadEnd;
	re.RegisterImages_LevelLoadEnd = RE_RegisterImages_LevelLoadEnd;
	re.SetWorldVisData = RE_SetWorldVisData;
	re.EndRegistration = RE_EndRegistration;
	re.ClearScene = RE_ClearScene;
	re.AddRefEntityToScene = RE_AddRefEntityToScene;
	re.AddPolyToScene = RE_AddPolyToScene;
	re.AddLightToScene = RE_AddLightToScene;
	re.RenderScene = RE_RenderScene;
	re.GetLighting = RE_GetLighting;
	re.SetColor = RE_SetColor;
	re.DrawStretchPic = RE_StretchPic;
	re.DrawRotatePic = RE_DrawRotatePic;
	re.DrawRotatePic2 = RE_DrawRotatePic2;
	re.LAGoggles = RE_LAGoggles;
	re.Scissor = RE_Scissor;
	re.DrawStretchRaw = RE_DrawStretchRaw;
	re.UploadCinematic = RE_UploadCinematic;
	re.BeginFrame = RE_BeginFrame;
	re.EndFrame = RE_EndFrame;
	re.ProcessDissolve = RE_ProcessDissolve;
	re.InitDissolve = RE_InitDissolve;
	re.GetScreenShot = RE_GetScreenShot;
	re.TempRawImage_ReadFromFile = RE_TempRawImage_ReadFromFile;
	re.TempRawImage_CleanUp = RE_TempRawImage_CleanUp;
	re.MarkFragments = R_MarkFragments;
	re.LerpTag = R_LerpTag;
	re.ModelBounds = R_ModelBounds;
	re.GetLightStyle = RE_GetLightStyle;
	re.SetLightStyle = RE_SetLightStyle;
	re.GetBModelVerts = RE_GetBModelVerts;
	re.WorldEffectCommand = R_WorldEffectCommand;
	re.GetModelBounds = RE_GetModelBounds;
	re.SVModelInit = RE_SVModelInit;

	re.RegisterFont = RE_RegisterFont;
	re.Font_HeightPixels = RE_Font_HeightPixels;
	re.Font_StrLenPixels = RE_Font_StrLenPixels;
	re.Font_DrawString = RE_Font_DrawString;
	re.Font_StrLenChars = RE_Font_StrLenChars;
	re.Language_IsAsian = Language_IsAsian;
	re.Language_UsesSpaces = Language_UsesSpaces;
	re.AnyLanguage_ReadCharFromString = AnyLanguage_ReadCharFromString;

	re.R_InitWorldEffects = R_InitWorldEffects;
	re.R_ClearStuffToStopGhoul2CrashingThings = R_ClearStuffToStopGhoul2CrashingThings;
	re.R_inPVS = R_inPVS;

	re.tr_distortionAlpha = get_tr_distortionAlpha;
	re.tr_distortionStretch = get_tr_distortionStretch;
	re.tr_distortionPrePost = get_tr_distortionPrePost;
	re.tr_distortionNegate = get_tr_distortionNegate;

	re.GetWindVector = R_GetWindVector;
	re.GetWindGusting = R_GetWindGusting;
	re.IsOutside = R_IsOutside;
	re.IsOutsideCausingPain = R_IsOutsideCausingPain;
	re.GetChanceOfSaberFizz = R_GetChanceOfSaberFizz;
	re.IsShaking = R_IsShaking;
	re.AddWeatherZone = R_AddWeatherZone;
	re.SetTempGlobalFogColor = R_SetTempGlobalFogColor;
	re.SetRangedFog = RE_SetRangedFog;

	re.TheGhoul2InfoArray = TheGhoul2InfoArray;

#ifdef JK2_MODE
	// JK2's save-game screenshot (sv_savegame.cpp) - rd-common's JPEG code,
	// as rd-vanilla.
	re.SaveJPGToBuffer = RE_SaveJPGToBuffer;
	re.LoadJPGFromBuffer = LoadJPGFromBuffer;
#endif

#define G2EX(x)	re.G2API_##x = G2API_##x
	G2EX(AddSkinGore);
	G2EX(ClearSkinGore);

	G2EX(AddBolt);
	G2EX(AddBoltSurfNum);
	G2EX(AddSurface);
	G2EX(AnimateG2Models);
	G2EX(AttachEnt);
	G2EX(AttachG2Model);
	G2EX(CollisionDetect);
	G2EX(CleanGhoul2Models);
	G2EX(CopyGhoul2Instance);
	G2EX(DetachEnt);
	G2EX(DetachG2Model);
	G2EX(GetAnimFileName);
	G2EX(GetAnimFileNameIndex);
	G2EX(GetAnimFileInternalNameIndex);
	G2EX(GetAnimIndex);
	G2EX(GetAnimRange);
	G2EX(GetAnimRangeIndex);
	G2EX(GetBoneAnim);
	G2EX(GetBoneAnimIndex);
	G2EX(GetBoneIndex);
	G2EX(GetBoltMatrix);
	G2EX(GetGhoul2ModelFlags);
	G2EX(GetGLAName);
	G2EX(GetParentSurface);
	G2EX(GetRagBonePos);
	G2EX(GetSurfaceIndex);
	G2EX(GetSurfaceName);
	G2EX(GetSurfaceRenderStatus);
	G2EX(GetTime);
	G2EX(GiveMeVectorFromMatrix);
	G2EX(HaveWeGhoul2Models);
	G2EX(IKMove);
	G2EX(InitGhoul2Model);
	G2EX(IsPaused);
	G2EX(ListBones);
	G2EX(ListSurfaces);
	G2EX(LoadGhoul2Models);
	G2EX(LoadSaveCodeDestructGhoul2Info);
	G2EX(PauseBoneAnim);
	G2EX(PauseBoneAnimIndex);
	G2EX(PrecacheGhoul2Model);
	G2EX(RagEffectorGoal);
	G2EX(RagEffectorKick);
	G2EX(RagForceSolve);
	G2EX(RagPCJConstraint);
	G2EX(RagPCJGradientSpeed);
	G2EX(RemoveBolt);
	G2EX(RemoveBone);
	G2EX(RemoveGhoul2Model);
	G2EX(RemoveSurface);
	G2EX(SaveGhoul2Models);
	G2EX(SetAnimIndex);
	G2EX(SetBoneAnim);
	G2EX(SetBoneAnimIndex);
	G2EX(SetBoneAngles);
	G2EX(SetBoneAnglesIndex);
	G2EX(SetBoneAnglesMatrix);
	G2EX(SetBoneIKState);
	G2EX(SetGhoul2ModelFlags);
	G2EX(SetGhoul2ModelIndexes);
	G2EX(SetLodBias);
	G2EX(SetNewOrigin);
	G2EX(SetRagDoll);
	G2EX(SetRootSurface);
	G2EX(SetShader);
	G2EX(SetSkin);
	G2EX(SetSurfaceOnOff);
	G2EX(SetTime);
	G2EX(StopBoneAnim);
	G2EX(StopBoneAnimIndex);
	G2EX(StopBoneAngles);
	G2EX(StopBoneAnglesIndex);

#undef G2EX

	return &re;
}
