//https://microsoft.github.io/DirectX-Specs/

#include "core/allocator.h"
#include "core/array.h"
#include "core/atomic.h"
#include "core/debug.h"
#include "core/hash_map.h"
#include "core/hash.h"
#include "core/job_system.h"
#include "core/log.h"
#include "core/math.h"
#include "core/os.h"
#include "core/path.h"
#include "core/profiler.h"
#include "core/ring_buffer.h"
#include "core/stream.h"
#include "core/string.h"
#include "core/sync.h"
#include "core/tag_allocator.h"
#include "nvml.h"
#include "renderer/gpu/gpu.h"

#define WIN32_LEAN_AND_MEAN
#define NOCRYPT
#include <d3d12.h>
#include <d3dx12.h>
#include "dxc/include/dxcapi.h"
#ifdef LUMIX_DEBUG
	#include <dxgidebug.h>
#endif
#include <dxgi1_6.h>
#include <dwmapi.h>
#include <malloc.h>
#undef TRANSPARENT // thank you MS

#include "renderer/gpu/renderdoc_app.h"
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dwmapi.lib")

#if defined LUMIX_DEBUG && !defined __clang__
	#define USE_PIX
	#pragma comment(lib, "WinPixEventRuntime.lib")
	#include "pix3.h"
#endif


namespace Lumix::gpu {

static constexpr u32 NUM_FRAMES = 2;
static constexpr u32 NUM_BACKBUFFERS = 3;
static constexpr u32 BUFFER_SCRATCH_BUFFER_SIZE = 8 * 1024 * 1024;
static constexpr u32 TEXTURE_SCRATCH_BUFFER_SIZE = 8 * 1024 * 1024;
static constexpr u32 MAX_SRV_DESCRIPTORS = 16 * 1024;
static constexpr u32 TIMESTAMP_QUERY_COUNT = 2048;
static constexpr u32 STATS_QUERY_COUNT = 128;
static constexpr u32 INVALID_HEAP_ID = 0xffFFffFF;
static constexpr u32 BINDLESS_SRV_ROOT_PARAMETER_INDEX = 6;
static constexpr u32 BINDLESS_SAMPLERS_ROOT_PARAMETER_INDEX = 7;
static constexpr u32 SRV_ROOT_PARAMETER_INDEX = 8;
static constexpr u32 UNIFORM_BLOCK_COUNT = 6;
static constexpr u32 ALL_UNIFORM_BLOCKS_DIRTY = (1 << UNIFORM_BLOCK_COUNT) - 1;

static DXGI_FORMAT getDXGIFormat(const Attribute& attr) {
	const bool as_int = attr.flags & Attribute::AS_INT;
	switch (attr.type) {
		case AttributeType::FLOAT:
			switch (attr.components_count) {
				case 1: return DXGI_FORMAT_R32_FLOAT;
				case 2: return DXGI_FORMAT_R32G32_FLOAT;
				case 3: return DXGI_FORMAT_R32G32B32_FLOAT;
				case 4: return DXGI_FORMAT_R32G32B32A32_FLOAT;
			}
			break;

		case AttributeType::I8: 
			switch(attr.components_count) {
				case 1: return as_int ? DXGI_FORMAT_R8_SINT : DXGI_FORMAT_R8_SNORM;
				case 2: return as_int ? DXGI_FORMAT_R8G8_SINT : DXGI_FORMAT_R8G8_SNORM;
				case 4: return as_int ? DXGI_FORMAT_R8G8B8A8_SINT : DXGI_FORMAT_R8G8B8A8_SNORM;
			}
			break;
		case AttributeType::U8: 
			switch(attr.components_count) {
				case 1: return as_int ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_R8_UNORM;
				case 2: return as_int ? DXGI_FORMAT_R8G8_UINT : DXGI_FORMAT_R8G8_UNORM;
				case 4: return as_int ? DXGI_FORMAT_R8G8B8A8_UINT : DXGI_FORMAT_R8G8B8A8_UNORM;
			}
			break;
		case AttributeType::I16: 
			switch(attr.components_count) {
				case 4: return as_int ? DXGI_FORMAT_R16G16B16A16_SINT : DXGI_FORMAT_R16G16B16A16_SNORM;
			}
			break;
		case AttributeType::U16: 
			switch(attr.components_count) {
				case 4: return as_int ? DXGI_FORMAT_R16G16B16A16_UINT : DXGI_FORMAT_R16G16B16A16_UNORM;
			}
			break;
		case AttributeType::U32:
			switch(attr.components_count) {
				case 1: return DXGI_FORMAT_R32_UINT;
				case 2: return DXGI_FORMAT_R32G32_UINT;
				case 3: return DXGI_FORMAT_R32G32B32_UINT;
				case 4: return DXGI_FORMAT_R32G32B32A32_UINT;
			}
			break;
	}
	ASSERT(false);
	return DXGI_FORMAT_R32_FLOAT;
}

static u32 sizeDXTC(u32 w, u32 h, DXGI_FORMAT format) {
	const bool is_dxt1 = format == DXGI_FORMAT_BC1_UNORM || format == DXGI_FORMAT_BC1_UNORM_SRGB;
	const bool is_ati = format == DXGI_FORMAT_BC4_UNORM;
	return ((w + 3) / 4) * ((h + 3) / 4) * (is_dxt1 || is_ati ? 8 : 16);
}

struct FormatDesc {
	bool compressed;
	u32 block_bytes;
	DXGI_FORMAT backing;
	DXGI_FORMAT internal;
	DXGI_FORMAT internal_srgb;

	u32 getRowPitch(u32 w) const {
		if (compressed) {
			return (w + 3) / 4 * block_bytes;
		}

		return w * block_bytes;
	}
	
	static FormatDesc get(DXGI_FORMAT format) {
		switch(format) {
			case DXGI_FORMAT_BC1_UNORM : return get(TextureFormat::BC1);
			case DXGI_FORMAT_BC2_UNORM : return get(TextureFormat::BC2);
			case DXGI_FORMAT_BC3_UNORM : return get(TextureFormat::BC3);
			case DXGI_FORMAT_BC4_UNORM : return get(TextureFormat::BC4);
			case DXGI_FORMAT_BC5_UNORM : return get(TextureFormat::BC5);
			case DXGI_FORMAT_R16_UNORM : return get(TextureFormat::R16);
			case DXGI_FORMAT_R8_UNORM : return get(TextureFormat::R8);
			case DXGI_FORMAT_R8G8_UNORM : return get(TextureFormat::RG8);
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : return get(TextureFormat::SRGBA);
			case DXGI_FORMAT_R8G8B8A8_UNORM : return get(TextureFormat::RGBA8);
			case DXGI_FORMAT_R16G16B16A16_UNORM : return get(TextureFormat::RGBA16);
			case DXGI_FORMAT_R16G16B16A16_FLOAT : return get(TextureFormat::RGBA16F);
			case DXGI_FORMAT_R32G32B32A32_FLOAT : return get(TextureFormat::RGBA32F);
			case DXGI_FORMAT_R11G11B10_FLOAT : return get(TextureFormat::R11G11B10F);
			case DXGI_FORMAT_R32G32_FLOAT : return get(TextureFormat::RG32F);
			case DXGI_FORMAT_R32G32B32_FLOAT : return get(TextureFormat::RGB32F);
			case DXGI_FORMAT_R16G16_FLOAT : return get(TextureFormat::RG16F);
			
			case DXGI_FORMAT_R32_TYPELESS : return get(TextureFormat::D32);
			case DXGI_FORMAT_R24G8_TYPELESS : return get(TextureFormat::D24S8);
			default: ASSERT(false); return {}; 
		}
	}

	static FormatDesc get(TextureFormat format) {
		switch(format) {
			case TextureFormat::BC1: return {			true,		8,	DXGI_FORMAT_BC1_TYPELESS,			DXGI_FORMAT_BC1_UNORM,				DXGI_FORMAT_BC1_UNORM_SRGB};
			case TextureFormat::BC2: return {			true,		16,	DXGI_FORMAT_BC2_TYPELESS,			DXGI_FORMAT_BC2_UNORM,				DXGI_FORMAT_BC2_UNORM_SRGB};
			case TextureFormat::BC3: return {			true,		16,	DXGI_FORMAT_BC3_TYPELESS,			DXGI_FORMAT_BC3_UNORM,				DXGI_FORMAT_BC3_UNORM_SRGB};
			case TextureFormat::BC4: return {			true,		8,	DXGI_FORMAT_BC4_TYPELESS,			DXGI_FORMAT_BC4_UNORM,				DXGI_FORMAT_UNKNOWN};
			case TextureFormat::BC5: return {			true,		16,	DXGI_FORMAT_BC5_TYPELESS,			DXGI_FORMAT_BC5_UNORM,				DXGI_FORMAT_UNKNOWN};
			case TextureFormat::R16: return {			false,		2,	DXGI_FORMAT_R16_TYPELESS,			DXGI_FORMAT_R16_UNORM,				DXGI_FORMAT_UNKNOWN};
			case TextureFormat::RG16: return {			false,		4,	DXGI_FORMAT_R16G16_TYPELESS,		DXGI_FORMAT_R16G16_UNORM,			DXGI_FORMAT_UNKNOWN};
			case TextureFormat::R8: return {			false,		1,	DXGI_FORMAT_R8_TYPELESS,			DXGI_FORMAT_R8_UNORM,				DXGI_FORMAT_UNKNOWN};
			case TextureFormat::RG8: return {			false,		2,	DXGI_FORMAT_R8G8_TYPELESS,			DXGI_FORMAT_R8G8_UNORM,				DXGI_FORMAT_UNKNOWN};
			case TextureFormat::BGRA8: return {			false,		4,	DXGI_FORMAT_B8G8R8A8_TYPELESS,		DXGI_FORMAT_B8G8R8A8_UNORM,			DXGI_FORMAT_B8G8R8A8_UNORM_SRGB};
			case TextureFormat::SRGBA: return {			false,		4,	DXGI_FORMAT_R8G8B8A8_TYPELESS,		DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,	DXGI_FORMAT_R8G8B8A8_UNORM_SRGB};
			case TextureFormat::RGBA8: return {			false,		4,	DXGI_FORMAT_R8G8B8A8_TYPELESS,		DXGI_FORMAT_R8G8B8A8_UNORM,			DXGI_FORMAT_R8G8B8A8_UNORM_SRGB};
			case TextureFormat::RGBA16: return {		false,		8,	DXGI_FORMAT_R16G16B16A16_TYPELESS,	DXGI_FORMAT_R16G16B16A16_UNORM,		DXGI_FORMAT_UNKNOWN};
			case TextureFormat::R11G11B10F: return {	false,		4,	DXGI_FORMAT_R11G11B10_FLOAT,		DXGI_FORMAT_R11G11B10_FLOAT,		DXGI_FORMAT_UNKNOWN};
			case TextureFormat::RGBA16F: return {		false,		8,	DXGI_FORMAT_R16G16B16A16_TYPELESS,	DXGI_FORMAT_R16G16B16A16_FLOAT,		DXGI_FORMAT_UNKNOWN};
			case TextureFormat::RGBA32F: return {		false,		16, DXGI_FORMAT_R32G32B32A32_TYPELESS,	DXGI_FORMAT_R32G32B32A32_FLOAT,		DXGI_FORMAT_UNKNOWN};
			case TextureFormat::RG32F: return {			false,		8,	DXGI_FORMAT_R32G32_TYPELESS,		DXGI_FORMAT_R32G32_FLOAT,			DXGI_FORMAT_UNKNOWN};
			case TextureFormat::RGB32F: return {		false,		12,	DXGI_FORMAT_R32G32B32_TYPELESS,		DXGI_FORMAT_R32G32B32_FLOAT,		DXGI_FORMAT_UNKNOWN};
			case TextureFormat::R16F: return {			false,		2,	DXGI_FORMAT_R16_TYPELESS,			DXGI_FORMAT_R16_FLOAT,				DXGI_FORMAT_UNKNOWN};
			case TextureFormat::R32F: return {			false,		4,	DXGI_FORMAT_R32_TYPELESS,			DXGI_FORMAT_R32_FLOAT,				DXGI_FORMAT_UNKNOWN};
			case TextureFormat::RG16F: return {			false,		4,	DXGI_FORMAT_R16G16_TYPELESS,		DXGI_FORMAT_R16G16_FLOAT,			DXGI_FORMAT_UNKNOWN};

			case TextureFormat::D32: return {			false,		4,	DXGI_FORMAT_R32_TYPELESS,			DXGI_FORMAT_R32_TYPELESS,			DXGI_FORMAT_UNKNOWN};
			case TextureFormat::D24S8: return {			false,		4,	DXGI_FORMAT_R24G8_TYPELESS,			DXGI_FORMAT_R24G8_TYPELESS,			DXGI_FORMAT_UNKNOWN};
			default: ASSERT(false); return {}; 
		}
	}
};

static u32 getSize(DXGI_FORMAT format) {
	switch(format) {
		case DXGI_FORMAT_R8_UNORM: return 1;
		case DXGI_FORMAT_R8G8_UNORM: return 2;
		case DXGI_FORMAT_R32_TYPELESS: return 4;
		case DXGI_FORMAT_R24G8_TYPELESS: return 4;
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_TYPELESS: return 4;
		case DXGI_FORMAT_R16G16B16A16_UNORM: return 8;
		case DXGI_FORMAT_R16G16B16A16_FLOAT: return 8;
		case DXGI_FORMAT_R32G32_FLOAT: return 8;
		case DXGI_FORMAT_R32G32B32_FLOAT: return 12;
		case DXGI_FORMAT_R32G32B32A32_TYPELESS: return 16;
		case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
		case DXGI_FORMAT_R16_UNORM: return 2;
		case DXGI_FORMAT_R16_FLOAT: return 2;
		case DXGI_FORMAT_R32_FLOAT: return 4;
		case DXGI_FORMAT_R16_TYPELESS: return 2;
		case DXGI_FORMAT_R16G16_FLOAT:
		case DXGI_FORMAT_R16G16_UNORM:
		case DXGI_FORMAT_R11G11B10_FLOAT:
		case DXGI_FORMAT_R10G10B10A2_UNORM: return 4;
		default: logError("Unsupported DXGI format ", (u32)format); return 0;
	}
}

static DXGI_FORMAT getDXGIFormat(TextureFormat format, bool is_srgb) {
	const FormatDesc& fd = FormatDesc::get(format);
	return is_srgb && fd.internal_srgb != DXGI_FORMAT_UNKNOWN ? fd.internal_srgb : fd.internal;
}

static void fromWChar(Span<char> out, const WCHAR* in)
{
	const WCHAR* c = in;
	char* cout = out.begin();
	const u32 size = out.length();
	while (*c && c - in < size - 1)
	{
		*cout = (char)*c;
		++cout;
		++c;
	}
	*cout = 0;
}


template <int N> static void toWChar(WCHAR (&out)[N], const char* in) {
	const char* c = in;
	WCHAR* cout = out;
	while (*c && c - in < N - 1) {
		*cout = *c;
		++cout;
		++c;
	}
	*cout = 0;
}

static bool isDepthFormat(DXGI_FORMAT format) {
	switch (format) {
		case DXGI_FORMAT_R24G8_TYPELESS: return true;
		case DXGI_FORMAT_R32_TYPELESS: return true;
		default: return false;
	}
}

static DXGI_FORMAT toSRVFormat(DXGI_FORMAT format) {
	switch (format) {
		case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
		default: return format;
	}
}

// UAV can not be srgb, so we use linear format (the conversion must be in the shader if necessary)
static DXGI_FORMAT toUAVFormat(DXGI_FORMAT format) {
	switch (format) {
		case DXGI_FORMAT_BC1_UNORM_SRGB: return DXGI_FORMAT_BC1_UNORM;
		case DXGI_FORMAT_BC2_UNORM_SRGB: return DXGI_FORMAT_BC2_UNORM;
		case DXGI_FORMAT_BC3_UNORM_SRGB: return DXGI_FORMAT_BC3_UNORM;
		case DXGI_FORMAT_BC7_UNORM_SRGB: return DXGI_FORMAT_BC7_UNORM;
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
		default: return format;
	}
}

static DXGI_FORMAT toDSViewFormat(DXGI_FORMAT format) {
	switch (format) {
		case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_D24_UNORM_S8_UINT;
		case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_D32_FLOAT;
		default: return format;
	}
}

static u32 calcSubresource(u32 mip, u32 array, u32 mip_count) {
	return mip + array * mip_count;
}

static void switchState(ID3D12GraphicsCommandList* cmd_list, ID3D12Resource* resource, D3D12_RESOURCE_STATES old_state, D3D12_RESOURCE_STATES new_state) {
	D3D12_RESOURCE_BARRIER barrier;
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
	barrier.Transition.pResource = resource;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = old_state;
	barrier.Transition.StateAfter = new_state;
	cmd_list->ResourceBarrier(1, &barrier);
}

struct Query {
	u64 result = 0;
	u32 idx;
	QueryType type;
	bool ready;
};

struct Program {
	Program(IAllocator& allocator) : disassembly(allocator) {}

	IDxcBlob* vs = nullptr;
	IDxcBlob* ps = nullptr;
	IDxcBlob* cs = nullptr;
	D3D12_INPUT_ELEMENT_DESC attributes[16];
	u32 attribute_count = 0;
	StateFlags state;
	D3D12_PRIMITIVE_TOPOLOGY primitive_topology;
	D3D12_PRIMITIVE_TOPOLOGY_TYPE primitive_topology_type;
	// `pso_hash` is source hash + vertex layout, it is not used as a key of the shader bytecode cache
	// for CS, there's 1:1 mapping from `pso_hash` to PSO
	// for VS/PS, there's 1:1 mapping from `pso_hash` and RT formats to PSO
	StableHash pso_hash;
	String disassembly;
	StaticString<64> name;
};

struct Buffer {
	D3D12_RESOURCE_STATES setState(ID3D12GraphicsCommandList* cmd_list, D3D12_RESOURCE_STATES new_state) {
		if (state == new_state) return state;
		D3D12_RESOURCE_STATES old_state = state;
		switchState(cmd_list, resource, state, new_state);
		state = new_state;
		return old_state;
	}

	ID3D12Resource* resource = nullptr;
	D3D12_GPU_VIRTUAL_ADDRESS gpu_address = 0;
	u8* mapped_ptr = nullptr;
	u32 size = 0;
	D3D12_RESOURCE_STATES state;
	u32 heap_id = INVALID_HEAP_ID;

	debug::AllocationInfo allocation_info;
	Local<TagAllocator> tag_allocator;
	StaticString<64> name;
};

struct Texture {
	D3D12_RESOURCE_STATES setState(ID3D12GraphicsCommandList* cmd_list, D3D12_RESOURCE_STATES new_state) {
		if (state == new_state) return state;
		D3D12_RESOURCE_STATES old_state = state;
		switchState(cmd_list, resource, state, new_state);
		state = new_state;
		return old_state;
	}

	ID3D12Resource* resource;
	D3D12_RESOURCE_STATES state;
	u32 heap_id = INVALID_HEAP_ID;
	DXGI_FORMAT dxgi_format;
	TextureFlags flags;
	u32 w;
	u32 h;
	bool is_view = false;

	debug::AllocationInfo allocation_info;
	Local<TagAllocator> tag_allocator;
	StaticString<64> name;
};

struct FrameBuffer {
	D3D12_CPU_DESCRIPTOR_HANDLE depth_stencil = {};
	D3D12_CPU_DESCRIPTOR_HANDLE render_targets[8] = {};
	DXGI_FORMAT formats[8] = {};
	DXGI_FORMAT ds_format = {};
	TextureHandle attachments[9] = {};
	u32 count = 0;
};

struct ShaderCompiler {
	ShaderCompiler(IAllocator& allocator)
		: m_allocator(allocator, "shader compiler")
		, m_cache(m_allocator) {}

	~ShaderCompiler() {
		if (m_dxc_compiler) m_dxc_compiler->Release();
		if (m_dxc_utils) m_dxc_utils->Release();
		if (m_dxc_lib) FreeLibrary(m_dxc_lib);
	}

	bool ensureDXC() {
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
	}

	bool compile(const VertexDecl& decl
		, const char* src
		, ShaderType type
		, const char* name
		, Program& program)
	{
		PROFILE_FUNCTION();
		profiler::pushString(name);
		program.attribute_count = decl.attributes_count;
		for (u8 i = 0; i < decl.attributes_count; ++i) {
			const Attribute& attr = decl.attributes[i];
			const bool instanced = attr.flags & Attribute::INSTANCED;
			program.attributes[i].AlignedByteOffset = attr.byte_offset;
			program.attributes[i].Format = getDXGIFormat(attr);
			program.attributes[i].SemanticIndex = i;
			program.attributes[i].SemanticName = "TEXCOORD";
			program.attributes[i].InputSlot = instanced ? 1 : 0;
			program.attributes[i].InputSlotClass = instanced ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA : D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
			program.attributes[i].InstanceDataStepRate = instanced ? 1 : 0;
		}

		RollingStableHasher hasher;
		hasher.begin();
		hasher.update(src, stringLength(src));
		if (type == ShaderType::SURFACE) {
			hasher.update(&program.primitive_topology, sizeof(program.primitive_topology));
			hasher.update(&program.state, sizeof(program.state));
		}

		const StableHash hash = hasher.end64();

		// same shader can be used with different vertex layouts, so the layout is a part of the PSO key
		RollingStableHasher pso_hasher;
		pso_hasher.begin();
		pso_hasher.update(&hash, sizeof(hash));
		pso_hasher.update(&program.attribute_count, sizeof(program.attribute_count));
		for (u32 i = 0; i < program.attribute_count; ++i) {
			const D3D12_INPUT_ELEMENT_DESC& attr = program.attributes[i];
			pso_hasher.update(&attr.Format, sizeof(attr.Format));
			pso_hasher.update(&attr.InputSlot, sizeof(attr.InputSlot));
			pso_hasher.update(&attr.AlignedByteOffset, sizeof(attr.AlignedByteOffset));
			pso_hasher.update(&attr.InputSlotClass, sizeof(attr.InputSlotClass));
			pso_hasher.update(&attr.InstanceDataStepRate, sizeof(attr.InstanceDataStepRate));
		}
		program.pso_hash = pso_hasher.end64();

		if (type == ShaderType::SURFACE) {
			auto iter = m_cache.find(hash);
			if (iter.isValid()) {
				program.vs = iter.value();
			}
			else {
				program.vs = compileStage(hash, src, L"vs_6_0", name, L"mainVS");
				if (!program.vs) return false;
			}

			const StableHash ps_hash = StableHash::fromU64(hash.getHashValue() + 1);

			iter = m_cache.find(ps_hash);
			if (iter.isValid()) {
				program.ps = iter.value();
			}
			else {
				program.ps = compileStage(ps_hash, src, L"ps_6_0", name, L"mainPS");
				if (!program.ps) return false;
			}
			return true;
		}

		ASSERT(type == ShaderType::COMPUTE);
		auto iter = m_cache.find(hash);
		if (iter.isValid()) {
			program.cs = iter.value();
			return true;
		}

		program.cs = compileStage(hash, src, L"cs_6_0", name, L"main");
		if (!program.cs) return false;
		if (program.cs->GetBufferSize() == 0) {
			program.cs->Release();
			program.cs = nullptr;
			return false;
		}

		return true;
	}

	IDxcBlob* compileStage(StableHash hash, const char* src, const wchar_t* target, const char* name, const wchar_t* entry_point) {
		PROFILE_FUNCTION();
		MutexGuard guard(m_dxc_mutex);
		if (!ensureDXC()) return nullptr;

		DxcBuffer source_buf;
		source_buf.Ptr = src;
		source_buf.Size = strlen(src);
		source_buf.Encoding = DXC_CP_UTF8;

		wchar_t wname[MAX_PATH];
		MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, MAX_PATH);

		const wchar_t* args[] = {
			wname,
			L"-E", entry_point,
			L"-T", target,
			L"-HV", L"2018",
			L"-flegacy-macro-expansion",
			L"-Zpr",
			#ifdef LUMIX_DEBUG
				L"-Zi", L"-Od", L"-Qembed_debug",
			#else
				L"-O3",
			#endif
		};

		IDxcResult* result = nullptr;
		HRESULT hr = m_dxc_compiler->Compile(&source_buf, args, (u32)lengthOf(args), nullptr, IID_PPV_ARGS(&result));
		if (FAILED(hr) || !result) {
			logError("DXC Compile failed for ", name);
			return nullptr;
		}

		IDxcBlobUtf8* errors = nullptr;
		result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);

		HRESULT status = S_OK;
		result->GetStatus(&status);
		if (errors && errors->GetStringLength() > 0) {
			if (SUCCEEDED(status)) {
				logInfo("gpu: ", errors->GetStringPointer());
			}
			else {
				logError(errors->GetStringPointer());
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

		m_cache.insert(hash, output);
		return output;
	}

	IDxcBlobUtf8* disassemble(IDxcBlob* blob) {
		MutexGuard guard(m_dxc_mutex);
		if (!ensureDXC() || !blob) return nullptr;
		DxcBuffer buf;
		buf.Ptr = blob->GetBufferPointer();
		buf.Size = blob->GetBufferSize();
		buf.Encoding = 0;
		IDxcResult* result = nullptr;
		if (FAILED(m_dxc_compiler->Disassemble(&buf, IID_PPV_ARGS(&result))) || !result) return nullptr;
		IDxcBlobUtf8* text = nullptr;
		result->GetOutput(DXC_OUT_DISASSEMBLY, IID_PPV_ARGS(&text), nullptr);
		result->Release();
		return text;
	}

	void saveCache(const char* filename) {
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

		u32 version = 2; // 2 = DXIL (DXC, -flegacy-macro-expansion)
		bool success = file.write(&version, sizeof(version));
		for (auto iter = m_cache.begin(), end = m_cache.end(); iter != end; ++iter) {
			const StableHash hash = iter.key();
			IDxcBlob* blob = iter.value();
			const u32 size = (u32)blob->GetBufferSize();
			success = file.write(&hash, sizeof(hash)) && success;
			success = file.write(&size, sizeof(size)) && success;
			success = file.write(blob->GetBufferPointer(), size) && success;
		}
		if (!success) {
			logError("Could not write ", filename);
		}
		file.close();
	}

	void loadCache(const char* filename) {
		PROFILE_FUNCTION();
		MutexGuard guard(m_dxc_mutex);
		if (!ensureDXC()) return;
		os::InputFile file;
		if (file.open(filename)) {
			u32 version;
			if (!file.read(&version, sizeof(version))) {
				logError("Could not read ", filename);
				file.close();
				return;
			}
			if (version != 2) {
				file.close();
				return;
			}
			Array<u8> tmp(m_allocator);
			StableHash hash;
			while (file.read(&hash, sizeof(hash))) {
				u32 size;
				if (file.read(&size, sizeof(size))) {
					tmp.resize(size);
					if (!file.read(tmp.begin(), size)) break;
					IDxcBlobEncoding* blob = nullptr;
					HRESULT res = m_dxc_utils->CreateBlob(tmp.begin(), size, DXC_CP_ACP, &blob);
					if (FAILED(res) || !blob) {
						logError("Failed to create DXC blob");
						break;
					}
					m_cache.insert(hash, blob);
				} else {
					break;
				}
			}
			file.close();
		}
	}

	static const char* getTypeDefine(gpu::ShaderType type) {
		return "";
	}

	TagAllocator m_allocator;
	Mutex m_dxc_mutex;
	HMODULE m_dxc_lib = nullptr;
	IDxcUtils* m_dxc_utils = nullptr;
	IDxcCompiler3* m_dxc_compiler = nullptr;
	bool m_dxc_failed = false;
	
	// cache source code -> binary blob
	HashMap<StableHash, IDxcBlob*> m_cache;
	// where the cache is loaded from and saved to, empty if the cache is disabled
	Path m_cache_path;
};

struct PSOCache {
	PSOCache(IAllocator& in_allocator)
		: allocator(in_allocator, "pso cache")
		, cache(allocator)
	{}

	ID3D12PipelineState* getPipelineStateCompute(ID3D12Device* device, ID3D12RootSignature* root_signature, ProgramHandle program) {
		auto iter = cache.find(program->pso_hash);
		if (iter.isValid()) return iter.value();

		if (!program->cs) return nullptr;

		Program& p = *program;
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
		desc.CS = {p.cs->GetBufferPointer(), p.cs->GetBufferSize()};
		desc.NodeMask = 1;
		desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
		desc.pRootSignature = root_signature;

		ID3D12PipelineState* pso;
		HRESULT hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso));
		if (FAILED(hr)) {
			logError("Failed to create compute PSO, hr = ", (u32)hr);
			pso = nullptr; // cache the failure, otherwise we'd retry and log every frame
		}
		cache.insert(program->pso_hash, pso);
		return pso;
	}

	ID3D12PipelineState* getPipelineState(ID3D12Device* device
		, ProgramHandle program
		, const FrameBuffer& fb
		, ID3D12RootSignature* root_signature)
	{
		CHECK(program);

		Program& p = *program;
		RollingStableHasher hasher;
		hasher.begin();
		hasher.update(&p.pso_hash, sizeof(p.pso_hash));
		hasher.update(&fb.ds_format, sizeof(fb.ds_format));
		hasher.update(&fb.formats[0], sizeof(fb.formats[0]) * fb.count);
		const StableHash hash = hasher.end64();

		auto iter = cache.find(hash);
		if (iter.isValid()) {
			return iter.value();
		}

		if (!p.vs || !p.ps) return nullptr;

		D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
		if (p.vs) desc.VS = {p.vs->GetBufferPointer(), p.vs->GetBufferSize()};
		if (p.ps) desc.PS = {p.ps->GetBufferPointer(), p.ps->GetBufferSize()};

		desc.PrimitiveTopologyType = program->primitive_topology_type;

		const StateFlags state = program->state;
		if (u64(state & StateFlags::CULL_BACK)) {
			desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
		} else if (u64(state & StateFlags::CULL_FRONT)) {
			desc.RasterizerState.CullMode = D3D12_CULL_MODE_FRONT;
		} else {
			desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		}

		desc.pRootSignature = root_signature;
		desc.RasterizerState.FrontCounterClockwise = TRUE;
		desc.RasterizerState.FillMode = u64(state & StateFlags::WIREFRAME) ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
		desc.RasterizerState.DepthClipEnable = FALSE;

		desc.DepthStencilState.DepthEnable = u64(state & StateFlags::DEPTH_FUNCTION) != 0;
		desc.DepthStencilState.DepthWriteMask = u64(state & StateFlags::DEPTH_WRITE) && desc.DepthStencilState.DepthEnable ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
		if (u64(state & StateFlags::DEPTH_FN_GREATER)) {
			desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
		}
		else if (u64(state & StateFlags::DEPTH_FN_EQUAL)) {
			desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
		}
		else {
			desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		}

		const StencilFuncs func = (StencilFuncs)((u64(state) >> 31) & 0xf);
		desc.DepthStencilState.StencilEnable = func != StencilFuncs::DISABLE;
		if (desc.DepthStencilState.StencilEnable) {
			desc.DepthStencilState.StencilReadMask = u8(u64(state) >> 43);
			desc.DepthStencilState.StencilWriteMask = u8(u64(state) >> 23);
			D3D12_COMPARISON_FUNC dx_func;
			switch (func) {
				case StencilFuncs::ALWAYS: dx_func = D3D12_COMPARISON_FUNC_ALWAYS; break;
				case StencilFuncs::EQUAL: dx_func = D3D12_COMPARISON_FUNC_EQUAL; break;
				case StencilFuncs::NOT_EQUAL: dx_func = D3D12_COMPARISON_FUNC_NOT_EQUAL; break;
				default: ASSERT(false); break;
			}
			auto toDXOp = [](StencilOps op) {
				constexpr D3D12_STENCIL_OP table[] = {D3D12_STENCIL_OP_KEEP,
					D3D12_STENCIL_OP_ZERO,
					D3D12_STENCIL_OP_REPLACE,
					D3D12_STENCIL_OP_INCR_SAT,
					D3D12_STENCIL_OP_DECR_SAT,
					D3D12_STENCIL_OP_INVERT,
					D3D12_STENCIL_OP_INCR,
					D3D12_STENCIL_OP_DECR};
				return table[(int)op];
			};
			const D3D12_STENCIL_OP sfail = toDXOp(StencilOps((u64(state) >> 51) & 0xf));
			const D3D12_STENCIL_OP zfail = toDXOp(StencilOps((u64(state) >> 55) & 0xf));
			const D3D12_STENCIL_OP zpass = toDXOp(StencilOps((u64(state) >> 59) & 0xf));

			desc.DepthStencilState.FrontFace.StencilFailOp = sfail;
			desc.DepthStencilState.FrontFace.StencilDepthFailOp = zfail;
			desc.DepthStencilState.FrontFace.StencilPassOp = zpass;
			desc.DepthStencilState.FrontFace.StencilFunc = dx_func;

			desc.DepthStencilState.BackFace.StencilFailOp = sfail;
			desc.DepthStencilState.BackFace.StencilDepthFailOp = zfail;
			desc.DepthStencilState.BackFace.StencilPassOp = zpass;
			desc.DepthStencilState.BackFace.StencilFunc = dx_func;
		}

		const u16 blend_bits = u16(u64(state) >> 7);

		auto to_dx = [&](BlendFactors factor) -> D3D12_BLEND {
			static const D3D12_BLEND table[] = {
				D3D12_BLEND_ZERO,
				D3D12_BLEND_ONE,
				D3D12_BLEND_SRC_COLOR,
				D3D12_BLEND_INV_SRC_COLOR,
				D3D12_BLEND_SRC_ALPHA,
				D3D12_BLEND_INV_SRC_ALPHA,
				D3D12_BLEND_DEST_COLOR,
				D3D12_BLEND_INV_DEST_COLOR,
				D3D12_BLEND_DEST_ALPHA,
				D3D12_BLEND_INV_DEST_ALPHA,
				D3D12_BLEND_SRC1_COLOR,
				D3D12_BLEND_INV_SRC1_COLOR,
				D3D12_BLEND_SRC1_ALPHA,
				D3D12_BLEND_INV_SRC1_ALPHA,
			};
			CHECK((u32)factor < lengthOf(table));
			return table[(int)factor];
		};

		for (u32 rt_idx = 0; rt_idx < (u32)lengthOf(desc.BlendState.RenderTarget); ++rt_idx) {
			if (blend_bits) {
				const BlendFactors src_rgb = (BlendFactors)(blend_bits & 0xf);
				const BlendFactors dst_rgb = (BlendFactors)((blend_bits >> 4) & 0xf);
				const BlendFactors src_a = (BlendFactors)((blend_bits >> 8) & 0xf);
				const BlendFactors dst_a = (BlendFactors)((blend_bits >> 12) & 0xf);

				desc.BlendState.RenderTarget[rt_idx].BlendEnable = true;
				desc.BlendState.AlphaToCoverageEnable = false;
				desc.BlendState.RenderTarget[rt_idx].SrcBlend = to_dx(src_rgb);
				desc.BlendState.RenderTarget[rt_idx].DestBlend = to_dx(dst_rgb);
				desc.BlendState.RenderTarget[rt_idx].BlendOp = D3D12_BLEND_OP_ADD;
				desc.BlendState.RenderTarget[rt_idx].SrcBlendAlpha = to_dx(src_a);
				desc.BlendState.RenderTarget[rt_idx].DestBlendAlpha = to_dx(dst_a);
				desc.BlendState.RenderTarget[rt_idx].BlendOpAlpha = D3D12_BLEND_OP_ADD;
				desc.BlendState.RenderTarget[rt_idx].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
			} else {
				desc.BlendState.RenderTarget[rt_idx].BlendEnable = false;
				desc.BlendState.RenderTarget[rt_idx].SrcBlend = D3D12_BLEND_SRC_ALPHA;
				desc.BlendState.RenderTarget[rt_idx].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
				desc.BlendState.RenderTarget[rt_idx].BlendOp = D3D12_BLEND_OP_ADD;
				desc.BlendState.RenderTarget[rt_idx].SrcBlendAlpha = D3D12_BLEND_SRC_ALPHA;
				desc.BlendState.RenderTarget[rt_idx].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
				desc.BlendState.RenderTarget[rt_idx].BlendOpAlpha = D3D12_BLEND_OP_ADD;
				desc.BlendState.RenderTarget[rt_idx].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
			}
		}

		desc.SampleDesc.Count = 1;
		desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
		desc.NodeMask = 1;
		desc.SampleMask = 0xffFFffFF;

		desc.InputLayout.NumElements = p.attribute_count;
		desc.InputLayout.pInputElementDescs = p.attributes;

		desc.DSVFormat = fb.ds_format;
		desc.NumRenderTargets = fb.count;
		for (u32 i = 0; i < fb.count; ++i) {
			desc.RTVFormats[i] = fb.formats[i];
		}

		ID3D12PipelineState* pso;
		HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
		if (FAILED(hr)) {
			logError("Failed to create graphics PSO, hr = ", (u32)hr);
			pso = nullptr; // cache the failure, otherwise we'd retry and log every frame
		}
		cache.insert(hash, pso);
		return pso;
	}

	// TODO separate compute and graphics cache
	// TODO graphics cache should be [framebuffer][pso_hash] -> PSO, and [framebuffer] can be computed once in setFramebuffer
	TagAllocator allocator;
	HashMap<StableHash, ID3D12PipelineState*> cache;
};

// TODO actually use gpu::TextureHandle.flags 
struct SamplerHeap {
	enum class SamplerFlags {
		NONE = 0,
		ANISOTROPIC_FILTER = 1 << 0,
		CLAMP_U = 1 << 1,
		CLAMP_V = 1 << 2,
		CLAMP_W = 1 << 3,
		POINT_FILTER = 1 << 4
	};

	void alloc(ID3D12Device* device, u32 id, SamplerFlags flags) {
		D3D12_SAMPLER_DESC desc = {};
		const bool is_aniso = u32(flags & SamplerFlags::ANISOTROPIC_FILTER);
		desc.AddressU = u32(flags & SamplerFlags::CLAMP_U) != 0 ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		desc.AddressV = u32(flags & SamplerFlags::CLAMP_V) != 0 ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		desc.AddressW = u32(flags & SamplerFlags::CLAMP_W) != 0 ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		desc.MipLODBias = 0;
		desc.Filter = is_aniso ? D3D12_FILTER_ANISOTROPIC : u32(flags & SamplerFlags::POINT_FILTER) ? D3D12_FILTER_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		desc.MaxLOD = 1000;
		desc.MinLOD = -1000;
		desc.MaxAnisotropy = is_aniso ? 8 : 1;
		desc.ComparisonFunc = (D3D12_COMPARISON_FUNC)0;
		D3D12_CPU_DESCRIPTOR_HANDLE cpu = cpu_begin;
		cpu.ptr += increment * id;
		device->CreateSampler(&desc, cpu);
	}

	bool init(ID3D12Device* device, u32 num_descriptors) {
		D3D12_DESCRIPTOR_HEAP_DESC desc;
		desc.NumDescriptors = num_descriptors;
		desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
		desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		desc.NodeMask = 1;
		if (device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)) != S_OK) return false;

		increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
		gpu_begin = heap->GetGPUDescriptorHandleForHeapStart();
		cpu_begin = heap->GetCPUDescriptorHandleForHeapStart();
		max_count = num_descriptors;

		alloc(device, 0, SamplerFlags::CLAMP_U | SamplerFlags::CLAMP_V | SamplerFlags::CLAMP_W);
		alloc(device, 1, SamplerFlags::NONE);
		alloc(device, 2, SamplerFlags::CLAMP_U | SamplerFlags::CLAMP_V | SamplerFlags::CLAMP_W | SamplerFlags::POINT_FILTER);
		alloc(device, 3, SamplerFlags::POINT_FILTER);

		return true;
	}

	ID3D12DescriptorHeap* heap = nullptr;
	D3D12_GPU_DESCRIPTOR_HANDLE gpu_begin;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu_begin;
	u32 increment = 0;
	u32 count = 0;
	u32 max_count = 0;
};

struct SRVUAVHeap {
	SRVUAVHeap(IAllocator& allocator)
		: free_list(allocator) {}

	void free(u32 id) {
		free_list.push(id);
	}

	D3D12_GPU_DESCRIPTOR_HANDLE allocTransient(ID3D12Device* device, Span<ID3D12Resource*> resources, Span<const D3D12_SHADER_RESOURCE_VIEW_DESC> srv_descs) {
		CHECK(resources.length() == srv_descs.length());
		CHECK(transient_count + resources.length() <= max_transient_count);
		D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
		CHECK(gpu.ptr);
		D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
		gpu.ptr += (max_resource_count * 2 + frame * max_transient_count + transient_count) * handle_increment_size;
		cpu.ptr += (max_resource_count * 2 + frame * max_transient_count + transient_count) * handle_increment_size;
		for (u32 i = 0; i < resources.length(); ++i) {
			if (resources[i]) device->CreateShaderResourceView(resources[i], &srv_descs[i], cpu);
			cpu.ptr += handle_increment_size;
		}
		transient_count += resources.length();
		return gpu;
	}

	void alloc(ID3D12Device* device, u32 heap_id, ID3D12Resource* res, const D3D12_SHADER_RESOURCE_VIEW_DESC& srv_desc, const D3D12_UNORDERED_ACCESS_VIEW_DESC* uav_desc) {
		D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
		cpu.ptr += heap_id * handle_increment_size;
		device->CreateShaderResourceView(res, &srv_desc, cpu);
		if (uav_desc) {
			cpu.ptr += handle_increment_size;
			device->CreateUnorderedAccessView(res, nullptr, uav_desc, cpu);
		}
	}

	u32 reserveID() {
		u32 id;
		bool popped = free_list.pop(id);
		CHECK(popped);
		return id;
	}

	void preinit(u32 num_resources, u32 num_transient) {
		max_transient_count = num_transient;
		max_resource_count = num_resources;
		for (u32 i = 2; i < max_resource_count; ++i) {
			free_list.push(i * 2);
		}
}

	bool init(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type) {
		D3D12_DESCRIPTOR_HEAP_DESC desc;
		desc.NumDescriptors = max_resource_count * 2 + max_transient_count * NUM_FRAMES;
		desc.Type = type;
		desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		desc.NodeMask = 1;
		if (device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)) != S_OK) return false;

		handle_increment_size = device->GetDescriptorHandleIncrementSize(type);
		gpu_begin = heap->GetGPUDescriptorHandleForHeapStart();
		cpu_begin = heap->GetCPUDescriptorHandleForHeapStart();

		// null texture srv
		D3D12_SHADER_RESOURCE_VIEW_DESC tsrv_desc = {};
		tsrv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		tsrv_desc.Format = DXGI_FORMAT_R8G8_B8G8_UNORM;
		tsrv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		device->CreateShaderResourceView(nullptr, &tsrv_desc, cpu_begin);

		// null buffer srv
		D3D12_CPU_DESCRIPTOR_HANDLE cpu = cpu_begin;
		cpu.ptr += handle_increment_size * 2;
		D3D12_SHADER_RESOURCE_VIEW_DESC bsrv_desc = {};
		bsrv_desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		bsrv_desc.Format = DXGI_FORMAT_R32_TYPELESS;
		bsrv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		bsrv_desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		device->CreateShaderResourceView(nullptr, &bsrv_desc, cpu);

		this->num_resouces = 2;

		return true;
	}

	void nextFrame() {
		transient_count = 0;
		frame = (frame + 1) % NUM_FRAMES;
	}

	RingBuffer<u32, 1024> free_list;
	ID3D12DescriptorHeap* heap = nullptr;
	D3D12_GPU_DESCRIPTOR_HANDLE gpu_begin;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu_begin;
	u32 handle_increment_size = 0;
	u32 num_resouces = 0;
	u32 max_resource_count = 0;
	u32 max_transient_count = 0;
	u32 transient_count = 0;
	u32 frame = 0;
};

struct RTVDSVHeap {
	D3D12_CPU_DESCRIPTOR_HANDLE allocDSV(ID3D12Device* device, const Texture& texture, gpu::FramebufferFlags flags) {
		CHECK(num_resources + 1 <= max_resource_count);

		D3D12_CPU_DESCRIPTOR_HANDLE cpu = cpu_begin;
		cpu.ptr += (max_resource_count * frame + num_resources) * handle_increment_size;
		++num_resources;

		D3D12_DEPTH_STENCIL_VIEW_DESC desc = {};
		desc.Format = toDSViewFormat(texture.dxgi_format);
		desc.Flags = D3D12_DSV_FLAG_NONE;
		if (isFlagSet(flags, gpu::FramebufferFlags::READONLY_DEPTH)) desc.Flags |= D3D12_DSV_FLAG_READ_ONLY_DEPTH;
		if (isFlagSet(flags, gpu::FramebufferFlags::READONLY_STENCIL)) desc.Flags |= D3D12_DSV_FLAG_READ_ONLY_STENCIL;
		desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		desc.Texture2D.MipSlice = 0;
		device->CreateDepthStencilView(texture.resource, &desc, cpu);
		return cpu;
		
		/*ASSERT(count + 1 <= max_count);
		D3D12_GPU_DESCRIPTOR_HANDLE gpu = gpu;
		D3D12_CPU_DESCRIPTOR_HANDLE cpu = cpu;
		gpu.ptr += count * increment;
		cpu.ptr += count * increment;
		D3D12_CPU_DESCRIPTOR_HANDLE res = cpu;
		++count;

		CHECK(texture.resource);
		CHECK(texture.resource);
		if (texture.resource) {
			D3D12_DEPTH_STENCIL_VIEW_DESC desc = {};
			desc.Format = toDSViewFormat(texture.dxgi_format);
			desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
			desc.Texture2D.MipSlice = 0;
			d3d->device->CreateDepthStencilView(texture.resource, &desc, cpu);
		}
		return res;*/
	}

	void nextFrame() {
		num_resources = 0;
		frame = (frame + 1) % NUM_FRAMES;
	}

	D3D12_CPU_DESCRIPTOR_HANDLE allocRTV(ID3D12Device* device, ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC& view_desc) {
		CHECK(resource);
		CHECK(num_resources + 1 <= max_resource_count);

		D3D12_CPU_DESCRIPTOR_HANDLE cpu = cpu_begin;
		cpu.ptr += (max_resource_count * frame + num_resources) * handle_increment_size;
		++num_resources;

		device->CreateRenderTargetView(resource, &view_desc, cpu);
		return cpu;
	}

	bool init(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type, u32 num_resources) {
		D3D12_DESCRIPTOR_HEAP_DESC desc;
		desc.NumDescriptors = num_resources * NUM_FRAMES;
		desc.Type = type;
		desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
		desc.NodeMask = 1;
		if (device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)) != S_OK) return false;

		handle_increment_size = device->GetDescriptorHandleIncrementSize(type);
		cpu_begin = heap->GetCPUDescriptorHandleForHeapStart();
		max_resource_count = num_resources;

		return true;
	}

	ID3D12DescriptorHeap* heap = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu_begin;
	u32 handle_increment_size = 0;
	u32 max_resource_count = 0;
	u32 num_resources = 0;
	u32 frame = 0;
};

static void logDeviceRemoved(ID3D12Device* device, HRESULT call_hr, const char* call);

static ID3D12Resource* createBuffer(ID3D12Device* device, const void* data, u64 size, D3D12_HEAP_TYPE type, const char* debug_name) {
	D3D12_HEAP_PROPERTIES upload_heap_props = {};
	upload_heap_props.Type = type;
	upload_heap_props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
	upload_heap_props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
	upload_heap_props.CreationNodeMask = 1;
	upload_heap_props.VisibleNodeMask = 1;

	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = size;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_UNKNOWN;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Flags = D3D12_RESOURCE_FLAG_NONE;

	desc.Flags = D3D12_RESOURCE_FLAG_NONE;
	ID3D12Resource* upload_buffer = nullptr;

	const D3D12_RESOURCE_STATES state = type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_GENERIC_READ;

	HRESULT hr = device->CreateCommittedResource(&upload_heap_props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&upload_buffer));
	if (FAILED(hr)) {
		// the device is gone (hang/removal): callers must handle nullptr
		logDeviceRemoved(device, hr, "CreateCommittedResource");
		return nullptr;
	}

	if (data) {
		void* ptr = nullptr;
		hr = upload_buffer->Map(0, nullptr, &ptr);
		CHECK(hr == S_OK);

		memcpy(ptr, data, size);
		upload_buffer->Unmap(0, nullptr);
	}

	return upload_buffer;
}

struct Frame {
	struct TextureRead {
		ID3D12Resource* staging;
		TextureReadCallback callback;
		// TODO size
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[16 * 6];
		u32 num_layouts;
		u32 dst_total_bytes;
	};

	Frame(IAllocator& allocator)
		: to_release(allocator)
		, to_heap_release(allocator)
		, to_resolve(allocator)
		, to_resolve_stats(allocator)
		, texture_reads(allocator)
	{}

	void clear();

	bool init(ID3D12Device* device) {
		if (device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&cmd_allocator)) != S_OK) return false;
		if (device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)) != S_OK) return false;

		scratch_buffer = createBuffer(device, nullptr, BUFFER_SCRATCH_BUFFER_SIZE, D3D12_HEAP_TYPE_UPLOAD, "scratch buffer");

		scratch_buffer->Map(0, nullptr, (void**)&scratch_buffer_begin);
		scratch_buffer_ptr = scratch_buffer_begin;

		texture_scratch_buffer = createBuffer(device, nullptr, TEXTURE_SCRATCH_BUFFER_SIZE, D3D12_HEAP_TYPE_UPLOAD, "texture scratch buffer");
		texture_scratch_buffer->Map(0, nullptr, (void**)&texture_scratch_buffer_begin);
		texture_scratch_buffer_ptr = texture_scratch_buffer_begin;

		timestamp_query_buffer = createBuffer(device, nullptr, sizeof(u64) * TIMESTAMP_QUERY_COUNT, D3D12_HEAP_TYPE_READBACK, "timestamps");
		stats_query_buffer = createBuffer(device, nullptr, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS) * STATS_QUERY_COUNT, D3D12_HEAP_TYPE_READBACK, "stats");

		return true;
	}

	bool isFinished() {
		return fence->GetCompletedValue() >= fence_value;
	}

	void wait() {
		if (fence_value != 0 && fence->GetCompletedValue() < fence_value) {
			PROFILE_BLOCK("wait for gpu");
			profiler::pushInt("Fence value", (u32)fence_value);
			fence->SetEventOnCompletion(fence_value, nullptr);
		}
	}

	void begin();
	void end(ID3D12CommandQueue* cmd_queue, ID3D12GraphicsCommandList* cmd_list, ID3D12QueryHeap* timestamp_query_heap, ID3D12QueryHeap* stats_query_heap);

	ID3D12Resource* scratch_buffer = nullptr;
	u8* scratch_buffer_ptr = nullptr;
	u8* scratch_buffer_begin = nullptr;
	ID3D12Resource* texture_scratch_buffer = nullptr;
	u8* texture_scratch_buffer_ptr = nullptr;
	u8* texture_scratch_buffer_begin = nullptr;
	ID3D12CommandAllocator* cmd_allocator = nullptr;
	Array<IUnknown*> to_release;
	Array<u32> to_heap_release;
	ID3D12Fence* fence = nullptr;
	u64 fence_value = 0;
	Array<Query*> to_resolve;
	Array<Query*> to_resolve_stats;
	Array<TextureRead> texture_reads;
	ID3D12Resource* timestamp_query_buffer;
	ID3D12Resource* stats_query_buffer;
	u8* timestamp_query_buffer_ptr;
	u8* stats_query_buffer_ptr;
	bool capture_requested = false;
};

struct SRV {
	TextureHandle texture;
	BufferHandle buffer;
};

struct D3D {
	struct Window {
		void* handle = nullptr;
		IDXGISwapChain3* swapchain = nullptr;
		HANDLE latency_waitable = nullptr;
		ID3D12Resource* backbuffers[NUM_BACKBUFFERS] = {};
		IVec2 size = IVec2(800, 600);
		u64 last_used_frame = 0;
		bool occluded = false;
		bool has_latency_token = false;
	};

	D3D(IAllocator& allocator) 
		: allocator(allocator)
		, vram_tag_allocator(getRoot(allocator), "VRAM")
		, texture_tag_allocator(vram_tag_allocator, "Textures")
		, buffer_tag_allocator(vram_tag_allocator, "Buffers")
		, rendertarget_tag_allocator(vram_tag_allocator, "Render targets")
		, srv_heap(allocator)
		, shader_compiler(allocator)
		, frames(allocator)
		, pso_cache(allocator)
	{}

	static IAllocator& getRoot(IAllocator& allocator) {
		IAllocator* a = &allocator;
		while (a->getParent()) a = a->getParent();
		return *a;
	}

	IAllocator& allocator;
	TagAllocator vram_tag_allocator;
	TagAllocator texture_tag_allocator;
	TagAllocator buffer_tag_allocator;
	TagAllocator rendertarget_tag_allocator;
	DWORD thread;
	RENDERDOC_API_1_0_2* rdoc_api = nullptr;
	IDXGIAdapter3* adapter = nullptr;
	ID3D12Device* device = nullptr;
	AtomicI32 dred_reported{0};
	ID3D12RootSignature* root_signature = nullptr;
	ID3D12Debug* debug = nullptr;
	ID3D12CommandQueue* cmd_queue = nullptr;
	u64 fence_value = 0;
	u64 query_frequency = 1;
	BufferHandle current_indirect_buffer = INVALID_BUFFER;
	BufferHandle current_index_buffer = INVALID_BUFFER;
	ProgramHandle current_program = INVALID_PROGRAM;
	PSOCache pso_cache;
	Window windows[64];
	Window* current_window = windows;
	FrameBuffer current_framebuffer;
	Array<Frame> frames;
	Frame* frame;
	ID3D12GraphicsCommandList* cmd_list = nullptr;
	HMODULE d3d_dll;
	HMODULE dxgi_dll;
	SRVUAVHeap srv_heap;
	ID3D12QueryHeap* timestamp_query_heap;
	ID3D12QueryHeap* stats_query_heap;
	u32 timestamp_query_count = 0;
	u32 stats_query_count = 0;
	SamplerHeap sampler_heap;
	RTVDSVHeap rtv_heap;
	RTVDSVHeap ds_heap;
	ShaderCompiler shader_compiler;
	D3D12_GPU_VIRTUAL_ADDRESS uniform_blocks[UNIFORM_BLOCK_COUNT] = {};
	u32 dirty_compute_uniform_blocks = 0;
	u32 dirty_gfx_uniform_blocks = 0;
	// program whose PSO and root arguments are currently set on cmd_list, INVALID_PROGRAM forces them to be set again
	ProgramHandle last_program = INVALID_PROGRAM;
	u64 frame_number = 0;
	u32 debug_groups_depth = 0;
	StaticString<128> debug_groups_queue[8];
	D3D12_GPU_DESCRIPTOR_HANDLE bound_shader_buffers = {};
	void* nvml_lib = nullptr;
	nvmlDevice_t nvml_device;

	AtomicI32 vsync{1};
	bool allow_tearing = false;
	Mutex disassembly_mutex;
};

static Local<D3D> d3d;

// root arguments (CBVs, descriptor tables) and PSO are lost whenever the command list is reset
// or used by external code, so everything cached in d3d must be applied again
static void invalidateBoundState() {
	d3d->last_program = INVALID_PROGRAM;
	d3d->dirty_compute_uniform_blocks = ALL_UNIFORM_BLOCKS_DIRTY;
	d3d->dirty_gfx_uniform_blocks = ALL_UNIFORM_BLOCKS_DIRTY;
}

void resetCommandList() {
	d3d->cmd_list->SetGraphicsRootSignature(d3d->root_signature);
	d3d->cmd_list->SetComputeRootSignature(d3d->root_signature);
	ID3D12DescriptorHeap* heaps[] = {d3d->srv_heap.heap, d3d->sampler_heap.heap};
	d3d->cmd_list->SetDescriptorHeaps(lengthOf(heaps), heaps);
	invalidateBoundState();
}

void* getDX12CommandList() {
	return d3d->cmd_list;
}

void* getDX12Device() {
	return d3d->device;
}

void* getDX12Resource(TextureHandle h) {
	return h->resource;
}

bool getDX12FrameFence(void** fence, u64* value) {
	*fence = d3d->frame->fence;
	// Frame::end increments the counter and signals the frame's fence with the new value after executing the command list
	*value = d3d->fence_value + 1;
	return true;
}

void barrier(BufferHandle buffer, BarrierType type) {
	switch(type) {
		case BarrierType::WRITE: buffer->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); break;
		case BarrierType::READ: buffer->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_GENERIC_READ); break;
		case BarrierType::COMMON: buffer->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COMMON); break;
	}
}

void barrier(TextureHandle texture, BarrierType type) {
	switch(type) {
		case BarrierType::WRITE: texture->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); break;
		case BarrierType::READ: 
			// DEPTH_READ is only valid for resources created with ALLOW_DEPTH_STENCIL (RENDER_TARGET flag), e.g. not for the shadow atlas, which is a UAV/copy target
			if (isDepthFormat(texture->dxgi_format) && isFlagSet(texture->flags, TextureFlags::RENDER_TARGET)) {
				texture->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_DEPTH_READ |  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}
			else {
				texture->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_GENERIC_READ);
			}
			break;
		case BarrierType::COMMON: texture->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COMMON); break;
	}
}

void memoryBarrier(BufferHandle buffer) {
	D3D12_RESOURCE_BARRIER barrier;
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
	barrier.UAV.pResource = buffer->resource;
	d3d->cmd_list->ResourceBarrier(1, &barrier);
}

void memoryBarrier(TextureHandle texture) {
	ASSERT(isFlagSet(texture->flags, TextureFlags::COMPUTE_WRITE));
	D3D12_RESOURCE_BARRIER barrier;
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
	barrier.UAV.pResource = texture->resource;
	d3d->cmd_list->ResourceBarrier(1, &barrier);
}

static const char* getDredName(const char* name, const wchar_t* wide_name, Span<char> buffer) {
	if (name) return name;
	if (!wide_name) return "<unnamed>";
	fromWChar(buffer, wide_name);
	return buffer.begin();
}

static const char* getBreadcrumbOpName(D3D12_AUTO_BREADCRUMB_OP op) {
	switch (op) {
		case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "SetMarker";
		case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BeginEvent";
		case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "EndEvent";
		case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DrawInstanced";
		case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DrawIndexedInstanced";
		case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "ExecuteIndirect";
		case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "Dispatch";
		case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
		case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
		case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "CopyResource";
		case D3D12_AUTO_BREADCRUMB_OP_COPYTILES: return "CopyTiles";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return "ResolveSubresource";
		case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "ClearRenderTargetView";
		case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: return "ClearUnorderedAccessView";
		case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "ClearDepthStencilView";
		case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
		case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: return "ExecuteBundle";
		case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "Present";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: return "ResolveQueryData";
		case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION: return "BeginSubmission";
		case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION: return "EndSubmission";
		case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME: return "DecodeFrame";
		case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES: return "ProcessFrames";
		case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT: return "AtomicCopyBufferUINT";
		case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT64: return "AtomicCopyBufferUINT64";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCEREGION: return "ResolveSubresourceRegion";
		case D3D12_AUTO_BREADCRUMB_OP_WRITEBUFFERIMMEDIATE: return "WriteBufferImmediate";
		case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME1: return "DecodeFrame1";
		case D3D12_AUTO_BREADCRUMB_OP_SETPROTECTEDRESOURCESESSION: return "SetProtectedResourceSession";
		case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME2: return "DecodeFrame2";
		case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES1: return "ProcessFrames1";
		case D3D12_AUTO_BREADCRUMB_OP_BUILDRAYTRACINGACCELERATIONSTRUCTURE: return "BuildRaytracingAccelerationStructure";
		case D3D12_AUTO_BREADCRUMB_OP_EMITRAYTRACINGACCELERATIONSTRUCTUREPOSTBUILDINFO: return "EmitRaytracingAccelerationStructurePostbuildInfo";
		case D3D12_AUTO_BREADCRUMB_OP_COPYRAYTRACINGACCELERATIONSTRUCTURE: return "CopyRaytracingAccelerationStructure";
		case D3D12_AUTO_BREADCRUMB_OP_DISPATCHRAYS: return "DispatchRays";
		case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEMETACOMMAND: return "InitializeMetaCommand";
		case D3D12_AUTO_BREADCRUMB_OP_EXECUTEMETACOMMAND: return "ExecuteMetaCommand";
		case D3D12_AUTO_BREADCRUMB_OP_ESTIMATEMOTION: return "EstimateMotion";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVEMOTIONVECTORHEAP: return "ResolveMotionVectorHeap";
		case D3D12_AUTO_BREADCRUMB_OP_SETPIPELINESTATE1: return "SetPipelineState1";
		case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEEXTENSIONCOMMAND: return "InitializeExtensionCommand";
		case D3D12_AUTO_BREADCRUMB_OP_EXECUTEEXTENSIONCOMMAND: return "ExecuteExtensionCommand";
		case D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH: return "DispatchMesh";
		case D3D12_AUTO_BREADCRUMB_OP_ENCODEFRAME: return "EncodeFrame";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVEENCODEROUTPUTMETADATA: return "ResolveEncoderOutputMetadata";
		// Numeric values keep these newer operations compatible with older Windows SDK headers.
		case D3D12_AUTO_BREADCRUMB_OP(45): return "Barrier";
		case D3D12_AUTO_BREADCRUMB_OP(46): return "BeginCommandList";
		case D3D12_AUTO_BREADCRUMB_OP(47): return "DispatchGraph";
		case D3D12_AUTO_BREADCRUMB_OP(48): return "SetProgram";
		case D3D12_AUTO_BREADCRUMB_OP(52): return "ProcessFrames2";
		default: return "Other";
	}
}

static void logDredAllocations(const char* label, const D3D12_DRED_ALLOCATION_NODE* node) {
	if (!node) logError("DRED: ", label, ": no matching allocations");
	for (; node; node = node->pNext) {
		char name[256];
		logError("DRED: ", label, ": ", getDredName(node->ObjectNameA, node->ObjectNameW, Span(name)), ", allocation type ", (u32)node->AllocationType);
	}
}

static void logDred(ID3D12Device* device) {
	ID3D12DeviceRemovedExtendedData* dred = nullptr;
	const HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&dred));
	if (FAILED(hr)) {
		logError("DRED: interface unavailable, HRESULT ", (u32)hr);
		return;
	}

	D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT breadcrumbs = {};
	const HRESULT breadcrumbs_hr = dred->GetAutoBreadcrumbsOutput(&breadcrumbs);
	if (FAILED(breadcrumbs_hr)) {
		logError("DRED: breadcrumbs unavailable, HRESULT ", (u32)breadcrumbs_hr);
	}
	else {
		if (!breadcrumbs.pHeadAutoBreadcrumbNode) logError("DRED: no breadcrumbs recorded");
		for (const D3D12_AUTO_BREADCRUMB_NODE* node = breadcrumbs.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
			char list_name[256];
			char queue_name[256];
			const u32 completed = node->pLastBreadcrumbValue ? minimum(*node->pLastBreadcrumbValue, node->BreadcrumbCount) : 0;
			logError("DRED: command list ", getDredName(node->pCommandListDebugNameA, node->pCommandListDebugNameW, Span(list_name)),
				", queue ", getDredName(node->pCommandQueueDebugNameA, node->pCommandQueueDebugNameW, Span(queue_name)),
				", completed ", completed, "/", node->BreadcrumbCount);
			if (!node->pCommandHistory || completed == node->BreadcrumbCount) continue;

			const u32 begin = completed > 8 ? completed - 8 : 0;
			const u32 end = completed + minimum(8u, node->BreadcrumbCount - completed);
			for (u32 i = begin; i < end; ++i) {
				const D3D12_AUTO_BREADCRUMB_OP op = node->pCommandHistory[i];
				logError("DRED: op ", i, " ", getBreadcrumbOpName(op), " (", (u32)op, ")",
					i < completed ? " completed" : " pending");
			}
		}
	}

	D3D12_DRED_PAGE_FAULT_OUTPUT page_fault = {};
	const HRESULT page_fault_hr = dred->GetPageFaultAllocationOutput(&page_fault);
	if (FAILED(page_fault_hr)) {
		logError("DRED: page fault data unavailable, HRESULT ", (u32)page_fault_hr);
	}
	else if (page_fault.PageFaultVA == 0) {
		logError("DRED: no GPU page fault recorded");
	}
	else {
		logError("DRED: GPU page fault address ", (u64)page_fault.PageFaultVA);
		logDredAllocations("existing", page_fault.pHeadExistingAllocationNode);
		logDredAllocations("recently freed", page_fault.pHeadRecentFreedAllocationNode);
	}
	dred->Release();
}

// call when a D3D12/DXGI call fails: asks the device why it was removed (hang, reset or removal) and logs it. S_OK means the device is still there
static void logDeviceRemoved(ID3D12Device* device, HRESULT call_hr, const char* call) {
	const HRESULT reason = device->GetDeviceRemovedReason();
	const char* name = "unknown";
	switch (reason) {
		case S_OK: name = "device not removed"; break;
		case DXGI_ERROR_DEVICE_HUNG: name = "DEVICE_HUNG (GPU hang, TDR)"; break;
		case DXGI_ERROR_DEVICE_RESET: name = "DEVICE_RESET (driver reset)"; break;
		case DXGI_ERROR_DEVICE_REMOVED: name = "DEVICE_REMOVED (driver crash or hardware)"; break;
		case DXGI_ERROR_DRIVER_INTERNAL_ERROR: name = "DRIVER_INTERNAL_ERROR"; break;
		case DXGI_ERROR_INVALID_CALL: name = "INVALID_CALL"; break;
	}
	logError(call, " failed, HRESULT ", (u32)call_hr, ". GetDeviceRemovedReason: ", name, " (", (u32)reason, ")");
	if (FAILED(reason) && d3d->dred_reported.compareExchange(1, 0)) logDred(device);
}

void Frame::end(ID3D12CommandQueue* cmd_queue, ID3D12GraphicsCommandList* cmd_list, ID3D12QueryHeap* timestamp_query_heap, ID3D12QueryHeap* stats_query_heap) {
	PROFILE_FUNCTION();
	#ifdef USE_PIX
		bool pix_capture_started = false;
	#endif
	timestamp_query_buffer->Unmap(0, nullptr);
	for (u32 i = 0, c = to_resolve.size(); i < c; ++i) {
		QueryHandle q = to_resolve[i];
		cmd_list->ResolveQueryData(timestamp_query_heap, D3D12_QUERY_TYPE_TIMESTAMP, q->idx, 1, timestamp_query_buffer, i * 8);
	}

	stats_query_buffer->Unmap(0, nullptr);
	for (u32 i = 0, c = to_resolve_stats.size(); i < c; ++i) {
		QueryHandle q = to_resolve_stats[i];
		cmd_list->ResolveQueryData(stats_query_heap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, q->idx, 1, stats_query_buffer, i * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
	}

	HRESULT hr = cmd_list->Close();
	CHECK(hr == S_OK);
	if (capture_requested) {
		if (d3d->rdoc_api) {
			if (!d3d->rdoc_api->IsRemoteAccessConnected()) {
				d3d->rdoc_api->LaunchReplayUI(1, "");
			}
			d3d->rdoc_api->TriggerCapture();
		}
		#ifdef USE_PIX
			if (PIXIsAttachedForGpuCapture()) {
				pix_capture_started = SUCCEEDED(PIXBeginCapture(PIX_CAPTURE_GPU, {}));
			}
		#endif
	}
	cmd_queue->ExecuteCommandLists(1, (ID3D12CommandList* const*)&cmd_list);
	if (capture_requested) {
		capture_requested = false;
		#ifdef USE_PIX
			if (pix_capture_started && (PIXGetCaptureState() & PIX_CAPTURE_GPU)) {
				PIXEndCapture(FALSE);
			}
		#endif
	}

	++d3d->fence_value;
	fence_value = d3d->fence_value;
	profiler::pushInt("Signal fence", (u32)fence_value);
	hr = cmd_queue->Signal(fence, fence_value);
	if (FAILED(hr)) logDeviceRemoved(d3d->device, hr, "ID3D12CommandQueue::Signal");
	CHECK(hr == S_OK);
}

void Frame::begin() {
	wait();
	const HRESULT timestamp_hr = timestamp_query_buffer->Map(0, nullptr, (void**)&timestamp_query_buffer_ptr);
	if (FAILED(timestamp_hr)) logDeviceRemoved(d3d->device, timestamp_hr, "timestamp query buffer Map");
	const HRESULT stats_hr = stats_query_buffer->Map(0, nullptr, (void**)&stats_query_buffer_ptr);
	if (FAILED(stats_hr)) logDeviceRemoved(d3d->device, stats_hr, "stats query buffer Map");

	for (u32 i = 0, c = to_resolve.size(); i < c; ++i) {
		QueryHandle q = to_resolve[i];
		memcpy(&q->result, timestamp_query_buffer_ptr + i * 8, sizeof(q->result));
		q->ready = true;
	}
	to_resolve.clear();

	for (u32 i = 0, c = to_resolve_stats.size(); i < c; ++i) {
		QueryHandle q = to_resolve_stats[i];
		D3D12_QUERY_DATA_PIPELINE_STATISTICS stats;
		memcpy(&stats, stats_query_buffer_ptr + i * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS), sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
		q->result = stats.CInvocations;
		q->ready = true;
	}
	to_resolve_stats.clear();

	for (IUnknown* res : to_release) {
		res->Release();
	}
	for (u32 i : to_heap_release) d3d->srv_heap.free(i);
	to_release.clear();
	to_heap_release.clear();

	for (const TextureRead& read : texture_reads) {
		u8* src = nullptr; 
		HRESULT hr = read.staging->Map(0, nullptr, (void**)&src);
		if (src && hr == S_OK) {
			u8* dst = (u8*)d3d->allocator.allocate(read.dst_total_bytes, 16);
			u8* dst_start = dst;
			for (u32 i = 0; i < read.num_layouts; ++i) {
				const auto& footprint = read.layouts[i].Footprint;
				u32 dst_row_size = footprint.Width * getSize(footprint.Format);
				for (u32 row = 0; row < footprint.Height; ++row) {
					memcpy(dst, src + read.layouts[i].Offset + row * footprint.RowPitch, dst_row_size);
					dst += dst_row_size;
				}
			}
			read.callback.invoke(Span(dst_start, read.dst_total_bytes));
			d3d->allocator.deallocate(dst_start);
			read.staging->Unmap(0, nullptr);
		}
		else {
			logError("Failed to map texture readback buffer");
			read.callback.invoke(Span<const u8>());
		}
		read.staging->Release();
	}
	texture_reads.clear();
}

void Frame::clear() {
	for (IUnknown* res : to_release) {
		res->Release();
	}
	for (u32 i : to_heap_release) d3d->srv_heap.free(i);
	fence->Release();
		
	to_release.clear();
	to_heap_release.clear();

	scratch_buffer->Release();
	texture_scratch_buffer->Release();
	timestamp_query_buffer->Release();
	stats_query_buffer->Release();
}

void captureFrame() {
	d3d->frame->capture_requested = true;
}

static void tryLoadRenderDoc() {
	HMODULE lib = LoadLibrary("renderdoc.dll");
	if (!lib) lib = LoadLibrary("C:\\Program Files\\RenderDoc\\renderdoc.dll");
	if (!lib) return;
	pRENDERDOC_GetAPI RENDERDOC_GetAPI = (pRENDERDOC_GetAPI)GetProcAddress(lib, "RENDERDOC_GetAPI");
	if (RENDERDOC_GetAPI) {
		if (!RENDERDOC_GetAPI(eRENDERDOC_API_Version_1_0_2, (void**)&d3d->rdoc_api)) d3d->rdoc_api = nullptr;
		if (d3d->rdoc_api) d3d->rdoc_api->MaskOverlayBits(~RENDERDOC_OverlayBits::eRENDERDOC_Overlay_Enabled, 0);
	}
	// FreeLibrary(lib);
}

QueryHandle createQuery(QueryType type) {
	checkThread();
	switch(type) {
		case QueryType::STATS: {
			CHECK(d3d->stats_query_count < STATS_QUERY_COUNT);
			Query* q = LUMIX_NEW(d3d->allocator, Query);
			q->idx = d3d->stats_query_count;
			q->type = type;
			++d3d->stats_query_count;
			return q;
		}
		case QueryType::TIMESTAMP: {
			CHECK(d3d->timestamp_query_count < TIMESTAMP_QUERY_COUNT);
			Query* q = LUMIX_NEW(d3d->allocator, Query);
			q->type = type;
			q->idx = d3d->timestamp_query_count;
			++d3d->timestamp_query_count;
			return q;
		}
		default: ASSERT(false); return INVALID_QUERY;
	}
}

void checkThread() {
	ASSERT(d3d->thread == GetCurrentThreadId());
}

void destroy(ProgramHandle program) {
	checkThread();

	CHECK(program);
	// a new program can be allocated at the same address, it must not be mistaken for the bound one
	if (d3d->last_program == program) d3d->last_program = INVALID_PROGRAM;
	if (d3d->current_program == program) d3d->current_program = INVALID_PROGRAM;
	LUMIX_DELETE(d3d->allocator, program);
}

void destroy(TextureHandle texture) {
	checkThread();
	CHECK(texture);
	for (TextureHandle& attachment : d3d->current_framebuffer.attachments) {
		if (attachment == texture) attachment = INVALID_TEXTURE;
	}
	Texture& t = *texture;
	debug::unregisterAlloc(t.allocation_info);
	if (t.resource && !t.is_view) d3d->frame->to_release.push(t.resource);
	if (t.heap_id != INVALID_HEAP_ID) d3d->frame->to_heap_release.push(t.heap_id);
	LUMIX_DELETE(d3d->allocator, texture);
}

void destroy(QueryHandle query) {
	checkThread();
	LUMIX_DELETE(d3d->allocator, query);
}

void update(TextureHandle texture, u32 mip, u32 x, u32 y, u32 z, u32 w, u32 h, TextureFormat format, const void* buf, u32 buf_size) {
	PROFILE_FUNCTION();
	// the texture was never created (device removed), so there is nothing to upload to
	if (!texture->resource) return;
	const D3D12_RESOURCE_STATES prev_state = texture->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COPY_DEST);

	const FormatDesc& fd = FormatDesc::get(format);
	D3D12_RESOURCE_DESC desc = texture->resource->GetDesc();
	if (fd.compressed) {
		w = (w + 3) & ~3;
		h = (h + 3) & ~3;
	}
	desc.Width = w;
	desc.Height = h;
	desc.MipLevels = 1;

	u32 num_rows;
	u64 total_bytes;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout;
	d3d->device->GetCopyableFootprints(&desc, 0, 1, 0, &layout, &num_rows, NULL, &total_bytes);

	const u32 tmp_row_pitch = layout.Footprint.RowPitch;

	const u64 scratch_offset = (u64(d3d->frame->texture_scratch_buffer_ptr - d3d->frame->texture_scratch_buffer_begin) + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~u64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
	// small uploads use the per-frame texture scratch buffer (no allocation), big textures get their own
	// staging buffer so they don't eat the scratch buffer used by many small uploads
	constexpr u64 MAX_SCRATCH_TEXTURE_BYTES = TEXTURE_SCRATCH_BUFFER_SIZE / 8;
	const bool use_scratch = total_bytes <= MAX_SCRATCH_TEXTURE_BYTES && scratch_offset + total_bytes <= TEXTURE_SCRATCH_BUFFER_SIZE;
	ID3D12Resource* staging;
	u8* tmp;
	if (use_scratch) {
		staging = d3d->frame->texture_scratch_buffer;
		layout.Offset = scratch_offset;
		tmp = d3d->frame->texture_scratch_buffer_begin + scratch_offset;
		d3d->frame->texture_scratch_buffer_ptr = tmp + total_bytes;
	}
	else {
		staging = createBuffer(d3d->device, nullptr, total_bytes, D3D12_HEAP_TYPE_UPLOAD, "staging");
		if (!staging) {
			texture->setState(d3d->cmd_list, prev_state);
			return;
		}
		const HRESULT map_hr = staging->Map(0, nullptr, (void**)&tmp);
		if (FAILED(map_hr)) {
			logDeviceRemoved(d3d->device, map_hr, "staging Map");
			d3d->frame->to_release.push(staging);
			texture->setState(d3d->cmd_list, prev_state);
			return;
		}
	}

	const u32 src_pitch = fd.getRowPitch(w);
	for (u32 i = 0, height = num_rows; i < height; ++i) {
		memcpy(&tmp[i * tmp_row_pitch], &((u8*)buf)[i * src_pitch], src_pitch);
	}

	if (!use_scratch) staging->Unmap(0, nullptr);

	D3D12_BOX box;
	box.left = 0;
	box.top = 0;
	box.right = w;
	box.bottom = h;
	box.front = 0;
	box.back = 1;

	const bool no_mips = u32(texture->flags & TextureFlags::NO_MIPS);
	const u32 mip_count = no_mips ? 1 : 1 + log2(maximum(texture->w, texture->h));

	D3D12_TEXTURE_COPY_LOCATION dst = {texture->resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
	dst.SubresourceIndex = z * mip_count + mip;
	D3D12_TEXTURE_COPY_LOCATION src = {staging, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {layout}};
	d3d->cmd_list->CopyTextureRegion(&dst, x, y, 0, &src, &box);

	texture->setState(d3d->cmd_list, prev_state);

	if (!use_scratch) d3d->frame->to_release.push(staging);
}

void copy(BufferHandle dst_handle, TextureHandle src_handle) {
	D3D12_RESOURCE_DESC desc = src_handle->resource->GetDesc();

	D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout;
	u32 num_rows;
	u64 total;
	d3d->device->GetCopyableFootprints(&desc
		, calcSubresource(0, 0, desc.MipLevels)
		, 1
		, 0
		, &layout
		, &num_rows
		, NULL
		, &total
	);
	u32 src_pitch = layout.Footprint.RowPitch;

	D3D12_TEXTURE_COPY_LOCATION srcLocation = {};
	srcLocation.pResource = src_handle->resource;
	srcLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	bool is_cubemap = isFlagSet(src_handle->flags, gpu::TextureFlags::IS_CUBE);
	bool no_mips = isFlagSet(src_handle->flags, gpu::TextureFlags::NO_MIPS);

	D3D12_TEXTURE_COPY_LOCATION dstLocation = {};
	dstLocation.pResource = dst_handle->resource;
	dstLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;

	dstLocation.PlacedFootprint = layout;
	dstLocation.PlacedFootprint.Offset = 0;
	
	const u32 src_mip_count = no_mips ? 1 : 1 + log2(maximum(src_handle->w, src_handle->h));

	for (int i = 0; i < (is_cubemap ? 6 : 1); ++i) {
		srcLocation.SubresourceIndex = calcSubresource(0, i, src_mip_count);
		dstLocation.PlacedFootprint.Offset = i * src_pitch * src_handle->h;

		D3D12_BOX box;
		box.left = 0;
		box.top = 0;
		box.right = (u32)desc.Width;
		box.bottom = (u32)desc.Height;
		box.front = 0;
		box.back = 1;

		d3d->cmd_list->CopyTextureRegion(&dstLocation, 0, 0, 0, &srcLocation, &box);
	}
}

void copy(TextureHandle dst, TextureHandle src, u32 dst_x, u32 dst_y) {
	CHECK(dst);
	CHECK(src);

	const bool no_mips = u32(src->flags & TextureFlags::NO_MIPS);
	const u32 src_mip_count = no_mips ? 1 : 1 + log2(maximum(src->w, src->h));
	const u32 dst_mip_count = no_mips ? 1 : 1 + log2(maximum(dst->w, dst->h));

	const D3D12_RESOURCE_STATES src_prev_state = src->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COPY_SOURCE);
	const D3D12_RESOURCE_STATES dst_prev_state = dst->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COPY_DEST);

	u32 mip = 0;
	while ((src->w >> mip) != 0 || (src->h >> mip) != 0) {
		const u32 w = maximum(src->w >> mip, 1);
		const u32 h = maximum(src->h >> mip, 1);

		if (u32(src->flags & TextureFlags::IS_CUBE)) {
			ASSERT(false); // TODO
			for (u32 face = 0; face < 6; ++face) {
				const UINT src_subres = mip +  face * src_mip_count;
				const UINT dst_subres = mip +  face * dst_mip_count;
				D3D12_TEXTURE_COPY_LOCATION dst = {};
				D3D12_TEXTURE_COPY_LOCATION src = {};
				D3D12_BOX src_box;
				d3d->cmd_list->CopyTextureRegion(&dst, dst_x, dst_y, 0, &src, &src_box);
				//d3d->cmd_list->CopyTextureRegion(dst->texture2D, dst_subres, dst_x, dst_y, 0, src->texture2D, src_subres, nullptr);
			}
		}
		else {
			D3D12_TEXTURE_COPY_LOCATION dst_loc = {};
			D3D12_TEXTURE_COPY_LOCATION src_loc = {};
			src_loc.pResource = src->resource;
			src_loc.SubresourceIndex = mip;
			dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			dst_loc.pResource = dst->resource;
			dst_loc.SubresourceIndex = mip;
			dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			d3d->cmd_list->CopyTextureRegion(&dst_loc, dst_x, dst_y, 0, &src_loc, nullptr);
		}
		++mip;
		if (u32(src->flags & TextureFlags::NO_MIPS)) break;
		if (u32(dst->flags & TextureFlags::NO_MIPS)) break;
	}
	src->setState(d3d->cmd_list, src_prev_state);
	dst->setState(d3d->cmd_list, dst_prev_state);
}

void readTexture(TextureHandle texture, TextureReadCallback callback) {
	if (!texture || !texture->resource) {
		logError("Texture read requested on an invalid or destroyed texture");
		callback.invoke(Span<const u8>());	// empty span signals failure, callers must not wait forever
		return;
	}
	const D3D12_RESOURCE_DESC desc = texture->resource->GetDesc();
	if (getSize(desc.Format) == 0) {
		callback.invoke(Span<const u8>());	// the data would not match the texture size, report failure instead
		return;
	}
	// 3D textures have only mip subresources, depth slices are part of the footprint
	const u32 array_size = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;

	u64 total_bytes = 0;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[16 * 6];
	if (desc.MipLevels * array_size > (u32)lengthOf(layouts)) {
		logError("Texture read requested on a texture with too many subresources");
		callback.invoke(Span<const u8>());
		return;
	}
	d3d->device->GetCopyableFootprints(&desc
		, 0
		, desc.MipLevels * array_size
		, 0
		, layouts
		, nullptr
		, nullptr
		, &total_bytes
	);

	ID3D12Resource* staging = createBuffer(d3d->device, nullptr, total_bytes, D3D12_HEAP_TYPE_READBACK, "staging");
	if (!staging) {
		callback.invoke(Span<const u8>()); // device removed, report failure
		return;
	}
	const D3D12_RESOURCE_STATES prev_state = texture->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COPY_SOURCE);
	
	D3D12_TEXTURE_COPY_LOCATION src_location = {};
	src_location.pResource = texture->resource;
	src_location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

	D3D12_TEXTURE_COPY_LOCATION dst_location = {};
	dst_location.pResource = staging;
	dst_location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;

	for (u32 face = 0; face < array_size; ++face) {
		for (u32 mip = 0; mip < desc.MipLevels; ++mip) {
			src_location.SubresourceIndex = calcSubresource(mip, face, desc.MipLevels);
			const auto& layout = layouts[src_location.SubresourceIndex];
			dst_location.PlacedFootprint = layout;
			//dst_location.PlacedFootprint.Offset += face * face_bytes;

			D3D12_BOX box;
			box.left = 0;
			box.top = 0;
			box.right = layout.Footprint.Width;
			box.bottom = layout.Footprint.Height;
			box.front = 0;
			box.back = 1;

			d3d->cmd_list->CopyTextureRegion(&dst_location, 0, 0, 0, &src_location, nullptr);
		}
	}
	texture->setState(d3d->cmd_list, prev_state);

	Frame::TextureRead& wait = d3d->frame->texture_reads.emplace();
	wait.staging = staging;
	wait.callback = callback;
	wait.num_layouts = array_size * desc.MipLevels;
	wait.dst_total_bytes = 0;
	for (u32 mip = 0; mip < desc.MipLevels; ++mip) {
		const auto& footprint = layouts[mip].Footprint;
		wait.dst_total_bytes += u32(footprint.Width * footprint.Height * desc.DepthOrArraySize * getSize(desc.Format));
	}
	memcpy(wait.layouts, layouts, sizeof(layouts[0]) * wait.num_layouts);
}

void beginQuery(QueryHandle query) {
	checkThread();
	CHECK(query);
	query->ready = false;
	d3d->cmd_list->BeginQuery(d3d->stats_query_heap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, query->idx);
}

void endQuery(QueryHandle query) {
	checkThread();
	CHECK(query);
	d3d->frame->to_resolve_stats.push(query);
	d3d->cmd_list->EndQuery(d3d->stats_query_heap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, query->idx);
}

void queryTimestamp(QueryHandle query) {
	checkThread();
	CHECK(query);
	query->ready = false;
	d3d->frame->to_resolve.push(query);
	d3d->cmd_list->EndQuery(d3d->timestamp_query_heap, D3D12_QUERY_TYPE_TIMESTAMP, query->idx);
}

u64 getQueryFrequency() {
	return d3d->query_frequency;
}

u64 getQueryResult(QueryHandle query) {
	checkThread();
	CHECK(query);
	CHECK(query->ready);
	return query->result;
}

bool isQueryReady(QueryHandle query) {
	checkThread();
	CHECK(query);
	return query->ready;
}

void preinit(IAllocator& allocator, bool load_renderdoc) {
	d3d.create(allocator);
	d3d->srv_heap.preinit(MAX_SRV_DESCRIPTORS, 1024);
	if (load_renderdoc) tryLoadRenderDoc();

	for (u32 i = 0; i < NUM_FRAMES; ++i) {
		d3d->frames.push(allocator);
	}
	d3d->frame = d3d->frames.begin();

	d3d->nvml_lib = []() -> void* {
		void* lib = os::loadLibrary("nvml.dll");
		if (!lib) return nullptr;
		
		logInfo("NVML loaded");
		#define LOAD_FN(X) do { \
			X = (decltype(X))os::getLibrarySymbol(lib, #X); \
			if (!X) { \
				logWarning("Failed to get " #X " from nvml.dll"); \
				os::unloadLibrary(lib); \
				return nullptr; \
			} \
		} while(false)

		LOAD_FN(nvmlInit_v2);
		LOAD_FN(nvmlShutdown);
		LOAD_FN(nvmlDeviceGetHandleByIndex_v2);
		LOAD_FN(nvmlDeviceGetName);
		LOAD_FN(nvmlDeviceGetClockInfo);
		LOAD_FN(nvmlDeviceGetMemoryInfo);
		LOAD_FN(nvmlDeviceGetMaxClockInfo);

		#undef LOAD_FN
		
		nvmlReturn_t result = nvmlInit_v2();
		if (result != NVML_SUCCESS) {
			logWarning("Failed to init NVML");
			os::unloadLibrary(lib);
			return nullptr;
		}
		
		nvmlDevice_t nvml_device;
		result = nvmlDeviceGetHandleByIndex_v2(0, &nvml_device);
		if (result != NVML_SUCCESS) {
			logWarning("Failed to get NVML device");
			nvmlShutdown();
			os::unloadLibrary(lib);
			return nullptr;
		}
		
		char name[96];
		result = nvmlDeviceGetName(nvml_device, name, sizeof(name));
		if (result == NVML_SUCCESS) {
			logInfo("NVML device: ", name);
		}
		else {
			logWarning("Failed to get NVML device name");
		}

		u32 max_mem_clock;
		if (nvmlDeviceGetMaxClockInfo(nvml_device, NVML_CLOCK_MEM, &max_mem_clock) == NVML_SUCCESS) {
			logInfo("Max GPU memory clock: ", max_mem_clock, " MHz");
		}
		else {
			logWarning("Failed to get max GPU memory clock");
		}

		u32 max_graphics_clock;
		if (nvmlDeviceGetMaxClockInfo(nvml_device, NVML_CLOCK_GRAPHICS, &max_graphics_clock) == NVML_SUCCESS) {
			logInfo("Max GPU graphics clock: ", max_graphics_clock, " MHz");
		}
		else {
			logWarning("Failed to get max GPU graphics clock");
		}

		d3d->nvml_device = nvml_device;
		return lib;
	}();
}

void shutdown() {
	if (!d3d->shader_compiler.m_cache_path.isEmpty()) d3d->shader_compiler.saveCache(d3d->shader_compiler.m_cache_path.c_str());

	if (d3d->nvml_lib) {
		nvmlShutdown();
		os::unloadLibrary(d3d->nvml_lib);
		d3d->nvml_lib = nullptr;
	}

	for (Frame& frame : d3d->frames) {
		frame.clear();
	}
	d3d->frames.clear();

	for (D3D::Window& w : d3d->windows) {
		if (!w.handle) continue;
		if (w.latency_waitable) CloseHandle(w.latency_waitable);
		w.swapchain->Release();
	}
	
	d3d->root_signature->Release();
	d3d->timestamp_query_heap->Release();
	d3d->stats_query_heap->Release();
	d3d->cmd_queue->Release();
	d3d->cmd_list->Release();
	if (d3d->debug) d3d->debug->Release();
	if (d3d->adapter) d3d->adapter->Release();
	d3d->device->Release();

	#ifdef LUMIX_DEBUG
		auto api_DXGIGetDebugInterface1 = (decltype(DXGIGetDebugInterface1)*)GetProcAddress(d3d->dxgi_dll, "DXGIGetDebugInterface1");
		IDXGIDebug1* dxgi_debug;
		if (api_DXGIGetDebugInterface1 && api_DXGIGetDebugInterface1(0, IID_PPV_ARGS(&dxgi_debug)) == S_OK) {
			dxgi_debug->ReportLiveObjects(DXGI_DEBUG_ALL, DXGI_DEBUG_RLO_FLAGS(DXGI_DEBUG_RLO_DETAIL | DXGI_DEBUG_RLO_IGNORE_INTERNAL));
			dxgi_debug->Release();
		}
	#endif

	FreeLibrary(d3d->d3d_dll);
	FreeLibrary(d3d->dxgi_dll);
	d3d.destroy();
}

ID3D12RootSignature* createRootSignature() {
	PROFILE_FUNCTION();

	D3D12_DESCRIPTOR_RANGE bindless_srv_desc_ranges[] = {
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, (UINT)-1, 0, 1, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, (UINT)-1, 0, 2, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, (UINT)-1, 0, 3, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, (UINT)-1, 0, 4, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, (UINT)-1, 0, 5, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, (UINT)-1, 0, 0, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, (UINT)-1, 0, 1, 0},
	};

	D3D12_DESCRIPTOR_RANGE srv_desc_range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 16, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
	D3D12_DESCRIPTOR_RANGE sampler_desc_range = {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 2048, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};

	D3D12_ROOT_PARAMETER rootParameter[] = {
		{D3D12_ROOT_PARAMETER_TYPE_CBV, {{0, 0}}, D3D12_SHADER_VISIBILITY_ALL},
		{D3D12_ROOT_PARAMETER_TYPE_CBV, {{0, 0}}, D3D12_SHADER_VISIBILITY_ALL},
		{D3D12_ROOT_PARAMETER_TYPE_CBV, {{0, 0}}, D3D12_SHADER_VISIBILITY_ALL},
		{D3D12_ROOT_PARAMETER_TYPE_CBV, {{0, 0}}, D3D12_SHADER_VISIBILITY_ALL},
		{D3D12_ROOT_PARAMETER_TYPE_CBV, {{0, 0}}, D3D12_SHADER_VISIBILITY_ALL},
		{D3D12_ROOT_PARAMETER_TYPE_CBV, {{0, 0}}, D3D12_SHADER_VISIBILITY_ALL},
		{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, {{lengthOf(bindless_srv_desc_ranges), bindless_srv_desc_ranges}}, D3D12_SHADER_VISIBILITY_ALL},
		{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, {{1, &sampler_desc_range}}, D3D12_SHADER_VISIBILITY_ALL},
		{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, {{1, &srv_desc_range}}, D3D12_SHADER_VISIBILITY_ALL},
	};
	rootParameter[0].Descriptor.RegisterSpace = 0;
	rootParameter[0].Descriptor.ShaderRegister = 0;
	rootParameter[1].Descriptor.RegisterSpace = 0;
	rootParameter[1].Descriptor.ShaderRegister = 1;
	rootParameter[2].Descriptor.RegisterSpace = 0;
	rootParameter[2].Descriptor.ShaderRegister = 2;
	rootParameter[3].Descriptor.RegisterSpace = 0;
	rootParameter[3].Descriptor.ShaderRegister = 3;
	rootParameter[4].Descriptor.RegisterSpace = 0;
	rootParameter[4].Descriptor.ShaderRegister = 4;
	rootParameter[5].Descriptor.RegisterSpace = 0;
	rootParameter[5].Descriptor.ShaderRegister = 5;

	D3D12_ROOT_SIGNATURE_DESC desc;
	desc.NumParameters = lengthOf(rootParameter);
	desc.pParameters = rootParameter;
	desc.NumStaticSamplers = 0;
	desc.pStaticSamplers = nullptr; //&staticSampler;
	desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

#define DECL_D3D_API(f) auto api_##f = (decltype(f)*)GetProcAddress(d3d->d3d_dll, #f);

	DECL_D3D_API(D3D12SerializeRootSignature);

	ID3DBlob* blob = NULL;
	ID3DBlob* error = NULL;

	HRESULT hr = api_D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
	if (error) {
		const char* msg = (const char*)error->GetBufferPointer();
		ASSERT(false);
	}
	if (hr != S_OK) return nullptr;

	ID3D12RootSignature* res;
	if (d3d->device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&res)) != S_OK) {
		blob->Release();
		return nullptr;
	}
	blob->Release();
	return res;
}

[[nodiscard]] static bool createSwapchain(HWND hwnd, D3D::Window& window, bool is_primary) {
	PROFILE_FUNCTION();
	DXGI_SWAP_CHAIN_DESC1 sd = {};
	sd.BufferCount = NUM_BACKBUFFERS;
	sd.Width = window.size.x;
	sd.Height = window.size.y;
	sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	sd.Flags = (is_primary ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0) | (d3d->allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
	sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	sd.SampleDesc.Count = 1;
	sd.SampleDesc.Quality = 0;
	sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	sd.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
	sd.Scaling = DXGI_SCALING_STRETCH;
	sd.Stereo = FALSE;

	IDXGIFactory4* dxgi_factory = NULL;
	IDXGISwapChain1* swapChain1 = NULL;

	if (CreateDXGIFactory1(IID_PPV_ARGS(&dxgi_factory)) != S_OK) return false;
	if (dxgi_factory->CreateSwapChainForHwnd(d3d->cmd_queue, (HWND)hwnd, &sd, NULL, NULL, &swapChain1) != S_OK) {
		dxgi_factory->Release();
		return false;
	}
	if (swapChain1->QueryInterface(IID_PPV_ARGS(&window.swapchain)) != S_OK) {
		swapChain1->Release();
		dxgi_factory->Release();
		return false;
	}
	dxgi_factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);

	swapChain1->Release();
	dxgi_factory->Release();
	if (is_primary) {
		window.swapchain->SetMaximumFrameLatency(1);
		window.latency_waitable = window.swapchain->GetFrameLatencyWaitableObject();
		// Acquire the token for the first frame so queued_presents + semaphore_count + has_latency_token == NUM_FRAMES.
		window.has_latency_token = window.latency_waitable && WaitForSingleObjectEx(window.latency_waitable, 0, FALSE) == WAIT_OBJECT_0;
	}
	else {
		window.latency_waitable = nullptr;
		window.has_latency_token = false;
	}
	window.occluded = false;

	for (u32 i = 0; i < NUM_BACKBUFFERS; ++i) {
		ID3D12Resource* backbuffer;
		if (window.swapchain->GetBuffer(i, IID_PPV_ARGS(&backbuffer)) != S_OK) return false;
		backbuffer->SetName(L"window_rb");
		window.backbuffers[i] = backbuffer;
	}

	const UINT current_bb_idx = window.swapchain->GetCurrentBackBufferIndex();
	switchState(d3d->cmd_list, window.backbuffers[current_bb_idx], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
	return true;
}

bool init(void* hwnd, InitFlags flags) {
	PROFILE_FUNCTION();
	const bool gpu_validation = isFlagSet(flags, InitFlags::GPU_VALIDATION);
	bool debug = isFlagSet(flags, InitFlags::DEBUG) || gpu_validation;
	#ifdef LUMIX_DEBUG
		debug = true;
	#endif

	d3d->vsync = 1;
	d3d->thread = GetCurrentThreadId();

	RECT rect;
	GetClientRect((HWND)hwnd, &rect);
	d3d->windows[0].size = IVec2(rect.right - rect.left, rect.bottom - rect.top);
	d3d->windows[0].handle = hwnd;
	d3d->current_window = &d3d->windows[0];

	{
		PROFILE_BLOCK("load libs");
		d3d->d3d_dll = LoadLibrary("d3d12.dll");
		d3d->dxgi_dll = LoadLibrary("dxgi.dll");
	}
	if (!d3d->d3d_dll) {
		logError("Failed to load d3d11.dll");
		return false;
	}
	if (!d3d->dxgi_dll) {
		logError("Failed to load dxgi.dll");
		return false;
	}

	#define DECL_D3D_API(f) auto api_##f = (decltype(f)*)GetProcAddress(d3d->d3d_dll, #f);

	DECL_D3D_API(D3D12CreateDevice);
	DECL_D3D_API(D3D12GetDebugInterface);

	// Collect diagnostics on player PCs independently of the debug layer and GPU validation.
	d3d->dred_reported = 0;
	if (isFlagSet(flags, InitFlags::DRED)) {
		ID3D12DeviceRemovedExtendedDataSettings* dred_settings = nullptr;
		if (api_D3D12GetDebugInterface && SUCCEEDED(api_D3D12GetDebugInterface(IID_PPV_ARGS(&dred_settings)))) {
			dred_settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
			dred_settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
			dred_settings->Release();
			logInfo("DRED: auto-breadcrumbs and page fault reporting enabled");
		}
		else {
			logWarning("DRED: settings unavailable, continuing without forced GPU diagnostics");
		}
	}

	if (debug) {
		if (api_D3D12GetDebugInterface(IID_PPV_ARGS(&d3d->debug)) != S_OK) {
			logWarning("Failed to get D3D12 debug interface (D3D12 SDK Layers / Graphics Tools not installed), continuing without debug layer");
			d3d->debug = nullptr;
		}
		else {
			d3d->debug->EnableDebugLayer();

			if (gpu_validation) {
				ID3D12Debug1* debug1 = nullptr;
				if (SUCCEEDED(d3d->debug->QueryInterface(IID_PPV_ARGS(&debug1)))) {
					debug1->SetEnableGPUBasedValidation(true);
					debug1->Release();
					logInfo("GPU-based validation enabled");
				}
				else {
					logWarning("GPU-based validation interface unavailable, continuing without GPU-based validation");
				}
			}
		}
	}

	// Enumerate and select the best adapter
	IDXGIFactory4* dxgi_factory = nullptr;
	HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&dxgi_factory));
	if (FAILED(hr)) {
		logError("Failed to create DXGI factory");
		return false;
	}

	IDXGIAdapter1* selected_adapter = nullptr;
	SIZE_T max_dedicated_memory = 0;

	for (UINT i = 0; ; ++i) {
		IDXGIAdapter1* adapter = nullptr;
		hr = dxgi_factory->EnumAdapters1(i, &adapter);
		if (FAILED(hr)) break;

		DXGI_ADAPTER_DESC1 desc;
		adapter->GetDesc1(&desc);

		char tmp[256];
		fromWChar(Span(tmp, tmp + sizeof(tmp)), desc.Description);
		LARGE_INTEGER umd_version = {};
		const bool has_umd = SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd_version));
		u32 output_count = 0;
		for (UINT o = 0; ; ++o) {
			IDXGIOutput* output = nullptr;
			if (FAILED(adapter->EnumOutputs(o, &output))) break;
			DXGI_OUTPUT_DESC out_desc = {};
			if (SUCCEEDED(output->GetDesc(&out_desc))) {
				DEVMODEW dm = {};
				dm.dmSize = sizeof(dm);
				const u32 hz = EnumDisplaySettingsW(out_desc.DeviceName, ENUM_CURRENT_SETTINGS, &dm) ? (u32)dm.dmDisplayFrequency : 0;
				char out_name[64];
				fromWChar(Span(out_name), out_desc.DeviceName);
				const i32 w = out_desc.DesktopCoordinates.right - out_desc.DesktopCoordinates.left;
				const i32 h = out_desc.DesktopCoordinates.bottom - out_desc.DesktopCoordinates.top;
				logInfo("  Adapter ", i, " output ", o, ": ", out_name, " ", w, "x", h, " @ ", hz, "Hz, attached=", out_desc.AttachedToDesktop ? 1 : 0);
			}
			output->Release();
			++output_count;
		}
		if (has_umd) {
			logInfo("Adapter ", i, ": ", tmp, ", Dedicated Video Memory: ", desc.DedicatedVideoMemory / (1024 * 1024)
				, " MB, Vendor ID: ", desc.VendorId
				, ", Driver: ", (u32)HIWORD(umd_version.HighPart), ".", (u32)LOWORD(umd_version.HighPart), ".", (u32)HIWORD(umd_version.LowPart), ".", (u32)LOWORD(umd_version.LowPart)
				, ", Outputs: ", output_count);
		}
		else {
			logInfo("Adapter ", i, ": ", tmp, ", Dedicated Video Memory: ", desc.DedicatedVideoMemory / (1024 * 1024)
				, " MB, Vendor ID: ", desc.VendorId
				, ", Outputs: ", output_count);
		}

		// Choose the adapter with the most dedicated video memory (simple heuristic for "best")
		if (desc.DedicatedVideoMemory > max_dedicated_memory) {
			max_dedicated_memory = desc.DedicatedVideoMemory;
			if (selected_adapter) selected_adapter->Release();
			selected_adapter = adapter;
		} else {
			adapter->Release();
		}
	}

	if (!selected_adapter) {
		logError("No suitable adapter found");
		dxgi_factory->Release();
		return false;
	}

	DXGI_ADAPTER_DESC1 selected_desc;
	selected_adapter->GetDesc1(&selected_desc);
	char tmp[256];
	fromWChar(Span(tmp, tmp + sizeof(tmp)), selected_desc.Description);
	logInfo("Selected adapter: ", tmp);

	{
		BOOL allow_tearing = FALSE;
		IDXGIFactory5* factory5 = nullptr;
		if (SUCCEEDED(dxgi_factory->QueryInterface(IID_PPV_ARGS(&factory5)))) {
			if (FAILED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow_tearing, sizeof(allow_tearing)))) {
				allow_tearing = FALSE;
			}
			factory5->Release();
		}
		d3d->allow_tearing = allow_tearing != FALSE;
		DWM_TIMING_INFO dwm = {};
		dwm.cbSize = sizeof(dwm);
		const HRESULT dwm_hr = DwmGetCompositionTimingInfo(nullptr, &dwm);
		const float dwm_hz = (SUCCEEDED(dwm_hr) && dwm.rateRefresh.uiDenominator > 0)
			? float(dwm.rateRefresh.uiNumerator) / float(dwm.rateRefresh.uiDenominator)
			: 0.f;
		logInfo("DXGI allow_tearing=", allow_tearing ? 1 : 0, ", DWM refresh=", dwm_hz, "Hz (hr=", (u32)dwm_hr, ")");
	}

	// Now create the device with the selected adapter
	D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_12_0;
	hr = api_D3D12CreateDevice(selected_adapter, featureLevel, IID_PPV_ARGS(&d3d->device));
	if (SUCCEEDED(hr)) {
		if (FAILED(selected_adapter->QueryInterface(IID_PPV_ARGS(&d3d->adapter)))) {
			d3d->adapter = nullptr;
		}
	}

	selected_adapter->Release();
	dxgi_factory->Release();

	if (FAILED(hr)) {
		logError("DX12 CreateDevice failed with selected adapter.");
		return false;
	}

/*	HRESULT hr = api_D3D12CreateDevice(NULL, featureLevel, IID_PPV_ARGS(&d3d->device));
	if (!SUCCEEDED(hr)) {
		logError("DX12 CreateDevice failed.");
		return false;
	}*/

	if (debug) {
		ID3D12InfoQueue* info_queue;
		hr = d3d->device->QueryInterface(IID_PPV_ARGS(&info_queue));
		if (SUCCEEDED(hr)) {
			info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, true);
			info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, true);
			//info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, true);
			D3D12_INFO_QUEUE_FILTER filter = {};

			filter.DenyList.NumCategories = 0;
			filter.DenyList.pCategoryList = nullptr;

			D3D12_MESSAGE_ID idlist[] = {
				D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE, 
				D3D12_MESSAGE_ID_CREATEINPUTLAYOUT_EMPTY_LAYOUT,
				D3D12_MESSAGE_ID_MAP_INVALID_NULLRANGE
			};
			filter.DenyList.NumIDs = lengthOf(idlist);
			filter.DenyList.pIDList = idlist;
			filter.DenyList.NumSeverities = 1;
			D3D12_MESSAGE_SEVERITY info_severity = D3D12_MESSAGE_SEVERITY_INFO;
			filter.DenyList.pSeverityList = &info_severity;
			info_queue->PushStorageFilter(&filter);
		}
	}

	d3d->root_signature = createRootSignature();
	CHECK(d3d->root_signature);

	D3D12_COMMAND_QUEUE_DESC desc = {};
	desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
	desc.NodeMask = 1;

	if (d3d->device->CreateCommandQueue(&desc, IID_PPV_ARGS(&d3d->cmd_queue)) != S_OK) return false;

	if (!d3d->srv_heap.init(d3d->device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)) return false;
	if (!d3d->sampler_heap.init(d3d->device, 2048)) return false;
	if (!d3d->rtv_heap.init(d3d->device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1024)) return false;
	if (!d3d->ds_heap.init(d3d->device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 256)) return false;

	for (Frame& f : d3d->frames) {
		if (!f.init(d3d->device)) return false;
	}

	if (d3d->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, d3d->frames[0].cmd_allocator, NULL, IID_PPV_ARGS(&d3d->cmd_list)) != S_OK) return false;
	d3d->cmd_list->Close();

	d3d->frame->timestamp_query_buffer->Map(0, nullptr, (void**)&d3d->frame->timestamp_query_buffer_ptr);
	d3d->frame->stats_query_buffer->Map(0, nullptr, (void**)&d3d->frame->stats_query_buffer_ptr);
	d3d->frame->cmd_allocator->Reset();
	d3d->cmd_list->Reset(d3d->frame->cmd_allocator, nullptr);
	
	resetCommandList();

	if (!createSwapchain((HWND)hwnd, d3d->windows[0], true)) return false;

	for (TextureHandle& h : d3d->current_framebuffer.attachments) h = INVALID_TEXTURE;

	{
		// the cache maps shader source to binary, so it's project independent and lives next to the executable,
		// it can't go through FileSystem since the project is mounted after the renderer is initialized
		char exe_path[MAX_PATH];
		os::getExecutablePath(Span(exe_path));
		d3d->shader_compiler.m_cache_path = Path(Path::getDir(exe_path), "shader_cache_dx");
	}
	if (!d3d->shader_compiler.m_cache_path.isEmpty()) d3d->shader_compiler.loadCache(d3d->shader_compiler.m_cache_path.c_str());

	{
		D3D12_QUERY_HEAP_DESC queryHeapDesc = {};
		queryHeapDesc.Count = TIMESTAMP_QUERY_COUNT;
		queryHeapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		if (d3d->device->CreateQueryHeap(&queryHeapDesc, IID_PPV_ARGS(&d3d->timestamp_query_heap)) != S_OK) return false;
		HRESULT freq_hr = d3d->cmd_queue->GetTimestampFrequency(&d3d->query_frequency);
		if (FAILED(freq_hr)) {
			logError("failed to get timestamp frequency, GPU timing will most likely be wrong");
			d3d->query_frequency = 1'000'000'000;
		}
	}

	{
		D3D12_QUERY_HEAP_DESC queryHeapDesc = {};
		queryHeapDesc.Count = STATS_QUERY_COUNT;
		queryHeapDesc.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
		if (d3d->device->CreateQueryHeap(&queryHeapDesc, IID_PPV_ARGS(&d3d->stats_query_heap)) != S_OK) return false;
	}

	if (isFlagSet(flags, InitFlags::STABLE_POWER_STATE)) {
		logInfo("GPU: trying to enable stable power state");
		d3d->device->SetStablePowerState(TRUE);
		logInfo("GPU: stable power state is enabled");
	}

	return true;
}

void pushDebugGroup(const char* msg) {
	#ifdef USE_PIX
		if (d3d->debug_groups_depth < lengthOf(d3d->debug_groups_queue)) {
			d3d->debug_groups_queue[d3d->debug_groups_depth] = msg;
		}
		++d3d->debug_groups_depth;
		WCHAR tmp[128];
		toWChar(tmp, msg);
		PIXBeginEvent(d3d->cmd_list, PIX_COLOR(0x55, 0xff, 0x55), tmp);
	#endif
}

void popDebugGroup() {
	#ifdef USE_PIX
		--d3d->debug_groups_depth;
		PIXEndEvent(d3d->cmd_list);
	#endif
}

void setFramebufferCube(TextureHandle cube, u32 face, u32 mip) {
	d3d->last_program = INVALID_PROGRAM;
	for (TextureHandle& texture : d3d->current_framebuffer.attachments) {
		if (texture) texture->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_GENERIC_READ);
		texture = INVALID_TEXTURE;
	}
	d3d->current_framebuffer.attachments[0] = cube;
	D3D12_CPU_DESCRIPTOR_HANDLE rt;

	D3D12_RENDER_TARGET_VIEW_DESC desc = {};
	desc.Format = cube->dxgi_format;
	desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
	desc.Texture2DArray.MipSlice = mip;
	desc.Texture2DArray.ArraySize = 1;
	desc.Texture2DArray.FirstArraySlice = face;

	rt = d3d->rtv_heap.allocRTV(d3d->device, cube->resource, desc);
	d3d->current_framebuffer.count = 1;
	d3d->current_framebuffer.formats[0] = cube->dxgi_format;
	d3d->current_framebuffer.render_targets[0] = rt;
	d3d->current_framebuffer.depth_stencil = {};
	d3d->current_framebuffer.ds_format = DXGI_FORMAT_UNKNOWN;
	cube->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_RENDER_TARGET);
	d3d->cmd_list->OMSetRenderTargets(1, &rt, FALSE, nullptr);
}

void setFramebuffer(const TextureHandle* attachments, u32 num, TextureHandle depth_stencil, FramebufferFlags flags) {
	checkThread();
	d3d->last_program = INVALID_PROGRAM;

	for (TextureHandle& texture : d3d->current_framebuffer.attachments) {
		if (texture) texture->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_GENERIC_READ);
		texture = INVALID_TEXTURE;
	}

	const bool readonly_depth = u32(flags & FramebufferFlags::READONLY_DEPTH);
	if (num == 0 && !depth_stencil) {
		D3D12_RENDER_TARGET_VIEW_DESC rtv_desc = {};
		rtv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
		rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
		rtv_desc.Texture2D.MipSlice = 0;
		rtv_desc.Texture2D.PlaneSlice = 0;

		d3d->current_framebuffer.count = 1;
		d3d->current_framebuffer.formats[0] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
		d3d->current_framebuffer.render_targets[0] = d3d->rtv_heap.allocRTV(d3d->device, d3d->current_window->backbuffers[d3d->current_window->swapchain->GetCurrentBackBufferIndex()], rtv_desc);
		d3d->current_framebuffer.depth_stencil = {};
		d3d->current_framebuffer.ds_format = DXGI_FORMAT_UNKNOWN;
	} else {
		d3d->current_framebuffer.count = 0;
		for (u32 i = 0; i < num; ++i) {
			d3d->current_framebuffer.attachments[i] = attachments[i];
			CHECK(attachments[i]);
			Texture& t = *attachments[i];
			CHECK(d3d->current_framebuffer.count < (u32)lengthOf(d3d->current_framebuffer.render_targets));
			t.setState(d3d->cmd_list, D3D12_RESOURCE_STATE_RENDER_TARGET);
			d3d->current_framebuffer.formats[d3d->current_framebuffer.count] = t.dxgi_format;
			
			D3D12_RENDER_TARGET_VIEW_DESC rtv_desc = {};
			rtv_desc.Format = t.dxgi_format;
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
			rtv_desc.Texture2D.MipSlice = 0;
			rtv_desc.Texture2D.PlaneSlice = 0;

			d3d->current_framebuffer.render_targets[d3d->current_framebuffer.count] = d3d->rtv_heap.allocRTV(d3d->device, t.resource, rtv_desc);
			++d3d->current_framebuffer.count;
		}
		if (depth_stencil) {
			depth_stencil->setState(d3d->cmd_list, readonly_depth 
				? D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
				 : D3D12_RESOURCE_STATE_DEPTH_WRITE);
			d3d->current_framebuffer.depth_stencil = d3d->ds_heap.allocDSV(d3d->device, *depth_stencil, flags);
			d3d->current_framebuffer.ds_format = toDSViewFormat(depth_stencil->dxgi_format);
		}
		else {
			d3d->current_framebuffer.depth_stencil = {};
			d3d->current_framebuffer.ds_format = DXGI_FORMAT_UNKNOWN;
		}
	}
	D3D12_CPU_DESCRIPTOR_HANDLE* ds = d3d->current_framebuffer.depth_stencil.ptr ? &d3d->current_framebuffer.depth_stencil : nullptr;
	d3d->cmd_list->OMSetRenderTargets(d3d->current_framebuffer.count, d3d->current_framebuffer.render_targets, FALSE, ds);
}

void clear(ClearFlags flags, const float* color, float depth) {
	if (u32(flags & ClearFlags::COLOR)) {
		for (u32 i = 0; i < d3d->current_framebuffer.count; ++i) {
			d3d->cmd_list->ClearRenderTargetView(d3d->current_framebuffer.render_targets[i], color, 0, nullptr);
		}
	}

	D3D12_CLEAR_FLAGS dx_flags = {};
	if (u32(flags & ClearFlags::DEPTH)) {
		dx_flags |= D3D12_CLEAR_FLAG_DEPTH;
	}
	if (u32(flags & ClearFlags::STENCIL)) {
		dx_flags |= D3D12_CLEAR_FLAG_STENCIL;
	}
	if (dx_flags && d3d->current_framebuffer.depth_stencil.ptr) {
		d3d->cmd_list->ClearDepthStencilView(d3d->current_framebuffer.depth_stencil, dx_flags, depth, 0, 0, nullptr);
	}
}

void* map(BufferHandle buffer, size_t size) {
	CHECK(buffer);
	CHECK(!buffer->mapped_ptr);
	HRESULT hr = buffer->resource->Map(0, nullptr, (void**)&buffer->mapped_ptr);
	// if you get random device removal errors here, see: 
	// https://github.com/microsoft/D3D11On12/issues/25
	// it's a bug in debug layer, either disable debug layer or use new sdk version - agility SDK or Win 11
	CHECK(hr == S_OK);
	CHECK(buffer->mapped_ptr);
	return buffer->mapped_ptr;
}

void unmap(BufferHandle buffer) {
	CHECK(buffer);
	CHECK(buffer->mapped_ptr);
	D3D12_RANGE range = {};
	buffer->resource->Unmap(0, &range);
	buffer->mapped_ptr = nullptr;
}

bool getMemoryStats(MemoryStats& stats) {
	return false;
}

void setCurrentWindow(void* window_handle) {
	checkThread();

	if (!window_handle) {
		d3d->current_window = &d3d->windows[0];
		d3d->current_window->last_used_frame = d3d->frame_number;
		return;
	}

	for (auto& window : d3d->windows) {
		if (window.handle == window_handle) {
			d3d->current_window = &window;
			d3d->current_window->last_used_frame = d3d->frame_number;
			return;
		}
	}

	for (auto& window : d3d->windows) {
		if (window.handle) continue;

		window.handle = window_handle;
		d3d->current_window = &window;
		d3d->current_window->last_used_frame = d3d->frame_number;
		RECT rect;
		GetClientRect((HWND)window_handle, &rect);
		window.size = IVec2(rect.right - rect.left, rect.bottom - rect.top);
		
		// window can get bigger than what driver allows for swapchains
		window.size = minimum(window.size, IVec2(16384));

		if (!createSwapchain((HWND)window_handle, window, false)) {
			logError("Failed to create swapchain");
			// a window without a swapchain must not be used by present()
			window.handle = nullptr;
			window.swapchain = nullptr;
			d3d->current_window = &d3d->windows[0];
		}
		return;
	}

	logError("Too many windows created.");
	ASSERT(false);
}

bool frameFinished(u32 frame_idx) {
	Frame& f = d3d->frames.begin()[frame_idx];
	return f.isFinished();
}

void waitFrame(u32 frame_idx) {
	Frame& f = d3d->frames.begin()[frame_idx];
	f.wait();
}

bool isVSyncEnabled() {
	return d3d->vsync != 0;
}

void enableVSync(bool enable) {
	d3d->vsync = enable ? 1 : 0;
}

void pushGPUCounters() {
	if (!d3d->adapter && !d3d->nvml_lib) return;

	PROFILE_BLOCK("gpu counters");
	if (d3d->nvml_lib) {
		u32 clock;
		nvmlReturn_t result = nvmlDeviceGetClockInfo(d3d->nvml_device, NVML_CLOCK_GRAPHICS, &clock);
		if (result == NVML_SUCCESS) {
			static u32 counter = profiler::createCounter("GPU clock (MHz)", 0);
			profiler::pushCounter(counter, (float)clock);
		}
	}

	if (d3d->adapter) {
		DXGI_QUERY_VIDEO_MEMORY_INFO mem_info = {};
		if (SUCCEEDED(d3d->adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mem_info))) {
			static u32 used_counter = profiler::createCounter("GPU used memory (GB)", 0);
			static u32 free_counter = profiler::createCounter("GPU free memory (GB)", 0);
			const u64 free_bytes = mem_info.Budget > mem_info.CurrentUsage ? mem_info.Budget - mem_info.CurrentUsage : 0;
			profiler::pushCounter(used_counter, float(mem_info.CurrentUsage / (1024.0 * 1024.0 * 1024.0)));
			profiler::pushCounter(free_counter, float(free_bytes / (1024.0 * 1024.0 * 1024.0)));
		}
	}
	else if (d3d->nvml_lib) {
		nvmlMemory_t mem;
		nvmlReturn_t result = nvmlDeviceGetMemoryInfo(d3d->nvml_device, &mem);
		if (result == NVML_SUCCESS) {
			static u32 used_counter = profiler::createCounter("GPU used memory (GB)", 0);
			static u32 free_counter = profiler::createCounter("GPU free memory (GB)", 0);
			profiler::pushCounter(used_counter, (float)(mem.used / 1024.f / 1024 / 1024));
			profiler::pushCounter(free_counter, (float)(mem.free / 1024.f / 1024 / 1024));
		}
	}
}

// waits until everything submitted to the queue, including Present, has finished
static void waitQueueIdle() {
	ID3D12Fence* fence;
	if (d3d->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)) != S_OK) {
		for (Frame& f : d3d->frames) f.wait();
		return;
	}
	if (SUCCEEDED(d3d->cmd_queue->Signal(fence, 1))) fence->SetEventOnCompletion(1, nullptr);
	fence->Release();
}

static void logPresentStall(const D3D::Window& window, u32 frame_idx, DWORD wait_res, float present_ms, float wait_ms, bool vsync, HRESULT present_hr) {
	static u32 present_stall_log_count = 0;
	if (present_stall_log_count >= 10) return;
	++present_stall_log_count;

	const HWND hwnd = (HWND)window.handle;
	RECT rect = {};
	GetClientRect(hwnd, &rect);
	const IVec2 size(rect.right - rect.left, rect.bottom - rect.top);
	const HWND fg = GetForegroundWindow();
	DWORD fg_pid = 0;
	if (fg) GetWindowThreadProcessId(fg, &fg_pid);
	const u32 window_idx = u32(&window - d3d->windows);
	u32 active_windows = 0;
	for (const auto& w : d3d->windows) {
		if (w.handle) ++active_windows;
	}
	const Frame& submitted = d3d->frames.begin()[frame_idx];
	const u64 gpu_fence_completed = submitted.fence->GetCompletedValue();
	UINT last_present_count = 0;
	window.swapchain->GetLastPresentCount(&last_present_count);
	DXGI_FRAME_STATISTICS stats = {};
	const HRESULT stats_hr = window.swapchain->GetFrameStatistics(&stats);
	BOOL fullscreen = FALSE;
	window.swapchain->GetFullscreenState(&fullscreen, nullptr);
	DWM_TIMING_INFO dwm = {};
	dwm.cbSize = sizeof(dwm);
	const HRESULT dwm_hr = DwmGetCompositionTimingInfo(nullptr, &dwm);
	const HRESULT removed_reason = d3d->device->GetDeviceRemovedReason();
	logWarning("DX12 present/latency stall (log ", present_stall_log_count, "/10): wait_res=", (u32)wait_res
		, ", present_ms=", present_ms
		, ", wait_ms=", wait_ms
		, ", window=", window_idx, "/", active_windows
		, ", frame=", d3d->frame_number
		, ", last_used_frame=", window.last_used_frame
		, ", vsync=", vsync ? 1 : 0
		, ", present_hr=", (u32)present_hr
		, ", fullscreen=", fullscreen ? 1 : 0
		, ", backbuffer_idx=", (u32)window.swapchain->GetCurrentBackBufferIndex()
		, ", size=", size.x, "x", size.y
		, " (swapchain ", window.size.x, "x", window.size.y, ")"
		, ", visible=", IsWindowVisible(hwnd) ? 1 : 0
		, ", iconic=", IsIconic(hwnd) ? 1 : 0
		, ", foreground=", fg == hwnd ? 1 : 0
		, ", fg_same_proc=", fg_pid == GetCurrentProcessId() ? 1 : 0
		, ", fg_pid=", (u32)fg_pid
		, ", fence=", gpu_fence_completed, "/", submitted.fence_value
		, ", last_present=", (u32)last_present_count
		, ", stats_hr=", (u32)stats_hr
		, ", stats_present=", (u32)stats.PresentCount
		, ", stats_refresh=", (u32)stats.PresentRefreshCount
		, ", stats_sync=", (u32)stats.SyncRefreshCount
		, ", dwm_hr=", (u32)dwm_hr
		, ", dwm_refresh=", (u64)dwm.cRefresh
		, ", dwm_dropped=", (u64)dwm.cFramesDropped
		, ", dwm_missed=", (u64)dwm.cFramesMissed
		, ", device_removed=", (u32)removed_reason);
}

u32 present() {
	PROFILE_FUNCTION();
	const bool vsync = d3d->vsync != 0;

	for (auto& window : d3d->windows) {
		if (!window.handle) continue;

		if (window.last_used_frame == d3d->frame_number || &window == d3d->windows) {
			const UINT current_idx = window.swapchain->GetCurrentBackBufferIndex();
			switchState(d3d->cmd_list, window.backbuffers[current_idx], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
		}
	}

	d3d->frame->end(d3d->cmd_queue, d3d->cmd_list, d3d->timestamp_query_heap, d3d->stats_query_heap);
	const u32 frame_idx = u32(d3d->frame - d3d->frames.begin());

	bool any_presented = false;
	bool any_skipped_hidden = false;

	// Present immediately after ExecuteCommandLists + Signal, before Frame::begin() GPU fence wait,
	// resource destruction, and synchronous readback callbacks.
	for (auto& window : d3d->windows) {
		if (!window.handle) continue;

		const bool is_primary = (&window == d3d->windows);
		if (window.last_used_frame != d3d->frame_number && !is_primary) continue;

		const HWND hwnd = (HWND)window.handle;
		if (IsIconic(hwnd) || !IsWindowVisible(hwnd)) {
			any_skipped_hidden = true;
			continue;
		}

		if (window.occluded) {
			const HRESULT test_hr = window.swapchain->Present(0, DXGI_PRESENT_TEST);
			if (test_hr == DXGI_STATUS_OCCLUDED) {
				any_skipped_hidden = true;
				continue;
			}
			window.occluded = false;
		}

		// Primary window holds a latency waitable token acquired at the end of the previous present().
		// If that wait timed out, try a non-blocking acquire here; otherwise skip Present() so
		// queued_presents + semaphore_count + has_latency_token == NUM_FRAMES never drifts.
		if (window.latency_waitable && !window.has_latency_token) {
			if (WaitForSingleObjectEx(window.latency_waitable, 0, FALSE) != WAIT_OBJECT_0) {
				continue;
			}
			window.has_latency_token = true;
		}

		any_presented = true;
		UINT present_count_before = 0;
		const bool has_present_count_before = window.latency_waitable && SUCCEEDED(window.swapchain->GetLastPresentCount(&present_count_before));
		const u64 present_t0 = os::Timer::getRawTimestamp();
		HRESULT present_hr = S_OK;
		{
			PROFILE_BLOCK("IDXGISwapChain3::Present");
			// Only the primary window syncs to VBlank; secondary windows present immediately
			// so multi-viewport windows never serialize VBlank waits across monitors.
			if (is_primary && vsync) {
				present_hr = window.swapchain->Present(1, 0);
			}
			else {
				present_hr = window.swapchain->Present(0, (!vsync && d3d->allow_tearing) ? DXGI_PRESENT_ALLOW_TEARING : 0);
			}
		}
		const float present_ms = float(double(os::Timer::getRawTimestamp() - present_t0) * 1000.0 / double(os::Timer::getFrequency()));

		if (present_hr == DXGI_STATUS_OCCLUDED) {
			window.occluded = true;
		}
		else if (FAILED(present_hr)) {
			logDeviceRemoved(d3d->device, present_hr, "IDXGISwapChain3::Present");
		}

		// Consume the latency token only if DXGI actually queued a present so
		// queued_presents + semaphore_count + has_latency_token == NUM_FRAMES never drifts.
		UINT present_count_after = 0;
		if (has_present_count_before && SUCCEEDED(window.swapchain->GetLastPresentCount(&present_count_after))) {
			if (present_count_after != present_count_before) {
				window.has_latency_token = false;
			}
		}
		else if (SUCCEEDED(present_hr) && present_hr != DXGI_STATUS_OCCLUDED) {
			window.has_latency_token = false;
		}

		if (present_ms > 50.f) {
			logPresentStall(window, frame_idx, WAIT_OBJECT_0, present_ms, 0.f, vsync, present_hr);
		}
	}

	++d3d->frame;
	if (d3d->frame >= d3d->frames.end()) d3d->frame = d3d->frames.begin();

	d3d->srv_heap.nextFrame();
	d3d->rtv_heap.nextFrame();
	d3d->ds_heap.nextFrame();

	for (auto& window : d3d->windows) {
		if (!window.handle) continue;

		if (window.last_used_frame + 2 < d3d->frame_number && &window != d3d->windows) {
			// window's last Present was queued before the frame we just submitted, so that frame's
			// fence covers it; release backbuffers and swapchain once that frame is finished
			Frame& submitted = d3d->frames.begin()[frame_idx];
			window.handle = nullptr;
			for (ID3D12Resource*& res : window.backbuffers) {
				submitted.to_release.push(res);
				res = nullptr;
			}
			if (window.latency_waitable) CloseHandle(window.latency_waitable);
			window.latency_waitable = nullptr;
			window.has_latency_token = false;
			window.occluded = false;
			submitted.to_release.push(window.swapchain);
			window.swapchain = nullptr;
		}
	}
	++d3d->frame_number;

	for (TextureHandle& h : d3d->current_framebuffer.attachments) h = INVALID_TEXTURE;
	
	d3d->frame->begin();
	d3d->frame->scratch_buffer_ptr = d3d->frame->scratch_buffer_begin;
	d3d->frame->texture_scratch_buffer_ptr = d3d->frame->texture_scratch_buffer_begin;
	d3d->frame->cmd_allocator->Reset();
	d3d->cmd_list->Reset(d3d->frame->cmd_allocator, nullptr);
	// transient SRV table of the previous frame is not valid anymore
	d3d->bound_shader_buffers = {};
	resetCommandList();

	bool any_waited = false;
	for (auto& window : d3d->windows) {
		if (!window.handle) continue;
		const bool is_primary = (&window == d3d->windows);
		if (window.last_used_frame + 1 != d3d->frame_number && !is_primary) continue;

		const HWND hwnd = (HWND)window.handle;
		const bool hidden = IsIconic(hwnd) || !IsWindowVisible(hwnd);

		if (!hidden && !window.occluded) {
			RECT rect;
			GetClientRect(hwnd, &rect);

			IVec2 size(rect.right - rect.left, rect.bottom - rect.top);
			// window can get bigger than what driver allows for swapchains
			size = minimum(size, IVec2(16384));

			// resize only after the present, ResizeBuffers discards the content of the backbuffers
			if (size != window.size && size.x > 0 && size.y > 0) {
				window.size = size;

				waitQueueIdle();

				for (ID3D12Resource*& res : window.backbuffers) {
					res->Release();
					res = nullptr;
				}

				DXGI_SWAP_CHAIN_DESC1 desc = {};
				window.swapchain->GetDesc1(&desc);
				HRESULT hr = window.swapchain->ResizeBuffers(0, size.x, size.y, DXGI_FORMAT_UNKNOWN, desc.Flags);
				CHECK(hr == S_OK);

				for (u32 i = 0; i < NUM_BACKBUFFERS; ++i) {
					hr = window.swapchain->GetBuffer(i, IID_PPV_ARGS(&window.backbuffers[i]));
					CHECK(hr == S_OK);
					window.backbuffers[i]->SetName(L"window_rb");
				}
			}

			if (window.latency_waitable && !window.has_latency_token) {
				PROFILE_BLOCK("wait for frame latency");
				any_waited = true;
				const u64 wait_t0 = os::Timer::getRawTimestamp();
				const DWORD wait_res = WaitForSingleObjectEx(window.latency_waitable, 100, FALSE);
				const float wait_ms = float(double(os::Timer::getRawTimestamp() - wait_t0) * 1000.0 / double(os::Timer::getFrequency()));
				if (wait_res == WAIT_OBJECT_0) {
					window.has_latency_token = true;
				}
				else if (wait_res == WAIT_TIMEOUT) {
					logPresentStall(window, frame_idx, wait_res, 0.f, wait_ms, vsync, S_OK);
					if (SUCCEEDED(d3d->device->GetDeviceRemovedReason())) {
						if (window.swapchain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED) {
							window.occluded = true;
						}
					}
				}
			}
		}

		const UINT current_idx = window.swapchain->GetCurrentBackBufferIndex();
		switchState(d3d->cmd_list, window.backbuffers[current_idx], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
	}

	if (!any_presented && !any_waited && any_skipped_hidden) {
		Sleep(16);
	}

	return frame_idx;
}

void createBuffer(BufferHandle buffer, BufferFlags flags, size_t size, const void* data, const char* debug_name) {
	PROFILE_FUNCTION();
	CHECK(buffer);
	CHECK(!buffer->resource);
	CHECK(size < UINT_MAX);
	buffer->size = (u32)size;
	buffer->name = debug_name;
	const bool mappable = u32(flags & BufferFlags::MAPPABLE);
	const bool shader_buffer = isFlagSet(flags, BufferFlags::SHADER_BUFFER);
	if (shader_buffer) {
		size = ((size + 15) / 16) * 16;
	}	

	D3D12_HEAP_PROPERTIES props = {};
	props.Type = mappable ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT;
	props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
	props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = size;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_UNKNOWN;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Flags = shader_buffer ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;

	buffer->state = mappable ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON;
	HRESULT hr = d3d->device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, buffer->state, NULL, IID_PPV_ARGS(&buffer->resource));
	CHECK(hr == S_OK);

	D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
	srv_desc = {};
	srv_desc.Format = DXGI_FORMAT_R32_TYPELESS;
	srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv_desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv_desc.Buffer.FirstElement = 0;
	srv_desc.Buffer.NumElements = UINT(size / sizeof(u32));
	srv_desc.Buffer.StructureByteStride = 0;
	srv_desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

	if (shader_buffer) {
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
		uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uav_desc.Format = DXGI_FORMAT_R32_TYPELESS;
		uav_desc.Buffer.CounterOffsetInBytes = 0;
		uav_desc.Buffer.FirstElement = 0;
		uav_desc.Buffer.NumElements = srv_desc.Buffer.NumElements;
		uav_desc.Buffer.StructureByteStride = 0;
		uav_desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;

		d3d->srv_heap.alloc(d3d->device, buffer->heap_id, buffer->resource, srv_desc, &uav_desc);
	}
	else {
		d3d->srv_heap.alloc(d3d->device, buffer->heap_id, buffer->resource, srv_desc, nullptr);
	}

	if (data) {
		ID3D12Resource* upload_buffer = createBuffer(d3d->device, data, size, D3D12_HEAP_TYPE_UPLOAD, "upload");
		if (upload_buffer) {
			D3D12_RESOURCE_STATES old_state = buffer->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COPY_DEST);
			d3d->cmd_list->CopyResource(buffer->resource, upload_buffer);
			buffer->setState(d3d->cmd_list, old_state);
			d3d->frame->to_release.push(upload_buffer);
		}
	}

	buffer->gpu_address = buffer->resource->GetGPUVirtualAddress();

	buffer->allocation_info.align = 0;
	buffer->allocation_info.size = size;
	buffer->allocation_info.flags = debug::AllocationInfo::IS_VRAM;
	buffer->tag_allocator.create(d3d->buffer_tag_allocator, buffer->name);
	buffer->allocation_info.tag = buffer->tag_allocator.get();
	debug::registerAlloc(buffer->allocation_info);

	if (debug_name) {
		WCHAR tmp[MAX_PATH];
		toWChar(tmp, debug_name);
		buffer->resource->SetName(tmp);
	}
}

ProgramHandle allocProgramHandle() {
	Program* p = LUMIX_NEW(d3d->allocator, Program)(d3d->allocator);
	return p;
}

BufferHandle allocBufferHandle() {
	BufferHandle b = LUMIX_NEW(d3d->allocator, Buffer);
	b->heap_id = d3d->srv_heap.reserveID();
	return b;
}

TextureHandle allocTextureHandle() {
	TextureHandle t = LUMIX_NEW(d3d->allocator, Texture);
	t->heap_id = d3d->srv_heap.reserveID();
	return t;
}

void createTextureView(TextureHandle view_handle, TextureHandle texture_handle, u32 layer, u32 mip) {
	Texture& texture = *texture_handle;
	Texture& view = *view_handle;
	view.dxgi_format = texture.dxgi_format;
	view.w = texture.w;
	view.h = texture.h;
	view.flags = texture.flags;
	view.resource = texture.resource;
	view.state = texture.state;
	view.is_view = true;
	
	const bool no_mips = u32(texture.flags & TextureFlags::NO_MIPS);
	const bool is_3d = u32(texture.flags & TextureFlags::IS_3D);
	const bool is_cubemap = u32(texture.flags & TextureFlags::IS_CUBE);
	const bool compute_write = u32(texture.flags & TextureFlags::COMPUTE_WRITE);
	const u32 mip_count = no_mips ? 1 : 1 + log2(maximum(view.w, view.h)) - mip;
	if (no_mips) mip = 0;
	ASSERT(!is_3d);
	
	if (is_cubemap) {
		D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
		srv_desc.Format = texture.dxgi_format;
		srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		srv_desc.Texture2DArray.MipLevels = mip_count;
		srv_desc.Texture2DArray.MostDetailedMip = mip;
		srv_desc.Texture2DArray.ArraySize = 1;
		srv_desc.Texture2DArray.FirstArraySlice = layer;
		srv_desc.Texture2DArray.ResourceMinLODClamp = 0;
		srv_desc.Texture2DArray.PlaneSlice = 0;

		D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
		uav_desc.Format = srv_desc.Format;
		uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
		uav_desc.Texture2DArray.ArraySize = 1;
		uav_desc.Texture2DArray.MipSlice = mip;
		uav_desc.Texture2DArray.PlaneSlice = 0;
		uav_desc.Texture2DArray.FirstArraySlice = layer;

		d3d->srv_heap.alloc(d3d->device, view.heap_id, texture.resource, srv_desc, compute_write ? &uav_desc : nullptr);
		return;
	}

	if (layer > 0) {
		D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
		srv_desc.Format = texture.dxgi_format;
		srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		srv_desc.Texture2DArray.MipLevels = mip_count;
		srv_desc.Texture2DArray.MostDetailedMip = mip;
		srv_desc.Texture2DArray.ArraySize = 1;
		srv_desc.Texture2DArray.FirstArraySlice = layer;
		srv_desc.Texture2DArray.ResourceMinLODClamp = 0;
		srv_desc.Texture2DArray.PlaneSlice = 0;

		D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
		uav_desc.Format = srv_desc.Format;
		uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
		uav_desc.Texture2DArray.ArraySize = 1;
		uav_desc.Texture2DArray.MipSlice = mip;
		uav_desc.Texture2DArray.PlaneSlice = 0;
		uav_desc.Texture2DArray.FirstArraySlice = layer;

		d3d->srv_heap.alloc(d3d->device, view.heap_id, texture.resource, srv_desc, compute_write ? &uav_desc : nullptr);
		return;
	}
	
	D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
	srv_desc.Format = texture.dxgi_format;
	srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv_desc.Texture2D.MipLevels = mip_count;
	srv_desc.Texture2D.MostDetailedMip = mip;
	srv_desc.Texture2D.ResourceMinLODClamp = 0;
	srv_desc.Texture2D.PlaneSlice = 0;

	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
	uav_desc.Format = srv_desc.Format;
	uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	uav_desc.Texture2D.MipSlice = mip;
	uav_desc.Texture2D.PlaneSlice = 0;

	d3d->srv_heap.alloc(d3d->device, view.heap_id, texture.resource, srv_desc, compute_write ? &uav_desc : nullptr);
}

void createTexture(TextureHandle handle, u32 w, u32 h, u32 depth, TextureFormat format, TextureFlags flags, const char* debug_name) {
	CHECK(handle);

	const bool is_srgb = u32(flags & TextureFlags::SRGB);
	const bool no_mips = u32(flags & TextureFlags::NO_MIPS);
	const bool is_3d = u32(flags & TextureFlags::IS_3D);
	const bool is_cubemap = u32(flags & TextureFlags::IS_CUBE);
	const bool compute_write = u32(flags & TextureFlags::COMPUTE_WRITE);
	const bool render_target = u32(flags & TextureFlags::RENDER_TARGET);
	// R32F and D32 share the same backing format, so the depth-ness must come from the texture format
	const bool is_depth = format == TextureFormat::D32 || format == TextureFormat::D24S8;

	switch (format) {
		case TextureFormat::R8:
		case TextureFormat::BGRA8:
		case TextureFormat::RGBA8:
		case TextureFormat::RGBA32F:
		case TextureFormat::R32F:
		case TextureFormat::RG32F:
		case TextureFormat::RG16F:
		case TextureFormat::RGB32F:
		case TextureFormat::SRGB:
		case TextureFormat::SRGBA:
		case TextureFormat::BC1:
		case TextureFormat::BC2:
		case TextureFormat::BC3:
		case TextureFormat::BC4:
		case TextureFormat::BC5: break;

		case TextureFormat::RG8:
		case TextureFormat::R16:
		case TextureFormat::RG16:
		case TextureFormat::RGBA16:
		case TextureFormat::R16F:
		case TextureFormat::RGBA16F:
		case TextureFormat::R11G11B10F:
		case TextureFormat::D32:
		case TextureFormat::D24S8: ASSERT(no_mips); break;
		default: ASSERT(false); return;
	}

	const u32 mip_count = no_mips ? 1 : 1 + log2(maximum(w, h, depth));
	Texture& texture = *handle;

	D3D12_HEAP_PROPERTIES props = {};
	props.Type = D3D12_HEAP_TYPE_DEFAULT;
	props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
	props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = is_3d ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = w;
	desc.Height = h;
	desc.DepthOrArraySize = depth * (is_cubemap ? 6 : 1);
	desc.MipLevels = mip_count;
	desc.Format = FormatDesc::get(format).backing;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	desc.Flags = render_target ? (is_depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) : D3D12_RESOURCE_FLAG_NONE;
	if (compute_write) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

	texture.name = debug_name;
	texture.is_view = false;
	texture.flags = flags;
	texture.w = w;
	texture.h = h;
	texture.dxgi_format = getDXGIFormat(format, is_srgb);

	D3D12_CLEAR_VALUE clear_val = {};
	D3D12_CLEAR_VALUE* clear_val_ptr = nullptr;
	if (render_target) {
		clear_val_ptr = &clear_val;
		if (is_depth) {
			clear_val.Format = toDSViewFormat(texture.dxgi_format);
			clear_val.DepthStencil.Depth = 0.0f;
			clear_val.DepthStencil.Stencil = 0;
		} else {
			clear_val.Format = toSRVFormat(texture.dxgi_format);
			clear_val_ptr = &clear_val;
			clear_val.Color[0] = 0.0f;
			clear_val.Color[1] = 0.0f;
			clear_val.Color[2] = 0.0f;
			clear_val.Color[3] = 1.0f;
		}
	}

	texture.state = is_depth ? D3D12_RESOURCE_STATE_COMMON : (compute_write ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_GENERIC_READ);
	const HRESULT create_hr = d3d->device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, texture.state, clear_val_ptr, IID_PPV_ARGS(&texture.resource));
	if (FAILED(create_hr)) {
		// texture.resource stays null: the handle is valid but unusable, and update()/copies check for that
		logError("Failed to create texture '", debug_name, "': ", w, "x", h, "x", depth, ", mips ", mip_count, ", dxgi format ", (u32)desc.Format, ", flags ", (u32)desc.Flags, (is_3d ? ", 3d" : ""), (is_cubemap ? ", cubemap" : ""));
		logDeviceRemoved(d3d->device, create_hr, "CreateCommittedResource (texture)");
		return;
	}
	
	D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
	srv_desc.Format = toSRVFormat(texture.dxgi_format);
	uav_desc.Format = toUAVFormat(srv_desc.Format);
	srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	if (is_3d) {
		srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
		srv_desc.Texture3D.MipLevels = mip_count;
		srv_desc.Texture3D.MostDetailedMip = 0;
		srv_desc.Texture3D.ResourceMinLODClamp = 0;

		uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
		uav_desc.Texture3D.MipSlice = 0;
		uav_desc.Texture3D.FirstWSlice = 0;
		uav_desc.Texture3D.WSize = -1;
	} else if (is_cubemap && depth <= 1) {
		srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
		srv_desc.TextureCube.MipLevels = mip_count;
		srv_desc.TextureCube.MostDetailedMip = 0;
		srv_desc.TextureCube.ResourceMinLODClamp = 0;

		uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		uav_desc.Texture2D.MipSlice = 0;
		uav_desc.Texture2D.PlaneSlice = 0;
	} else if (is_cubemap && depth > 1) {
		srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
		srv_desc.TextureCubeArray.MipLevels = mip_count;
		srv_desc.TextureCubeArray.MostDetailedMip = 0;
		srv_desc.TextureCubeArray.ResourceMinLODClamp = 0;
		srv_desc.TextureCubeArray.First2DArrayFace = 0;
		srv_desc.TextureCubeArray.NumCubes = depth;

		uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		uav_desc.Texture2D.MipSlice = 0;
		uav_desc.Texture2D.PlaneSlice = 0;
	} else if (depth > 1) {
		srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		srv_desc.Texture2DArray.MipLevels = mip_count;
		srv_desc.Texture2DArray.MipLevels = mip_count;
		srv_desc.Texture2DArray.MostDetailedMip = 0;
		srv_desc.Texture2DArray.ResourceMinLODClamp = 0;
		srv_desc.Texture2DArray.PlaneSlice = 0;
		srv_desc.Texture2DArray.ArraySize = depth;

		uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
		uav_desc.Texture2DArray.MipSlice = 0;
		uav_desc.Texture2DArray.PlaneSlice = 0;
		uav_desc.Texture2DArray.ArraySize = depth;
	}
	else {
		srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv_desc.Texture2D.MipLevels = mip_count;
		srv_desc.Texture2D.MostDetailedMip = 0;
		srv_desc.Texture2D.ResourceMinLODClamp = 0;
		srv_desc.Texture2D.PlaneSlice = 0;

		uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		uav_desc.Texture2D.MipSlice = 0;
		uav_desc.Texture2D.PlaneSlice = 0;
	}

	d3d->srv_heap.alloc(d3d->device, texture.heap_id, texture.resource, srv_desc, compute_write ? &uav_desc : nullptr);

	if (debug_name) {
		WCHAR tmp[MAX_PATH];
		toWChar(tmp, debug_name);
		texture.resource->SetName(tmp);
	}

	D3D12_RESOURCE_DESC res_desc = {
		.Dimension = desc.Dimension,
		.Alignment = desc.Alignment,
		.Width = desc.Width,
		.Height = desc.Height,
		.DepthOrArraySize = desc.DepthOrArraySize,
		.MipLevels = desc.MipLevels,
		.Format = texture.dxgi_format,
		.SampleDesc = desc.SampleDesc,
		.Layout = desc.Layout,
		.Flags = desc.Flags
	};
	D3D12_RESOURCE_ALLOCATION_INFO info = d3d->device->GetResourceAllocationInfo(0, 1, &res_desc);

	texture.allocation_info.align = (u32)info.Alignment;
	texture.allocation_info.size = info.SizeInBytes;
	texture.allocation_info.flags = debug::AllocationInfo::IS_VRAM;
	if (render_target) {
		texture.tag_allocator.create(d3d->rendertarget_tag_allocator, texture.name);
	}
	else {
		texture.tag_allocator.create(d3d->texture_tag_allocator, texture.name);
	}
	texture.allocation_info.tag = texture.tag_allocator.get();
	debug::registerAlloc(texture.allocation_info);
}

void setDebugName(TextureHandle texture, const char* debug_name) {
	WCHAR tmp[MAX_PATH];
	toWChar(tmp, debug_name);
	texture->resource->SetName(tmp);
}

IAllocator& getAllocator() { return d3d->allocator; }

void viewport(u32 x, u32 y, u32 w, u32 h) {
	D3D12_VIEWPORT vp = {};
	vp.Width = (float)w;
	vp.Height = (float)h;
	vp.MinDepth = 0.0f;
	vp.MaxDepth = 1.0f;
	vp.TopLeftX = (float)x;
	vp.TopLeftY = (float)y;
	d3d->cmd_list->RSSetViewports(1, &vp);
	D3D12_RECT scissor;
	scissor.left = x;
	scissor.top = y;
	scissor.right = x + w;
	scissor.bottom = y + h;
	d3d->cmd_list->RSSetScissorRects(1, &scissor);
}

void requestDisassembly(ProgramHandle program) {
	if (program->cs) {
		IDxcBlobUtf8* cs_blob = d3d->shader_compiler.disassemble(program->cs);
		if (!cs_blob) return;
		MutexGuard guard(d3d->disassembly_mutex);
		program->disassembly = "";
		program->disassembly.append(StringView(cs_blob->GetStringPointer(), (u32)cs_blob->GetStringLength()));
		cs_blob->Release();
		return;
	}

	if (!program->vs || !program->ps) return;
	IDxcBlobUtf8* vs_blob = d3d->shader_compiler.disassemble(program->vs);
	if (!vs_blob) return;
	IDxcBlobUtf8* ps_blob = d3d->shader_compiler.disassemble(program->ps);
	if (!ps_blob) {
		vs_blob->Release();
		return;
	}
	MutexGuard guard(d3d->disassembly_mutex);
	program->disassembly = "";
	program->disassembly.append("====VS====\n", StringView(vs_blob->GetStringPointer(), (u32)vs_blob->GetStringLength()));
	program->disassembly.append("====PS====\n", StringView(ps_blob->GetStringPointer(), (u32)ps_blob->GetStringLength()));
	vs_blob->Release();
	ps_blob->Release();
}

bool getDisassembly(ProgramHandle program, String& output) {
	MutexGuard guard(d3d->disassembly_mutex);
	if (program->disassembly.length() == 0) return false;
	output = program->disassembly;
	return true;
}


void useProgram(ProgramHandle handle) {
	d3d->current_program = handle;
}

void scissor(u32 x, u32 y, u32 w, u32 h) {
	D3D12_RECT rect;
	rect.left = x;
	rect.top = y;
	rect.right = x + w;
	rect.bottom = y + h;
	d3d->cmd_list->RSSetScissorRects(1, &rect);
}

enum class PipelineType {
	NONE,
	COMPUTE,
	GRAPHICS
};

static void applyComputeUniformBlocks() {
	if (d3d->dirty_compute_uniform_blocks == 0) return;
	for (u32 i = 0; i < UNIFORM_BLOCK_COUNT; ++i) {
		if (d3d->dirty_compute_uniform_blocks & (1 << i)) {
			d3d->cmd_list->SetComputeRootConstantBufferView(i, d3d->uniform_blocks[i]);
		}
	}
	d3d->dirty_compute_uniform_blocks = 0;
}

[[nodiscard]] static bool setPipelineStateCompute() {
	if (d3d->last_program != d3d->current_program) {
		ID3D12PipelineState* pso = d3d->pso_cache.getPipelineStateCompute(d3d->device, d3d->root_signature, d3d->current_program);
		if (!pso) return false;
		d3d->last_program = d3d->current_program;
		d3d->cmd_list->SetPipelineState(pso);
		d3d->cmd_list->SetComputeRootDescriptorTable(BINDLESS_SRV_ROOT_PARAMETER_INDEX, d3d->srv_heap.gpu_begin);
		d3d->cmd_list->SetComputeRootDescriptorTable(BINDLESS_SAMPLERS_ROOT_PARAMETER_INDEX, d3d->sampler_heap.gpu_begin);
		if (d3d->bound_shader_buffers.ptr) d3d->cmd_list->SetComputeRootDescriptorTable(SRV_ROOT_PARAMETER_INDEX, d3d->bound_shader_buffers);
	}
	applyComputeUniformBlocks();
	return true;
}

[[nodiscard]] static bool setPipelineStateGraphics() {
	if (d3d->last_program != d3d->current_program) {
		const u8 stencil_ref = u8(u64(d3d->current_program->state) >> 35);
		d3d->cmd_list->OMSetStencilRef(stencil_ref);

		ID3D12PipelineState* pso = d3d->pso_cache.getPipelineState(d3d->device, d3d->current_program, d3d->current_framebuffer, d3d->root_signature);
		if (!pso) return false;
		d3d->cmd_list->SetPipelineState(pso);
		d3d->cmd_list->SetGraphicsRootDescriptorTable(BINDLESS_SRV_ROOT_PARAMETER_INDEX, d3d->srv_heap.gpu_begin);
		d3d->cmd_list->SetGraphicsRootDescriptorTable(BINDLESS_SAMPLERS_ROOT_PARAMETER_INDEX, d3d->sampler_heap.gpu_begin);
		if (d3d->bound_shader_buffers.ptr) d3d->cmd_list->SetGraphicsRootDescriptorTable(SRV_ROOT_PARAMETER_INDEX, d3d->bound_shader_buffers);
		d3d->last_program = d3d->current_program;
	}

	if (d3d->dirty_gfx_uniform_blocks == 0) return true;
	for (u32 i = 0; i < UNIFORM_BLOCK_COUNT; ++i) {
		if (d3d->dirty_gfx_uniform_blocks & (1 << i)) {
			d3d->cmd_list->SetGraphicsRootConstantBufferView(i, d3d->uniform_blocks[i]);
		}
	}
	d3d->dirty_gfx_uniform_blocks = 0;
	
	return true;
}

void drawArraysInstanced(u32 indices_count, u32 instances_count) {
	CHECK(d3d->current_program);
	if (setPipelineStateGraphics()) {
		d3d->cmd_list->IASetPrimitiveTopology(d3d->current_program->primitive_topology);
		d3d->cmd_list->DrawInstanced(indices_count, instances_count, 0, 0);
	}
}

void drawArrays(u32 offset, u32 count) {
	CHECK(d3d->current_program);
	if (setPipelineStateGraphics()) {
		d3d->cmd_list->IASetPrimitiveTopology(d3d->current_program->primitive_topology);
		d3d->cmd_list->DrawInstanced(count, 1, offset, 0);
	}
}

bool isOriginBottomLeft() {
	return false;
}

void destroy(BufferHandle buffer) {
	checkThread();
	CHECK(buffer);
	Buffer& t = *buffer;
	if (t.resource) d3d->frame->to_release.push(t.resource);
	if (t.heap_id != INVALID_HEAP_ID) d3d->frame->to_heap_release.push(t.heap_id);

	debug::unregisterAlloc(buffer->allocation_info);

	LUMIX_DELETE(d3d->allocator, buffer);
}


void bindShaderBuffers(Span<BufferHandle> buffers, Span<const u32> strides) {
	ID3D12Resource* resources[16];
	D3D12_SHADER_RESOURCE_VIEW_DESC descs[16] = {};

	CHECK(buffers.length() <= lengthOf(resources));
	CHECK(strides.length() == buffers.length());
	for(u32 i = 0; i < buffers.length(); ++i) {
		resources[i] = buffers[i] ? buffers[i]->resource : nullptr;
		if (buffers[i]) {
			descs[i].ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			// a StructuredBuffer<T> in the shader needs a structured view with the size of T, validation checks it
			const u32 stride = strides[i];
			descs[i].Format = stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
			descs[i].Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			descs[i].Buffer.FirstElement = 0;
			descs[i].Buffer.NumElements = UINT(buffers[i]->size / (stride ? stride : sizeof(u32)));
			descs[i].Buffer.StructureByteStride = stride;
			descs[i].Buffer.Flags = stride ? D3D12_BUFFER_SRV_FLAG_NONE : D3D12_BUFFER_SRV_FLAG_RAW;
			buffers[i]->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_GENERIC_READ);
		}
	}
	d3d->bound_shader_buffers = d3d->srv_heap.allocTransient(d3d->device, Span(resources, buffers.length()), Span(descs, buffers.length()));
	d3d->last_program = INVALID_PROGRAM;
}

void bindUniformBuffer(u32 index, BufferHandle buffer, size_t offset, size_t size) {
	CHECK(index < lengthOf(d3d->uniform_blocks));
	if (buffer) {
		d3d->uniform_blocks[index] = buffer->gpu_address + offset;
	} else {
		D3D12_GPU_VIRTUAL_ADDRESS dummy = {};
		d3d->uniform_blocks[index] = dummy;
	}
	d3d->dirty_compute_uniform_blocks |= 1 << index;
	d3d->dirty_gfx_uniform_blocks |= 1 << index;
}


void bindIndirectBuffer(BufferHandle handle) {
	d3d->current_indirect_buffer = handle;
	if (handle) handle->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
}

void bindIndexBuffer(BufferHandle handle) {
	d3d->current_index_buffer = handle;
}

void dispatch(u32 num_groups_x, u32 num_groups_y, u32 num_groups_z) {
	CHECK(d3d->current_program);
	if (setPipelineStateCompute()) {
		d3d->cmd_list->Dispatch(num_groups_x, num_groups_y, num_groups_z);
	}
}

void bindVertexBuffer(u32 binding_idx, BufferHandle buffer, u32 buffer_offset, u32 stride_in_bytes) {
	if (buffer) {
		D3D12_VERTEX_BUFFER_VIEW vbv;
		vbv.BufferLocation = buffer->gpu_address + buffer_offset;
		vbv.StrideInBytes = stride_in_bytes;
		vbv.SizeInBytes = UINT(buffer->size - buffer_offset);
		d3d->cmd_list->IASetVertexBuffers(binding_idx, 1, &vbv);
	} else {
		D3D12_VERTEX_BUFFER_VIEW vbv = {};
		vbv.BufferLocation = 0;
		vbv.StrideInBytes = stride_in_bytes;
		vbv.SizeInBytes = 0;
		d3d->cmd_list->IASetVertexBuffers(binding_idx, 1, &vbv);
	}
}

BindlessHandle getBindlessHandle(TextureHandle texture) {
	return BindlessHandle(texture->heap_id);
}

BindlessHandle getBindlessHandle(BufferHandle buffer) {
	return BindlessHandle(buffer->heap_id);
}

RWBindlessHandle getRWBindlessHandle(TextureHandle texture) {
	return RWBindlessHandle(texture->heap_id + 1);
}

RWBindlessHandle getRWBindlessHandle(BufferHandle buffer) {
	return RWBindlessHandle(buffer->heap_id + 1);
}

void drawIndirect(DataType index_type, u32 indirect_buffer_offset) {
	CHECK(d3d->current_program);
	if (!setPipelineStateGraphics()) return;

	DXGI_FORMAT dxgi_index_type;
	switch (index_type) {
		case DataType::U32:
			dxgi_index_type = DXGI_FORMAT_R32_UINT;
			break;
		case DataType::U16:
			dxgi_index_type = DXGI_FORMAT_R16_UINT;
			break;
	}

	CHECK(d3d->current_index_buffer);
	D3D12_INDEX_BUFFER_VIEW ibv = {};
	ibv.BufferLocation = d3d->current_index_buffer->gpu_address;
	ibv.Format = dxgi_index_type;
	ibv.SizeInBytes = d3d->current_index_buffer->size;
	d3d->cmd_list->IASetIndexBuffer(&ibv);
	d3d->cmd_list->IASetPrimitiveTopology(d3d->current_program->primitive_topology);

	static ID3D12CommandSignature* signature = [&]() {
		D3D12_INDIRECT_ARGUMENT_DESC arg_desc = {};
		arg_desc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;

		D3D12_COMMAND_SIGNATURE_DESC desc = {};
		desc.NodeMask = 1;
		desc.ByteStride = sizeof(u32) * 5;
		desc.NumArgumentDescs = 1;
		desc.pArgumentDescs = &arg_desc;
		ID3D12CommandSignature* result;
		d3d->device->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&result));
		return result;
	}();

	d3d->cmd_list->ExecuteIndirect(signature, 1, d3d->current_indirect_buffer->resource, indirect_buffer_offset, nullptr, 0);
}

void draw(const Drawcall& draw) {
	D3D* d = d3d.get();
	d->current_program = draw.program;

	if (!setPipelineStateGraphics()) return;
	
	gpu::BufferHandle vb0 = draw.vertex_buffers[0];
	const u32 vb0_offset = draw.vertex_buffer_offsets[0];
	gpu::BufferHandle vb1 = draw.vertex_buffers[1];
	const u32 vb1_offset = draw.vertex_buffer_offsets[1];

	D3D12_VERTEX_BUFFER_VIEW vbv[] = {
		{
			.BufferLocation = vb0->gpu_address + vb0_offset,
			.SizeInBytes = UINT(vb0->size - vb0_offset),
			.StrideInBytes = draw.vertex_buffer_sizes[0],
		},
		{
			.BufferLocation = vb1->gpu_address + vb1_offset,
			.SizeInBytes = UINT(vb1->size - vb1_offset),
			.StrideInBytes = draw.vertex_buffer_sizes[1],
		}
	};

	d->cmd_list->IASetVertexBuffers(0, 2, vbv);

	DXGI_FORMAT dxgi_index_type;
	u32 offset_shift = 0;
	switch (draw.index_type) {
		case DataType::U32:
			dxgi_index_type = DXGI_FORMAT_R32_UINT;
			offset_shift = 2;
			break;
		case DataType::U16:
			dxgi_index_type = DXGI_FORMAT_R16_UINT;
			offset_shift = 1;
			break;
	}

	D3D12_INDEX_BUFFER_VIEW ibv = {
		.BufferLocation = draw.index_buffer->gpu_address,
		.SizeInBytes = draw.indices_count * (1 << offset_shift),
		.Format = dxgi_index_type,
	};
	d->cmd_list->IASetIndexBuffer(&ibv);
	d->cmd_list->IASetPrimitiveTopology(draw.program->primitive_topology);
	d->cmd_list->DrawIndexedInstanced(draw.indices_count, draw.instances_count, 0, 0, 0);
}

void drawIndexedInstanced(u32 indices_count, u32 instances_count, DataType index_type) {
	CHECK(d3d->current_program);
	if (!setPipelineStateGraphics()) return;

	DXGI_FORMAT dxgi_index_type;
	u32 offset_shift = 0;
	switch (index_type) {
		case DataType::U32:
			dxgi_index_type = DXGI_FORMAT_R32_UINT;
			offset_shift = 2;
			break;
		case DataType::U16:
			dxgi_index_type = DXGI_FORMAT_R16_UINT;
			offset_shift = 1;
			break;
	}

	CHECK(d3d->current_index_buffer);
	D3D12_INDEX_BUFFER_VIEW ibv = {};
	ibv.BufferLocation = d3d->current_index_buffer->gpu_address;
	ibv.Format = dxgi_index_type;
	ibv.SizeInBytes = indices_count * (1 << offset_shift);
	d3d->cmd_list->IASetIndexBuffer(&ibv);
	d3d->cmd_list->IASetPrimitiveTopology(d3d->current_program->primitive_topology);
	d3d->cmd_list->DrawIndexedInstanced(indices_count, instances_count, 0, 0, 0);
}

void drawIndexed(u32 offset_bytes, u32 count, DataType index_type) {
	if (!setPipelineStateGraphics()) return;

	DXGI_FORMAT dxgi_index_type;
	u32 offset_shift = 0;
	switch (index_type) {
		case DataType::U32:
			dxgi_index_type = DXGI_FORMAT_R32_UINT;
			offset_shift = 2;
			break;
		case DataType::U16:
			dxgi_index_type = DXGI_FORMAT_R16_UINT;
			offset_shift = 1;
			break;
	}

	CHECK((offset_bytes & ((1 << offset_shift) - 1)) == 0);
	CHECK(d3d->current_index_buffer);
	D3D12_INDEX_BUFFER_VIEW ibv = {};
	ibv.BufferLocation = d3d->current_index_buffer->gpu_address + offset_bytes;
	ibv.Format = dxgi_index_type;
	ibv.SizeInBytes = count * (1 << offset_shift);
	d3d->cmd_list->IASetIndexBuffer(&ibv);
	d3d->cmd_list->IASetPrimitiveTopology(d3d->current_program->primitive_topology);
	d3d->cmd_list->DrawIndexedInstanced(count, 1, 0, 0, 0);
}

void copy(BufferHandle dst, BufferHandle src, u32 dst_offset, u32 src_offset, u32 size) {
	CHECK(src);
	CHECK(dst);
	D3D12_RESOURCE_STATES prev_dst = dst->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COPY_DEST);
	D3D12_RESOURCE_STATES prev_src = src->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_GENERIC_READ);
	d3d->cmd_list->CopyBufferRegion(dst->resource, dst_offset, src->resource, src_offset, size);
	dst->setState(d3d->cmd_list, prev_dst);
	src->setState(d3d->cmd_list, prev_src);
}

void update(BufferHandle buffer, const void* data, size_t size) {
	PROFILE_FUNCTION();
	checkThread();
	CHECK(buffer);

	u8* dst = d3d->frame->scratch_buffer_ptr;
	CHECK(size + dst <= d3d->frame->scratch_buffer_begin + BUFFER_SCRATCH_BUFFER_SIZE);
	memcpy(dst, data, size);
	UINT64 src_offset = dst - d3d->frame->scratch_buffer_begin;
	D3D12_RESOURCE_STATES prev_state = buffer->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COPY_DEST);
	d3d->cmd_list->CopyBufferRegion(buffer->resource, 0, d3d->frame->scratch_buffer, src_offset, size);
	buffer->setState(d3d->cmd_list, prev_state);

	d3d->frame->scratch_buffer_ptr += size;
}

void createProgram(ProgramHandle program
	, StateFlags state
	, const VertexDecl& decl
	, const char* src
	, ShaderType type
	, const char* name)
{
	CHECK(program);
	program->name = name;
	program->state = state;
	
	switch (decl.primitive_type) {
		case PrimitiveType::NONE:
		case PrimitiveType::TRIANGLES:
			program->primitive_topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
			program->primitive_topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
			break;
		case PrimitiveType::TRIANGLE_STRIP:
			program->primitive_topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
			program->primitive_topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
			break;
		case PrimitiveType::LINES:
			program->primitive_topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST;
			program->primitive_topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
			break;
		case PrimitiveType::POINTS:
			program->primitive_topology = D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
			program->primitive_topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
			break;
		default: ASSERT(0); break;
	}

	d3d->shader_compiler.compile(decl, src, type, name, *program);
}

} // namespace

#include "renderer/dlss.inl"
#include "renderer/fsr3.inl"
