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
#include "renderer/gpu/command_stream.h"
#include "renderer/gpu/gpu_nvperf.h"

#define WIN32_LEAN_AND_MEAN
#define NOCRYPT
#include <d3d12.h>
#include <d3dx12.h>
#include "dxc/include/dxcapi.h"
#ifdef LUMIX_DEBUG
	#include <dxgidebug.h>
#endif
#include <dxgi1_6.h>
#include <malloc.h>
#undef TRANSPARENT // thank you MS

#include "renderer/gpu/renderdoc_app.h"
#pragma comment(lib, "dxgi.lib")

#if defined LUMIX_DEBUG && !defined __clang__
	#define USE_PIX
	#pragma comment(lib, "WinPixEventRuntime.lib")
	#include "pix3.h"
#endif


namespace Lumix::gpu {

static constexpr u32 NUM_BACKBUFFERS = 2;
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

struct FormatDesc {
	bool compressed;
	u32 block_bytes;
	DXGI_FORMAT backing;
	DXGI_FORMAT internal;
	DXGI_FORMAT internal_srgb;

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

static DXGI_FORMAT toSRVFormat(DXGI_FORMAT format) {
	switch (format) {
		case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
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

static void flushBarriers(ID3D12GraphicsCommandList* cmd_list);
static void pushBarrier(ID3D12GraphicsCommandList* cmd_list, const D3D12_RESOURCE_BARRIER& barrier);

static void switchState(ID3D12GraphicsCommandList* cmd_list, ID3D12Resource* resource, D3D12_RESOURCE_STATES old_state, D3D12_RESOURCE_STATES new_state) {
	D3D12_RESOURCE_BARRIER barrier;
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
	barrier.Transition.pResource = resource;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = old_state;
	barrier.Transition.StateAfter = new_state;
	pushBarrier(cmd_list, barrier);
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
	StateFlags state;
	D3D12_PRIMITIVE_TOPOLOGY primitive_topology;
	D3D12_PRIMITIVE_TOPOLOGY_TYPE primitive_topology_type;
	// `pso_hash` is source hash, it is not used as a key of the shader bytecode cache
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

	bool compile(const char* src
		, ShaderType type
		, const char* name
		, Program& program)
	{
		PROFILE_FUNCTION();
		profiler::pushString(name);

		RollingStableHasher hasher;
		hasher.begin();
		hasher.update(src, stringLength(src));
		if (type == ShaderType::SURFACE) {
			hasher.update(&program.primitive_topology, sizeof(program.primitive_topology));
			hasher.update(&program.state, sizeof(program.state));
		}

		const StableHash hash = hasher.end64();
		program.pso_hash = hash;

		if (type == ShaderType::SURFACE) {
			auto iter = m_cache.find(hash);
			if (iter.isValid()) {
				program.vs = iter.value();
			}
			else {
				program.vs = compileStage(hash, src, L"vs_6_2", name, L"mainVS");
				if (!program.vs) return false;
			}

			const StableHash ps_hash = StableHash::fromU64(hash.getHashValue() + 1);

			iter = m_cache.find(ps_hash);
			if (iter.isValid()) {
				program.ps = iter.value();
			}
			else {
				program.ps = compileStage(ps_hash, src, L"ps_6_2", name, L"mainPS");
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

		program.cs = compileStage(hash, src, L"cs_6_2", name, L"main");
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
			L"-HV", L"2021",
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

	bool init(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type) {
		D3D12_DESCRIPTOR_HEAP_DESC desc;
		desc.NumDescriptors = max_resource_count * 2 + max_transient_count * NUM_BACKBUFFERS;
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
		frame = (frame + 1) % NUM_BACKBUFFERS;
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
	void nextFrame() {
		num_resources = 0;
		frame = (frame + 1) % NUM_BACKBUFFERS;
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
		desc.NumDescriptors = num_resources * NUM_BACKBUFFERS;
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

	struct BufferRead {
		ID3D12Resource* staging;	// own buffer of the read, nullptr if the read is in readback_buffer of the frame (at `offset`)
		u64 offset;
		BufferReadCallback callback;
		u32 size;
	};

	Frame(IAllocator& allocator)
		: to_release(allocator)
		, to_heap_release(allocator)
		, to_resolve(allocator)
		, to_resolve_stats(allocator)
		, texture_reads(allocator)
		, buffer_reads(allocator)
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

	void wait() {
		if (fence_value != 0) {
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
	Array<BufferRead> buffer_reads;
	// Linear allocator of buffer reads (like scratch_buffer for uploads): a read takes the next range, all of them are
	// done when the frame is begun again (the GPU has finished, the callbacks are called) and the allocator starts over.
	// A read that does not fit gets its own buffer, and the buffer is recreated big enough for all the reads of the frame when it begins.
	ID3D12Resource* readback_buffer = nullptr;
	u64 readback_capacity = 0;
	u64 readback_used = 0;
	u64 readback_requested = 0;	// everything the reads of the frame wanted, fitting or not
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
	D3D12_RESOURCE_BARRIER pending_barriers[32];
	u32 pending_barriers_count = 0;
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

	bool vsync = true;
	bool vsync_dirty = false;
	Mutex vsync_mutex;
	Mutex disassembly_mutex;
};

static Local<D3D> d3d;

void resetCommandList() {
	d3d->cmd_list->SetGraphicsRootSignature(d3d->root_signature);
	d3d->cmd_list->SetComputeRootSignature(d3d->root_signature);
	ID3D12DescriptorHeap* heaps[] = {d3d->srv_heap.heap, d3d->sampler_heap.heap};
	d3d->cmd_list->SetDescriptorHeaps(lengthOf(heaps), heaps);
	// root arguments (CBVs, descriptor tables) and PSO are lost whenever the command list is reset
	// or used by external code, so everything cached in d3d must be applied again
	d3d->last_program = INVALID_PROGRAM;
	d3d->dirty_compute_uniform_blocks = ALL_UNIFORM_BLOCKS_DIRTY;
	d3d->dirty_gfx_uniform_blocks = ALL_UNIFORM_BLOCKS_DIRTY;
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
			if ((texture->dxgi_format == DXGI_FORMAT_R24G8_TYPELESS || texture->dxgi_format == DXGI_FORMAT_R32_TYPELESS) && isFlagSet(texture->flags, TextureFlags::RENDER_TARGET)) {
				texture->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_DEPTH_READ |  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}
			else {
				texture->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_GENERIC_READ);
			}
			break;
		case BarrierType::COMMON: texture->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COMMON); break;
	}
}

static void flushBarriers(ID3D12GraphicsCommandList* cmd_list) {
	if (d3d->pending_barriers_count == 0) return;
	cmd_list->ResourceBarrier(d3d->pending_barriers_count, d3d->pending_barriers);
	d3d->pending_barriers_count = 0;
}

static void pushBarrier(ID3D12GraphicsCommandList* cmd_list, const D3D12_RESOURCE_BARRIER& barrier) {
	if (d3d->pending_barriers_count == lengthOf(d3d->pending_barriers)) {
		flushBarriers(cmd_list);
	}
	if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
		for (u32 i = 0; i < d3d->pending_barriers_count; ++i) {
			const D3D12_RESOURCE_BARRIER& prev = d3d->pending_barriers[i];
			if (prev.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && prev.Transition.pResource == barrier.Transition.pResource) {
				flushBarriers(cmd_list);
				break;
			}
		}
	}
	else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
		for (u32 i = 0; i < d3d->pending_barriers_count; ++i) {
			const D3D12_RESOURCE_BARRIER& prev = d3d->pending_barriers[i];
			if (prev.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && (prev.UAV.pResource == nullptr || prev.UAV.pResource == barrier.UAV.pResource)) {
				return;
			}
		}
	}
	d3d->pending_barriers[d3d->pending_barriers_count++] = barrier;
}

static const char* getDredName(const char* name, const wchar_t* wide_name, Span<char> buffer) {
	if (name) return name;
	if (!wide_name) return "<unnamed>";
	fromWChar(buffer, wide_name);
	return buffer.begin();
}

static void logDredAllocations(const char* label, const D3D12_DRED_ALLOCATION_NODE* node) {
	if (!node) logError("DRED: ", label, ": no matching allocations");
	for (; node; node = node->pNext) {
		char name[256];
		logError("DRED: ", label, ": ", getDredName(node->ObjectNameA, node->ObjectNameW, Span(name)), ", allocation type ", (u32)node->AllocationType);
	}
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
	if (FAILED(reason) && d3d->dred_reported.compareExchange(1, 0)) {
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
					const char* op_name = "Other";
					switch (op) {
						case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: op_name = "SetMarker"; break;
						case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: op_name = "BeginEvent"; break;
						case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: op_name = "EndEvent"; break;
						case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: op_name = "DrawInstanced"; break;
						case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: op_name = "DrawIndexedInstanced"; break;
						case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: op_name = "ExecuteIndirect"; break;
						case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: op_name = "Dispatch"; break;
						case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: op_name = "CopyBufferRegion"; break;
						case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: op_name = "CopyTextureRegion"; break;
						case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: op_name = "CopyResource"; break;
						case D3D12_AUTO_BREADCRUMB_OP_COPYTILES: op_name = "CopyTiles"; break;
						case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: op_name = "ResolveSubresource"; break;
						case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: op_name = "ClearRenderTargetView"; break;
						case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: op_name = "ClearUnorderedAccessView"; break;
						case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: op_name = "ClearDepthStencilView"; break;
						case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: op_name = "ResourceBarrier"; break;
						case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: op_name = "ExecuteBundle"; break;
						case D3D12_AUTO_BREADCRUMB_OP_PRESENT: op_name = "Present"; break;
						case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: op_name = "ResolveQueryData"; break;
						case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION: op_name = "BeginSubmission"; break;
						case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION: op_name = "EndSubmission"; break;
						case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME: op_name = "DecodeFrame"; break;
						case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES: op_name = "ProcessFrames"; break;
						case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT: op_name = "AtomicCopyBufferUINT"; break;
						case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT64: op_name = "AtomicCopyBufferUINT64"; break;
						case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCEREGION: op_name = "ResolveSubresourceRegion"; break;
						case D3D12_AUTO_BREADCRUMB_OP_WRITEBUFFERIMMEDIATE: op_name = "WriteBufferImmediate"; break;
						case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME1: op_name = "DecodeFrame1"; break;
						case D3D12_AUTO_BREADCRUMB_OP_SETPROTECTEDRESOURCESESSION: op_name = "SetProtectedResourceSession"; break;
						case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME2: op_name = "DecodeFrame2"; break;
						case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES1: op_name = "ProcessFrames1"; break;
						case D3D12_AUTO_BREADCRUMB_OP_BUILDRAYTRACINGACCELERATIONSTRUCTURE: op_name = "BuildRaytracingAccelerationStructure"; break;
						case D3D12_AUTO_BREADCRUMB_OP_EMITRAYTRACINGACCELERATIONSTRUCTUREPOSTBUILDINFO: op_name = "EmitRaytracingAccelerationStructurePostbuildInfo"; break;
						case D3D12_AUTO_BREADCRUMB_OP_COPYRAYTRACINGACCELERATIONSTRUCTURE: op_name = "CopyRaytracingAccelerationStructure"; break;
						case D3D12_AUTO_BREADCRUMB_OP_DISPATCHRAYS: op_name = "DispatchRays"; break;
						case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEMETACOMMAND: op_name = "InitializeMetaCommand"; break;
						case D3D12_AUTO_BREADCRUMB_OP_EXECUTEMETACOMMAND: op_name = "ExecuteMetaCommand"; break;
						case D3D12_AUTO_BREADCRUMB_OP_ESTIMATEMOTION: op_name = "EstimateMotion"; break;
						case D3D12_AUTO_BREADCRUMB_OP_RESOLVEMOTIONVECTORHEAP: op_name = "ResolveMotionVectorHeap"; break;
						case D3D12_AUTO_BREADCRUMB_OP_SETPIPELINESTATE1: op_name = "SetPipelineState1"; break;
						case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEEXTENSIONCOMMAND: op_name = "InitializeExtensionCommand"; break;
						case D3D12_AUTO_BREADCRUMB_OP_EXECUTEEXTENSIONCOMMAND: op_name = "ExecuteExtensionCommand"; break;
						case D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH: op_name = "DispatchMesh"; break;
							// Numeric values keep these newer operations compatible with older Windows SDK headers.
						case D3D12_AUTO_BREADCRUMB_OP(43): op_name = "EncodeFrame"; break;
						case D3D12_AUTO_BREADCRUMB_OP(44): op_name = "ResolveEncoderOutputMetadata"; break;
						case D3D12_AUTO_BREADCRUMB_OP(45): op_name = "Barrier"; break;
						case D3D12_AUTO_BREADCRUMB_OP(46): op_name = "BeginCommandList"; break;
						case D3D12_AUTO_BREADCRUMB_OP(47): op_name = "DispatchGraph"; break;
						case D3D12_AUTO_BREADCRUMB_OP(48): op_name = "SetProgram"; break;
						case D3D12_AUTO_BREADCRUMB_OP(52): op_name = "ProcessFrames2"; break;
						default: op_name = "Other"; break;
					}
					logError("DRED: op ", i, " ", op_name, " (", (u32)op, ")",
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

	flushBarriers(cmd_list);
	HRESULT hr = cmd_list->Close();
	CHECK(hr == S_OK);
	// fence_value is 0 the first time this frame is used; waiting for 0 is a no-op and triggers a D3D12 warning
	if (fence_value != 0) {
		hr = cmd_queue->Wait(fence, fence_value);
		CHECK(hr == S_OK);
	}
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
	nvperf::beforeSubmit(cmd_queue);
	cmd_queue->ExecuteCommandLists(1, (ID3D12CommandList* const*)&cmd_list);
	nvperf::afterSubmit(cmd_queue);	// waits for the GPU when this frame was profiled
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

	u8* arena = nullptr;
	for (const BufferRead& read : buffer_reads) {
		u8* src = nullptr;
		HRESULT hr = S_OK;
		if (read.staging) {
			hr = read.staging->Map(0, nullptr, (void**)&src);
		}
		else {
			if (!arena) hr = readback_buffer->Map(0, nullptr, (void**)&arena);
			if (arena) src = arena + read.offset;
		}
		if (src && hr == S_OK) {
			read.callback.invoke(Span<const u8>(src, read.size));
			if (read.staging) read.staging->Unmap(0, nullptr);
		}
		else {
			logError("Failed to map buffer readback buffer");
			read.callback.invoke(Span<const u8>());
		}
		if (read.staging) read.staging->Release();
	}
	if (arena) readback_buffer->Unmap(0, nullptr);
	buffer_reads.clear();

	// everything is read, the allocator starts over (bigger if the reads of the last use of the frame did not fit)
	readback_used = 0;
	if (readback_requested > readback_capacity) {
		if (readback_buffer) readback_buffer->Release();
		readback_capacity = 64 * 1024;
		while (readback_capacity < readback_requested) readback_capacity *= 2;
		readback_buffer = createBuffer(d3d->device, nullptr, readback_capacity, D3D12_HEAP_TYPE_READBACK, "buffer readback");
		if (!readback_buffer) readback_capacity = 0;
	}
	readback_requested = 0;
}

void Frame::clear() {
	for (IUnknown* res : to_release) {
		res->Release();
	}
	for (u32 i : to_heap_release) d3d->srv_heap.free(i);
	fence->Release();
		
	to_release.clear();
	to_heap_release.clear();

	for (const BufferRead& r : buffer_reads) if (r.staging) r.staging->Release();
	buffer_reads.clear();
	if (readback_buffer) readback_buffer->Release();
	readback_buffer = nullptr;

	scratch_buffer->Release();
	texture_scratch_buffer->Release();
	timestamp_query_buffer->Release();
	stats_query_buffer->Release();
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

static void update(TextureHandle texture, u32 mip, u32 x, u32 y, u32 z, u32 w, u32 h, TextureFormat format, const void* buf, u32 buf_size) {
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

	const u32 src_pitch = fd.compressed ? (w + 3) / 4 * fd.block_bytes : w * fd.block_bytes;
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
	flushBarriers(d3d->cmd_list);
	d3d->cmd_list->CopyTextureRegion(&dst, x, y, 0, &src, &box);

	texture->setState(d3d->cmd_list, prev_state);

	if (!use_scratch) d3d->frame->to_release.push(staging);
}

static void copy(BufferHandle dst_handle, TextureHandle src_handle) {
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

	flushBarriers(d3d->cmd_list);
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

static void copy(TextureHandle dst, TextureHandle src, u32 dst_x, u32 dst_y) {
	CHECK(dst);
	CHECK(src);

	const bool no_mips = u32(src->flags & TextureFlags::NO_MIPS);
	const u32 src_mip_count = no_mips ? 1 : 1 + log2(maximum(src->w, src->h));
	const u32 dst_mip_count = no_mips ? 1 : 1 + log2(maximum(dst->w, dst->h));

	const D3D12_RESOURCE_STATES src_prev_state = src->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COPY_SOURCE);
	const D3D12_RESOURCE_STATES dst_prev_state = dst->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COPY_DEST);
	flushBarriers(d3d->cmd_list);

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

static void readTexture(TextureHandle texture, TextureReadCallback callback) {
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
	flushBarriers(d3d->cmd_list);
	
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

static void readBuffer(BufferHandle buffer, u32 offset, u32 size, BufferReadCallback callback) {
	if (!buffer || !buffer->resource || size == 0 || u64(offset) + size > buffer->size) {
		logError("Buffer read requested on an invalid or destroyed buffer, or out of its range");
		callback.invoke(Span<const u8>());
		return;
	}
	// the next range of the readback buffer of the frame (linear allocator), or an own buffer if it does not fit (creating a
	// committed resource is slow, the readback buffer of the frame is bigger the next time it is used)
	Frame& read_frame = *d3d->frame;
	const u64 aligned_size = (u64(size) + 255) & ~u64(255);
	ID3D12Resource* staging = nullptr;	// own buffer
	ID3D12Resource* dst = nullptr;
	u64 dst_offset = 0;
	if (read_frame.readback_buffer && read_frame.readback_used + aligned_size <= read_frame.readback_capacity) {
		dst = read_frame.readback_buffer;
		dst_offset = read_frame.readback_used;
		read_frame.readback_used += aligned_size;
	}
	else {
		staging = createBuffer(d3d->device, nullptr, size, D3D12_HEAP_TYPE_READBACK, "buffer staging");
		dst = staging;
	}
	read_frame.readback_requested += aligned_size;
	if (!dst) {
		callback.invoke(Span<const u8>()); // device removed, report failure
		return;
	}
	const D3D12_RESOURCE_STATES prev_state = buffer->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COPY_SOURCE);
	flushBarriers(d3d->cmd_list);
	d3d->cmd_list->CopyBufferRegion(dst, dst_offset, buffer->resource, offset, size);
	buffer->setState(d3d->cmd_list, prev_state);

	Frame::BufferRead& wait = d3d->frame->buffer_reads.emplace();
	wait.staging = staging;
	wait.offset = dst_offset;
	wait.callback = callback;
	wait.size = size;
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
	d3d->srv_heap.max_transient_count = 1024;
	d3d->srv_heap.max_resource_count = MAX_SRV_DESCRIPTORS;
	for (u32 i = 2; i < d3d->srv_heap.max_resource_count; ++i) {
		d3d->srv_heap.free_list.push(i * 2);
	}
	if (load_renderdoc) {
		HMODULE lib = LoadLibrary("renderdoc.dll");
		if (!lib) lib = LoadLibrary("C:\\Program Files\\RenderDoc\\renderdoc.dll");
		pRENDERDOC_GetAPI RENDERDOC_GetAPI = lib ? (pRENDERDOC_GetAPI)GetProcAddress(lib, "RENDERDOC_GetAPI") : nullptr;
		if (RENDERDOC_GetAPI) {
			if (!RENDERDOC_GetAPI(eRENDERDOC_API_Version_1_0_2, (void**)&d3d->rdoc_api)) d3d->rdoc_api = nullptr;
			if (d3d->rdoc_api) d3d->rdoc_api->MaskOverlayBits(~RENDERDOC_OverlayBits::eRENDERDOC_Overlay_Enabled, 0);
		}
		// FreeLibrary(lib);
	}

	for (u32 i = 0; i < NUM_BACKBUFFERS; ++i) {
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
	shutdownProfiler();
	nvperf::shutdown();
	if (!d3d->shader_compiler.m_cache_path.isEmpty()) {
		const char* filename = d3d->shader_compiler.m_cache_path.c_str();
		const StringView dir = Path::getDir(filename);
		if (dir.size() > 0) {
			char dir_path[MAX_PATH];
			copyString(Span(dir_path), dir);
			if (!os::makePath(dir_path)) logError("Could not create directory ", dir_path);
		}

		os::OutputFile file;
		if (!file.open(filename)) {
			logError("Could not open ", filename, " for writing, shader cache not saved");
		}
		else {
			u32 version = 1; // 1 = DXIL (DXC)
			bool success = file.write(&version, sizeof(version));
			for (auto iter = d3d->shader_compiler.m_cache.begin(), end = d3d->shader_compiler.m_cache.end(); iter != end; ++iter) {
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
	}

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
	if(d3d->debug) d3d->debug->Release();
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

// index of the root constant b6 in createRootSignature
static constexpr u32 ROOT_PARAMETER_DRAW_ID = 9;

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
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, (UINT)-1, 0, 2, 0},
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
		{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, {{0, 0}}, D3D12_SHADER_VISIBILITY_ALL},
	};
	// per draw id, filled by indirect draws (see ROOT_PARAMETER_DRAW_ID)
	rootParameter[ROOT_PARAMETER_DRAW_ID].Constants.ShaderRegister = 6;
	rootParameter[ROOT_PARAMETER_DRAW_ID].Constants.RegisterSpace = 0;
	rootParameter[ROOT_PARAMETER_DRAW_ID].Constants.Num32BitValues = 1;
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

[[nodiscard]] static bool createSwapchain(HWND hwnd, D3D::Window& window, bool vsync) {
	PROFILE_FUNCTION();
	DXGI_SWAP_CHAIN_DESC1 sd = {};
	sd.BufferCount = NUM_BACKBUFFERS;
	sd.Width = window.size.x;
	sd.Height = window.size.y;
	sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (vsync ? 0 : DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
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
	if (dxgi_factory->CreateSwapChainForHwnd(d3d->cmd_queue, (HWND)hwnd, &sd, NULL, NULL, &swapChain1) != S_OK) return false;
	if (swapChain1->QueryInterface(IID_PPV_ARGS(&window.swapchain)) != S_OK) return false;

	swapChain1->Release();
	dxgi_factory->Release();
	window.swapchain->SetMaximumFrameLatency(1);
	window.latency_waitable = window.swapchain->GetFrameLatencyWaitableObject();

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

	d3d->vsync = true;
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
		logInfo("Adapter ", i, ": ", tmp, ", Dedicated Video Memory: ", desc.DedicatedVideoMemory / (1024 * 1024), " MB, Vendor ID: ", desc.VendorId);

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

	// Now create the device with the selected adapter
	D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_12_0;
	hr = api_D3D12CreateDevice(selected_adapter, featureLevel, IID_PPV_ARGS(&d3d->device));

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

	if (!createSwapchain((HWND)hwnd, d3d->windows[0], d3d->vsync)) return false;

	for (TextureHandle& h : d3d->current_framebuffer.attachments) h = INVALID_TEXTURE;

	{
		// the cache maps shader source to binary, so it's project independent and lives next to the executable,
		// it can't go through FileSystem since the project is mounted after the renderer is initialized
		char exe_path[MAX_PATH];
		os::getExecutablePath(Span(exe_path));
		d3d->shader_compiler.m_cache_path = Path(Path::getDir(exe_path), "shader_cache_dx");
	}
	if (!d3d->shader_compiler.m_cache_path.isEmpty()) {
		PROFILE_BLOCK("load shader cache");
		ShaderCompiler& sc = d3d->shader_compiler;
		const char* filename = sc.m_cache_path.c_str();
		MutexGuard guard(sc.m_dxc_mutex);
		os::InputFile file;
		if (sc.ensureDXC() && file.open(filename)) {
			u32 version;
			if (!file.read(&version, sizeof(version))) {
				logError("Could not read ", filename);
			}
			else if (version == 1) {
				Array<u8> blob_data(sc.m_allocator);
				StableHash hash;
				while (file.read(&hash, sizeof(hash))) {
					u32 size;
					if (!file.read(&size, sizeof(size))) break;
					blob_data.resize(size);
					if (!file.read(blob_data.begin(), size)) break;
					IDxcBlobEncoding* blob = nullptr;
					HRESULT res = sc.m_dxc_utils->CreateBlob(blob_data.begin(), size, DXC_CP_ACP, &blob);
					if (FAILED(res) || !blob) {
						logError("Failed to create DXC blob");
						break;
					}
					sc.m_cache.insert(hash, blob);
				}
			}
			file.close();
		}
	}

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
		// It only works with the developer mode of Windows on. Without it the call fails and REMOVES THE DEVICE, so check first.
		DWORD developer_mode = 0;
		DWORD developer_mode_size = sizeof(developer_mode);
		const LSTATUS reg_result = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AppModelUnlock", L"AllowDevelopmentWithoutDevLicense", RRF_RT_REG_DWORD, nullptr, &developer_mode, &developer_mode_size);
		if (reg_result != ERROR_SUCCESS || developer_mode == 0) {
			logError("GPU: the stable power state needs the developer mode of Windows (Settings / System / For developers), it is off, so the GPU clocks are not stable.");
		}
		else {
			logInfo("GPU: trying to enable stable power state");
			const HRESULT stable_hr = d3d->device->SetStablePowerState(TRUE);
			if (SUCCEEDED(stable_hr)) logInfo("GPU: stable power state is enabled");
			else logError("GPU: could not enable stable power state (HRESULT ", (u32)stable_hr, "), the GPU clocks are not stable.");
		}
	}

	initProfiler();
	return true;
}

void pushDebugGroup(const char* msg) {
	// profile blocks are debug groups, the counters of the Nsight Perf SDK are collected per range (see gpu_nvperf.h)
	if (nvperf::isRecordingFrame()) nvperf::pushRange(d3d->cmd_list, msg);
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
	if (nvperf::isRecordingFrame()) nvperf::popRange(d3d->cmd_list);
	#ifdef USE_PIX
		--d3d->debug_groups_depth;
		PIXEndEvent(d3d->cmd_list);
	#endif
}

static void setFramebufferCube(TextureHandle cube, u32 face, u32 mip) {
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

static void setFramebuffer(const TextureHandle* attachments, u32 num, TextureHandle depth_stencil, FramebufferFlags flags) {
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
			RTVDSVHeap& ds_heap = d3d->ds_heap;
			CHECK(ds_heap.num_resources + 1 <= ds_heap.max_resource_count);
			D3D12_CPU_DESCRIPTOR_HANDLE cpu = ds_heap.cpu_begin;
			cpu.ptr += (ds_heap.max_resource_count * ds_heap.frame + ds_heap.num_resources) * ds_heap.handle_increment_size;
			++ds_heap.num_resources;

			D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = {};
			dsv_desc.Format = toDSViewFormat(depth_stencil->dxgi_format);
			dsv_desc.Flags = D3D12_DSV_FLAG_NONE;
			if (isFlagSet(flags, gpu::FramebufferFlags::READONLY_DEPTH)) dsv_desc.Flags |= D3D12_DSV_FLAG_READ_ONLY_DEPTH;
			if (isFlagSet(flags, gpu::FramebufferFlags::READONLY_STENCIL)) dsv_desc.Flags |= D3D12_DSV_FLAG_READ_ONLY_STENCIL;
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
			dsv_desc.Texture2D.MipSlice = 0;
			d3d->device->CreateDepthStencilView(depth_stencil->resource, &dsv_desc, cpu);
			d3d->current_framebuffer.depth_stencil = cpu;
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

static void clear(ClearFlags flags, const float* color, float depth) {
	flushBarriers(d3d->cmd_list);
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

static void setCurrentWindow(void* window_handle) {
	checkThread();

	bool vsync = []() {
		MutexGuard guard(d3d->vsync_mutex);
		return d3d->vsync;
	}();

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

		if (!createSwapchain((HWND)window_handle, window, vsync)) {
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
	return f.fence->GetCompletedValue() == f.fence_value;
}

void waitFrame(u32 frame_idx) {
	Frame& f = d3d->frames.begin()[frame_idx];
	f.wait();
}

bool isVSyncEnabled() {
	MutexGuard guard(d3d->vsync_mutex);
	return d3d->vsync;
}

void enableVSync(bool enable) {
	MutexGuard guard(d3d->vsync_mutex);
	d3d->vsync = enable;
	d3d->vsync_dirty = true;
}

void pushGPUCounters() {
	if (!d3d->nvml_lib) return;

	PROFILE_BLOCK("nvml read stats");
	u32 clock;
	nvmlReturn_t result = nvmlDeviceGetClockInfo(d3d->nvml_device, NVML_CLOCK_GRAPHICS, &clock);
	if (result == NVML_SUCCESS) {
		static u32 counter = profiler::createCounter("GPU clock (MHz)", 0);
		profiler::pushCounter(counter, (float)clock);
	}
	nvmlMemory_t mem;
	result = nvmlDeviceGetMemoryInfo(d3d->nvml_device, &mem);
	if (result == NVML_SUCCESS) {
		static u32 used_counter = profiler::createCounter("GPU used memory (GB)", 0);
		static u32 free_counter = profiler::createCounter("GPU free memory (GB)", 0);
		profiler::pushCounter(used_counter, (float)(mem.used / 1024.f / 1024 / 1024));
		profiler::pushCounter(free_counter, (float)(mem.free / 1024.f / 1024 / 1024));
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

u32 present() {
	PROFILE_FUNCTION();
	profilerBeforePresent();
	d3d->vsync_mutex.enter();
	const bool vsync = d3d->vsync;
	const bool vsync_dirty = d3d->vsync_dirty;
	d3d->vsync_dirty = false;
	d3d->vsync_mutex.exit();
	for (auto& window : d3d->windows) {
		if (!window.handle) continue;

		if (window.last_used_frame == d3d->frame_number || &window == d3d->windows) {
			const UINT current_idx = window.swapchain->GetCurrentBackBufferIndex();
			switchState(d3d->cmd_list, window.backbuffers[current_idx], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
		}
	}

	d3d->frame->end(d3d->cmd_queue, d3d->cmd_list, d3d->timestamp_query_heap, d3d->stats_query_heap);
	const u32 frame_idx = u32(d3d->frame - d3d->frames.begin());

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
	nvperf::frameBegin(d3d->cmd_queue);	// starts a requested counter capture, this frame is the first one recorded with ranges

	for (auto& window : d3d->windows) {
		if (!window.handle) continue;
		if (window.last_used_frame + 1 != d3d->frame_number && &window != d3d->windows) continue;
		
		RECT rect;
		GetClientRect((HWND)window.handle, &rect);

		IVec2 size(rect.right - rect.left, rect.bottom - rect.top);
		// window can get bigger than what driver allows for swapchains
		size = minimum(size, IVec2(16384));

		if (vsync_dirty) {
			waitQueueIdle();

			for (ID3D12Resource* res : window.backbuffers) {
				res->Release();
			}
			if (window.latency_waitable) CloseHandle(window.latency_waitable);
			window.latency_waitable = nullptr;
			window.swapchain->Release();
			window.last_used_frame = 0;
			if (!createSwapchain((HWND)window.handle, window, vsync)) {
				logError("Failed to create swapchain");
			}
			continue;
		}

		if (vsync) {
			PROFILE_BLOCK("IDXGISwapChain3::Present");
			const HRESULT present_hr = window.swapchain->Present(1, 0);
			if (FAILED(present_hr)) logDeviceRemoved(d3d->device, present_hr, "IDXGISwapChain3::Present");
		}
		else {
			PROFILE_BLOCK("IDXGISwapChain3::Present");
			const HRESULT present_hr = window.swapchain->Present(0, DXGI_PRESENT_ALLOW_TEARING);
			if (FAILED(present_hr)) logDeviceRemoved(d3d->device, present_hr, "IDXGISwapChain3::Present");
		}

		if (window.latency_waitable) {
			// swapchain has SetMaximumFrameLatency(1), wait until it can accept another frame
			PROFILE_BLOCK("wait for frame latency");
			WaitForSingleObjectEx(window.latency_waitable, 1000, TRUE);
		}

		//DXGI_FRAME_STATISTICS stats;
		//window.swapchain->GetFrameStatistics(&stats);

		// resize only after the present, ResizeBuffers discards the content of the backbuffers
		if (size != window.size && size.x != 0) {
			window.size = size;

			waitQueueIdle();

			for (ID3D12Resource* res : window.backbuffers) {
				res->Release();
			}

			HRESULT hr = window.swapchain->ResizeBuffers(0, size.x, size.y, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (vsync ? 0 : DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING));
			CHECK(hr == S_OK);

			for (u32 i = 0; i < NUM_BACKBUFFERS; ++i) {
				hr = window.swapchain->GetBuffer(i, IID_PPV_ARGS(&window.backbuffers[i]));
				CHECK(hr == S_OK);
				window.backbuffers[i]->SetName(L"window_rb");
			}
		}

		const UINT current_idx = window.swapchain->GetCurrentBackBufferIndex();
		switchState(d3d->cmd_list, window.backbuffers[current_idx], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
	}

	profilerAfterPresent();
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
			flushBarriers(d3d->cmd_list);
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

static void createTextureView(TextureHandle view_handle, TextureHandle texture_handle, u32 layer, u32 mip) {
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

static void createTexture(TextureHandle handle, u32 w, u32 h, u32 depth, TextureFormat format, TextureFlags flags, const char* debug_name) {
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
	const FormatDesc fd = FormatDesc::get(format);
	texture.dxgi_format = is_srgb && fd.internal_srgb != DXGI_FORMAT_UNKNOWN ? fd.internal_srgb : fd.internal;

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
	// UAV can not be srgb, so we use linear format (the conversion must be in the shader if necessary)
	switch (srv_desc.Format) {
		case DXGI_FORMAT_BC1_UNORM_SRGB: uav_desc.Format = DXGI_FORMAT_BC1_UNORM; break;
		case DXGI_FORMAT_BC2_UNORM_SRGB: uav_desc.Format = DXGI_FORMAT_BC2_UNORM; break;
		case DXGI_FORMAT_BC3_UNORM_SRGB: uav_desc.Format = DXGI_FORMAT_BC3_UNORM; break;
		case DXGI_FORMAT_BC7_UNORM_SRGB: uav_desc.Format = DXGI_FORMAT_BC7_UNORM; break;
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: uav_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: uav_desc.Format = DXGI_FORMAT_B8G8R8X8_UNORM; break;
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: uav_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
		default: uav_desc.Format = srv_desc.Format; break;
	}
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

IAllocator& getAllocator() { return d3d->allocator; }

static void requestDisassembly(ProgramHandle program) {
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


enum class PipelineType {
	NONE,
	COMPUTE,
	GRAPHICS
};

[[nodiscard]] static bool setPipelineStateCompute() {
	flushBarriers(d3d->cmd_list);
	if (d3d->last_program != d3d->current_program) {
		Program& p = *d3d->current_program;
		ID3D12PipelineState* pso = nullptr;
		auto iter = d3d->pso_cache.cache.find(p.pso_hash);
		if (iter.isValid()) {
			pso = iter.value();
		}
		else if (p.cs) {
			D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
			desc.CS = {p.cs->GetBufferPointer(), p.cs->GetBufferSize()};
			desc.NodeMask = 1;
			desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
			desc.pRootSignature = d3d->root_signature;

			HRESULT hr = d3d->device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso));
			if (FAILED(hr)) {
				logError("Failed to create compute PSO, hr = ", (u32)hr);
				pso = nullptr; // cache the failure, otherwise we'd retry and log every frame
			}
			d3d->pso_cache.cache.insert(p.pso_hash, pso);
		}
		if (!pso) return false;
		d3d->last_program = d3d->current_program;
		d3d->cmd_list->SetPipelineState(pso);
		d3d->cmd_list->SetComputeRootDescriptorTable(BINDLESS_SRV_ROOT_PARAMETER_INDEX, d3d->srv_heap.gpu_begin);
		d3d->cmd_list->SetComputeRootDescriptorTable(BINDLESS_SAMPLERS_ROOT_PARAMETER_INDEX, d3d->sampler_heap.gpu_begin);
		if (d3d->bound_shader_buffers.ptr) d3d->cmd_list->SetComputeRootDescriptorTable(SRV_ROOT_PARAMETER_INDEX, d3d->bound_shader_buffers);
	}
	if (d3d->dirty_compute_uniform_blocks == 0) return true;
	for (u32 i = 0; i < UNIFORM_BLOCK_COUNT; ++i) {
		if (d3d->dirty_compute_uniform_blocks & (1 << i)) {
			d3d->cmd_list->SetComputeRootConstantBufferView(i, d3d->uniform_blocks[i]);
		}
	}
	d3d->dirty_compute_uniform_blocks = 0;
	return true;
}

[[nodiscard]] static bool setPipelineStateGraphics() {
	flushBarriers(d3d->cmd_list);
	if (d3d->last_program != d3d->current_program) {
		const u8 stencil_ref = u8(u64(d3d->current_program->state) >> 35);
		d3d->cmd_list->OMSetStencilRef(stencil_ref);

		Program& p = *d3d->current_program;
		const FrameBuffer& fb = d3d->current_framebuffer;
		RollingStableHasher hasher;
		hasher.begin();
		hasher.update(&p.pso_hash, sizeof(p.pso_hash));
		hasher.update(&fb.ds_format, sizeof(fb.ds_format));
		hasher.update(&fb.formats[0], sizeof(fb.formats[0]) * fb.count);
		const StableHash hash = hasher.end64();

		ID3D12PipelineState* pso = nullptr;
		auto iter = d3d->pso_cache.cache.find(hash);
		if (iter.isValid()) {
			pso = iter.value();
		}
		else if (p.vs && p.ps) {
			D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
			if (p.vs) desc.VS = {p.vs->GetBufferPointer(), p.vs->GetBufferSize()};
			if (p.ps) desc.PS = {p.ps->GetBufferPointer(), p.ps->GetBufferSize()};

			desc.PrimitiveTopologyType = p.primitive_topology_type;

			const StateFlags state = p.state;
			if (u64(state & StateFlags::CULL_BACK)) {
				desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
			} else if (u64(state & StateFlags::CULL_FRONT)) {
				desc.RasterizerState.CullMode = D3D12_CULL_MODE_FRONT;
			} else {
				desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
			}

			desc.pRootSignature = d3d->root_signature;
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

			desc.DSVFormat = fb.ds_format;
			desc.NumRenderTargets = fb.count;
			for (u32 i = 0; i < fb.count; ++i) {
				desc.RTVFormats[i] = fb.formats[i];
			}

			HRESULT hr = d3d->device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
			if (FAILED(hr)) {
				logError("Failed to create graphics PSO of ", p.name, ", hr = ", (u32)hr
					, ", topology type = ", (u32)desc.PrimitiveTopologyType, ", render targets = ", fb.count, ", ds format = ", (u32)fb.ds_format
					, ", rt0 format = ", fb.count ? (u32)fb.formats[0] : 0u, ", state = ", (u64)state);
				pso = nullptr; // cache the failure, otherwise we'd retry and log every frame
			}
			d3d->pso_cache.cache.insert(hash, pso);
		}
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

void destroy(BufferHandle buffer) {
	checkThread();
	CHECK(buffer);
	Buffer& t = *buffer;
	if (t.resource) d3d->frame->to_release.push(t.resource);
	if (t.heap_id != INVALID_HEAP_ID) d3d->frame->to_heap_release.push(t.heap_id);

	debug::unregisterAlloc(buffer->allocation_info);

	LUMIX_DELETE(d3d->allocator, buffer);
}


static void bindShaderBuffers(Span<BufferHandle> buffers, Span<const u32> strides) {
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
	SRVUAVHeap& heap = d3d->srv_heap;
	CHECK(heap.transient_count + buffers.length() <= heap.max_transient_count);
	D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle = heap.heap->GetGPUDescriptorHandleForHeapStart();
	CHECK(gpu_handle.ptr);
	D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap.heap->GetCPUDescriptorHandleForHeapStart();
	gpu_handle.ptr += (heap.max_resource_count * 2 + heap.frame * heap.max_transient_count + heap.transient_count) * heap.handle_increment_size;
	cpu.ptr += (heap.max_resource_count * 2 + heap.frame * heap.max_transient_count + heap.transient_count) * heap.handle_increment_size;
	for (u32 i = 0; i < buffers.length(); ++i) {
		if (resources[i]) d3d->device->CreateShaderResourceView(resources[i], &descs[i], cpu);
		cpu.ptr += heap.handle_increment_size;
	}
	heap.transient_count += buffers.length();
	d3d->bound_shader_buffers = gpu_handle;
	d3d->last_program = INVALID_PROGRAM;
}


static void dispatchIndirect(u32 indirect_buffer_offset) {
	CHECK(d3d->current_program);
	if (!d3d->current_indirect_buffer || !d3d->current_indirect_buffer->resource) {
		logError("Indirect dispatch without an indirect buffer");
		return;
	}
	if (!setPipelineStateCompute()) return;

	// a command is the three groups, a signature that only dispatches needs no root signature
	static ID3D12CommandSignature* signature = [&]() {
		D3D12_INDIRECT_ARGUMENT_DESC arg_desc = {};
		arg_desc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;

		D3D12_COMMAND_SIGNATURE_DESC desc = {};
		desc.NodeMask = 1;
		desc.ByteStride = sizeof(u32) * 3;
		desc.NumArgumentDescs = 1;
		desc.pArgumentDescs = &arg_desc;
		ID3D12CommandSignature* result = nullptr;
		if (FAILED(d3d->device->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&result)))) {
			logError("Failed to create the command signature of indirect dispatches");
		}
		return result;
	}();
	if (!signature) return;

	d3d->cmd_list->ExecuteIndirect(signature, 1, d3d->current_indirect_buffer->resource, indirect_buffer_offset, nullptr, 0);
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

static void drawIndirect(DataType index_type, u32 indirect_buffer_offset, u32 count) {
	CHECK(d3d->current_program);
	if (!d3d->current_indirect_buffer || !d3d->current_indirect_buffer->resource) {
		logError("Indirect draw without an indirect buffer");
		return;
	}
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
		// a command is: draw id (root constant b6, instance data of shaders is addressed by it), indexed draw arguments
		D3D12_INDIRECT_ARGUMENT_DESC arg_desc[2] = {};
		arg_desc[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
		arg_desc[0].Constant.RootParameterIndex = ROOT_PARAMETER_DRAW_ID;
		arg_desc[0].Constant.DestOffsetIn32BitValues = 0;
		arg_desc[0].Constant.Num32BitValuesToSet = 1;
		arg_desc[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;

		D3D12_COMMAND_SIGNATURE_DESC desc = {};
		desc.NodeMask = 1;
		desc.ByteStride = sizeof(u32) * 6;
		desc.NumArgumentDescs = lengthOf(arg_desc);
		desc.pArgumentDescs = arg_desc;
		ID3D12CommandSignature* result;
		d3d->device->CreateCommandSignature(&desc, d3d->root_signature, IID_PPV_ARGS(&result));
		return result;
	}();

	d3d->cmd_list->ExecuteIndirect(signature, count, d3d->current_indirect_buffer->resource, indirect_buffer_offset, nullptr, 0);
}

static void drawIndirectCount(DataType index_type, u32 indirect_buffer_offset, BufferHandle count_buffer, u32 count_buffer_offset, u32 max_count) {
	CHECK(d3d->current_program);
	if (!d3d->current_indirect_buffer || !d3d->current_indirect_buffer->resource || !count_buffer || !count_buffer->resource) {
		logError("Indirect draw count without indirect/count buffer");
		return;
	}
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

	count_buffer->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
	flushBarriers(d3d->cmd_list);

	static ID3D12CommandSignature* signature = [&]() {
		// a command is: draw id (root constant b6 = cluster slot), indexed draw arguments (24 bytes)
		D3D12_INDIRECT_ARGUMENT_DESC arg_desc[2] = {};
		arg_desc[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
		arg_desc[0].Constant.RootParameterIndex = ROOT_PARAMETER_DRAW_ID;
		arg_desc[0].Constant.DestOffsetIn32BitValues = 0;
		arg_desc[0].Constant.Num32BitValuesToSet = 1;
		arg_desc[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;

		D3D12_COMMAND_SIGNATURE_DESC desc = {};
		desc.NodeMask = 1;
		desc.ByteStride = sizeof(u32) * 6;
		desc.NumArgumentDescs = lengthOf(arg_desc);
		desc.pArgumentDescs = arg_desc;
		ID3D12CommandSignature* result;
		d3d->device->CreateCommandSignature(&desc, d3d->root_signature, IID_PPV_ARGS(&result));
		return result;
	}();

	d3d->cmd_list->ExecuteIndirect(signature, max_count, d3d->current_indirect_buffer->resource, indirect_buffer_offset, count_buffer->resource, count_buffer_offset);
}

static void draw(const Drawcall& draw) {
	D3D* d = d3d.get();
	flushBarriers(d->cmd_list);
	d->current_program = draw.program;

	if (!setPipelineStateGraphics()) return;
	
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

static void drawIndexedInstanced(u32 indices_count, u32 instances_count, DataType index_type) {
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

static void drawIndexed(u32 offset_bytes, u32 count, DataType index_type) {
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

static void copy(BufferHandle dst, BufferHandle src, u32 dst_offset, u32 src_offset, u32 size) {
	CHECK(src);
	CHECK(dst);
	D3D12_RESOURCE_STATES prev_dst = dst->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COPY_DEST);
	D3D12_RESOURCE_STATES prev_src = src->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_GENERIC_READ);
	flushBarriers(d3d->cmd_list);
	d3d->cmd_list->CopyBufferRegion(dst->resource, dst_offset, src->resource, src_offset, size);
	dst->setState(d3d->cmd_list, prev_dst);
	src->setState(d3d->cmd_list, prev_src);
}

static void update(BufferHandle buffer, const void* data, size_t size) {
	PROFILE_FUNCTION();
	checkThread();
	CHECK(buffer);

	u8* dst = d3d->frame->scratch_buffer_ptr;
	CHECK(size + dst <= d3d->frame->scratch_buffer_begin + BUFFER_SCRATCH_BUFFER_SIZE);
	memcpy(dst, data, size);
	UINT64 src_offset = dst - d3d->frame->scratch_buffer_begin;
	D3D12_RESOURCE_STATES prev_state = buffer->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_COPY_DEST);
	flushBarriers(d3d->cmd_list);
	d3d->cmd_list->CopyBufferRegion(buffer->resource, 0, d3d->frame->scratch_buffer, src_offset, size);
	buffer->setState(d3d->cmd_list, prev_state);

	d3d->frame->scratch_buffer_ptr += size;
}

static void createProgram(ProgramHandle program
	, StateFlags state
	, PrimitiveType primitive_type
	, const char* src
	, ShaderType type
	, const char* name)
{
	CHECK(program);
	program->name = name;
	program->state = state;
	
	switch (primitive_type) {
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

	d3d->shader_compiler.compile(src, type, name, *program);
}

void execute(CommandStream& stream) {
	stream.num_drawcalls = 0;
	stream.upload_duration = 0;
	stream.upload_size = 0;
	u32 num_drawcalls = 0;
	u64 upload_duration = 0;
	u64 upload_size = 0;

	const CommandStream::Page* page = stream.finalize();
	#define READ(T, N) T N; memcpy(&N, ptr, sizeof(T)); ptr += sizeof(T)
	while (page) {
		const u8* ptr = page->data;
		for (;;) {
			READ(Instruction, instr);
			switch(instr) {
				case Instruction::END: goto next_page;
				case Instruction::DRAW: {
					READ(Drawcall, drawcall);
					draw(drawcall);
					++num_drawcalls;
					break;
				}
				case Instruction::DIRTY_CACHE: {
					READ(u32, dirty);
					if (dirty & cmd::Dirty::PROGRAM) {
						READ(ProgramHandle, program);
						d3d->current_program = program;
					}
					if (dirty & cmd::Dirty::INDEX_BUFFER) {
						READ(BufferHandle, buf);
						d3d->current_index_buffer = buf;
					}
					if (dirty & cmd::Dirty::INDIRECT_BUFFER) {
						READ(BufferHandle, buf);
						d3d->current_indirect_buffer = buf;
						if (buf) buf->setState(d3d->cmd_list, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
					}
					break;
				}
				case Instruction::DRAW_INDIRECT: {
					READ(cmd::DrawIndirect, data);
					drawIndirect(data.index_type, data.indirect_buffer_offset, data.count);
					++num_drawcalls;
					break;
				}
				case Instruction::DRAW_INDIRECT_COUNT: {
					READ(cmd::DrawIndirectCount, data);
					drawIndirectCount(data.index_type, data.indirect_buffer_offset, data.count_buffer, data.count_buffer_offset, data.max_count);
					++num_drawcalls;
					break;
				}
				case Instruction::UAV_BARRIER: {
					D3D12_RESOURCE_BARRIER barrier;
					barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
					barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
					barrier.UAV.pResource = nullptr;
					pushBarrier(d3d->cmd_list, barrier);
					break;
				}
				case Instruction::TEXTURE_BARRIER: {
					READ(cmd::TextureBarrier, data);
					barrier(data.texture, data.type);
					break;
				}
				case Instruction::BUFFER_BARRIER: {
					READ(cmd::BufferBarrier, data);
					barrier(data.buffer, data.type);
					break;
				}
				case Instruction::POP_DEBUG_GROUP:
					popDebugGroup();
					break;
				case Instruction::PUSH_DEBUG_GROUP: {
					READ(const char*, msg);
					pushDebugGroup(msg);
					break;
				}
				case Instruction::UPDATE_BUFFER: {
					READ(cmd::UpdateBuffer, data);
					const u64 begin = os::Timer::getRawTimestamp();
					update(data.buffer, data.data, data.size);
					upload_size += data.size;
					upload_duration += os::Timer::getRawTimestamp() - begin;
					break;
				}
				case Instruction::UPDATE_TEXTURE: {
					READ(cmd::UpdateTexture, data);
					const u64 begin = os::Timer::getRawTimestamp();
					update(data.texture, data.mip, data.x, data.y, data.z, data.w, data.h, data.format, data.buf, data.size);
					upload_size += data.size;
					upload_duration += os::Timer::getRawTimestamp() - begin;
					break;
				}
				case Instruction::BIND_SHADER_BUFFER: {
					READ(cmd::BindShaderBuffers, data);
					bindShaderBuffers(data.buffers, data.strides);
					break;
				}
				case Instruction::CREATE_PROGRAM: {
					READ(cmd::CreateProgram*, data);
					createProgram(data->program
						, data->state
						, data->primitive_type
						, data->source.c_str()
						, data->type
						, data->name.c_str()
					);
					LUMIX_DELETE(getAllocator(), data);
					break;
				}
				case Instruction::SET_FRAMEBUFFER_CUBE: {
					READ(cmd::SetFramebufferCube, data);
					setFramebufferCube(data.cube, data.face, data.mip);
					break;
				}
				case Instruction::SET_FRAMEBUFFER: {
					READ(u32, num);
					READ(TextureHandle, ds);
					READ(FramebufferFlags, flags);
					setFramebuffer((const TextureHandle*)ptr, num, ds, flags);
					ptr += sizeof(TextureHandle) * num;
					break;
				}
				case Instruction::CLEAR: {
					READ(cmd::Clear, data);
					clear(data.flags, &data.color.x, data.depth);
					break;
				}
				case Instruction::BIND_UNIFORM_BUFFER: {
					READ(cmd::BindUniformBuffer, data);
					CHECK(data.ub_index < lengthOf(d3d->uniform_blocks));
					d3d->uniform_blocks[data.ub_index] = data.buffer ? data.buffer->gpu_address + data.offset : D3D12_GPU_VIRTUAL_ADDRESS{};
					d3d->dirty_compute_uniform_blocks |= 1 << data.ub_index;
					d3d->dirty_gfx_uniform_blocks |= 1 << data.ub_index;
					break;
				}
				case Instruction::DRAW_ARRAYS: {
					READ(cmd::DrawArrays, data);
					CHECK(d3d->current_program);
					if (setPipelineStateGraphics()) {
						d3d->cmd_list->IASetPrimitiveTopology(d3d->current_program->primitive_topology);
						d3d->cmd_list->DrawInstanced(data.count, 1, data.offset, 0);
					}
					++num_drawcalls;
					break;
				}
				case Instruction::REQUEST_DISASSEMBLY: {
					READ(ProgramHandle, program);
					requestDisassembly(program);
					break;
				}
				case Instruction::DRAW_INDEXED_INSTANCED: {
					READ(cmd::DrawIndexedInstanced, data);
					drawIndexedInstanced(data.indices_count, data.instances_count, data.index_type);
					++num_drawcalls;
					break;
				}
				case Instruction::DRAW_ARRAYS_INSTANCED: {
					READ(cmd::DrawArraysInstanced, data);
					CHECK(d3d->current_program);
					if (setPipelineStateGraphics()) {
						d3d->cmd_list->IASetPrimitiveTopology(d3d->current_program->primitive_topology);
						d3d->cmd_list->DrawInstanced(data.indices_count, data.instances_count, 0, 0);
					}
					++num_drawcalls;
					break;
				}
				case Instruction::DRAW_INDEXED: {
					READ(cmd::DrawIndexed, data);
					drawIndexed(data.offset, data.count, data.type);
					++num_drawcalls;
					break;
				}
				case Instruction::SET_CURRENT_WINDOW: {
					READ(void*, window_handle);
					setCurrentWindow(window_handle);
					break;
				}
				case Instruction::SCISSOR: {
					READ(IVec4, vec);
					D3D12_RECT rect;
					rect.left = vec.x;
					rect.top = vec.y;
					rect.right = vec.x + vec.z;
					rect.bottom = vec.y + vec.w;
					d3d->cmd_list->RSSetScissorRects(1, &rect);
					break;
				}
				case Instruction::SET_TEXTURE_DEBUG_NAME: {
					READ(TextureHandle, texture);
					READ(u32, len);
					const char* debug_name = (const char*)ptr;
					ptr += len;
					WCHAR tmp[MAX_PATH];
					toWChar(tmp, debug_name);
					texture->resource->SetName(tmp);
					break;
				}
				case Instruction::CREATE_TEXTURE: {
					READ(cmd::CreateTexture, data);
					READ(u32, len);
					const char* debug_name = (const char*)ptr;
					ptr += len;
					createTexture(data.handle, data.w, data.h, data.depth, data.format, data.flags, debug_name);
					break;
				}
				case Instruction::CREATE_BUFFER: {
					READ(cmd::CreateBuffer, data);
					READ(u32, len);
					const char* debug_name = (const char*)ptr;
					ptr += len;
					const u64 begin = os::Timer::getRawTimestamp();
					createBuffer(data.buffer, data.flags, data.size, data.data, debug_name);
					if (data.size > 0) {
						upload_size += data.size;
						upload_duration += os::Timer::getRawTimestamp() - begin;
					}
					break;
				}
				case Instruction::COPY_TEXTURE_TO_BUFFER: {
					READ(cmd::CopyTextureToBuffer, data);
					copy(data.dst, data.src);
					break;
				}
				case Instruction::COPY_TEXTURE: {
					READ(cmd::CopyTexture, data);
					copy(data.dst, data.src, data.dst_x, data.dst_y);
					break;
				}
				case Instruction::COPY_BUFFER: {
					READ(cmd::CopyBuffer, data);
					copy(data.dst, data.src, data.dst_offset, data.src_offset, data.size);
					break;
				}
				case Instruction::READ_TEXTURE: {
					READ(cmd::ReadTexture, data);
					readTexture(data.texture, data.callback);
					break;
				}
				case Instruction::READ_BUFFER: {
					READ(cmd::ReadBuffer, data);
					readBuffer(data.buffer, data.offset, data.size, data.callback);
					break;
				}
				case Instruction::DESTROY_TEXTURE: {
					READ(TextureHandle, texture);
					destroy(texture);
					break;
				}
				case Instruction::DESTROY_PROGRAM: {
					READ(ProgramHandle, program);
					destroy(program);
					break;
				}
				case Instruction::DESTROY_BUFFER: {
					READ(BufferHandle, buffer);
					destroy(buffer);
					break;
				}
				case Instruction::FREE_MEMORY: {
					READ(cmd::FreeMemory, data);
					data.allocator->deallocate(data.ptr);
					break;
				}
				case Instruction::FREE_ALIGNED_MEMORY: {
					READ(cmd::FreeMemory, data);
					data.allocator->deallocate(data.ptr);
					break;
				}
				case Instruction::DISPATCH: {
					READ(IVec3, size);
					CHECK(d3d->current_program);
					if (setPipelineStateCompute()) d3d->cmd_list->Dispatch(size.x, size.y, size.z);
					break;
				}
				case Instruction::DISPATCH_INDIRECT: {
					READ(u32, offset);
					dispatchIndirect(offset);
					break;
				}
				case Instruction::FUNCTION: {
					READ(u32, payload_size);
					using F = void (*)(void*);
					READ(F, func);
					void* payload = (void*)ptr;
					ptr += payload_size;
					func(payload);
					break;
				}
				case Instruction::BEGIN_PROFILE_BLOCK: {
					READ(i64, link);
					READ(bool, stats);
					READ(u32, len);
					beginProfileBlock((const char*)ptr, link, stats);
					ptr += len;
					break;
				}
				case Instruction::END_PROFILE_BLOCK:
					endProfileBlock();
					break;
				case Instruction::CAPTURE_FRAME: {
					d3d->frame->capture_requested = true;
					break;
				}
				case Instruction::CREATE_TEXTURE_VIEW: {
					READ(cmd::CreateTextureView, data);
					createTextureView(data.view, data.texture, data.layer, data.mip);
					break;
				}
				case Instruction::VIEWPORT: {
					READ(IVec4, vec);
					D3D12_VIEWPORT vp = {};
					vp.Width = (float)vec.z;
					vp.Height = (float)vec.w;
					vp.MinDepth = 0.0f;
					vp.MaxDepth = 1.0f;
					vp.TopLeftX = (float)vec.x;
					vp.TopLeftY = (float)vec.y;
					d3d->cmd_list->RSSetViewports(1, &vp);
					D3D12_RECT scissor_rect;
					scissor_rect.left = vec.x;
					scissor_rect.top = vec.y;
					scissor_rect.right = vec.x + vec.z;
					scissor_rect.bottom = vec.y + vec.w;
					d3d->cmd_list->RSSetScissorRects(1, &scissor_rect);
					break;
				}
			}
		}
		next_page:

		page = page->header.next;
	}
	#undef READ

	stream.num_drawcalls = num_drawcalls;
	stream.upload_duration = upload_duration;
	stream.upload_size = upload_size;
}

} // namespace

#include "renderer/dlss.inl"
#include "renderer/fsr3.inl"
