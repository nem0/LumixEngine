// Vulkan 1.3 backend for LumixEngine
#include "core/allocator.h"
#include "core/array.h"
#include "core/debug.h"
#include "core/hash.h"
#include "core/hash_map.h"
#include "core/log.h"
#include "core/math.h"
#include "core/os.h"
#include "core/path.h"
#include "core/profiler.h"
#include "core/string.h"
#include "core/sync.h"
#include "core/tag_allocator.h"
#include "renderer/gpu/gpu.h"

#if defined(__linux__)
	#define VK_USE_PLATFORM_XLIB_KHR
	#include <dlfcn.h>
#elif defined(_WIN32)
	#define VK_USE_PLATFORM_WIN32_KHR
	#define WIN32_LEAN_AND_MEAN
	#define NOCRYPT
	#include <windows.h>
	#include <objbase.h>
	#undef TRANSPARENT
	#undef ERROR
	#undef min
	#undef max
#endif

#define VK_NO_PROTOTYPES
#include "vulkan/vulkan.h"

#if defined(_WIN32)
	#include "dxc/include/dxcapi.h"
#endif

#include <string.h>

// Dynamic Vulkan function table (loaded from vulkan-1.dll / libvulkan.so.1 at runtime, no Vulkan SDK needed)
#define VK_GLOBAL_FUNCS(X) \
	X(vkCreateInstance) \
	X(vkEnumerateInstanceExtensionProperties) \
	X(vkEnumerateInstanceLayerProperties)

#if defined(_WIN32)
	#define VK_PLATFORM_INSTANCE_FUNCS(X) X(vkCreateWin32SurfaceKHR)
#elif defined(__linux__)
	#define VK_PLATFORM_INSTANCE_FUNCS(X) X(vkCreateXlibSurfaceKHR)
#else
	#define VK_PLATFORM_INSTANCE_FUNCS(X)
#endif

#define VK_INSTANCE_FUNCS(X) \
	X(vkDestroyInstance) \
	X(vkEnumeratePhysicalDevices) \
	X(vkGetPhysicalDeviceProperties) \
	X(vkGetPhysicalDeviceProperties2) \
	X(vkGetPhysicalDeviceFeatures2) \
	X(vkGetPhysicalDeviceFormatProperties) \
	X(vkGetPhysicalDeviceMemoryProperties) \
	X(vkGetPhysicalDeviceQueueFamilyProperties) \
	X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
	X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
	X(vkGetPhysicalDeviceSurfacePresentModesKHR) \
	X(vkGetPhysicalDeviceSurfaceSupportKHR) \
	X(vkDestroySurfaceKHR) \
	X(vkCreateDevice) \
	X(vkGetDeviceProcAddr) \
	VK_PLATFORM_INSTANCE_FUNCS(X)

#define VK_DEVICE_FUNCS(X) \
	X(vkAcquireNextImageKHR) \
	X(vkAllocateCommandBuffers) \
	X(vkAllocateDescriptorSets) \
	X(vkAllocateMemory) \
	X(vkBeginCommandBuffer) \
	X(vkBindBufferMemory) \
	X(vkBindImageMemory) \
	X(vkCmdBeginQuery) \
	X(vkCmdBeginRendering) \
	X(vkCmdBindDescriptorSets) \
	X(vkCmdBindIndexBuffer) \
	X(vkCmdBindPipeline) \
	X(vkCmdBindVertexBuffers2) \
	X(vkCmdClearAttachments) \
	X(vkCmdCopyBuffer) \
	X(vkCmdCopyBufferToImage) \
	X(vkCmdCopyImage) \
	X(vkCmdCopyImageToBuffer) \
	X(vkCmdDispatch) \
	X(vkCmdDraw) \
	X(vkCmdDrawIndexed) \
	X(vkCmdDrawIndexedIndirect) \
	X(vkCmdEndQuery) \
	X(vkCmdEndRendering) \
	X(vkCmdPipelineBarrier2) \
	X(vkCmdSetScissor) \
	X(vkCmdSetViewport) \
	X(vkCmdWriteTimestamp) \
	X(vkCreateBuffer) \
	X(vkCreateCommandPool) \
	X(vkCreateComputePipelines) \
	X(vkCreateDescriptorPool) \
	X(vkCreateDescriptorSetLayout) \
	X(vkCreateFence) \
	X(vkCreateGraphicsPipelines) \
	X(vkCreateImage) \
	X(vkCreateImageView) \
	X(vkCreatePipelineCache) \
	X(vkCreatePipelineLayout) \
	X(vkCreateQueryPool) \
	X(vkCreateSampler) \
	X(vkCreateSemaphore) \
	X(vkCreateShaderModule) \
	X(vkCreateSwapchainKHR) \
	X(vkDestroyBuffer) \
	X(vkDestroyCommandPool) \
	X(vkDestroyDescriptorPool) \
	X(vkDestroyDescriptorSetLayout) \
	X(vkDestroyDevice) \
	X(vkDestroyFence) \
	X(vkDestroyImage) \
	X(vkDestroyImageView) \
	X(vkDestroyPipeline) \
	X(vkDestroyPipelineCache) \
	X(vkDestroyPipelineLayout) \
	X(vkDestroyQueryPool) \
	X(vkDestroySampler) \
	X(vkDestroySemaphore) \
	X(vkDestroyShaderModule) \
	X(vkDestroySwapchainKHR) \
	X(vkDeviceWaitIdle) \
	X(vkEndCommandBuffer) \
	X(vkFreeMemory) \
	X(vkGetBufferMemoryRequirements) \
	X(vkGetDeviceQueue) \
	X(vkGetFenceStatus) \
	X(vkGetImageMemoryRequirements) \
	X(vkGetPipelineCacheData) \
	X(vkGetQueryPoolResults) \
	X(vkGetSwapchainImagesKHR) \
	X(vkMapMemory) \
	X(vkQueuePresentKHR) \
	X(vkQueueSubmit) \
	X(vkResetCommandPool) \
	X(vkResetDescriptorPool) \
	X(vkResetFences) \
	X(vkResetQueryPool) \
	X(vkUnmapMemory) \
	X(vkUpdateDescriptorSets) \
	X(vkWaitForFences)

#define VK_DECL_FN(name) static PFN_##name name = nullptr;
static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
VK_GLOBAL_FUNCS(VK_DECL_FN)
VK_INSTANCE_FUNCS(VK_DECL_FN)
VK_DEVICE_FUNCS(VK_DECL_FN)
#undef VK_DECL_FN

#if defined(_WIN32)
	static HMODULE g_vk_lib = nullptr;
#else
	static void* g_vk_lib = nullptr;
#endif

static bool loadVulkanLoader() {
	if (vkGetInstanceProcAddr) return true;
	#if defined(_WIN32)
		g_vk_lib = LoadLibraryA("vulkan-1.dll");
		if (!g_vk_lib) return false;
		vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)GetProcAddress(g_vk_lib, "vkGetInstanceProcAddr");
	#else
		g_vk_lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
		if (!g_vk_lib) g_vk_lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
		if (!g_vk_lib) return false;
		vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(g_vk_lib, "vkGetInstanceProcAddr");
	#endif
	if (!vkGetInstanceProcAddr) return false;
	#define VK_LOAD_GLOBAL(name) name = (PFN_##name)vkGetInstanceProcAddr(nullptr, #name); if (!name) return false;
	VK_GLOBAL_FUNCS(VK_LOAD_GLOBAL)
	#undef VK_LOAD_GLOBAL
	return true;
}

static bool loadVulkanInstanceFuncs(VkInstance instance) {
	#define VK_LOAD_INST(name) name = (PFN_##name)vkGetInstanceProcAddr(instance, #name); if (!name) return false;
	VK_INSTANCE_FUNCS(VK_LOAD_INST)
	#undef VK_LOAD_INST
	return true;
}

static bool loadVulkanDeviceFuncs(VkDevice device) {
	#define VK_LOAD_DEV(name) name = (PFN_##name)vkGetDeviceProcAddr(device, #name); if (!name) return false;
	VK_DEVICE_FUNCS(VK_LOAD_DEV)
	#undef VK_LOAD_DEV
	return true;
}

static void unloadVulkanLoader() {
	if (g_vk_lib) {
		#if defined(_WIN32)
			FreeLibrary(g_vk_lib);
		#else
			dlclose(g_vk_lib);
		#endif
		g_vk_lib = nullptr;
	}
	vkGetInstanceProcAddr = nullptr;
}

namespace Lumix::gpu {

static constexpr u32 NUM_BACKBUFFERS = 2;
static constexpr u32 MAX_WINDOWS = 16;
static constexpr u32 UNIFORM_BLOCK_COUNT = 6;
static constexpr u32 MAX_SHADER_BUFFERS = 16;
static constexpr u32 MAX_COLOR_ATTACHMENTS = 8;
static constexpr u32 BUFFER_SCRATCH_SIZE = 8 * 1024 * 1024;
static constexpr u32 TEXTURE_SCRATCH_SIZE = 16 * 1024 * 1024;
static constexpr u32 MAX_PER_FRAME_DESCRIPTOR_SETS = 8192;
static constexpr u32 DEFAULT_MAX_BINDLESS = 4096;
static constexpr u32 TIMESTAMP_QUERY_COUNT = 2048;
static constexpr u32 STATS_QUERY_COUNT = 512;

static constexpr u32 BINDING_UBO_BASE = 0;      // b0..b6 -> bindings 0..6
static constexpr u32 BINDING_SRV_BASE = 16;     // t0..t15 -> bindings 16..31
static constexpr u32 BINDING_SAMPLER_BASE = 32; // s0..s3 -> bindings 32..35

// Set 1 bindless bindings (matches draw_stream.cpp #ifdef __spirv__)
static constexpr u32 BINDLESS_TEX_2D = 0;
static constexpr u32 BINDLESS_TEX_CUBE_ARRAY = 1;
static constexpr u32 BINDLESS_TEX_2D_ARRAY = 2;
static constexpr u32 BINDLESS_TEX_CUBE = 3;
static constexpr u32 BINDLESS_BUFFER = 4;
static constexpr u32 BINDLESS_RW_TEX_2D = 5;
static constexpr u32 BINDLESS_RW_BUFFER = 6;
static constexpr u32 BINDLESS_COHERENT_BUFFER = 7;

// -----------------------------------------------------------------------------
// Format helpers
// -----------------------------------------------------------------------------

struct VkFormatInfo {
	VkFormat format;
	VkFormat srgb_format;
	u32 bytes_per_block;
	u32 block_size;
	bool compressed;
	bool is_depth;
	bool has_stencil;
};

static VkFormatInfo getFormatInfo(TextureFormat fmt) {
	switch (fmt) {
		case TextureFormat::R8:          return {VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UNORM, 1, 1, false, false, false};
		case TextureFormat::RG8:         return {VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_UNORM, 2, 1, false, false, false};
		case TextureFormat::D32:         return {VK_FORMAT_D32_SFLOAT, VK_FORMAT_D32_SFLOAT, 4, 1, false, true, false};
		case TextureFormat::D24S8:       return {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, 4, 1, false, true, true};
		case TextureFormat::RGBA8:       return {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, 4, 1, false, false, false};
		case TextureFormat::RGBA16:      return {VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_UNORM, 8, 1, false, false, false};
		case TextureFormat::RGBA16F:     return {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, 8, 1, false, false, false};
		case TextureFormat::RGBA32F:     return {VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, 16, 1, false, false, false};
		case TextureFormat::BGRA8:       return {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, 4, 1, false, false, false};
		case TextureFormat::R16F:        return {VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16_SFLOAT, 2, 1, false, false, false};
		case TextureFormat::R16:         return {VK_FORMAT_R16_UNORM, VK_FORMAT_R16_UNORM, 2, 1, false, false, false};
		case TextureFormat::R32F:        return {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_SFLOAT, 4, 1, false, false, false};
		case TextureFormat::RG32F:       return {VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, 8, 1, false, false, false};
		case TextureFormat::SRGB:        return {VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB, 4, 1, false, false, false};
		case TextureFormat::SRGBA:       return {VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB, 4, 1, false, false, false};
		case TextureFormat::BC1:         return {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_SRGB_BLOCK, 8, 4, true, false, false};
		case TextureFormat::BC2:         return {VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_BC2_SRGB_BLOCK, 16, 4, true, false, false};
		case TextureFormat::BC3:         return {VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK, 16, 4, true, false, false};
		case TextureFormat::BC4:         return {VK_FORMAT_BC4_UNORM_BLOCK, VK_FORMAT_BC4_UNORM_BLOCK, 8, 4, true, false, false};
		case TextureFormat::BC5:         return {VK_FORMAT_BC5_UNORM_BLOCK, VK_FORMAT_BC5_UNORM_BLOCK, 16, 4, true, false, false};
		case TextureFormat::R11G11B10F:  return {VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4, 1, false, false, false};
		case TextureFormat::RGB32F:      return {VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, 12, 1, false, false, false};
		case TextureFormat::RG16:        return {VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_UNORM, 4, 1, false, false, false};
		case TextureFormat::RG16F:       return {VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, 4, 1, false, false, false};
	}
	ASSERT(false);
	return {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, 4, 1, false, false, false};
}

static VkFormat toSrgbFormat(VkFormat f) {
	switch (f) {
		case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
		case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
		default: return f;
	}
}

static VkFormat toLinearFormat(VkFormat f) {
	switch (f) {
		case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
		case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
		default: return f;
	}
}

static VkImageAspectFlags getAspectMask(const VkFormatInfo& info) {
	if (!info.is_depth) return VK_IMAGE_ASPECT_COLOR_BIT;
	return info.has_stencil ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : VK_IMAGE_ASPECT_DEPTH_BIT;
}

static VkFormat toVkFormat(const Attribute& attr) {
	const bool as_int = attr.flags & Attribute::AS_INT;
	switch (attr.type) {
		case AttributeType::FLOAT:
			switch (attr.components_count) {
				case 1: return VK_FORMAT_R32_SFLOAT;
				case 2: return VK_FORMAT_R32G32_SFLOAT;
				case 3: return VK_FORMAT_R32G32B32_SFLOAT;
				case 4: return VK_FORMAT_R32G32B32A32_SFLOAT;
			}
			break;
		case AttributeType::I8:
			switch (attr.components_count) {
				case 1: return as_int ? VK_FORMAT_R8_SINT : VK_FORMAT_R8_SNORM;
				case 2: return as_int ? VK_FORMAT_R8G8_SINT : VK_FORMAT_R8G8_SNORM;
				case 4: return as_int ? VK_FORMAT_R8G8B8A8_SINT : VK_FORMAT_R8G8B8A8_SNORM;
			}
			break;
		case AttributeType::U8:
			switch (attr.components_count) {
				case 1: return as_int ? VK_FORMAT_R8_UINT : VK_FORMAT_R8_UNORM;
				case 2: return as_int ? VK_FORMAT_R8G8_UINT : VK_FORMAT_R8G8_UNORM;
				case 4: return as_int ? VK_FORMAT_R8G8B8A8_UINT : VK_FORMAT_R8G8B8A8_UNORM;
			}
			break;
		case AttributeType::I16:
			if (attr.components_count == 4) return as_int ? VK_FORMAT_R16G16B16A16_SINT : VK_FORMAT_R16G16B16A16_SNORM;
			break;
		case AttributeType::U16:
			if (attr.components_count == 4) return as_int ? VK_FORMAT_R16G16B16A16_UINT : VK_FORMAT_R16G16B16A16_UNORM;
			break;
		case AttributeType::U32:
			switch (attr.components_count) {
				case 1: return VK_FORMAT_R32_UINT;
				case 2: return VK_FORMAT_R32G32_UINT;
				case 3: return VK_FORMAT_R32G32B32_UINT;
				case 4: return VK_FORMAT_R32G32B32A32_UINT;
			}
			break;
	}
	ASSERT(false);
	return VK_FORMAT_R32G32B32A32_SFLOAT;
}

static VkPrimitiveTopology toVkTopology(PrimitiveType type) {
	switch (type) {
		case PrimitiveType::TRIANGLES: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
		case PrimitiveType::TRIANGLE_STRIP: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
		case PrimitiveType::LINES: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
		case PrimitiveType::POINTS: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
		case PrimitiveType::NONE: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	}
	return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

static VkBlendFactor toVkBlendFactor(BlendFactors factor) {
	static const VkBlendFactor table[] = {
		VK_BLEND_FACTOR_ZERO,
		VK_BLEND_FACTOR_ONE,
		VK_BLEND_FACTOR_SRC_COLOR,
		VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
		VK_BLEND_FACTOR_SRC_ALPHA,
		VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
		VK_BLEND_FACTOR_DST_COLOR,
		VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
		VK_BLEND_FACTOR_DST_ALPHA,
		VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
		VK_BLEND_FACTOR_SRC1_COLOR,
		VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
		VK_BLEND_FACTOR_SRC1_ALPHA,
		VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA,
	};
	CHECK((u32)factor < lengthOf(table));
	return table[(u32)factor];
}

static VkStencilOp toVkStencilOp(StencilOps op) {
	switch (op) {
		case StencilOps::KEEP: return VK_STENCIL_OP_KEEP;
		case StencilOps::ZERO: return VK_STENCIL_OP_ZERO;
		case StencilOps::REPLACE: return VK_STENCIL_OP_REPLACE;
		case StencilOps::INCR: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
		case StencilOps::INCR_WRAP: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
		case StencilOps::DECR: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
		case StencilOps::DECR_WRAP: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
		case StencilOps::INVERT: return VK_STENCIL_OP_INVERT;
	}
	return VK_STENCIL_OP_KEEP;
}

// -----------------------------------------------------------------------------
// GPU resource structs
// -----------------------------------------------------------------------------

struct GpuAlloc {
	VkDeviceMemory memory = VK_NULL_HANDLE;
	VkDeviceSize offset = 0;
	VkDeviceSize size = 0;
	u8* mapped_ptr = nullptr;
	u32 block_idx = UINT32_MAX;
};

struct GpuAllocator {
	static constexpr VkDeviceSize DEVICE_BLOCK_SIZE = 64 * 1024 * 1024;
	static constexpr VkDeviceSize HOST_BLOCK_SIZE = 16 * 1024 * 1024;

	struct FreeRange {
		VkDeviceSize offset;
		VkDeviceSize size;
	};

	struct Block {
		Block(IAllocator& allocator) : free_ranges(allocator) {}
		VkDeviceMemory memory = VK_NULL_HANDLE;
		VkDeviceSize size = 0;
		u8* mapped_ptr = nullptr;
		u32 memory_type = 0;
		bool is_linear = false;
		bool dedicated = false;
		bool alive = false;
		Array<FreeRange> free_ranges;
	};

	GpuAllocator(IAllocator& in_allocator)
		: allocator(in_allocator)
		, blocks(in_allocator)
	{}

	static VkDeviceSize alignUp(VkDeviceSize v, VkDeviceSize align) {
		return align > 1 ? ((v + align - 1) & ~(align - 1)) : v;
	}

	u32 allocBlock(VkDevice device, VkDeviceSize size, u32 memory_type, bool is_linear, bool host_visible, bool dedicated) {
		VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		ai.allocationSize = size;
		ai.memoryTypeIndex = memory_type;
		VkDeviceMemory mem = VK_NULL_HANDLE;
		if (vkAllocateMemory(device, &ai, nullptr, &mem) != VK_SUCCESS) {
			logError("vkAllocateMemory failed (", (u64)size, " bytes)");
			return UINT32_MAX;
		}
		u8* mapped = nullptr;
		if (host_visible) {
			if (vkMapMemory(device, mem, 0, size, 0, (void**)&mapped) != VK_SUCCESS) {
				vkFreeMemory(device, mem, nullptr);
				return UINT32_MAX;
			}
		}

		u32 idx = UINT32_MAX;
		for (u32 i = 0; i < (u32)blocks.size(); ++i) {
			if (!blocks[i]->alive) {
				idx = i;
				break;
			}
		}
		if (idx == UINT32_MAX) {
			idx = (u32)blocks.size();
			blocks.push(LUMIX_NEW(allocator, Block)(allocator));
		}
		Block& b = *blocks[idx];
		b.memory = mem;
		b.size = size;
		b.mapped_ptr = mapped;
		b.memory_type = memory_type;
		b.is_linear = is_linear;
		b.dedicated = dedicated;
		b.alive = true;
		b.free_ranges.clear();
		if (!dedicated) {
			b.free_ranges.push({0, size});
		}
		return idx;
	}

	GpuAlloc alloc(VkDevice device, const VkPhysicalDeviceMemoryProperties& mem_props, const VkMemoryRequirements& req, VkMemoryPropertyFlags props, bool is_linear) {
		MutexGuard guard(mutex);
		u32 mem_type = UINT32_MAX;
		for (u32 i = 0; i < mem_props.memoryTypeCount; ++i) {
			if ((req.memoryTypeBits & (1u << i)) && (mem_props.memoryTypes[i].propertyFlags & props) == props) {
				mem_type = i;
				break;
			}
		}
		if (mem_type == UINT32_MAX) {
			logError("Failed to find suitable Vulkan memory type");
			return {};
		}

		const bool host_visible = (mem_props.memoryTypes[mem_type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
		const VkDeviceSize block_size = host_visible ? HOST_BLOCK_SIZE : DEVICE_BLOCK_SIZE;
		const VkDeviceSize alignment = req.alignment > 0 ? req.alignment : 1;

		// Oversized allocations get a dedicated block so they free back to the OS immediately
		if (req.size > block_size / 2) {
			u32 idx = allocBlock(device, req.size, mem_type, is_linear, host_visible, true);
			if (idx == UINT32_MAX) return {};
			Block& b = *blocks[idx];
			return {b.memory, 0, req.size, b.mapped_ptr, idx};
		}

		auto tryBlock = [&](u32 idx) -> GpuAlloc {
			Block& b = *blocks[idx];
			for (u32 i = 0; i < (u32)b.free_ranges.size(); ++i) {
				const FreeRange r = b.free_ranges[i];
				const VkDeviceSize aligned = alignUp(r.offset, alignment);
				const VkDeviceSize pad = aligned - r.offset;
				if (pad + req.size <= r.size) {
					const VkDeviceSize tail_offset = aligned + req.size;
					const VkDeviceSize tail_size = (r.offset + r.size) - tail_offset;
					if (pad > 0 && tail_size > 0) {
						b.free_ranges[i] = {r.offset, pad};
						b.free_ranges.insert(i + 1, {tail_offset, tail_size});
					} else if (pad > 0) {
						b.free_ranges[i] = {r.offset, pad};
					} else if (tail_size > 0) {
						b.free_ranges[i] = {tail_offset, tail_size};
					} else {
						b.free_ranges.erase(i);
					}
					return {b.memory, aligned, req.size, b.mapped_ptr ? (b.mapped_ptr + aligned) : nullptr, idx};
				}
			}
			return {};
		};

		for (u32 i = 0; i < (u32)blocks.size(); ++i) {
			Block& b = *blocks[i];
			if (!b.alive || b.dedicated || b.memory_type != mem_type || b.is_linear != is_linear) continue;
			GpuAlloc res = tryBlock(i);
			if (res.memory) return res;
		}

		u32 new_idx = allocBlock(device, block_size, mem_type, is_linear, host_visible, false);
		if (new_idx == UINT32_MAX) return {};
		return tryBlock(new_idx);
	}

	void free(VkDevice device, const GpuAlloc& a) {
		if (!a.memory || a.block_idx == UINT32_MAX) return;
		MutexGuard guard(mutex);
		Block& b = *blocks[a.block_idx];
		if (!b.alive) return;
		if (b.dedicated) {
			if (b.mapped_ptr) vkUnmapMemory(device, b.memory);
			vkFreeMemory(device, b.memory, nullptr);
			b.memory = VK_NULL_HANDLE;
			b.mapped_ptr = nullptr;
			b.alive = false;
			return;
		}

		// Insert sorted and coalesce adjacent ranges
		u32 pos = 0;
		while (pos < (u32)b.free_ranges.size() && b.free_ranges[pos].offset < a.offset) ++pos;
		b.free_ranges.insert(pos, {a.offset, a.size});

		if (pos + 1 < (u32)b.free_ranges.size()) {
			FreeRange& cur = b.free_ranges[pos];
			const FreeRange& next = b.free_ranges[pos + 1];
			if (cur.offset + cur.size == next.offset) {
				cur.size += next.size;
				b.free_ranges.erase(pos + 1);
			}
		}
		if (pos > 0) {
			FreeRange& prev = b.free_ranges[pos - 1];
			const FreeRange& cur = b.free_ranges[pos];
			if (prev.offset + prev.size == cur.offset) {
				prev.size += cur.size;
				b.free_ranges.erase(pos);
			}
		}
	}

	void destroyAll(VkDevice device) {
		MutexGuard guard(mutex);
		for (Block* b : blocks) {
			if (b->alive) {
				if (b->mapped_ptr) vkUnmapMemory(device, b->memory);
				if (b->memory) vkFreeMemory(device, b->memory, nullptr);
				b->alive = false;
			}
			LUMIX_DELETE(allocator, b);
		}
		blocks.clear();
	}

	IAllocator& allocator;
	Mutex mutex;
	Array<Block*> blocks;
};

struct Buffer {
	VkBuffer buffer = VK_NULL_HANDLE;
	GpuAlloc alloc;
	u32 size = 0;
	u32 bindless_id = 0;
	BufferFlags flags = BufferFlags::NONE;
	BarrierType state = BarrierType::COMMON;
	StaticString<64> name;
};

struct Texture {
	VkImage image = VK_NULL_HANDLE;
	GpuAlloc alloc;
	VkImageView srv_view = VK_NULL_HANDLE;
	VkImageView uav_view = VK_NULL_HANDLE;
	VkImageView rtv_view = VK_NULL_HANDLE;
	VkFormat vk_format = VK_FORMAT_UNDEFINED;
	VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
	TextureFormat format = TextureFormat::RGBA8;
	TextureFlags flags = TextureFlags::NONE;
	u32 w = 0;
	u32 h = 0;
	u32 depth = 1;
	u32 mip_count = 1;
	u32 layer_count = 1;
	u32 bindless_id = 0;
	bool is_view = false;
	bool is_depth = false;
	bool has_stencil = false;
	StaticString<64> name;
};

struct Program {
	Program(IAllocator& allocator) : name(allocator) {}
	VkShaderModule vs = VK_NULL_HANDLE;
	VkShaderModule ps = VK_NULL_HANDLE;
	VkShaderModule cs = VK_NULL_HANDLE;
	StateFlags state = StateFlags::NONE;
	PrimitiveType primitive_type = PrimitiveType::TRIANGLES;
	ShaderType type = ShaderType::SURFACE;
	StableHash pso_hash;
	String name;
	// vertex layout, attribute i is TEXCOORDi in the shader
	u8 attribute_count = 0;
	Attribute attributes[VertexDecl::MAX_ATTRIBUTES] = {};
	// location of TEXCOORDi in the vertex shader, 0xff if the shader does not read it
	u8 input_locations[VertexDecl::MAX_ATTRIBUTES];
	// bit i is set if vertex buffer binding i is read by the shader
	u8 vertex_binding_mask = 0;
};

struct Query {
	QueryType type = QueryType::TIMESTAMP;
	u32 idx = 0;
	u64 result = 0;
	bool written = false;
	bool ready = false;
};

struct BindlessAllocator {
	BindlessAllocator(IAllocator& allocator, u32 max_slots)
		: free_list(allocator)
		, max_count(max_slots)
	{}

	u32 alloc() {
		MutexGuard guard(mutex);
		if (!free_list.empty()) {
			u32 id = free_list.back();
			free_list.pop();
			return id;
		}
		if (next_id >= max_count) {
			logError("Bindless descriptor limit reached (", max_count, ")");
			return 0;
		}
		return next_id++;
	}

	void free(u32 id) {
		if (id == 0) return;
		MutexGuard guard(mutex);
		free_list.push(id);
	}

	Mutex mutex;
	Array<u32> free_list;
	u32 next_id = 1; // 0 is reserved for INVALID_BINDLESS_HANDLE
	u32 max_count = DEFAULT_MAX_BINDLESS;
};

// -----------------------------------------------------------------------------
// DXC HLSL -> SPIR-V shader compiler
// -----------------------------------------------------------------------------

struct CompiledStage {
	CompiledStage(IAllocator& allocator) : spirv(allocator) {}
	Array<u8> spirv;
	// vertex shader only: location of TEXCOORDi, 0xff if not an input of the shader
	u8 input_locations[VertexDecl::MAX_ATTRIBUTES];
};

// "TEXCOORD3" -> 3, case insensitive like HLSL semantics
static bool parseTexcoordIndex(const char* semantic, u32& index) {
	const char* prefix = "TEXCOORD";
	for (const char* p = prefix; *p; ++p, ++semantic) {
		char c = *semantic;
		if (c >= 'a' && c <= 'z') c = c - 'a' + 'A';
		if (c != *p) return false;
	}
	index = 0;
	for (; *semantic; ++semantic) {
		if (*semantic < '0' || *semantic > '9') return false;
		index = index * 10 + (*semantic - '0');
	}
	return true;
}

// DXC assigns locations to stage inputs in declaration order, while the vertex layout refers to them by the semantic index (TEXCOORDi),
// so the vertex shader is compiled with -fspv-reflect, which adds the semantics as decorations. Here we read the TEXCOORDi -> location mapping
// and strip the reflection instructions (and their extensions) to not depend on VK_GOOGLE_hlsl_functionality1 and VK_GOOGLE_user_type.
static void reflectInputsAndStrip(Array<u8>& spirv, u8 (&input_locations)[VertexDecl::MAX_ATTRIBUTES], IAllocator& allocator) {
	memset(input_locations, 0xff, sizeof(input_locations));
	const u32* words = (const u32*)spirv.begin();
	const u32 word_count = spirv.size() / 4;
	if (word_count < 5) return;
	const u32 bound = words[3];

	enum : u32 {
		OP_EXTENSION = 10,
		OP_VARIABLE = 59,
		OP_DECORATE = 71,
		OP_DECORATE_ID = 332,
		OP_DECORATE_STRING = 5632,
		OP_MEMBER_DECORATE_STRING = 5633,
		DECORATION_LOCATION = 30,
		DECORATION_HLSL_COUNTER_BUFFER = 5634,
		DECORATION_USER_SEMANTIC = 5635,
		STORAGE_CLASS_INPUT = 1,
	};

	Array<u32> locations(allocator);
	Array<const char*> semantics(allocator);
	Array<bool> is_input(allocator);
	locations.resize(bound);
	semantics.resize(bound);
	is_input.resize(bound);
	for (u32 i = 0; i < bound; ++i) {
		locations[i] = 0xffFFffFF;
		semantics[i] = nullptr;
		is_input[i] = false;
	}

	Array<u32> stripped(allocator);
	stripped.reserve(word_count);
	for (u32 i = 0; i < 5; ++i) stripped.push(words[i]);

	for (u32 i = 5; i < word_count;) {
		const u32 len = words[i] >> 16;
		const u32 op = words[i] & 0xffFF;
		if (len == 0 || i + len > word_count) break;
		bool strip = false;
		switch (op) {
			case OP_VARIABLE:
				if (len >= 4 && words[i + 2] < bound) is_input[words[i + 2]] = words[i + 3] == STORAGE_CLASS_INPUT;
				break;
			case OP_DECORATE:
				if (len >= 4 && words[i + 2] == DECORATION_LOCATION && words[i + 1] < bound) locations[words[i + 1]] = words[i + 3];
				break;
			case OP_DECORATE_STRING:
				if (len >= 4 && words[i + 2] == DECORATION_USER_SEMANTIC && words[i + 1] < bound) semantics[words[i + 1]] = (const char*)&words[i + 3];
				strip = true;
				break;
			case OP_MEMBER_DECORATE_STRING:
				strip = true;
				break;
			case OP_DECORATE_ID:
				strip = len >= 3 && words[i + 2] == DECORATION_HLSL_COUNTER_BUFFER;
				break;
			case OP_EXTENSION: {
				const char* ext = (const char*)&words[i + 1];
				strip = startsWith(ext, "SPV_GOOGLE_hlsl_functionality1") || startsWith(ext, "SPV_GOOGLE_user_type");
				break;
			}
		}
		if (!strip) {
			for (u32 j = 0; j < len; ++j) stripped.push(words[i + j]);
		}
		i += len;
	}

	for (u32 id = 0; id < bound; ++id) {
		if (!is_input[id] || !semantics[id] || locations[id] == 0xffFFffFF) continue;
		u32 index;
		if (!parseTexcoordIndex(semantics[id], index) || index >= VertexDecl::MAX_ATTRIBUTES) continue;
		input_locations[index] = (u8)locations[id];
	}

	spirv.resize(stripped.size() * 4);
	memcpy(spirv.begin(), stripped.begin(), stripped.size() * 4);
}

struct ShaderCompiler {
	ShaderCompiler(IAllocator& allocator)
		: m_allocator(allocator, "vk shader compiler")
		, m_cache(m_allocator)
	{}

	~ShaderCompiler() {
		for (auto iter = m_cache.begin(), end = m_cache.end(); iter != end; ++iter) {
			LUMIX_DELETE(m_allocator, iter.value());
		}
		#if defined(_WIN32)
			if (m_dxc_compiler) m_dxc_compiler->Release();
			if (m_dxc_utils) m_dxc_utils->Release();
			if (m_dxc_lib) FreeLibrary(m_dxc_lib);
		#endif
	}

	bool ensureDXC() {
		#if defined(_WIN32)
			if (m_dxc_compiler && m_dxc_utils) return true;
			if (m_dxc_failed) return false;
			m_dxc_lib = LoadLibraryA("dxcompiler.dll");
			if (!m_dxc_lib) {
				logError("Failed to load dxcompiler.dll");
				m_dxc_failed = true;
				return false;
			}
			auto create_instance = (DxcCreateInstanceProc)GetProcAddress(m_dxc_lib, "DxcCreateInstance");
			if (!create_instance) {
				logError("Failed to find DxcCreateInstance in dxcompiler.dll");
				m_dxc_failed = true;
				return false;
			}
			if (FAILED(create_instance(CLSID_DxcUtils, IID_PPV_ARGS(&m_dxc_utils)))
				|| FAILED(create_instance(CLSID_DxcCompiler, IID_PPV_ARGS(&m_dxc_compiler))))
			{
				logError("Failed to create DXC compiler/utils instances");
				m_dxc_failed = true;
				return false;
			}
			return true;
		#else
			if (!m_dxc_failed) {
				logError("DXC SPIR-V compilation on Linux requires libdxcompiler.so integration");
				m_dxc_failed = true;
			}
			return false;
		#endif
	}

	CompiledStage* compileStage(StableHash hash, const char* src, const wchar_t* target, const char* name, const wchar_t* entry_point, bool reflect_inputs) {
		PROFILE_FUNCTION();
		MutexGuard guard(m_mutex);
		auto iter = m_cache.find(hash);
		if (iter.isValid()) return iter.value();

		#if defined(_WIN32)
			if (!ensureDXC()) return nullptr;

			DxcBuffer source_buf = {};
			source_buf.Ptr = src;
			source_buf.Size = strlen(src);
			source_buf.Encoding = DXC_CP_UTF8;

			wchar_t wname[MAX_PATH];
			MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, MAX_PATH);

			const wchar_t* args[] = {
				wname,
				L"-E", entry_point,
				L"-T", target,
				// shaders are written for FXC (DX12 backend), 2021 is stricter (e.g. no vector ternary/logical operators)
				L"-HV", L"2018",
				L"-flegacy-macro-expansion",
				L"-Zpr",
				L"-spirv",
				L"-fspv-target-env=vulkan1.3",
				L"-fvk-use-dx-layout",
				// SV_InstanceID does not include the base instance, like in DX
				L"-fvk-support-nonzero-base-instance",
				// Set 0: b0..b6 -> bindings 0..6
				L"-fvk-bind-register", L"b0", L"0", L"0", L"0",
				L"-fvk-bind-register", L"b1", L"0", L"1", L"0",
				L"-fvk-bind-register", L"b2", L"0", L"2", L"0",
				L"-fvk-bind-register", L"b3", L"0", L"3", L"0",
				L"-fvk-bind-register", L"b4", L"0", L"4", L"0",
				L"-fvk-bind-register", L"b5", L"0", L"5", L"0",
				L"-fvk-bind-register", L"b6", L"0", L"6", L"0",
				// Set 0: t0..t15 -> bindings 16..31
				L"-fvk-bind-register", L"t0", L"0", L"16", L"0",
				L"-fvk-bind-register", L"t1", L"0", L"17", L"0",
				L"-fvk-bind-register", L"t2", L"0", L"18", L"0",
				L"-fvk-bind-register", L"t3", L"0", L"19", L"0",
				L"-fvk-bind-register", L"t4", L"0", L"20", L"0",
				L"-fvk-bind-register", L"t5", L"0", L"21", L"0",
				L"-fvk-bind-register", L"t6", L"0", L"22", L"0",
				L"-fvk-bind-register", L"t7", L"0", L"23", L"0",
				L"-fvk-bind-register", L"t8", L"0", L"24", L"0",
				L"-fvk-bind-register", L"t9", L"0", L"25", L"0",
				L"-fvk-bind-register", L"t10", L"0", L"26", L"0",
				L"-fvk-bind-register", L"t11", L"0", L"27", L"0",
				L"-fvk-bind-register", L"t12", L"0", L"28", L"0",
				L"-fvk-bind-register", L"t13", L"0", L"29", L"0",
				L"-fvk-bind-register", L"t14", L"0", L"30", L"0",
				L"-fvk-bind-register", L"t15", L"0", L"31", L"0",
				// Set 0: s0..s3 -> bindings 32..35
				L"-fvk-bind-register", L"s0", L"0", L"32", L"0",
				L"-fvk-bind-register", L"s1", L"0", L"33", L"0",
				L"-fvk-bind-register", L"s2", L"0", L"34", L"0",
				L"-fvk-bind-register", L"s3", L"0", L"35", L"0",
				// Set 1: bindless arrays
				L"-fvk-bind-register", L"t0", L"1", L"0", L"1",
				L"-fvk-bind-register", L"t0", L"2", L"1", L"1",
				L"-fvk-bind-register", L"t0", L"3", L"2", L"1",
				L"-fvk-bind-register", L"t0", L"4", L"3", L"1",
				L"-fvk-bind-register", L"t0", L"5", L"4", L"1",
				L"-fvk-bind-register", L"u0", L"0", L"5", L"1",
				L"-fvk-bind-register", L"u0", L"1", L"6", L"1",
				L"-fvk-bind-register", L"u0", L"2", L"7", L"1",
				#ifdef LUMIX_DEBUG
					L"-Od",
				#else
					L"-O3",
				#endif
			};

			const wchar_t* all_args[lengthOf(args) + 1];
			memcpy(all_args, args, sizeof(args));
			u32 arg_count = (u32)lengthOf(args);
			if (reflect_inputs) all_args[arg_count++] = L"-fspv-reflect";

			IDxcResult* result = nullptr;
			HRESULT hr = m_dxc_compiler->Compile(&source_buf, all_args, arg_count, nullptr, IID_PPV_ARGS(&result));
			if (FAILED(hr) || !result) {
				logError("DXC SPIR-V compile failed for ", name);
				return nullptr;
			}

			IDxcBlobUtf8* errors = nullptr;
			result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);

			HRESULT status = S_OK;
			result->GetStatus(&status);
			if (errors && errors->GetStringLength() > 0) {
				if (SUCCEEDED(status)) {
					logInfo("vk shader: ", errors->GetStringPointer());
				} else {
					logError("vk shader (", name, "): ", errors->GetStringPointer());
				}
			}
			if (errors) errors->Release();

			if (FAILED(status)) {
				result->Release();
				return nullptr;
			}

			IDxcBlob* output = nullptr;
			hr = result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&output), nullptr);
			result->Release();
			if (FAILED(hr) || !output || output->GetBufferSize() == 0) {
				if (output) output->Release();
				return nullptr;
			}

			CompiledStage* stage = LUMIX_NEW(m_allocator, CompiledStage)(m_allocator);
			stage->spirv.resize((u32)output->GetBufferSize());
			memcpy(stage->spirv.begin(), output->GetBufferPointer(), output->GetBufferSize());
			output->Release();
			if (reflect_inputs) reflectInputsAndStrip(stage->spirv, stage->input_locations, m_allocator);
			else memset(stage->input_locations, 0xff, sizeof(stage->input_locations));

			m_cache.insert(hash, stage);
			m_dirty = true;
			return stage;
		#else
			(void)src; (void)target; (void)name; (void)entry_point; (void)reflect_inputs;
			ensureDXC();
			return nullptr;
		#endif
	}

	void saveCache(const char* filename) {
		MutexGuard guard(m_mutex);
		if (!m_dirty) return;
		const StringView dir = Path::getDir(filename);
		if (dir.size() > 0) {
			char dir_path[MAX_PATH];
			copyString(Span(dir_path), dir);
			if (!os::makePath(dir_path)) logError("Could not create directory ", dir_path);
		}
		os::OutputFile file;
		if (!file.open(filename)) {
			logError("Could not open ", filename, " for writing, shader cache not saved");
			return;
		}
		const u32 version = 2; // 2 = SPIR-V + input_locations
		bool success = file.write(&version, sizeof(version));
		for (auto iter = m_cache.begin(), end = m_cache.end(); iter != end; ++iter) {
			const StableHash hash = iter.key();
			const CompiledStage* stage = iter.value();
			const u32 size = stage ? stage->spirv.size() : 0;
			success = file.write(&hash, sizeof(hash)) && success;
			success = file.write(stage->input_locations, sizeof(stage->input_locations)) && success;
			success = file.write(&size, sizeof(size)) && success;
			if (size > 0) success = file.write(stage->spirv.begin(), size) && success;
		}
		if (!success) logError("Could not write ", filename);
		file.close();
		m_dirty = false;
	}

	void loadCache(const char* filename) {
		PROFILE_FUNCTION();
		MutexGuard guard(m_mutex);
		os::InputFile file;
		if (!file.open(filename)) return;
		u32 version = 0;
		if (!file.read(&version, sizeof(version)) || version != 2) {
			file.close();
			return;
		}
		StableHash hash;
		while (file.read(&hash, sizeof(hash))) {
			u8 input_locs[VertexDecl::MAX_ATTRIBUTES];
			u32 size = 0;
			if (!file.read(input_locs, sizeof(input_locs)) || !file.read(&size, sizeof(size))) break;
			CompiledStage* stage = LUMIX_NEW(m_allocator, CompiledStage)(m_allocator);
			memcpy(stage->input_locations, input_locs, sizeof(input_locs));
			stage->spirv.resize(size);
			if (size > 0 && !file.read(stage->spirv.begin(), size)) {
				LUMIX_DELETE(m_allocator, stage);
				break;
			}
			m_cache.insert(hash, stage);
		}
		file.close();
	}

	TagAllocator m_allocator;
	Mutex m_mutex;
	HashMap<StableHash, CompiledStage*> m_cache;
	Path m_cache_path;
	bool m_dirty = false;
	bool m_dxc_failed = false;
	#if defined(_WIN32)
		HMODULE m_dxc_lib = nullptr;
		IDxcUtils* m_dxc_utils = nullptr;
		IDxcCompiler3* m_dxc_compiler = nullptr;
	#endif
};

// -----------------------------------------------------------------------------
// Frame, Window, Framebuffer, and Vulkan state
// -----------------------------------------------------------------------------

struct Frame {
	Frame(IAllocator& allocator)
		: destroy_buffers(allocator)
		, destroy_images(allocator)
		, destroy_views(allocator)
		, destroy_allocs(allocator)
		, destroy_modules(allocator)
		, destroy_bindless_ids(allocator)
		, destroy_queries(allocator)
		, readbacks(allocator)
		, pending_timestamps(allocator)
		, pending_stats(allocator)
	{}

	struct PendingReadback {
		VkBuffer buffer = VK_NULL_HANDLE;
		GpuAlloc alloc;
		u32 size = 0;
		TextureReadCallback callback;
	};

	VkCommandPool cmd_pool = VK_NULL_HANDLE;
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	VkFence fence = VK_NULL_HANDLE;
	VkDescriptorPool desc_pool = VK_NULL_HANDLE;

	VkBuffer buf_scratch = VK_NULL_HANDLE;
	GpuAlloc buf_scratch_alloc;
	u32 buf_scratch_offset = 0;

	VkBuffer tex_scratch = VK_NULL_HANDLE;
	GpuAlloc tex_scratch_alloc;
	u32 tex_scratch_offset = 0;

	Array<VkBuffer> destroy_buffers;
	Array<VkImage> destroy_images;
	Array<VkImageView> destroy_views;
	Array<GpuAlloc> destroy_allocs;
	Array<VkShaderModule> destroy_modules;
	Array<u32> destroy_bindless_ids;
	Array<Query*> destroy_queries;
	Array<PendingReadback> readbacks;
	Array<Query*> pending_timestamps;
	Array<Query*> pending_stats;

	bool submitted = false;
};

struct Window {
	void* handle = nullptr;
	VkSurfaceKHR surface = VK_NULL_HANDLE;
	VkSwapchainKHR swapchain = VK_NULL_HANDLE;
	VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
	VkFormat srgb_format = VK_FORMAT_B8G8R8A8_SRGB;
	VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	IVec2 size = IVec2(0, 0);
	VkImage images[8] = {};
	VkImageView views[8] = {};
	VkImageLayout layouts[8] = {};
	u32 image_count = 0;
	u32 current_image = 0;
	bool image_acquired = false;
	bool needs_recreate = false;
	VkSemaphore acquire_sem[NUM_BACKBUFFERS] = {};
	VkSemaphore present_sem[8] = {};
	u64 last_used_frame = 0;
};

struct FrameBufferState {
	TextureHandle color_attachments[MAX_COLOR_ATTACHMENTS] = {};
	VkImageView color_views[MAX_COLOR_ATTACHMENTS] = {};
	VkFormat color_formats[MAX_COLOR_ATTACHMENTS] = {};
	u32 color_count = 0;

	TextureHandle ds_attachment = INVALID_TEXTURE;
	VkImageView ds_view = VK_NULL_HANDLE;
	VkFormat ds_format = VK_FORMAT_UNDEFINED;
	bool ds_readonly = false;
	bool ds_has_stencil = false;
	bool is_backbuffer = false;

	u32 width = 1;
	u32 height = 1;

	ClearFlags pending_clear = ClearFlags(0);
	float clear_color[4] = {0, 0, 0, 1};
	float clear_depth = 0.0f;
	u32 clear_stencil = 0;

	bool active = false;
};

struct UniformBinding {
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceSize offset = 0;
	VkDeviceSize size = 0;
};

struct VKState {
	VKState(IAllocator& in_allocator)
		: allocator(in_allocator, "gpu_vulkan")
		, gpu_alloc(allocator)
		, shader_compiler(allocator)
		, bindless_alloc(allocator, DEFAULT_MAX_BINDLESS)
		, pso_cache(allocator)
		, frames{Frame(allocator), Frame(allocator)}
	{}

	TagAllocator allocator;
	GpuAllocator gpu_alloc;
	VkInstance instance = VK_NULL_HANDLE;
	VkDebugUtilsMessengerEXT debug_messenger = VK_NULL_HANDLE;
	VkPhysicalDevice physical_device = VK_NULL_HANDLE;
	VkPhysicalDeviceProperties device_props = {};
	VkPhysicalDeviceMemoryProperties mem_props = {};
	VkDevice device = VK_NULL_HANDLE;
	VkQueue queue = VK_NULL_HANDLE;
	u32 queue_family = 0;

	PFN_vkCmdBeginDebugUtilsLabelEXT pfn_begin_label = nullptr;
	PFN_vkCmdEndDebugUtilsLabelEXT pfn_end_label = nullptr;
	PFN_vkSetDebugUtilsObjectNameEXT pfn_set_name = nullptr;

	VkDescriptorSetLayout set0_layout = VK_NULL_HANDLE;
	VkDescriptorSetLayout set1_layout = VK_NULL_HANDLE;
	VkDescriptorPool bindless_pool = VK_NULL_HANDLE;
	VkDescriptorSet bindless_set = VK_NULL_HANDLE;
	VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
	VkSampler samplers[4] = {};

	VkBuffer dummy_buffer = VK_NULL_HANDLE;
	GpuAlloc dummy_buffer_alloc;

	VkQueryPool timestamp_pool = VK_NULL_HANDLE;
	u32 next_timestamp_query = 0;
	VkQueryPool stats_pool = VK_NULL_HANDLE;
	u32 next_stats_query = 0;

	ShaderCompiler shader_compiler;
	BindlessAllocator bindless_alloc;
	HashMap<StableHash, VkPipeline> pso_cache;
	VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
	Path pipeline_cache_path;
	u32 max_bindless = DEFAULT_MAX_BINDLESS;

	Window windows[MAX_WINDOWS];
	Window* current_window = nullptr;

	Frame frames[NUM_BACKBUFFERS];
	u32 frame_idx = 0;
	u64 frame_number = 0;

	FrameBufferState fb;
	ProgramHandle current_program = INVALID_PROGRAM;
	VkPipeline last_gfx_pipeline = VK_NULL_HANDLE;
	VkPipeline last_compute_pipeline = VK_NULL_HANDLE;
	BufferHandle current_index_buffer = INVALID_BUFFER;
	BufferHandle current_indirect_buffer = INVALID_BUFFER;
	struct VertexBufferBinding {
		BufferHandle buffer = INVALID_BUFFER;
		u32 offset = 0;
		u32 stride = 0;
	};
	// binding 0 is per vertex, binding 1 is per instance
	VertexBufferBinding vertex_buffers[2];

	UniformBinding uniform_blocks[UNIFORM_BLOCK_COUNT];
	BufferHandle shader_buffers[MAX_SHADER_BUFFERS] = {};
	u32 shader_buffer_count = 0;
	VkDescriptorSet current_set0 = VK_NULL_HANDLE;
	bool desc_dirty = true;
	bool set0_bound_gfx = false;
	bool set0_bound_compute = false;
	bool bindless_bound_gfx = false;
	bool bindless_bound_compute = false;

	VkViewport current_viewport = {0, 0, 1, 1, 0, 1};
	VkRect2D current_scissor = {{0, 0}, {16384, 16384}};
	bool scissor_set = false;

	bool pending_barrier = false;
	VkPipelineStageFlags2 dirty_src_stages = 0;
	VkAccessFlags2 dirty_src_access = 0;

	Mutex vsync_mutex;
	bool vsync = true;
	bool vsync_dirty = false;
	bool has_fill_mode_non_solid = false;
	bool has_depth_clamp = false;
	bool has_pipeline_stats = false;
};

static IAllocator* g_preinit_allocator = nullptr;
static VKState* vk = nullptr;

// -----------------------------------------------------------------------------
// Helpers: memory, barriers, debug names
// -----------------------------------------------------------------------------

static bool createRawBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags mem_props, VkBuffer& out_buf, GpuAlloc& out_alloc) {
	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = size > 0 ? size : 16;
	bci.usage = usage;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (vkCreateBuffer(vk->device, &bci, nullptr, &out_buf) != VK_SUCCESS) return false;

	VkMemoryRequirements req;
	vkGetBufferMemoryRequirements(vk->device, out_buf, &req);
	out_alloc = vk->gpu_alloc.alloc(vk->device, vk->mem_props, req, mem_props, true);
	if (!out_alloc.memory) {
		vkDestroyBuffer(vk->device, out_buf, nullptr);
		out_buf = VK_NULL_HANDLE;
		return false;
	}
	if (vkBindBufferMemory(vk->device, out_buf, out_alloc.memory, out_alloc.offset) != VK_SUCCESS) {
		vkDestroyBuffer(vk->device, out_buf, nullptr);
		vk->gpu_alloc.free(vk->device, out_alloc);
		out_buf = VK_NULL_HANDLE;
		out_alloc = {};
		return false;
	}
	return true;
}

static void setObjectName(VkObjectType type, u64 handle, const char* name) {
	if (!vk || !vk->pfn_set_name || !name || !name[0] || !handle) return;
	VkDebugUtilsObjectNameInfoEXT info{VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT};
	info.objectType = type;
	info.objectHandle = handle;
	info.pObjectName = name;
	vk->pfn_set_name(vk->device, &info);
}

static Frame& currentFrame() {
	return vk->frames[vk->frame_idx];
}

static void layoutStageAccess(VkImageLayout layout, VkPipelineStageFlags2& stage, VkAccessFlags2& access) {
	switch (layout) {
		case VK_IMAGE_LAYOUT_UNDEFINED:
			stage = VK_PIPELINE_STAGE_2_NONE;
			access = VK_ACCESS_2_NONE;
			return;
		case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
			stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
			access = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
			return;
		case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
			stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
			access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
			return;
		case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
			stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
			access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT;
			return;
		case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
			stage = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
			access = VK_ACCESS_2_SHADER_READ_BIT;
			return;
		case VK_IMAGE_LAYOUT_GENERAL:
			stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
			access = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
			return;
		case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
			stage = VK_PIPELINE_STAGE_2_COPY_BIT;
			access = VK_ACCESS_2_TRANSFER_READ_BIT;
			return;
		case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
			stage = VK_PIPELINE_STAGE_2_COPY_BIT;
			access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
			return;
		case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
			stage = VK_PIPELINE_STAGE_2_NONE;
			access = VK_ACCESS_2_NONE;
			return;
		default:
			stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
			access = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
			return;
	}
}

static void transitionImage(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect, VkImageLayout old_layout, VkImageLayout new_layout, u32 base_mip = 0, u32 mip_count = VK_REMAINING_MIP_LEVELS, u32 base_layer = 0, u32 layer_count = VK_REMAINING_ARRAY_LAYERS) {
	if (old_layout == new_layout) return;

	VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	layoutStageAccess(old_layout, b.srcStageMask, b.srcAccessMask);
	layoutStageAccess(new_layout, b.dstStageMask, b.dstAccessMask);
	b.oldLayout = old_layout;
	b.newLayout = new_layout;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange = {aspect, base_mip, mip_count, base_layer, layer_count};

	VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	dep.imageMemoryBarrierCount = 1;
	dep.pImageMemoryBarriers = &b;
	vkCmdPipelineBarrier2(cmd, &dep);
}

static void transitionTexture(Texture& tex, VkImageLayout new_layout) {
	if (!tex.image || tex.layout == new_layout) return;
	VkImageAspectFlags aspect = tex.is_depth
		? (tex.has_stencil ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : VK_IMAGE_ASPECT_DEPTH_BIT)
		: VK_IMAGE_ASPECT_COLOR_BIT;
	transitionImage(currentFrame().cmd, tex.image, aspect, tex.layout, new_layout);
	tex.layout = new_layout;
}

static void flushPendingClearAndEndRenderPass() {
	if (!vk) return;
	if (!vk->fb.active && u32(vk->fb.pending_clear) != 0 && (vk->fb.color_count > 0 || vk->fb.ds_view)) {
		// Begin and immediately end dynamic rendering to perform the pending clear
		VkRenderingAttachmentInfo color_atts[MAX_COLOR_ATTACHMENTS] = {};
		for (u32 i = 0; i < vk->fb.color_count; ++i) {
			color_atts[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
			color_atts[i].imageView = vk->fb.color_views[i];
			color_atts[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			color_atts[i].loadOp = u32(vk->fb.pending_clear & ClearFlags::COLOR) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
			color_atts[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			memcpy(color_atts[i].clearValue.color.float32, vk->fb.clear_color, sizeof(float) * 4);
		}
		VkRenderingAttachmentInfo depth_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
		VkRenderingAttachmentInfo stencil_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
		if (vk->fb.ds_view) {
			const VkImageLayout ds_layout = vk->fb.ds_readonly ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
			depth_att.imageView = vk->fb.ds_view;
			depth_att.imageLayout = ds_layout;
			depth_att.loadOp = u32(vk->fb.pending_clear & ClearFlags::DEPTH) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
			depth_att.storeOp = vk->fb.ds_readonly ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE;
			depth_att.clearValue.depthStencil.depth = vk->fb.clear_depth;
			depth_att.clearValue.depthStencil.stencil = vk->fb.clear_stencil;

			stencil_att = depth_att;
			stencil_att.loadOp = u32(vk->fb.pending_clear & ClearFlags::STENCIL) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		}
		VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
		ri.renderArea = {{0, 0}, {vk->fb.width, vk->fb.height}};
		ri.layerCount = 1;
		ri.colorAttachmentCount = vk->fb.color_count;
		ri.pColorAttachments = vk->fb.color_count ? color_atts : nullptr;
		ri.pDepthAttachment = vk->fb.ds_view ? &depth_att : nullptr;
		ri.pStencilAttachment = (vk->fb.ds_view && vk->fb.ds_has_stencil) ? &stencil_att : nullptr;

		vkCmdBeginRendering(currentFrame().cmd, &ri);
		vkCmdEndRendering(currentFrame().cmd);
		vk->fb.pending_clear = ClearFlags(0);
		return;
	}
	if (vk->fb.active) {
		vkCmdEndRendering(currentFrame().cmd);
		vk->fb.active = false;
	}
}

static void ensureRenderPassActive() {
	if (vk->fb.active) return;
	if (vk->fb.color_count == 0 && !vk->fb.ds_view) return;

	VkRenderingAttachmentInfo color_atts[MAX_COLOR_ATTACHMENTS] = {};
	for (u32 i = 0; i < vk->fb.color_count; ++i) {
		color_atts[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		color_atts[i].imageView = vk->fb.color_views[i];
		color_atts[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		color_atts[i].loadOp = u32(vk->fb.pending_clear & ClearFlags::COLOR) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		color_atts[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		memcpy(color_atts[i].clearValue.color.float32, vk->fb.clear_color, sizeof(float) * 4);
	}

	VkRenderingAttachmentInfo depth_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	VkRenderingAttachmentInfo stencil_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	if (vk->fb.ds_view) {
		const VkImageLayout ds_layout = vk->fb.ds_readonly ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		depth_att.imageView = vk->fb.ds_view;
		depth_att.imageLayout = ds_layout;
		depth_att.loadOp = u32(vk->fb.pending_clear & ClearFlags::DEPTH) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		depth_att.storeOp = vk->fb.ds_readonly ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE;
		depth_att.clearValue.depthStencil.depth = vk->fb.clear_depth;
		depth_att.clearValue.depthStencil.stencil = vk->fb.clear_stencil;

		stencil_att = depth_att;
		stencil_att.loadOp = u32(vk->fb.pending_clear & ClearFlags::STENCIL) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
	}

	VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
	ri.renderArea = {{0, 0}, {vk->fb.width, vk->fb.height}};
	ri.layerCount = 1;
	ri.colorAttachmentCount = vk->fb.color_count;
	ri.pColorAttachments = vk->fb.color_count ? color_atts : nullptr;
	ri.pDepthAttachment = vk->fb.ds_view ? &depth_att : nullptr;
	ri.pStencilAttachment = (vk->fb.ds_view && vk->fb.ds_has_stencil) ? &stencil_att : nullptr;

	vkCmdBeginRendering(currentFrame().cmd, &ri);
	vk->fb.active = true;
	vk->fb.pending_clear = ClearFlags(0);
	vk->last_gfx_pipeline = VK_NULL_HANDLE;
}

// -----------------------------------------------------------------------------
// Swapchain & Window helpers
// -----------------------------------------------------------------------------

static IVec2 getWindowSize(void* window_handle) {
	#if defined(_WIN32)
		RECT rect = {};
		if (GetClientRect((HWND)window_handle, &rect)) {
			return minimum(IVec2(rect.right - rect.left, rect.bottom - rect.top), IVec2(16384));
		}
	#else
		(void)window_handle;
	#endif
	return IVec2(0, 0);
}

static void destroySwapchain(Window& w) {
	if (!vk || !vk->device) return;
	for (u32 i = 0; i < w.image_count; ++i) {
		if (w.views[i]) vkDestroyImageView(vk->device, w.views[i], nullptr);
		w.views[i] = VK_NULL_HANDLE;
		w.images[i] = VK_NULL_HANDLE;
		w.layouts[i] = VK_IMAGE_LAYOUT_UNDEFINED;
	}
	w.image_count = 0;
	w.image_acquired = false;
	if (w.swapchain) {
		vkDestroySwapchainKHR(vk->device, w.swapchain, nullptr);
		w.swapchain = VK_NULL_HANDLE;
	}
}

static bool createSwapchain(Window& w, bool vsync) {
	if (!w.surface) return false;
	VkSurfaceCapabilitiesKHR caps;
	if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk->physical_device, w.surface, &caps) != VK_SUCCESS) return false;

	VkExtent2D extent = caps.currentExtent;
	if (extent.width == UINT32_MAX || extent.height == UINT32_MAX) {
		IVec2 sz = getWindowSize(w.handle);
		extent.width = clamp((u32)sz.x, caps.minImageExtent.width, caps.maxImageExtent.width);
		extent.height = clamp((u32)sz.y, caps.minImageExtent.height, caps.maxImageExtent.height);
	}
	if (extent.width == 0 || extent.height == 0) {
		w.size = IVec2(0, 0);
		return true; // minimized
	}

	u32 fmt_count = 0;
	vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical_device, w.surface, &fmt_count, nullptr);
	VkSurfaceFormatKHR fmts[32];
	fmt_count = minimum(fmt_count, (u32)lengthOf(fmts));
	vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical_device, w.surface, &fmt_count, fmts);

	VkSurfaceFormatKHR chosen = fmt_count ? fmts[0] : VkSurfaceFormatKHR{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
	for (u32 i = 0; i < fmt_count; ++i) {
		if ((fmts[i].format == VK_FORMAT_B8G8R8A8_SRGB || fmts[i].format == VK_FORMAT_R8G8B8A8_SRGB)
			&& fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
		{
			chosen = fmts[i];
			break;
		}
	}
	w.format = chosen.format;
	w.srgb_format = chosen.format;
	w.color_space = chosen.colorSpace;

	u32 mode_count = 0;
	vkGetPhysicalDeviceSurfacePresentModesKHR(vk->physical_device, w.surface, &mode_count, nullptr);
	VkPresentModeKHR modes[16];
	mode_count = minimum(mode_count, (u32)lengthOf(modes));
	vkGetPhysicalDeviceSurfacePresentModesKHR(vk->physical_device, w.surface, &mode_count, modes);

	VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
	if (!vsync) {
		for (u32 i = 0; i < mode_count; ++i) {
			if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR || modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) {
				present_mode = modes[i];
				if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) break;
			}
		}
	}

	u32 min_images = maximum(caps.minImageCount, present_mode == VK_PRESENT_MODE_MAILBOX_KHR ? 3u : NUM_BACKBUFFERS);
	if (caps.maxImageCount > 0 && min_images > caps.maxImageCount) min_images = caps.maxImageCount;

	VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
	sci.surface = w.surface;
	sci.minImageCount = min_images;
	sci.imageFormat = chosen.format;
	sci.imageColorSpace = chosen.colorSpace;
	sci.imageExtent = extent;
	sci.imageArrayLayers = 1;
	sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	sci.preTransform = caps.currentTransform;
	sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	sci.presentMode = present_mode;
	sci.clipped = VK_TRUE;
	sci.oldSwapchain = VK_NULL_HANDLE;

	if (vkCreateSwapchainKHR(vk->device, &sci, nullptr, &w.swapchain) != VK_SUCCESS) {
		logError("vkCreateSwapchainKHR failed");
		return false;
	}

	w.size = IVec2((i32)extent.width, (i32)extent.height);
	w.image_count = 8;
	vkGetSwapchainImagesKHR(vk->device, w.swapchain, &w.image_count, w.images);
	for (u32 i = 0; i < w.image_count; ++i) {
		VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
		iv.image = w.images[i];
		iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
		iv.format = w.format;
		iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		vkCreateImageView(vk->device, &iv, nullptr, &w.views[i]);
		w.layouts[i] = VK_IMAGE_LAYOUT_UNDEFINED;
	}
	w.image_acquired = false;
	w.needs_recreate = false;
	return true;
}

static bool initWindow(Window& w, void* window_handle, bool vsync) {
	w.handle = window_handle;
	#if defined(__linux__)
		VkXlibSurfaceCreateInfoKHR sc{VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR};
		sc.dpy = (Display*)os::getNativeDisplay();
		sc.window = (::Window)(uintptr_t)window_handle;
		if (vkCreateXlibSurfaceKHR(vk->instance, &sc, nullptr, &w.surface) != VK_SUCCESS) return false;
	#else
		VkWin32SurfaceCreateInfoKHR sc{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
		sc.hinstance = GetModuleHandle(nullptr);
		sc.hwnd = (HWND)window_handle;
		if (vkCreateWin32SurfaceKHR(vk->instance, &sc, nullptr, &w.surface) != VK_SUCCESS) return false;
	#endif

	VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	for (u32 i = 0; i < NUM_BACKBUFFERS; ++i) {
		vkCreateSemaphore(vk->device, &si, nullptr, &w.acquire_sem[i]);
	}
	for (u32 i = 0; i < 8; ++i) {
		vkCreateSemaphore(vk->device, &si, nullptr, &w.present_sem[i]);
	}
	return createSwapchain(w, vsync);
}

static void destroyWindow(Window& w) {
	if (!vk || !vk->device) return;
	destroySwapchain(w);
	for (u32 i = 0; i < NUM_BACKBUFFERS; ++i) {
		if (w.acquire_sem[i]) vkDestroySemaphore(vk->device, w.acquire_sem[i], nullptr);
		w.acquire_sem[i] = VK_NULL_HANDLE;
	}
	for (u32 i = 0; i < 8; ++i) {
		if (w.present_sem[i]) vkDestroySemaphore(vk->device, w.present_sem[i], nullptr);
		w.present_sem[i] = VK_NULL_HANDLE;
	}
	if (w.surface) {
		vkDestroySurfaceKHR(vk->instance, w.surface, nullptr);
		w.surface = VK_NULL_HANDLE;
	}
	w.handle = nullptr;
}

static bool ensureWindowImageAcquired(Window& w) {
	if (w.image_acquired) return true;
	if (!w.swapchain) {
		bool vsync = false;
		{
			MutexGuard g(vk->vsync_mutex);
			vsync = vk->vsync;
		}
		if (!createSwapchain(w, vsync) || !w.swapchain) return false;
	}

	VkResult res = vkAcquireNextImageKHR(vk->device, w.swapchain, UINT64_MAX, w.acquire_sem[vk->frame_idx], VK_NULL_HANDLE, &w.current_image);
	if (res == VK_ERROR_OUT_OF_DATE_KHR) {
		vkDeviceWaitIdle(vk->device);
		destroySwapchain(w);
		bool vsync = false;
		{
			MutexGuard g(vk->vsync_mutex);
			vsync = vk->vsync;
		}
		if (!createSwapchain(w, vsync) || !w.swapchain) return false;
		res = vkAcquireNextImageKHR(vk->device, w.swapchain, UINT64_MAX, w.acquire_sem[vk->frame_idx], VK_NULL_HANDLE, &w.current_image);
	}
	if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
		return false;
	}
	if (res == VK_SUBOPTIMAL_KHR) w.needs_recreate = true;
	w.image_acquired = true;
	w.last_used_frame = vk->frame_number;
	return true;
}

// -----------------------------------------------------------------------------
// Frame cleanup & begin
// -----------------------------------------------------------------------------

static void cleanupFrame(Frame& f) {
	// Resolve pending readbacks now that the fence has signaled
	for (Frame::PendingReadback& rb : f.readbacks) {
		if (rb.alloc.mapped_ptr) rb.callback.invoke(Span<const u8>(rb.alloc.mapped_ptr, rb.size));
		else rb.callback.invoke(Span<const u8>());
		if (rb.buffer) vkDestroyBuffer(vk->device, rb.buffer, nullptr);
		vk->gpu_alloc.free(vk->device, rb.alloc);
	}
	f.readbacks.clear();

	for (VkImageView v : f.destroy_views) vkDestroyImageView(vk->device, v, nullptr);
	f.destroy_views.clear();
	for (VkImage img : f.destroy_images) vkDestroyImage(vk->device, img, nullptr);
	f.destroy_images.clear();
	for (VkBuffer b : f.destroy_buffers) vkDestroyBuffer(vk->device, b, nullptr);
	f.destroy_buffers.clear();
	for (const GpuAlloc& a : f.destroy_allocs) vk->gpu_alloc.free(vk->device, a);
	f.destroy_allocs.clear();
	for (VkShaderModule sm : f.destroy_modules) vkDestroyShaderModule(vk->device, sm, nullptr);
	f.destroy_modules.clear();
	for (u32 id : f.destroy_bindless_ids) vk->bindless_alloc.free(id);
	f.destroy_bindless_ids.clear();

	if (vk->timestamp_pool) {
		for (Query* q : f.pending_timestamps) {
			u64 val = 0;
			if (vkGetQueryPoolResults(vk->device, vk->timestamp_pool, q->idx, 1, sizeof(u64), &val, sizeof(u64), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
				q->result = val;
			}
			q->ready = true;
		}
	}
	f.pending_timestamps.clear();

	if (vk->stats_pool) {
		for (Query* q : f.pending_stats) {
			u64 val = 0;
			if (vkGetQueryPoolResults(vk->device, vk->stats_pool, q->idx, 1, sizeof(u64), &val, sizeof(u64), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
				q->result = val;
			}
			q->ready = true;
		}
	}
	f.pending_stats.clear();

	for (Query* q : f.destroy_queries) LUMIX_DELETE(vk->allocator, q);
	f.destroy_queries.clear();
}

static void beginFrameRecording() {
	Frame& f = currentFrame();
	if (f.submitted) {
		vkWaitForFences(vk->device, 1, &f.fence, VK_TRUE, UINT64_MAX);
		f.submitted = false;
	}
	cleanupFrame(f);
	vkResetFences(vk->device, 1, &f.fence);
	vkResetCommandPool(vk->device, f.cmd_pool, 0);
	vkResetDescriptorPool(vk->device, f.desc_pool, 0);
	f.buf_scratch_offset = 0;
	f.tex_scratch_offset = 0;

	VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(f.cmd, &bi);

	vk->last_gfx_pipeline = VK_NULL_HANDLE;
	vk->last_compute_pipeline = VK_NULL_HANDLE;
	vk->current_set0 = VK_NULL_HANDLE;
	vk->desc_dirty = true;
	vk->set0_bound_gfx = false;
	vk->set0_bound_compute = false;
	vk->bindless_bound_gfx = false;
	vk->bindless_bound_compute = false;
	vk->fb = {};
	vk->scissor_set = false;
	vk->pending_barrier = false;
	vk->dirty_src_stages = 0;
	vk->dirty_src_access = 0;
}

// -----------------------------------------------------------------------------
// Descriptor set 0 allocation & binding
// -----------------------------------------------------------------------------

static void bindDescriptors(VkPipelineBindPoint bind_point) {
	Frame& f = currentFrame();
	if (vk->desc_dirty || !vk->current_set0) {
		VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
		ai.descriptorPool = f.desc_pool;
		ai.descriptorSetCount = 1;
		ai.pSetLayouts = &vk->set0_layout;
		VkDescriptorSet set0 = VK_NULL_HANDLE;
		if (vkAllocateDescriptorSets(vk->device, &ai, &set0) != VK_SUCCESS) {
			logError("Failed to allocate per-draw Vulkan descriptor set");
			return;
		}

		VkDescriptorBufferInfo ubo_infos[UNIFORM_BLOCK_COUNT + 1] = {};
		VkWriteDescriptorSet writes[UNIFORM_BLOCK_COUNT + 1 + MAX_SHADER_BUFFERS] = {};
		u32 write_count = 0;

		for (u32 i = 0; i < UNIFORM_BLOCK_COUNT; ++i) {
			if (vk->uniform_blocks[i].buffer) {
				ubo_infos[i].buffer = vk->uniform_blocks[i].buffer;
				ubo_infos[i].offset = vk->uniform_blocks[i].offset;
				ubo_infos[i].range = vk->uniform_blocks[i].size ? vk->uniform_blocks[i].size : VK_WHOLE_SIZE;
			} else {
				ubo_infos[i].buffer = vk->dummy_buffer;
				ubo_infos[i].offset = 0;
				ubo_infos[i].range = VK_WHOLE_SIZE;
			}
			VkWriteDescriptorSet& w = writes[write_count++];
			w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			w.dstSet = set0;
			w.dstBinding = BINDING_UBO_BASE + i;
			w.descriptorCount = 1;
			w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			w.pBufferInfo = &ubo_infos[i];
		}
		// b6 (DrawId) dummy binding
		ubo_infos[UNIFORM_BLOCK_COUNT] = {vk->dummy_buffer, 0, VK_WHOLE_SIZE};
		{
			VkWriteDescriptorSet& w = writes[write_count++];
			w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			w.dstSet = set0;
			w.dstBinding = BINDING_UBO_BASE + UNIFORM_BLOCK_COUNT;
			w.descriptorCount = 1;
			w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			w.pBufferInfo = &ubo_infos[UNIFORM_BLOCK_COUNT];
		}

		VkDescriptorBufferInfo srv_infos[MAX_SHADER_BUFFERS] = {};
		for (u32 i = 0; i < MAX_SHADER_BUFFERS; ++i) {
			BufferHandle b = (i < vk->shader_buffer_count) ? vk->shader_buffers[i] : INVALID_BUFFER;
			if (b && b->buffer) {
				srv_infos[i] = {b->buffer, 0, VK_WHOLE_SIZE};
			} else {
				srv_infos[i] = {vk->dummy_buffer, 0, VK_WHOLE_SIZE};
			}
			VkWriteDescriptorSet& w = writes[write_count++];
			w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			w.dstSet = set0;
			w.dstBinding = BINDING_SRV_BASE + i;
			w.descriptorCount = 1;
			w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			w.pBufferInfo = &srv_infos[i];
		}

		vkUpdateDescriptorSets(vk->device, write_count, writes, 0, nullptr);
		vk->current_set0 = set0;
		vk->desc_dirty = false;
		vk->set0_bound_gfx = false;
		vk->set0_bound_compute = false;
	}

	bool& set0_bound = (bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS) ? vk->set0_bound_gfx : vk->set0_bound_compute;
	bool& bindless_bound = (bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS) ? vk->bindless_bound_gfx : vk->bindless_bound_compute;

	if (!set0_bound && !bindless_bound) {
		VkDescriptorSet sets[2] = {vk->current_set0, vk->bindless_set};
		vkCmdBindDescriptorSets(f.cmd, bind_point, vk->pipeline_layout, 0, 2, sets, 0, nullptr);
		set0_bound = true;
		bindless_bound = true;
	} else if (!set0_bound) {
		vkCmdBindDescriptorSets(f.cmd, bind_point, vk->pipeline_layout, 0, 1, &vk->current_set0, 0, nullptr);
		set0_bound = true;
	} else if (!bindless_bound) {
		vkCmdBindDescriptorSets(f.cmd, bind_point, vk->pipeline_layout, 1, 1, &vk->bindless_set, 0, nullptr);
		bindless_bound = true;
	}
}

// -----------------------------------------------------------------------------
// Pipeline cache (Graphics & Compute)
// -----------------------------------------------------------------------------

static VkPipeline getGraphicsPipeline(ProgramHandle prog) {
	if (!prog || !prog->vs || !prog->ps) return VK_NULL_HANDLE;

	RollingStableHasher hasher;
	hasher.begin();
	hasher.update(&prog->pso_hash, sizeof(prog->pso_hash));
	hasher.update(&vk->fb.ds_format, sizeof(vk->fb.ds_format));
	hasher.update(&vk->fb.color_count, sizeof(vk->fb.color_count));
	if (vk->fb.color_count > 0) {
		hasher.update(vk->fb.color_formats, sizeof(VkFormat) * vk->fb.color_count);
	}
	const StableHash hash = hasher.end64();

	auto iter = vk->pso_cache.find(hash);
	if (iter.isValid()) return iter.value();

	VkPipelineShaderStageCreateInfo stages[2] = {};
	stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = prog->vs;
	stages[0].pName = "mainVS";

	stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = prog->ps;
	stages[1].pName = "mainPS";

	// attribute i of the vertex layout is TEXCOORDi, instanced attributes are in binding 1; strides are dynamic (bindVertexBuffer)
	VkVertexInputAttributeDescription vi_attrs[VertexDecl::MAX_ATTRIBUTES];
	VkVertexInputBindingDescription vi_bindings[2];
	u32 vi_attr_count = 0;
	bool binding_used[2] = {false, false};
	for (u32 i = 0; i < prog->attribute_count; ++i) {
		if (prog->input_locations[i] == 0xff) continue;
		const Attribute& attr = prog->attributes[i];
		const u32 binding = (attr.flags & Attribute::INSTANCED) ? 1 : 0;
		binding_used[binding] = true;
		VkVertexInputAttributeDescription& desc = vi_attrs[vi_attr_count++];
		desc.location = prog->input_locations[i];
		desc.binding = binding;
		desc.format = toVkFormat(attr);
		desc.offset = attr.byte_offset;
	}
	u32 vi_binding_count = 0;
	for (u32 i = 0; i < 2; ++i) {
		if (!binding_used[i]) continue;
		vi_bindings[vi_binding_count++] = {i, 0, i == 1 ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
	}
	VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	vi.vertexAttributeDescriptionCount = vi_attr_count;
	vi.pVertexAttributeDescriptions = vi_attrs;
	vi.vertexBindingDescriptionCount = vi_binding_count;
	vi.pVertexBindingDescriptions = vi_bindings;

	VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	ia.topology = toVkTopology(prog->primitive_type);

	VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	vp.viewportCount = 1;
	vp.scissorCount = 1;

	const StateFlags state = prog->state;
	VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	rs.polygonMode = (u64(state & StateFlags::WIREFRAME) && vk->has_fill_mode_non_solid) ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
	if (u64(state & StateFlags::CULL_BACK)) rs.cullMode = VK_CULL_MODE_BACK_BIT;
	else if (u64(state & StateFlags::CULL_FRONT)) rs.cullMode = VK_CULL_MODE_FRONT_BIT;
	else rs.cullMode = VK_CULL_MODE_NONE;
	rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	rs.depthClampEnable = vk->has_depth_clamp ? VK_TRUE : VK_FALSE;
	rs.lineWidth = 1.0f;

	VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
	ds.depthTestEnable = u64(state & StateFlags::DEPTH_FUNCTION) != 0 ? VK_TRUE : VK_FALSE;
	ds.depthWriteEnable = (u64(state & StateFlags::DEPTH_WRITE) && ds.depthTestEnable) ? VK_TRUE : VK_FALSE;
	if (u64(state & StateFlags::DEPTH_FN_GREATER)) ds.depthCompareOp = VK_COMPARE_OP_GREATER;
	else if (u64(state & StateFlags::DEPTH_FN_EQUAL)) ds.depthCompareOp = VK_COMPARE_OP_EQUAL;
	else ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;

	const StencilFuncs sfunc = (StencilFuncs)((u64(state) >> 31) & 0xf);
	ds.stencilTestEnable = sfunc != StencilFuncs::DISABLE ? VK_TRUE : VK_FALSE;
	if (ds.stencilTestEnable) {
		VkStencilOpState sop = {};
		sop.compareMask = u8(u64(state) >> 43);
		sop.writeMask = u8(u64(state) >> 23);
		sop.reference = u8(u64(state) >> 35);
		switch (sfunc) {
			case StencilFuncs::ALWAYS: sop.compareOp = VK_COMPARE_OP_ALWAYS; break;
			case StencilFuncs::EQUAL: sop.compareOp = VK_COMPARE_OP_EQUAL; break;
			case StencilFuncs::NOT_EQUAL: sop.compareOp = VK_COMPARE_OP_NOT_EQUAL; break;
			default: sop.compareOp = VK_COMPARE_OP_ALWAYS; break;
		}
		sop.failOp = toVkStencilOp(StencilOps((u64(state) >> 51) & 0xf));
		sop.depthFailOp = toVkStencilOp(StencilOps((u64(state) >> 55) & 0xf));
		sop.passOp = toVkStencilOp(StencilOps((u64(state) >> 59) & 0xf));
		ds.front = sop;
		ds.back = sop;
	}

	const u16 blend_bits = u16(u64(state) >> 7);
	VkPipelineColorBlendAttachmentState cb_atts[MAX_COLOR_ATTACHMENTS] = {};
	for (u32 i = 0; i < vk->fb.color_count; ++i) {
		cb_atts[i].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
		if (blend_bits) {
			cb_atts[i].blendEnable = VK_TRUE;
			cb_atts[i].srcColorBlendFactor = toVkBlendFactor((BlendFactors)(blend_bits & 0xf));
			cb_atts[i].dstColorBlendFactor = toVkBlendFactor((BlendFactors)((blend_bits >> 4) & 0xf));
			cb_atts[i].colorBlendOp = VK_BLEND_OP_ADD;
			cb_atts[i].srcAlphaBlendFactor = toVkBlendFactor((BlendFactors)((blend_bits >> 8) & 0xf));
			cb_atts[i].dstAlphaBlendFactor = toVkBlendFactor((BlendFactors)((blend_bits >> 12) & 0xf));
			cb_atts[i].alphaBlendOp = VK_BLEND_OP_ADD;
		}
	}

	VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	cb.attachmentCount = vk->fb.color_count;
	cb.pAttachments = vk->fb.color_count ? cb_atts : nullptr;

	VkDynamicState dyn_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE};
	VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	dyn.dynamicStateCount = vi_binding_count > 0 ? 3u : 2u;
	dyn.pDynamicStates = dyn_states;

	VkPipelineRenderingCreateInfo rend{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	rend.colorAttachmentCount = vk->fb.color_count;
	rend.pColorAttachmentFormats = vk->fb.color_count ? vk->fb.color_formats : nullptr;
	rend.depthAttachmentFormat = vk->fb.ds_format;
	rend.stencilAttachmentFormat = vk->fb.ds_has_stencil ? vk->fb.ds_format : VK_FORMAT_UNDEFINED;

	VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	gpci.pNext = &rend;
	gpci.stageCount = 2;
	gpci.pStages = stages;
	gpci.pVertexInputState = &vi;
	gpci.pInputAssemblyState = &ia;
	gpci.pViewportState = &vp;
	gpci.pRasterizationState = &rs;
	gpci.pMultisampleState = &ms;
	gpci.pDepthStencilState = &ds;
	gpci.pColorBlendState = &cb;
	gpci.pDynamicState = &dyn;
	gpci.layout = vk->pipeline_layout;

	VkPipeline pipe = VK_NULL_HANDLE;
	if (vkCreateGraphicsPipelines(vk->device, vk->pipeline_cache, 1, &gpci, nullptr, &pipe) != VK_SUCCESS) {
		logError("Failed to create Vulkan graphics pipeline for ", prog->name);
		pipe = VK_NULL_HANDLE;
	}
	vk->pso_cache.insert(hash, pipe);
	return pipe;
}

static VkPipeline getComputePipeline(ProgramHandle prog) {
	if (!prog || !prog->cs) return VK_NULL_HANDLE;
	auto iter = vk->pso_cache.find(prog->pso_hash);
	if (iter.isValid()) return iter.value();

	VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
	cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	cpci.stage.module = prog->cs;
	cpci.stage.pName = "main";
	cpci.layout = vk->pipeline_layout;

	VkPipeline pipe = VK_NULL_HANDLE;
	if (vkCreateComputePipelines(vk->device, vk->pipeline_cache, 1, &cpci, nullptr, &pipe) != VK_SUCCESS) {
		logError("Failed to create Vulkan compute pipeline for ", prog->name);
		pipe = VK_NULL_HANDLE;
	}
	vk->pso_cache.insert(prog->pso_hash, pipe);
	return pipe;
}

static void flushPendingBarrier() {
	if (!vk || !vk->pending_barrier) return;
	vk->pending_barrier = false;
	if (vk->dirty_src_stages == 0) return;
	flushPendingClearAndEndRenderPass();
	VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
	mb.srcStageMask = vk->dirty_src_stages;
	mb.srcAccessMask = vk->dirty_src_access;
	mb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT;
	mb.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
	VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	dep.memoryBarrierCount = 1;
	dep.pMemoryBarriers = &mb;
	vkCmdPipelineBarrier2(currentFrame().cmd, &dep);
	vk->dirty_src_stages = 0;
	vk->dirty_src_access = 0;
}

static bool prepareGraphicsDraw() {
	if (!vk || !vk->current_program) return false;
	if (vk->fb.color_count == 0 && !vk->fb.ds_view) return false;

	VkPipeline pipe = getGraphicsPipeline(vk->current_program);
	if (!pipe) return false;

	flushPendingBarrier();
	ensureRenderPassActive();
	VkCommandBuffer cmd = currentFrame().cmd;
	if (pipe != vk->last_gfx_pipeline) {
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
		vk->last_gfx_pipeline = pipe;
	}

	vkCmdSetViewport(cmd, 0, 1, &vk->current_viewport);
	VkRect2D sc = vk->scissor_set ? vk->current_scissor : VkRect2D{{0, 0}, {vk->fb.width, vk->fb.height}};
	vkCmdSetScissor(cmd, 0, 1, &sc);

	if (vk->current_program->vertex_binding_mask) {
		VkBuffer buffers[2];
		VkDeviceSize offsets[2];
		VkDeviceSize strides[2];
		for (u32 i = 0; i < 2; ++i) {
			const VKState::VertexBufferBinding& b = vk->vertex_buffers[i];
			const bool bound = b.buffer && b.buffer->buffer;
			buffers[i] = bound ? b.buffer->buffer : vk->dummy_buffer;
			offsets[i] = bound ? b.offset : 0;
			strides[i] = bound ? b.stride : 0;
		}
		vkCmdBindVertexBuffers2(cmd, 0, 2, buffers, offsets, nullptr, strides);
	}

	bindDescriptors(VK_PIPELINE_BIND_POINT_GRAPHICS);
	vk->dirty_src_stages |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT;
	vk->dirty_src_access |= VK_ACCESS_2_SHADER_WRITE_BIT;
	return true;
}

static bool prepareComputeDispatch() {
	if (!vk || !vk->current_program) return false;
	flushPendingClearAndEndRenderPass();
	flushPendingBarrier();

	VkPipeline pipe = getComputePipeline(vk->current_program);
	if (!pipe) return false;

	VkCommandBuffer cmd = currentFrame().cmd;
	if (pipe != vk->last_compute_pipeline) {
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
		vk->last_compute_pipeline = pipe;
	}
	bindDescriptors(VK_PIPELINE_BIND_POINT_COMPUTE);
	vk->dirty_src_stages |= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
	vk->dirty_src_access |= VK_ACCESS_2_SHADER_WRITE_BIT;
	return true;
}

// -----------------------------------------------------------------------------
// Validation callback
// -----------------------------------------------------------------------------

static VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(
	VkDebugUtilsMessageSeverityFlagBitsEXT severity,
	VkDebugUtilsMessageTypeFlagsEXT,
	const VkDebugUtilsMessengerCallbackDataEXT* data,
	void*)
{
	if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
		logError("Vulkan: ", data->pMessage);
	} else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
		logWarning("Vulkan: ", data->pMessage);
	}
	return VK_FALSE;
}

// -----------------------------------------------------------------------------
// Public gpu:: API
// -----------------------------------------------------------------------------

void preinit(IAllocator& allocator, bool) {
	g_preinit_allocator = &allocator;
	vk = LUMIX_NEW(allocator, VKState)(allocator);
}

IAllocator& getAllocator() {
	return vk ? (IAllocator&)vk->allocator : *g_preinit_allocator;
}

bool init(void* window_handle, InitFlags flags) {
	PROFILE_FUNCTION();
	ASSERT(vk);

	if (!loadVulkanLoader()) {
		logError("Failed to load Vulkan runtime (vulkan-1.dll / libvulkan.so.1)");
		return false;
	}

	const bool want_debug = u32(flags & (InitFlags::DEBUG | InitFlags::GPU_VALIDATION)) != 0;

	VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
	app.pApplicationName = "LumixEngine";
	app.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
	app.pEngineName = "LumixEngine";
	app.engineVersion = VK_MAKE_VERSION(1, 0, 0);
	app.apiVersion = VK_API_VERSION_1_3;

	const char* inst_exts[4];
	u32 inst_ext_count = 0;
	inst_exts[inst_ext_count++] = VK_KHR_SURFACE_EXTENSION_NAME;
	#if defined(__linux__)
		inst_exts[inst_ext_count++] = VK_KHR_XLIB_SURFACE_EXTENSION_NAME;
	#else
		inst_exts[inst_ext_count++] = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
	#endif

	bool has_debug_utils = false;
	bool has_validation = false;
	if (want_debug) {
		u32 ext_count = 0;
		vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, nullptr);
		Array<VkExtensionProperties> exts(vk->allocator);
		exts.resize(ext_count);
		vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, exts.begin());
		for (const VkExtensionProperties& e : exts) {
			if (strcmp(e.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) {
				has_debug_utils = true;
				break;
			}
		}
		if (has_debug_utils) inst_exts[inst_ext_count++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;

		u32 layer_count = 0;
		vkEnumerateInstanceLayerProperties(&layer_count, nullptr);
		Array<VkLayerProperties> layers(vk->allocator);
		layers.resize(layer_count);
		vkEnumerateInstanceLayerProperties(&layer_count, layers.begin());
		for (const VkLayerProperties& l : layers) {
			if (strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
				has_validation = true;
				break;
			}
		}
	}

	const char* val_layer = "VK_LAYER_KHRONOS_validation";
	VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	ici.pApplicationInfo = &app;
	ici.enabledExtensionCount = inst_ext_count;
	ici.ppEnabledExtensionNames = inst_exts;
	if (has_validation) {
		ici.enabledLayerCount = 1;
		ici.ppEnabledLayerNames = &val_layer;
	}

	if (vkCreateInstance(&ici, nullptr, &vk->instance) != VK_SUCCESS) {
		logError("vkCreateInstance failed (Vulkan 1.3 required)");
		return false;
	}
	if (!loadVulkanInstanceFuncs(vk->instance)) {
		logError("Failed to load Vulkan instance functions");
		return false;
	}

	if (has_debug_utils) {
		auto create_dbg = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(vk->instance, "vkCreateDebugUtilsMessengerEXT");
		if (create_dbg) {
			VkDebugUtilsMessengerCreateInfoEXT dci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
			dci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
			dci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
			dci.pfnUserCallback = debugCallback;
			create_dbg(vk->instance, &dci, nullptr, &vk->debug_messenger);
		}
	}

	// Create primary window surface first so we can check present support
	VkSurfaceKHR probe_surface = VK_NULL_HANDLE;
	#if defined(__linux__)
		VkXlibSurfaceCreateInfoKHR sc{VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR};
		sc.dpy = (Display*)os::getNativeDisplay();
		sc.window = (::Window)(uintptr_t)window_handle;
		if (vkCreateXlibSurfaceKHR(vk->instance, &sc, nullptr, &probe_surface) != VK_SUCCESS) return false;
	#else
		VkWin32SurfaceCreateInfoKHR sc{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
		sc.hinstance = GetModuleHandle(nullptr);
		sc.hwnd = (HWND)window_handle;
		if (vkCreateWin32SurfaceKHR(vk->instance, &sc, nullptr, &probe_surface) != VK_SUCCESS) return false;
	#endif

	u32 gpu_count = 0;
	vkEnumeratePhysicalDevices(vk->instance, &gpu_count, nullptr);
	if (gpu_count == 0) {
		vkDestroySurfaceKHR(vk->instance, probe_surface, nullptr);
		logError("No Vulkan physical devices found");
		return false;
	}
	VkPhysicalDevice gpus[16];
	gpu_count = minimum(gpu_count, (u32)lengthOf(gpus));
	vkEnumeratePhysicalDevices(vk->instance, &gpu_count, gpus);

	int best_score = -1;
	for (u32 i = 0; i < gpu_count; ++i) {
		VkPhysicalDeviceProperties props;
		vkGetPhysicalDeviceProperties(gpus[i], &props);
		if (props.apiVersion < VK_API_VERSION_1_3) continue;

		u32 qf_count = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qf_count, nullptr);
		VkQueueFamilyProperties qfs[32];
		qf_count = minimum(qf_count, (u32)lengthOf(qfs));
		vkGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qf_count, qfs);

		for (u32 q = 0; q < qf_count; ++q) {
			VkBool32 present = VK_FALSE;
			vkGetPhysicalDeviceSurfaceSupportKHR(gpus[i], q, probe_surface, &present);
			const VkQueueFlags need = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
			if (present && (qfs[q].queueFlags & need) == need) {
				int score = (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? 100 : 10;
				if (score > best_score) {
					best_score = score;
					vk->physical_device = gpus[i];
					vk->device_props = props;
					vk->queue_family = q;
				}
				break;
			}
		}
	}
	vkDestroySurfaceKHR(vk->instance, probe_surface, nullptr);

	if (!vk->physical_device) {
		logError("No Vulkan 1.3 GPU with graphics+compute+present support found");
		return false;
	}

	logInfo("Vulkan GPU: ", vk->device_props.deviceName);
	vkGetPhysicalDeviceMemoryProperties(vk->physical_device, &vk->mem_props);

	// Query supported features
	VkPhysicalDeviceVulkan13Features avail13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
	VkPhysicalDeviceVulkan12Features avail12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
	avail12.pNext = &avail13;
	VkPhysicalDeviceVulkan11Features avail11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
	avail11.pNext = &avail12;
	VkPhysicalDeviceFeatures2 avail2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
	avail2.pNext = &avail11;
	vkGetPhysicalDeviceFeatures2(vk->physical_device, &avail2);

	VkPhysicalDeviceVulkan13Features feat13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
	feat13.dynamicRendering = VK_TRUE;
	feat13.synchronization2 = VK_TRUE;
	feat13.shaderDemoteToHelperInvocation = avail13.shaderDemoteToHelperInvocation;

	VkPhysicalDeviceVulkan12Features feat12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
	feat12.pNext = &feat13;
	feat12.descriptorIndexing = VK_TRUE;
	feat12.runtimeDescriptorArray = avail12.runtimeDescriptorArray;
	feat12.descriptorBindingPartiallyBound = VK_TRUE;
	feat12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
	feat12.descriptorBindingStorageImageUpdateAfterBind = VK_TRUE;
	feat12.descriptorBindingStorageBufferUpdateAfterBind = VK_TRUE;
	feat12.shaderSampledImageArrayNonUniformIndexing = avail12.shaderSampledImageArrayNonUniformIndexing;
	feat12.shaderStorageBufferArrayNonUniformIndexing = avail12.shaderStorageBufferArrayNonUniformIndexing;
	feat12.shaderStorageImageArrayNonUniformIndexing = avail12.shaderStorageImageArrayNonUniformIndexing;
	feat12.drawIndirectCount = avail12.drawIndirectCount;
	feat12.hostQueryReset = avail12.hostQueryReset;

	// SV_InstanceID without the base instance (-fvk-support-nonzero-base-instance) needs DrawParameters
	VkPhysicalDeviceVulkan11Features feat11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
	feat11.pNext = &feat12;
	feat11.shaderDrawParameters = avail11.shaderDrawParameters;
	if (!avail11.shaderDrawParameters) logWarning("Vulkan: shaderDrawParameters is not supported, shaders using SV_InstanceID will fail");

	VkPhysicalDeviceFeatures2 feat2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
	feat2.pNext = &feat11;
	feat2.features.fillModeNonSolid = avail2.features.fillModeNonSolid;
	feat2.features.samplerAnisotropy = avail2.features.samplerAnisotropy;
	feat2.features.imageCubeArray = avail2.features.imageCubeArray;
	feat2.features.shaderStorageImageExtendedFormats = avail2.features.shaderStorageImageExtendedFormats;
	feat2.features.shaderStorageImageReadWithoutFormat = avail2.features.shaderStorageImageReadWithoutFormat;
	feat2.features.shaderStorageImageWriteWithoutFormat = avail2.features.shaderStorageImageWriteWithoutFormat;
	feat2.features.fragmentStoresAndAtomics = avail2.features.fragmentStoresAndAtomics;
	feat2.features.vertexPipelineStoresAndAtomics = avail2.features.vertexPipelineStoresAndAtomics;
	feat2.features.drawIndirectFirstInstance = avail2.features.drawIndirectFirstInstance;
	feat2.features.multiDrawIndirect = avail2.features.multiDrawIndirect;
	feat2.features.depthClamp = avail2.features.depthClamp;
	feat2.features.pipelineStatisticsQuery = avail2.features.pipelineStatisticsQuery;
	vk->has_fill_mode_non_solid = avail2.features.fillModeNonSolid == VK_TRUE;
	vk->has_depth_clamp = avail2.features.depthClamp == VK_TRUE;
	vk->has_pipeline_stats = avail2.features.pipelineStatisticsQuery == VK_TRUE;

	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
	qci.queueFamilyIndex = vk->queue_family;
	qci.queueCount = 1;
	qci.pQueuePriorities = &prio;

	const char* dev_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
	VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
	dci.pNext = &feat2;
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qci;
	dci.enabledExtensionCount = (u32)lengthOf(dev_exts);
	dci.ppEnabledExtensionNames = dev_exts;

	if (vkCreateDevice(vk->physical_device, &dci, nullptr, &vk->device) != VK_SUCCESS) {
		logError("vkCreateDevice failed");
		return false;
	}
	if (!loadVulkanDeviceFuncs(vk->device)) {
		logError("Failed to load Vulkan device functions");
		return false;
	}
	vkGetDeviceQueue(vk->device, vk->queue_family, 0, &vk->queue);

	if (has_debug_utils) {
		vk->pfn_begin_label = (PFN_vkCmdBeginDebugUtilsLabelEXT)vkGetDeviceProcAddr(vk->device, "vkCmdBeginDebugUtilsLabelEXT");
		vk->pfn_end_label = (PFN_vkCmdEndDebugUtilsLabelEXT)vkGetDeviceProcAddr(vk->device, "vkCmdEndDebugUtilsLabelEXT");
		vk->pfn_set_name = (PFN_vkSetDebugUtilsObjectNameEXT)vkGetDeviceProcAddr(vk->device, "vkSetDebugUtilsObjectNameEXT");
	}

	// Samplers (s0: LinearClamp, s1: LinearWrap, s2: NearestClamp, s3: NearestWrap)
	auto makeSampler = [&](VkFilter filter, VkSamplerMipmapMode mip, VkSamplerAddressMode addr) -> VkSampler {
		VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
		sci.magFilter = filter;
		sci.minFilter = filter;
		sci.mipmapMode = mip;
		sci.addressModeU = addr;
		sci.addressModeV = addr;
		sci.addressModeW = addr;
		sci.minLod = 0.0f;
		sci.maxLod = VK_LOD_CLAMP_NONE;
		sci.maxAnisotropy = 1.0f;
		VkSampler s = VK_NULL_HANDLE;
		vkCreateSampler(vk->device, &sci, nullptr, &s);
		return s;
	};
	vk->samplers[0] = makeSampler(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
	vk->samplers[1] = makeSampler(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT);
	vk->samplers[2] = makeSampler(VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
	vk->samplers[3] = makeSampler(VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT);

	// Set 0 layout: b0..b6 (UBO), t0..t15 (SSBO), s0..s3 (immutable samplers)
	{
		VkDescriptorSetLayoutBinding bindings[7 + MAX_SHADER_BUFFERS + 4] = {};
		u32 b_idx = 0;
		for (u32 i = 0; i < 7; ++i) {
			bindings[b_idx].binding = BINDING_UBO_BASE + i;
			bindings[b_idx].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			bindings[b_idx].descriptorCount = 1;
			bindings[b_idx].stageFlags = VK_SHADER_STAGE_ALL;
			++b_idx;
		}
		for (u32 i = 0; i < MAX_SHADER_BUFFERS; ++i) {
			bindings[b_idx].binding = BINDING_SRV_BASE + i;
			bindings[b_idx].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			bindings[b_idx].descriptorCount = 1;
			bindings[b_idx].stageFlags = VK_SHADER_STAGE_ALL;
			++b_idx;
		}
		for (u32 i = 0; i < 4; ++i) {
			bindings[b_idx].binding = BINDING_SAMPLER_BASE + i;
			bindings[b_idx].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
			bindings[b_idx].descriptorCount = 1;
			bindings[b_idx].stageFlags = VK_SHADER_STAGE_ALL;
			bindings[b_idx].pImmutableSamplers = &vk->samplers[i];
			++b_idx;
		}
		VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
		lci.bindingCount = b_idx;
		lci.pBindings = bindings;
		if (vkCreateDescriptorSetLayout(vk->device, &lci, nullptr, &vk->set0_layout) != VK_SUCCESS) return false;
	}

	// Set 1 layout: global bindless descriptor set (8 bindings)
	{
		VkPhysicalDeviceVulkan12Properties props12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
		VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
		props2.pNext = &props12;
		vkGetPhysicalDeviceProperties2(vk->physical_device, &props2);

		u32 limit = DEFAULT_MAX_BINDLESS;
		if (props12.maxDescriptorSetUpdateAfterBindSampledImages > 0)
			limit = minimum(limit, props12.maxDescriptorSetUpdateAfterBindSampledImages / 4);
		if (props12.maxDescriptorSetUpdateAfterBindStorageBuffers > 0)
			limit = minimum(limit, props12.maxDescriptorSetUpdateAfterBindStorageBuffers / 3);
		if (props12.maxDescriptorSetUpdateAfterBindStorageImages > 0)
			limit = minimum(limit, props12.maxDescriptorSetUpdateAfterBindStorageImages);
		vk->max_bindless = maximum(limit, 256u);
		vk->bindless_alloc.max_count = vk->max_bindless;

		const VkDescriptorType types[8] = {
			VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  // 0: 2D
			VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  // 1: CubeArray
			VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  // 2: 2DArray
			VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  // 3: Cube
			VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 4: ByteAddressBuffer
			VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  // 5: RWTexture2D
			VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 6: RWByteAddressBuffer
			VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 7: globallycoherent RWByteAddressBuffer
		};
		VkDescriptorSetLayoutBinding bindings[8] = {};
		VkDescriptorBindingFlags bflags[8] = {};
		for (u32 i = 0; i < 8; ++i) {
			bindings[i].binding = i;
			bindings[i].descriptorType = types[i];
			bindings[i].descriptorCount = vk->max_bindless;
			bindings[i].stageFlags = VK_SHADER_STAGE_ALL;
			bflags[i] = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
		}
		VkDescriptorSetLayoutBindingFlagsCreateInfo bfci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
		bfci.bindingCount = 8;
		bfci.pBindingFlags = bflags;

		VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
		lci.pNext = &bfci;
		lci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
		lci.bindingCount = 8;
		lci.pBindings = bindings;
		if (vkCreateDescriptorSetLayout(vk->device, &lci, nullptr, &vk->set1_layout) != VK_SUCCESS) return false;

		VkDescriptorPoolSize pool_sizes[] = {
			{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, vk->max_bindless * 4},
			{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, vk->max_bindless},
			{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, vk->max_bindless * 3},
		};
		VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
		pci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
		pci.maxSets = 1;
		pci.poolSizeCount = (u32)lengthOf(pool_sizes);
		pci.pPoolSizes = pool_sizes;
		if (vkCreateDescriptorPool(vk->device, &pci, nullptr, &vk->bindless_pool) != VK_SUCCESS) return false;

		VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
		dsai.descriptorPool = vk->bindless_pool;
		dsai.descriptorSetCount = 1;
		dsai.pSetLayouts = &vk->set1_layout;
		if (vkAllocateDescriptorSets(vk->device, &dsai, &vk->bindless_set) != VK_SUCCESS) return false;
	}

	// Pipeline layout
	{
		VkDescriptorSetLayout set_layouts[2] = {vk->set0_layout, vk->set1_layout};
		VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
		plci.setLayoutCount = 2;
		plci.pSetLayouts = set_layouts;
		if (vkCreatePipelineLayout(vk->device, &plci, nullptr, &vk->pipeline_layout) != VK_SUCCESS) return false;
	}

	// Dummy buffer for unbound UBO/SSBO slots
	if (!createRawBuffer(256,
		VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
		vk->dummy_buffer, vk->dummy_buffer_alloc))
	{
		return false;
	}
	if (vk->dummy_buffer_alloc.mapped_ptr) {
		memset(vk->dummy_buffer_alloc.mapped_ptr, 0, 256);
	}

	// Timestamp query pool
	{
		VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
		qpci.queryCount = TIMESTAMP_QUERY_COUNT;
		if (vkCreateQueryPool(vk->device, &qpci, nullptr, &vk->timestamp_pool) == VK_SUCCESS && avail12.hostQueryReset) {
			vkResetQueryPool(vk->device, vk->timestamp_pool, 0, TIMESTAMP_QUERY_COUNT);
		}
	}

	// Pipeline statistics query pool (clipping invocations = triangles)
	if (vk->has_pipeline_stats) {
		VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		qpci.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
		qpci.queryCount = STATS_QUERY_COUNT;
		qpci.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT;
		if (vkCreateQueryPool(vk->device, &qpci, nullptr, &vk->stats_pool) == VK_SUCCESS && avail12.hostQueryReset) {
			vkResetQueryPool(vk->device, vk->stats_pool, 0, STATS_QUERY_COUNT);
		}
	}

	// Per-frame resources
	for (u32 i = 0; i < NUM_BACKBUFFERS; ++i) {
		Frame& f = vk->frames[i];
		VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		cpci.queueFamilyIndex = vk->queue_family;
		cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		if (vkCreateCommandPool(vk->device, &cpci, nullptr, &f.cmd_pool) != VK_SUCCESS) return false;

		VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		cbai.commandPool = f.cmd_pool;
		cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cbai.commandBufferCount = 1;
		if (vkAllocateCommandBuffers(vk->device, &cbai, &f.cmd) != VK_SUCCESS) return false;

		VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
		if (vkCreateFence(vk->device, &fci, nullptr, &f.fence) != VK_SUCCESS) return false;

		VkDescriptorPoolSize dp_sizes[] = {
			{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, MAX_PER_FRAME_DESCRIPTOR_SETS * 7},
			{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, MAX_PER_FRAME_DESCRIPTOR_SETS * MAX_SHADER_BUFFERS},
			{VK_DESCRIPTOR_TYPE_SAMPLER, MAX_PER_FRAME_DESCRIPTOR_SETS * 4},
		};
		VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
		dpci.maxSets = MAX_PER_FRAME_DESCRIPTOR_SETS;
		dpci.poolSizeCount = (u32)lengthOf(dp_sizes);
		dpci.pPoolSizes = dp_sizes;
		if (vkCreateDescriptorPool(vk->device, &dpci, nullptr, &f.desc_pool) != VK_SUCCESS) return false;

		if (!createRawBuffer(BUFFER_SCRATCH_SIZE, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			f.buf_scratch, f.buf_scratch_alloc)) return false;

		if (!createRawBuffer(TEXTURE_SCRATCH_SIZE, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			f.tex_scratch, f.tex_scratch_alloc)) return false;
	}

	// Primary window
	if (!initWindow(vk->windows[0], window_handle, vk->vsync)) {
		logError("Failed to initialize primary Vulkan window");
		return false;
	}
	vk->current_window = &vk->windows[0];

	// Load persistent SPIR-V and VkPipelineCache from next to the executable
	{
		char exe_path[MAX_PATH];
		os::getExecutablePath(Span(exe_path));
		vk->shader_compiler.m_cache_path = Path(Path::getDir(exe_path), "shader_cache_vk");
		vk->shader_compiler.loadCache(vk->shader_compiler.m_cache_path.c_str());

		vk->pipeline_cache_path = Path(Path::getDir(exe_path), "pipeline_cache_vk");
		Array<u8> pc_data(vk->allocator);
		os::InputFile pc_file;
		if (pc_file.open(vk->pipeline_cache_path.c_str())) {
			const u64 sz = pc_file.size();
			if (sz > 0 && sz < 256 * 1024 * 1024) {
				pc_data.resize((u32)sz);
				if (!pc_file.read(pc_data.begin(), sz)) pc_data.clear();
			}
			pc_file.close();
		}
		VkPipelineCacheCreateInfo pcci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
		pcci.initialDataSize = pc_data.size();
		pcci.pInitialData = pc_data.empty() ? nullptr : pc_data.begin();
		if (vkCreatePipelineCache(vk->device, &pcci, nullptr, &vk->pipeline_cache) != VK_SUCCESS) {
			vk->pipeline_cache = VK_NULL_HANDLE;
		}
	}

	beginFrameRecording();
	return true;
}

void shutdown() {
	if (!vk) return;
	if (!vk->shader_compiler.m_cache_path.isEmpty()) {
		vk->shader_compiler.saveCache(vk->shader_compiler.m_cache_path.c_str());
	}
	if (vk->device) {
		vkDeviceWaitIdle(vk->device);

		if (vk->pipeline_cache) {
			if (!vk->pipeline_cache_path.isEmpty()) {
				size_t data_size = 0;
				if (vkGetPipelineCacheData(vk->device, vk->pipeline_cache, &data_size, nullptr) == VK_SUCCESS && data_size > 0) {
					Array<u8> pc_data(vk->allocator);
					pc_data.resize((u32)data_size);
					if (vkGetPipelineCacheData(vk->device, vk->pipeline_cache, &data_size, pc_data.begin()) == VK_SUCCESS && data_size > 0) {
						os::OutputFile pc_file;
						if (pc_file.open(vk->pipeline_cache_path.c_str())) {
							if (!pc_file.write(pc_data.begin(), data_size)) {
								logError("Could not write ", vk->pipeline_cache_path);
							}
							pc_file.close();
						}
					}
				}
			}
			vkDestroyPipelineCache(vk->device, vk->pipeline_cache, nullptr);
			vk->pipeline_cache = VK_NULL_HANDLE;
		}

		for (auto iter = vk->pso_cache.begin(), end = vk->pso_cache.end(); iter != end; ++iter) {
			if (iter.value()) vkDestroyPipeline(vk->device, iter.value(), nullptr);
		}
		vk->pso_cache.clear();

		for (Window& w : vk->windows) {
			if (w.handle) destroyWindow(w);
		}

		for (Frame& f : vk->frames) {
			cleanupFrame(f);
			if (f.buf_scratch) vkDestroyBuffer(vk->device, f.buf_scratch, nullptr);
			vk->gpu_alloc.free(vk->device, f.buf_scratch_alloc);
			if (f.tex_scratch) vkDestroyBuffer(vk->device, f.tex_scratch, nullptr);
			vk->gpu_alloc.free(vk->device, f.tex_scratch_alloc);
			if (f.desc_pool) vkDestroyDescriptorPool(vk->device, f.desc_pool, nullptr);
			if (f.fence) vkDestroyFence(vk->device, f.fence, nullptr);
			if (f.cmd_pool) vkDestroyCommandPool(vk->device, f.cmd_pool, nullptr);
		}

		if (vk->timestamp_pool) vkDestroyQueryPool(vk->device, vk->timestamp_pool, nullptr);
		if (vk->stats_pool) vkDestroyQueryPool(vk->device, vk->stats_pool, nullptr);
		if (vk->dummy_buffer) vkDestroyBuffer(vk->device, vk->dummy_buffer, nullptr);
		vk->gpu_alloc.free(vk->device, vk->dummy_buffer_alloc);
		vk->gpu_alloc.destroyAll(vk->device);
		if (vk->pipeline_layout) vkDestroyPipelineLayout(vk->device, vk->pipeline_layout, nullptr);
		if (vk->bindless_pool) vkDestroyDescriptorPool(vk->device, vk->bindless_pool, nullptr);
		if (vk->set1_layout) vkDestroyDescriptorSetLayout(vk->device, vk->set1_layout, nullptr);
		if (vk->set0_layout) vkDestroyDescriptorSetLayout(vk->device, vk->set0_layout, nullptr);
		for (VkSampler s : vk->samplers) {
			if (s) vkDestroySampler(vk->device, s, nullptr);
		}
		vkDestroyDevice(vk->device, nullptr);
	}
	if (vk->debug_messenger) {
		auto destroy_dbg = (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(vk->instance, "vkDestroyDebugUtilsMessengerEXT");
		if (destroy_dbg) destroy_dbg(vk->instance, vk->debug_messenger, nullptr);
	}
	if (vk->instance) vkDestroyInstance(vk->instance, nullptr);
	unloadVulkanLoader();

	LUMIX_DELETE(*g_preinit_allocator, vk);
	vk = nullptr;
}

void setCurrentWindow(void* window_handle) {
	if (!vk) return;
	if (!window_handle) {
		vk->current_window = &vk->windows[0];
		vk->current_window->last_used_frame = vk->frame_number;
		return;
	}
	for (Window& w : vk->windows) {
		if (w.handle == window_handle) {
			vk->current_window = &w;
			w.last_used_frame = vk->frame_number;
			return;
		}
	}
	bool vsync = false;
	{
		MutexGuard g(vk->vsync_mutex);
		vsync = vk->vsync;
	}
	for (Window& w : vk->windows) {
		if (w.handle) continue;
		if (initWindow(w, window_handle, vsync)) {
			vk->current_window = &w;
			w.last_used_frame = vk->frame_number;
		} else {
			destroyWindow(w);
			vk->current_window = &vk->windows[0];
		}
		return;
	}
	logError("Too many Vulkan windows created");
}

u32 present() {
	PROFILE_FUNCTION();
	if (!vk) return 0;

	flushPendingClearAndEndRenderPass();

	bool vsync = false;
	bool vsync_dirty = false;
	{
		MutexGuard g(vk->vsync_mutex);
		vsync = vk->vsync;
		vsync_dirty = vk->vsync_dirty;
		vk->vsync_dirty = false;
	}

	Frame& f = currentFrame();
	const u32 submitted_idx = vk->frame_idx;

	// Transition all acquired swapchain images to PRESENT_SRC
	VkSemaphore wait_sems[MAX_WINDOWS];
	VkPipelineStageFlags wait_stages[MAX_WINDOWS];
	VkSemaphore signal_sems[MAX_WINDOWS];
	Window* present_windows[MAX_WINDOWS];
	u32 present_count = 0;

	for (Window& w : vk->windows) {
		if (!w.handle || !w.swapchain || !w.image_acquired) continue;
		VkImage img = w.images[w.current_image];
		transitionImage(f.cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, w.layouts[w.current_image], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
		w.layouts[w.current_image] = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

		wait_sems[present_count] = w.acquire_sem[submitted_idx];
		wait_stages[present_count] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		signal_sems[present_count] = w.present_sem[w.current_image];
		present_windows[present_count] = &w;
		++present_count;
	}

	vkEndCommandBuffer(f.cmd);

	VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
	si.waitSemaphoreCount = present_count;
	si.pWaitSemaphores = present_count ? wait_sems : nullptr;
	si.pWaitDstStageMask = present_count ? wait_stages : nullptr;
	si.commandBufferCount = 1;
	si.pCommandBuffers = &f.cmd;
	si.signalSemaphoreCount = present_count;
	si.pSignalSemaphores = present_count ? signal_sems : nullptr;
	vkQueueSubmit(vk->queue, 1, &si, f.fence);
	f.submitted = true;

	for (u32 i = 0; i < present_count; ++i) {
		Window& w = *present_windows[i];
		VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
		pi.waitSemaphoreCount = 1;
		pi.pWaitSemaphores = &signal_sems[i];
		pi.swapchainCount = 1;
		pi.pSwapchains = &w.swapchain;
		pi.pImageIndices = &w.current_image;
		VkResult pres = vkQueuePresentKHR(vk->queue, &pi);
		w.image_acquired = false;
		if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) {
			w.needs_recreate = true;
		}
	}

	// Clean up stale secondary windows & handle resize/vsync changes
	for (u32 i = 0; i < MAX_WINDOWS; ++i) {
		Window& w = vk->windows[i];
		if (!w.handle) continue;
		if (i > 0 && w.last_used_frame + 2 < vk->frame_number) {
			vkDeviceWaitIdle(vk->device);
			destroyWindow(w);
			continue;
		}
		IVec2 cur_size = getWindowSize(w.handle);
		if (vsync_dirty || w.needs_recreate || (cur_size.x > 0 && cur_size.y > 0 && cur_size != w.size)) {
			vkDeviceWaitIdle(vk->device);
			destroySwapchain(w);
			createSwapchain(w, vsync);
		}
	}

	++vk->frame_number;
	vk->frame_idx = (vk->frame_idx + 1) % NUM_BACKBUFFERS;
	beginFrameRecording();
	return submitted_idx;
}

void waitFrame(u32 frame_idx) {
	if (!vk || frame_idx >= NUM_BACKBUFFERS) return;
	Frame& f = vk->frames[frame_idx];
	if (f.submitted) {
		vkWaitForFences(vk->device, 1, &f.fence, VK_TRUE, UINT64_MAX);
	}
}

bool frameFinished(u32 frame_idx) {
	if (!vk || frame_idx >= NUM_BACKBUFFERS) return true;
	Frame& f = vk->frames[frame_idx];
	if (!f.submitted) return true;
	return vkGetFenceStatus(vk->device, f.fence) == VK_SUCCESS;
}

void enableVSync(bool enable) {
	if (!vk) return;
	MutexGuard g(vk->vsync_mutex);
	if (vk->vsync != enable) {
		vk->vsync = enable;
		vk->vsync_dirty = true;
	}
}

bool isVSyncEnabled() {
	if (!vk) return true;
	MutexGuard g(vk->vsync_mutex);
	return vk->vsync;
}

bool isOriginBottomLeft() { return false; }
void captureFrame() {}
void checkThread() {}
void pushGPUCounters() {}
bool getMemoryStats(MemoryStats&) { return false; }

// -----------------------------------------------------------------------------
// Resource handle allocation & destruction
// -----------------------------------------------------------------------------

TextureHandle allocTextureHandle() {
	Texture* t = LUMIX_NEW(vk->allocator, Texture);
	t->bindless_id = vk->bindless_alloc.alloc();
	return t;
}

BufferHandle allocBufferHandle() {
	Buffer* b = LUMIX_NEW(vk->allocator, Buffer);
	b->bindless_id = vk->bindless_alloc.alloc();
	return b;
}

ProgramHandle allocProgramHandle() {
	return LUMIX_NEW(vk->allocator, Program)(vk->allocator);
}

QueryHandle createQuery(QueryType type) {
	Query* q = LUMIX_NEW(vk->allocator, Query);
	q->type = type;
	if (type == QueryType::STATS) {
		q->idx = vk->next_stats_query++ % STATS_QUERY_COUNT;
	} else {
		q->idx = vk->next_timestamp_query++ % TIMESTAMP_QUERY_COUNT;
	}
	return q;
}

void destroy(TextureHandle p) {
	if (!p) return;
	Frame& f = currentFrame();
	if (p->srv_view) f.destroy_views.push(p->srv_view);
	if (p->uav_view && p->uav_view != p->srv_view) f.destroy_views.push(p->uav_view);
	if (p->rtv_view && p->rtv_view != p->srv_view && p->rtv_view != p->uav_view) f.destroy_views.push(p->rtv_view);
	if (!p->is_view) {
		if (p->image) f.destroy_images.push(p->image);
		if (p->alloc.memory) f.destroy_allocs.push(p->alloc);
	}
	if (p->bindless_id) f.destroy_bindless_ids.push(p->bindless_id);
	LUMIX_DELETE(vk->allocator, p);
}

void destroy(BufferHandle p) {
	if (!p) return;
	Frame& f = currentFrame();
	if (p->buffer) f.destroy_buffers.push(p->buffer);
	if (p->alloc.memory) f.destroy_allocs.push(p->alloc);
	if (p->bindless_id) f.destroy_bindless_ids.push(p->bindless_id);
	LUMIX_DELETE(vk->allocator, p);
}

void destroy(ProgramHandle p) {
	if (!p) return;
	Frame& f = currentFrame();
	if (p->vs) f.destroy_modules.push(p->vs);
	if (p->ps) f.destroy_modules.push(p->ps);
	if (p->cs) f.destroy_modules.push(p->cs);
	LUMIX_DELETE(vk->allocator, p);
}

void destroy(QueryHandle p) {
	if (!p) return;
	currentFrame().destroy_queries.push(p);
}

// -----------------------------------------------------------------------------
// Bindless descriptor updates
// -----------------------------------------------------------------------------

static void writeBindlessBuffer(u32 id, VkBuffer buffer, bool is_rw) {
	if (id == 0 || !buffer) return;
	VkDescriptorBufferInfo bi{buffer, 0, VK_WHOLE_SIZE};
	VkWriteDescriptorSet writes[3] = {};
	u32 count = 0;

	writes[count].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[count].dstSet = vk->bindless_set;
	writes[count].dstBinding = BINDLESS_BUFFER;
	writes[count].dstArrayElement = id;
	writes[count].descriptorCount = 1;
	writes[count].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	writes[count].pBufferInfo = &bi;
	++count;

	if (is_rw) {
		writes[count] = writes[0];
		writes[count].dstBinding = BINDLESS_RW_BUFFER;
		++count;

		writes[count] = writes[0];
		writes[count].dstBinding = BINDLESS_COHERENT_BUFFER;
		++count;
	}
	vkUpdateDescriptorSets(vk->device, count, writes, 0, nullptr);
}

static void writeBindlessTexture(Texture& tex) {
	if (tex.bindless_id == 0) return;
	VkWriteDescriptorSet writes[2] = {};
	VkDescriptorImageInfo srv_info = {};
	VkDescriptorImageInfo uav_info = {};
	u32 count = 0;

	if (tex.srv_view) {
		const bool is_cube = u32(tex.flags & TextureFlags::IS_CUBE) != 0;
		u32 binding = BINDLESS_TEX_2D;
		if (is_cube && tex.depth > 1) binding = BINDLESS_TEX_CUBE_ARRAY;
		else if (is_cube) binding = BINDLESS_TEX_CUBE;
		else if (tex.depth > 1 && !(u32(tex.flags & TextureFlags::IS_3D))) binding = BINDLESS_TEX_2D_ARRAY;

		srv_info.imageView = tex.srv_view;
		srv_info.imageLayout = tex.is_depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

		writes[count].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[count].dstSet = vk->bindless_set;
		writes[count].dstBinding = binding;
		writes[count].dstArrayElement = tex.bindless_id;
		writes[count].descriptorCount = 1;
		writes[count].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		writes[count].pImageInfo = &srv_info;
		++count;
	}

	if (tex.uav_view) {
		uav_info.imageView = tex.uav_view;
		uav_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

		writes[count].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[count].dstSet = vk->bindless_set;
		writes[count].dstBinding = BINDLESS_RW_TEX_2D;
		writes[count].dstArrayElement = tex.bindless_id;
		writes[count].descriptorCount = 1;
		writes[count].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		writes[count].pImageInfo = &uav_info;
		++count;
	}

	if (count > 0) vkUpdateDescriptorSets(vk->device, count, writes, 0, nullptr);
}

BindlessHandle getBindlessHandle(BufferHandle b) { return b ? BindlessHandle(b->bindless_id) : INVALID_BINDLESS_HANDLE; }
BindlessHandle getBindlessHandle(TextureHandle t) { return t ? BindlessHandle(t->bindless_id) : INVALID_BINDLESS_HANDLE; }
RWBindlessHandle getRWBindlessHandle(BufferHandle b) { return b ? RWBindlessHandle(b->bindless_id) : INVALID_RW_BINDLESS_HANDLE; }
RWBindlessHandle getRWBindlessHandle(TextureHandle t) { return t ? RWBindlessHandle(t->bindless_id) : INVALID_RW_BINDLESS_HANDLE; }

// -----------------------------------------------------------------------------
// Buffer & Texture creation
// -----------------------------------------------------------------------------

void createBuffer(BufferHandle handle, BufferFlags flags, size_t size, const void* data, const char* debug_name) {
	PROFILE_FUNCTION();
	CHECK(handle);
	handle->flags = flags;
	handle->size = (u32)size;
	if (debug_name) handle->name = debug_name;

	const bool mappable = u32(flags & BufferFlags::MAPPABLE) != 0;
	const bool shader_buffer = u32(flags & BufferFlags::SHADER_BUFFER) != 0;
	VkDeviceSize alloc_size = size;
	if (shader_buffer) alloc_size = (alloc_size + 15) & ~VkDeviceSize(15);
	if (alloc_size == 0) alloc_size = 16;

	VkBufferUsageFlags usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT
		| VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
		| VK_BUFFER_USAGE_INDEX_BUFFER_BIT
		| VK_BUFFER_USAGE_VERTEX_BUFFER_BIT
		| VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT
		| VK_BUFFER_USAGE_TRANSFER_SRC_BIT
		| VK_BUFFER_USAGE_TRANSFER_DST_BIT;

	VkMemoryPropertyFlags mem_props = mappable
		? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
		: VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

	if (!createRawBuffer(alloc_size, usage, mem_props, handle->buffer, handle->alloc)) {
		logError("Failed to create Vulkan buffer ", debug_name ? debug_name : "");
		return;
	}
	setObjectName(VK_OBJECT_TYPE_BUFFER, (u64)handle->buffer, debug_name);
	writeBindlessBuffer(handle->bindless_id, handle->buffer, shader_buffer);

	if (data && size > 0) {
		if (mappable && handle->alloc.mapped_ptr) {
			memcpy(handle->alloc.mapped_ptr, data, size);
		} else {
			update(handle, data, size);
		}
	}
}

void createTexture(TextureHandle handle, u32 w, u32 h, u32 depth, TextureFormat format, TextureFlags flags, const char* debug_name) {
	PROFILE_FUNCTION();
	CHECK(handle);
	const bool is_srgb = u32(flags & TextureFlags::SRGB) != 0;
	const bool no_mips = u32(flags & TextureFlags::NO_MIPS) != 0;
	const bool is_3d = u32(flags & TextureFlags::IS_3D) != 0;
	const bool is_cube = u32(flags & TextureFlags::IS_CUBE) != 0;
	const bool compute_write = u32(flags & TextureFlags::COMPUTE_WRITE) != 0;
	const bool render_target = u32(flags & TextureFlags::RENDER_TARGET) != 0;

	const VkFormatInfo info = getFormatInfo(format);
	VkFormat vk_fmt = is_srgb ? info.srgb_format : info.format;

	// If storage image is requested on an sRGB format, fall back to linear backing with MUTABLE
	VkImageCreateFlags create_flags = 0;
	if (is_cube) create_flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
	if (compute_write && vk_fmt != toLinearFormat(vk_fmt)) {
		create_flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
	}

	const u32 mip_count = no_mips ? 1 : (1 + log2(maximum(w, h, depth)));
	const u32 layer_count = is_3d ? 1 : (depth * (is_cube ? 6 : 1));

	VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	if (render_target) {
		usage |= info.is_depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	}
	if (compute_write && !info.is_depth && !info.compressed) {
		VkFormatProperties fp;
		vkGetPhysicalDeviceFormatProperties(vk->physical_device, toLinearFormat(vk_fmt), &fp);
		if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) {
			usage |= VK_IMAGE_USAGE_STORAGE_BIT;
		}
	}

	VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.flags = create_flags;
	ici.imageType = is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
	ici.format = vk_fmt;
	ici.extent = {w, h, is_3d ? depth : 1};
	ici.mipLevels = mip_count;
	ici.arrayLayers = layer_count;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = usage;
	ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	if (vkCreateImage(vk->device, &ici, nullptr, &handle->image) != VK_SUCCESS) {
		logError("Failed to create Vulkan image ", debug_name ? debug_name : "");
		return;
	}

	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(vk->device, handle->image, &req);
	handle->alloc = vk->gpu_alloc.alloc(vk->device, vk->mem_props, req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false);
	if (!handle->alloc.memory || vkBindImageMemory(vk->device, handle->image, handle->alloc.memory, handle->alloc.offset) != VK_SUCCESS) {
		vkDestroyImage(vk->device, handle->image, nullptr);
		vk->gpu_alloc.free(vk->device, handle->alloc);
		handle->image = VK_NULL_HANDLE;
		handle->alloc = {};
		return;
	}

	handle->vk_format = vk_fmt;
	handle->format = format;
	handle->flags = flags;
	handle->w = w;
	handle->h = h;
	handle->depth = depth;
	handle->mip_count = mip_count;
	handle->layer_count = layer_count;
	handle->is_view = false;
	handle->is_depth = info.is_depth;
	handle->has_stencil = info.has_stencil;
	handle->layout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (debug_name) handle->name = debug_name;
	setObjectName(VK_OBJECT_TYPE_IMAGE, (u64)handle->image, debug_name);

	// SRV view (depth-only aspect for depth formats so shaders can sample it)
	VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	iv.image = handle->image;
	iv.format = vk_fmt;
	if (is_3d) iv.viewType = VK_IMAGE_VIEW_TYPE_3D;
	else if (is_cube && depth > 1) iv.viewType = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
	else if (is_cube) iv.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
	else if (depth > 1) iv.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
	else iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
	iv.subresourceRange.aspectMask = info.is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
	iv.subresourceRange.baseMipLevel = 0;
	iv.subresourceRange.levelCount = mip_count;
	iv.subresourceRange.baseArrayLayer = 0;
	iv.subresourceRange.layerCount = layer_count;
	vkCreateImageView(vk->device, &iv, nullptr, &handle->srv_view);

	// RTV / DSV view (mip 0, layer 0, full aspect for depth+stencil)
	if (render_target) {
		VkImageViewCreateInfo rv = iv;
		rv.viewType = VK_IMAGE_VIEW_TYPE_2D;
		rv.subresourceRange.aspectMask = getAspectMask(info);
		rv.subresourceRange.levelCount = 1;
		rv.subresourceRange.layerCount = 1;
		vkCreateImageView(vk->device, &rv, nullptr, &handle->rtv_view);
	}

	// UAV view (linear format, mip 0)
	if (usage & VK_IMAGE_USAGE_STORAGE_BIT) {
		VkImageViewCreateInfo uv = iv;
		uv.viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
		uv.format = toLinearFormat(vk_fmt);
		uv.subresourceRange.levelCount = 1;
		uv.subresourceRange.layerCount = 1;
		vkCreateImageView(vk->device, &uv, nullptr, &handle->uav_view);
	}

	writeBindlessTexture(*handle);

	// Transition immediately to read-only layout so sampling before write is valid
	flushPendingClearAndEndRenderPass();
	transitionTexture(*handle, handle->is_depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

void createTextureView(TextureHandle view, TextureHandle texture, u32 layer, u32 mip) {
	CHECK(view && texture);
	view->image = texture->image;
	view->alloc = {};
	view->vk_format = texture->vk_format;
	view->format = texture->format;
	view->flags = texture->flags;
	view->w = maximum(1u, texture->w >> mip);
	view->h = maximum(1u, texture->h >> mip);
	view->depth = 1;
	view->mip_count = 1;
	view->layer_count = 1;
	view->is_view = true;
	view->is_depth = texture->is_depth;
	view->has_stencil = texture->has_stencil;
	view->layout = texture->layout;

	const VkFormatInfo info = getFormatInfo(texture->format);
	VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	iv.image = texture->image;
	iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
	iv.format = texture->vk_format;
	iv.subresourceRange = {(VkImageAspectFlags)(info.is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), mip, 1, layer, 1};
	vkCreateImageView(vk->device, &iv, nullptr, &view->srv_view);

	if (u32(texture->flags & TextureFlags::RENDER_TARGET)) {
		VkImageViewCreateInfo rv = iv;
		rv.subresourceRange.aspectMask = getAspectMask(info);
		vkCreateImageView(vk->device, &rv, nullptr, &view->rtv_view);
	}
	if (texture->uav_view) {
		VkImageViewCreateInfo uv = iv;
		uv.format = toLinearFormat(texture->vk_format);
		vkCreateImageView(vk->device, &uv, nullptr, &view->uav_view);
	}
	writeBindlessTexture(*view);
}

// -----------------------------------------------------------------------------
// Program compilation
// -----------------------------------------------------------------------------

static VkShaderModule createShaderModule(const Array<u8>& spirv) {
	VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	ci.codeSize = spirv.size();
	ci.pCode = (const u32*)spirv.begin();
	VkShaderModule mod = VK_NULL_HANDLE;
	if (vkCreateShaderModule(vk->device, &ci, nullptr, &mod) != VK_SUCCESS) {
		logError("vkCreateShaderModule failed");
		return VK_NULL_HANDLE;
	}
	return mod;
}

void createProgram(ProgramHandle prog, StateFlags state, const VertexDecl& decl, const char* src, ShaderType type, const char* name) {
	PROFILE_FUNCTION();
	CHECK(prog);
	const PrimitiveType primitive_type = decl.primitive_type;
	prog->state = state;
	prog->primitive_type = primitive_type;
	prog->type = type;
	prog->name = name ? name : "";
	prog->attribute_count = decl.attributes_count;
	memcpy(prog->attributes, decl.attributes, sizeof(decl.attributes[0]) * decl.attributes_count);
	memset(prog->input_locations, 0xff, sizeof(prog->input_locations));
	prog->vertex_binding_mask = 0;

	RollingStableHasher hasher;
	hasher.begin();
	hasher.update(src, stringLength(src));
	if (type == ShaderType::SURFACE) {
		hasher.update(&primitive_type, sizeof(primitive_type));
		hasher.update(&state, sizeof(state));
	}
	const StableHash hash = hasher.end64();

	// same shader can be used with different vertex layouts, so the layout is a part of the PSO key
	RollingStableHasher pso_hasher;
	pso_hasher.begin();
	pso_hasher.update(&hash, sizeof(hash));
	pso_hasher.update(&decl.attributes_count, sizeof(decl.attributes_count));
	pso_hasher.update(decl.attributes, sizeof(decl.attributes[0]) * decl.attributes_count);
	prog->pso_hash = pso_hasher.end64();

	if (type == ShaderType::SURFACE) {
		CompiledStage* vs = vk->shader_compiler.compileStage(hash, src, L"vs_6_2", name, L"mainVS", true);
		const StableHash ps_hash = StableHash::fromU64(hash.getHashValue() + 1);
		CompiledStage* ps = vk->shader_compiler.compileStage(ps_hash, src, L"ps_6_2", name, L"mainPS", false);
		if (vs) {
			prog->vs = createShaderModule(vs->spirv);
			memcpy(prog->input_locations, vs->input_locations, sizeof(prog->input_locations));
			for (u32 i = 0; i < decl.attributes_count; ++i) {
				if (prog->input_locations[i] == 0xff) continue;
				prog->vertex_binding_mask |= (decl.attributes[i].flags & Attribute::INSTANCED) ? 2 : 1;
			}
			for (u32 i = decl.attributes_count; i < VertexDecl::MAX_ATTRIBUTES; ++i) {
				if (prog->input_locations[i] != 0xff) logError("Shader ", name, " reads TEXCOORD", i, " which is not in its vertex layout");
			}
		}
		if (ps) prog->ps = createShaderModule(ps->spirv);
	} else {
		CompiledStage* cs = vk->shader_compiler.compileStage(hash, src, L"cs_6_2", name, L"main", false);
		if (cs) prog->cs = createShaderModule(cs->spirv);
	}
}

void requestDisassembly(ProgramHandle) {}
bool getDisassembly(ProgramHandle, String&) { return false; }

// -----------------------------------------------------------------------------
// Framebuffers, Viewport, Scissor, Clear
// -----------------------------------------------------------------------------

void setFramebuffer(const TextureHandle* attachments, u32 num, TextureHandle ds, FramebufferFlags flags) {
	if (!vk) return;
	flushPendingClearAndEndRenderPass();

	// Transition previous color attachments back to shader read
	for (u32 i = 0; i < vk->fb.color_count; ++i) {
		if (vk->fb.color_attachments[i]) {
			transitionTexture(*vk->fb.color_attachments[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		}
	}
	if (vk->fb.ds_attachment) {
		transitionTexture(*vk->fb.ds_attachment, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
	}

	vk->fb = {};
	vk->last_gfx_pipeline = VK_NULL_HANDLE;

	if (num == 0 && !ds) {
		Window* w = vk->current_window ? vk->current_window : &vk->windows[0];
		if (!w->handle || !ensureWindowImageAcquired(*w)) return;
		VkImage img = w->images[w->current_image];
		transitionImage(currentFrame().cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, w->layouts[w->current_image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
		w->layouts[w->current_image] = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

		vk->fb.color_count = 1;
		vk->fb.color_views[0] = w->views[w->current_image];
		vk->fb.color_formats[0] = w->format;
		vk->fb.is_backbuffer = true;
		vk->fb.width = (u32)w->size.x;
		vk->fb.height = (u32)w->size.y;
	} else {
		vk->fb.color_count = minimum(num, MAX_COLOR_ATTACHMENTS);
		for (u32 i = 0; i < vk->fb.color_count; ++i) {
			TextureHandle t = attachments[i];
			CHECK(t && t->rtv_view);
			transitionTexture(*t, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
			vk->fb.color_attachments[i] = t;
			vk->fb.color_views[i] = t->rtv_view;
			vk->fb.color_formats[i] = t->vk_format;
			vk->fb.width = t->w;
			vk->fb.height = t->h;
		}
		if (ds && ds->rtv_view) {
			const bool readonly_depth = u32(flags & FramebufferFlags::READONLY_DEPTH) != 0;
			transitionTexture(*ds, readonly_depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
			vk->fb.ds_attachment = ds;
			vk->fb.ds_view = ds->rtv_view;
			vk->fb.ds_format = ds->vk_format;
			vk->fb.ds_readonly = readonly_depth;
			vk->fb.ds_has_stencil = ds->has_stencil;
			if (vk->fb.color_count == 0) {
				vk->fb.width = ds->w;
				vk->fb.height = ds->h;
			}
		}
	}
}

void setFramebufferCube(TextureHandle cube, u32 face, u32 mip) {
	if (!vk || !cube || !cube->image) return;
	flushPendingClearAndEndRenderPass();
	transitionTexture(*cube, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

	VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	iv.image = cube->image;
	iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
	iv.format = cube->vk_format;
	iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, face, 1};
	VkImageView view = VK_NULL_HANDLE;
	vkCreateImageView(vk->device, &iv, nullptr, &view);
	currentFrame().destroy_views.push(view);

	vk->fb = {};
	vk->fb.color_count = 1;
	vk->fb.color_attachments[0] = cube;
	vk->fb.color_views[0] = view;
	vk->fb.color_formats[0] = cube->vk_format;
	vk->fb.width = maximum(1u, cube->w >> mip);
	vk->fb.height = maximum(1u, cube->h >> mip);
	vk->last_gfx_pipeline = VK_NULL_HANDLE;
}

void viewport(u32 x, u32 y, u32 w, u32 h) {
	if (!vk) return;
	// Negative viewport height flips Y to match DX12 NDC/screen-space convention
	vk->current_viewport.x = (float)x;
	vk->current_viewport.y = (float)(y + h);
	vk->current_viewport.width = (float)w;
	vk->current_viewport.height = -(float)h;
	vk->current_viewport.minDepth = 0.0f;
	vk->current_viewport.maxDepth = 1.0f;
	vk->current_scissor.offset = {(i32)x, (i32)y};
	vk->current_scissor.extent = {w, h};
	vk->scissor_set = true;
}

void scissor(u32 x, u32 y, u32 w, u32 h) {
	if (!vk) return;
	vk->current_scissor.offset = {(i32)x, (i32)y};
	vk->current_scissor.extent = {w, h};
	vk->scissor_set = true;
}

void clear(ClearFlags flags, const float* color, float depth) {
	if (!vk) return;
	if (!vk->fb.active) {
		vk->fb.pending_clear = ClearFlags(u32(vk->fb.pending_clear) | u32(flags));
		if (u32(flags & ClearFlags::COLOR) && color) {
			memcpy(vk->fb.clear_color, color, sizeof(float) * 4);
		}
		if (u32(flags & ClearFlags::DEPTH)) {
			vk->fb.clear_depth = depth;
		}
		return;
	}

	// Mid-pass clear via vkCmdClearAttachments
	VkClearAttachment atts[MAX_COLOR_ATTACHMENTS + 1] = {};
	u32 count = 0;
	if (u32(flags & ClearFlags::COLOR) && color) {
		for (u32 i = 0; i < vk->fb.color_count; ++i) {
			atts[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			atts[count].colorAttachment = i;
			memcpy(atts[count].clearValue.color.float32, color, sizeof(float) * 4);
			++count;
		}
	}
	VkImageAspectFlags ds_mask = 0;
	if (u32(flags & ClearFlags::DEPTH)) ds_mask |= VK_IMAGE_ASPECT_DEPTH_BIT;
	if (u32(flags & ClearFlags::STENCIL) && vk->fb.ds_has_stencil) ds_mask |= VK_IMAGE_ASPECT_STENCIL_BIT;
	if (ds_mask && vk->fb.ds_view) {
		atts[count].aspectMask = ds_mask;
		atts[count].clearValue.depthStencil = {depth, 0};
		++count;
	}
	if (count > 0) {
		VkClearRect rect = {{{0, 0}, {vk->fb.width, vk->fb.height}}, 0, 1};
		vkCmdClearAttachments(currentFrame().cmd, count, atts, 1, &rect);
	}
}

// -----------------------------------------------------------------------------
// Binding & Draw / Dispatch
// -----------------------------------------------------------------------------

void useProgram(ProgramHandle program) {
	if (vk) vk->current_program = program;
}

void bindIndexBuffer(BufferHandle buffer) {
	if (vk) vk->current_index_buffer = buffer;
}

void bindVertexBuffer(u32 binding_idx, BufferHandle buffer, u32 buffer_offset, u32 stride) {
	if (!vk || binding_idx >= lengthOf(vk->vertex_buffers)) return;
	vk->vertex_buffers[binding_idx] = {buffer, buffer_offset, stride};
}

void bindUniformBuffer(u32 ub_index, BufferHandle buffer, size_t offset, size_t size) {
	if (!vk || ub_index >= UNIFORM_BLOCK_COUNT) return;
	UniformBinding nb = (buffer && buffer->buffer)
		? UniformBinding{buffer->buffer, (VkDeviceSize)offset, (VkDeviceSize)size}
		: UniformBinding{};
	UniformBinding& cur = vk->uniform_blocks[ub_index];
	if (cur.buffer != nb.buffer || cur.offset != nb.offset || cur.size != nb.size) {
		cur = nb;
		vk->desc_dirty = true;
	}
}

void bindIndirectBuffer(BufferHandle buffer) {
	if (vk) vk->current_indirect_buffer = buffer;
}

void bindShaderBuffers(Span<BufferHandle> buffers, Span<const u32>) {
	if (!vk) return;
	const u32 n = minimum((u32)buffers.length(), MAX_SHADER_BUFFERS);
	bool changed = (n != vk->shader_buffer_count);
	for (u32 i = 0; i < n; ++i) {
		if (vk->shader_buffers[i] != buffers[i]) {
			vk->shader_buffers[i] = buffers[i];
			changed = true;
		}
	}
	vk->shader_buffer_count = n;
	if (changed) vk->desc_dirty = true;
}

void drawArrays(u32 offset, u32 count) {
	if (!prepareGraphicsDraw()) return;
	vkCmdDraw(currentFrame().cmd, count, 1, offset, 0);
}

void drawArraysInstanced(u32 indices_count, u32 instances_count) {
	if (!prepareGraphicsDraw()) return;
	vkCmdDraw(currentFrame().cmd, indices_count, instances_count, 0, 0);
}

void drawIndexed(u32 offset_bytes, u32 count, DataType type) {
	if (!vk->current_index_buffer || !vk->current_index_buffer->buffer) return;
	if (!prepareGraphicsDraw()) return;
	VkCommandBuffer cmd = currentFrame().cmd;
	VkIndexType idx_type = (type == DataType::U16) ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
	u32 first_index = offset_bytes / (type == DataType::U16 ? 2u : 4u);
	vkCmdBindIndexBuffer(cmd, vk->current_index_buffer->buffer, 0, idx_type);
	vkCmdDrawIndexed(cmd, count, 1, first_index, 0, 0);
}

void drawIndexedInstanced(u32 indices_count, u32 instances_count, DataType index_type) {
	if (!vk->current_index_buffer || !vk->current_index_buffer->buffer) return;
	if (!prepareGraphicsDraw()) return;
	VkCommandBuffer cmd = currentFrame().cmd;
	VkIndexType idx_type = (index_type == DataType::U16) ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
	vkCmdBindIndexBuffer(cmd, vk->current_index_buffer->buffer, 0, idx_type);
	vkCmdDrawIndexed(cmd, indices_count, instances_count, 0, 0, 0);
}

void draw(const Drawcall& dc) {
	useProgram(dc.program);
	bindIndexBuffer(dc.index_buffer);
	for (u32 i = 0; i < 2; ++i) {
		bindVertexBuffer(i, dc.vertex_buffers[i], dc.vertex_buffer_offsets[i], dc.vertex_buffer_sizes[i]);
	}
	drawIndexedInstanced(dc.indices_count, dc.instances_count, dc.index_type);
}

void drawIndirect(DataType index_type, u32 indirect_buffer_offset) {
	if (!vk->current_indirect_buffer || !vk->current_indirect_buffer->buffer) return;
	if (!vk->current_index_buffer || !vk->current_index_buffer->buffer) return;
	if (!prepareGraphicsDraw()) return;
	VkCommandBuffer cmd = currentFrame().cmd;
	VkIndexType idx_type = (index_type == DataType::U16) ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
	vkCmdBindIndexBuffer(cmd, vk->current_index_buffer->buffer, 0, idx_type);
	// one command, 20 bytes: { indexCount, instanceCount, firstIndex, vertexOffset, firstInstance }
	vkCmdDrawIndexedIndirect(cmd, vk->current_indirect_buffer->buffer, (VkDeviceSize)indirect_buffer_offset, 1, 20);
}

void dispatch(u32 num_groups_x, u32 num_groups_y, u32 num_groups_z) {
	if (!prepareComputeDispatch()) return;
	vkCmdDispatch(currentFrame().cmd, num_groups_x, num_groups_y, num_groups_z);
}

// -----------------------------------------------------------------------------
// Barriers
// -----------------------------------------------------------------------------

static void computeMemoryBarrier() {
	if (!vk) return;
	if (vk->fb.active) flushPendingClearAndEndRenderPass();
	vk->pending_barrier = true;
}

void memoryBarrier(BufferHandle buffer) {
	if (buffer) buffer->state = BarrierType::WRITE;
	computeMemoryBarrier();
}

void memoryBarrier(TextureHandle) {
	computeMemoryBarrier();
}

void barrier(BufferHandle buffer, BarrierType type) {
	if (!vk || !buffer || !buffer->buffer) return;
	if (buffer->state == BarrierType::READ && type == BarrierType::READ) return;
	buffer->state = type;
	computeMemoryBarrier();
}

void barrier(TextureHandle texture, BarrierType type) {
	if (!vk || !texture || !texture->image) return;
	VkImageLayout target = VK_IMAGE_LAYOUT_GENERAL;
	if (type == BarrierType::READ) target = texture->is_depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	else if (type == BarrierType::WRITE) target = VK_IMAGE_LAYOUT_GENERAL;
	if (texture->layout == target && type == BarrierType::READ) return;
	flushPendingClearAndEndRenderPass();
	if (texture->layout == target) {
		computeMemoryBarrier();
	} else {
		transitionTexture(*texture, target);
	}
}

// -----------------------------------------------------------------------------
// Uploads, Copies, Map/Unmap, Readback
// -----------------------------------------------------------------------------

void* map(BufferHandle buffer, size_t) {
	if (!vk || !buffer) return nullptr;
	return buffer->alloc.mapped_ptr;
}

void unmap(BufferHandle) {
	// Host-visible blocks are persistently mapped and HOST_COHERENT
}

void update(BufferHandle buffer, const void* data, size_t size) {
	if (!vk || !buffer || !buffer->buffer || !data || size == 0) return;
	if (buffer->alloc.mapped_ptr) {
		memcpy(buffer->alloc.mapped_ptr, data, size);
		return;
	}

	flushPendingClearAndEndRenderPass();
	flushPendingBarrier();
	Frame& f = currentFrame();
	const u32 aligned = (f.buf_scratch_offset + 15u) & ~15u;
	if (aligned + size <= BUFFER_SCRATCH_SIZE) {
		memcpy(f.buf_scratch_alloc.mapped_ptr + aligned, data, size);
		VkBufferCopy copy_region{aligned, 0, size};
		vkCmdCopyBuffer(f.cmd, f.buf_scratch, buffer->buffer, 1, &copy_region);
		f.buf_scratch_offset = aligned + (u32)size;
	} else {
		VkBuffer staging = VK_NULL_HANDLE;
		GpuAlloc staging_alloc;
		if (!createRawBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			staging, staging_alloc)) return;
		memcpy(staging_alloc.mapped_ptr, data, size);
		VkBufferCopy copy_region{0, 0, size};
		vkCmdCopyBuffer(f.cmd, staging, buffer->buffer, 1, &copy_region);
		f.destroy_buffers.push(staging);
		f.destroy_allocs.push(staging_alloc);
	}
	buffer->state = BarrierType::COMMON;
	vk->dirty_src_stages |= VK_PIPELINE_STAGE_2_COPY_BIT;
	vk->dirty_src_access |= VK_ACCESS_2_TRANSFER_WRITE_BIT;
	computeMemoryBarrier();
}

void update(TextureHandle texture, u32 mip, u32 x, u32 y, u32 z, u32 w, u32 h, TextureFormat format, const void* buf, u32 buf_size) {
	if (!vk || !texture || !texture->image || !buf || buf_size == 0) return;
	flushPendingClearAndEndRenderPass();

	const VkImageLayout prev_layout = texture->layout;
	transitionTexture(*texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

	Frame& f = currentFrame();
	const u32 aligned = (f.tex_scratch_offset + 15u) & ~15u;
	VkBuffer src_buf = VK_NULL_HANDLE;
	VkDeviceSize src_offset = 0;

	if (aligned + buf_size <= TEXTURE_SCRATCH_SIZE) {
		memcpy(f.tex_scratch_alloc.mapped_ptr + aligned, buf, buf_size);
		src_buf = f.tex_scratch;
		src_offset = aligned;
		f.tex_scratch_offset = aligned + buf_size;
	} else {
		GpuAlloc staging_alloc;
		if (!createRawBuffer(buf_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			src_buf, staging_alloc)) return;
		memcpy(staging_alloc.mapped_ptr, buf, buf_size);
		f.destroy_buffers.push(src_buf);
		f.destroy_allocs.push(staging_alloc);
	}

	const VkFormatInfo info = getFormatInfo(format);
	const bool is_3d = u32(texture->flags & TextureFlags::IS_3D) != 0;
	VkBufferImageCopy region = {};
	region.bufferOffset = src_offset;
	region.imageSubresource.aspectMask = info.is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
	region.imageSubresource.mipLevel = mip;
	region.imageSubresource.baseArrayLayer = is_3d ? 0 : z;
	region.imageSubresource.layerCount = 1;
	region.imageOffset = {(i32)x, (i32)y, is_3d ? (i32)z : 0};
	region.imageExtent = {w, h, 1};

	vkCmdCopyBufferToImage(f.cmd, src_buf, texture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	transitionTexture(*texture, prev_layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : prev_layout);
}

void copy(BufferHandle dst, BufferHandle src, u32 dst_offset, u32 src_offset, u32 size) {
	if (!vk || !dst || !src || !dst->buffer || !src->buffer || size == 0) return;
	flushPendingClearAndEndRenderPass();
	flushPendingBarrier();
	VkBufferCopy region{src_offset, dst_offset, size};
	vkCmdCopyBuffer(currentFrame().cmd, src->buffer, dst->buffer, 1, &region);
	dst->state = BarrierType::COMMON;
	vk->dirty_src_stages |= VK_PIPELINE_STAGE_2_COPY_BIT;
	vk->dirty_src_access |= VK_ACCESS_2_TRANSFER_WRITE_BIT;
	computeMemoryBarrier();
}

void copy(TextureHandle dst, TextureHandle src, u32 dst_x, u32 dst_y) {
	if (!vk || !dst || !src || !dst->image || !src->image) return;
	flushPendingClearAndEndRenderPass();
	const VkImageLayout src_prev = src->layout;
	const VkImageLayout dst_prev = dst->layout;
	transitionTexture(*src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	transitionTexture(*dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

	VkImageAspectFlags aspect = src->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
	const u32 mips = minimum(src->mip_count, dst->mip_count);
	const u32 layers = minimum(src->layer_count, dst->layer_count);
	for (u32 m = 0; m < mips; ++m) {
		VkImageCopy region = {};
		region.srcSubresource = {aspect, m, 0, layers};
		region.dstSubresource = {aspect, m, 0, layers};
		region.dstOffset = {(i32)(dst_x >> m), (i32)(dst_y >> m), 0};
		region.extent = {maximum(1u, src->w >> m), maximum(1u, src->h >> m), 1};
		vkCmdCopyImage(currentFrame().cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	}
	transitionTexture(*src, src_prev);
	transitionTexture(*dst, dst_prev);
}

void copy(BufferHandle dst, TextureHandle src) {
	if (!vk || !dst || !src || !dst->buffer || !src->image) return;
	flushPendingClearAndEndRenderPass();
	const VkImageLayout src_prev = src->layout;
	transitionTexture(*src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

	VkBufferImageCopy region = {};
	region.imageSubresource = {(VkImageAspectFlags)(src->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, src->layer_count};
	region.imageExtent = {src->w, src->h, 1};
	vkCmdCopyImageToBuffer(currentFrame().cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->buffer, 1, &region);

	transitionTexture(*src, src_prev);
}

void readTexture(TextureHandle texture, TextureReadCallback callback) {
	if (!vk || !texture || !texture->image) {
		callback.invoke(Span<const u8>());
		return;
	}
	flushPendingClearAndEndRenderPass();
	const u32 bytes = getSize(texture->format, texture->w, texture->h) * texture->layer_count;
	Frame::PendingReadback rb = {};
	rb.size = bytes;
	rb.callback = callback;
	if (!createRawBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
		rb.buffer, rb.alloc))
	{
		callback.invoke(Span<const u8>());
		return;
	}

	const VkImageLayout prev = texture->layout;
	transitionTexture(*texture, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	VkBufferImageCopy region = {};
	region.imageSubresource = {(VkImageAspectFlags)(texture->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, texture->layer_count};
	region.imageExtent = {texture->w, texture->h, 1};
	vkCmdCopyImageToBuffer(currentFrame().cmd, texture->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buffer, 1, &region);
	transitionTexture(*texture, prev);

	currentFrame().readbacks.push(rb);
}

// -----------------------------------------------------------------------------
// Queries, Debug, DX12 interop stubs
// -----------------------------------------------------------------------------

void queryTimestamp(QueryHandle query) {
	if (!vk || !query || !vk->timestamp_pool) return;
	if (query->written) {
		vkResetQueryPool(vk->device, vk->timestamp_pool, query->idx, 1);
	}
	Frame& f = currentFrame();
	vkCmdWriteTimestamp(f.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk->timestamp_pool, query->idx);
	query->written = true;
	query->ready = false;
	f.pending_timestamps.push(query);
}

void beginQuery(QueryHandle query) {
	if (!vk || !query) return;
	if (query->type != QueryType::STATS || !vk->stats_pool) {
		query->result = 0;
		query->ready = true;
		return;
	}
	flushPendingClearAndEndRenderPass();
	if (query->written) {
		vkResetQueryPool(vk->device, vk->stats_pool, query->idx, 1);
	}
	vkCmdBeginQuery(currentFrame().cmd, vk->stats_pool, query->idx, 0);
	query->written = true;
	query->ready = false;
}

void endQuery(QueryHandle query) {
	if (!vk || !query) return;
	if (query->type != QueryType::STATS || !vk->stats_pool) {
		query->result = 0;
		query->ready = true;
		return;
	}
	flushPendingClearAndEndRenderPass();
	vkCmdEndQuery(currentFrame().cmd, vk->stats_pool, query->idx);
	currentFrame().pending_stats.push(query);
}

u64 getQueryResult(QueryHandle query) {
	if (!vk || !query) return 0;
	return query->result;
}

u64 getQueryFrequency() {
	if (!vk || vk->device_props.limits.timestampPeriod <= 0.0f) return 1000000000ull;
	return (u64)(1e9 / (double)vk->device_props.limits.timestampPeriod);
}

bool isQueryReady(QueryHandle query) {
	if (!vk || !query) return false;
	return query->ready;
}

void setDebugName(TextureHandle texture, const char* debug_name) {
	if (!texture) return;
	if (debug_name) texture->name = debug_name;
	setObjectName(VK_OBJECT_TYPE_IMAGE, (u64)texture->image, debug_name);
}

void pushDebugGroup(const char* msg) {
	if (!vk || !vk->pfn_begin_label || !msg) return;
	VkDebugUtilsLabelEXT label{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
	label.pLabelName = msg;
	vk->pfn_begin_label(currentFrame().cmd, &label);
}

void popDebugGroup() {
	if (!vk || !vk->pfn_end_label) return;
	vk->pfn_end_label(currentFrame().cmd);
}

void* getDX12Device() { return nullptr; }
void* getDX12CommandList() { return nullptr; }
void* getDX12Resource(TextureHandle) { return nullptr; }
void resetCommandList() {}
bool getDX12FrameFence(void**, u64*) { return false; }

} // namespace Lumix::gpu

#ifdef _WIN32
namespace Lumix {
struct Renderer;
bool initDLSS(Renderer&, IAllocator&) { return false; }
void initFSR3(Renderer&, IAllocator&) {}
} // namespace Lumix
#endif
