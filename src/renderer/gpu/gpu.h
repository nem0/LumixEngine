#pragma once

#include "core/allocator.h"
#include "core/crt.h"
#include "core/delegate.h"
#include "core/span.h"
#include "engine/lumix.h"
#ifndef _WIN32
	#include <string.h>
#endif

namespace Lumix {

struct IAllocator;
struct PageAllocator;
struct String;

namespace gpu {

struct Buffer;
struct Program;
struct Texture;
struct Query;
using BufferHandle = Buffer*;
using ProgramHandle = Program*;
using TextureHandle = Texture*;
using QueryHandle = Query*;
const BufferHandle INVALID_BUFFER = nullptr;
const ProgramHandle INVALID_PROGRAM = nullptr;
const TextureHandle INVALID_TEXTURE = nullptr;
const QueryHandle INVALID_QUERY = nullptr;

struct BindlessHandle {
	constexpr BindlessHandle() {}
	explicit BindlessHandle(u32 value) : value(value) {}
	u32 value = 0;
};

static constexpr BindlessHandle INVALID_BINDLESS_HANDLE = {};

struct RWBindlessHandle {
	constexpr RWBindlessHandle() {}
	explicit RWBindlessHandle(u32 value) : value(value) {}
	u32 value = 0;
};

static constexpr RWBindlessHandle INVALID_RW_BINDLESS_HANDLE = {};

enum class InitFlags : u32 {
	NONE = 0,
	DEBUG = 1 << 0,
	// disable dynamic frequency scaling
	// can crash gpu if PC is not in developer mode
	STABLE_POWER_STATE = 1 << 1,
	DRED = 1 << 2,
	GPU_VALIDATION = 1 << 3
};

enum class BarrierType : u8 {
	READ,
	WRITE,
	COMMON,
};

enum class FramebufferFlags : u32 {
	NONE = 0,
	SRGB = 1 << 0,
	READONLY_DEPTH = 1 << 1,
	READONLY_STENCIL = 1 << 2,

	READONLY_DEPTH_STENCIL = READONLY_DEPTH | READONLY_STENCIL,
};

enum class StateFlags : u64 {
	NONE = 0,
	WIREFRAME = 1 << 0,
	DEPTH_FN_GREATER = 1 << 1,
	DEPTH_FN_EQUAL = 1 << 2,
	DEPTH_FUNCTION = DEPTH_FN_GREATER | DEPTH_FN_EQUAL,
	CULL_FRONT = 1 << 3,
	CULL_BACK = 1 << 4,
	DEPTH_WRITE = 1 << 5,

	/* 16 bits reserved for blending*/
	/* 40 bits reserver for stencil*/ 
};

enum class QueryType : u32 {
	TIMESTAMP,
	STATS
};

enum class PrimitiveType : u8 {
	TRIANGLES,
	TRIANGLE_STRIP,
	LINES,
	POINTS,

	NONE
};

enum class ShaderType : u32 {
	COMPUTE,
	SURFACE
};


enum class ClearFlags : u32 {
	COLOR = 1 << 0,
	DEPTH = 1 << 1,
	STENCIL = 1 << 2,

	ALL = COLOR | DEPTH | STENCIL,
};


enum class StencilFuncs : u8 {
	DISABLE,
	ALWAYS,
	EQUAL,
	NOT_EQUAL,
};

enum class StencilOps : u8 {
	KEEP,
	ZERO,
	REPLACE,
	INCR,
	INCR_WRAP,
	DECR,
	DECR_WRAP,
	INVERT
};


enum class BlendFactors : u8 {
	ZERO,
	ONE,
	SRC_COLOR,
	ONE_MINUS_SRC_COLOR,
	SRC_ALPHA,
	ONE_MINUS_SRC_ALPHA,
	DST_COLOR,
	ONE_MINUS_DST_COLOR,
	DST_ALPHA,
	ONE_MINUS_DST_ALPHA,
	SRC1_COLOR,
	ONE_MINUS_SRC1_COLOR,
	SRC1_ALPHA,
	ONE_MINUS_SRC1_ALPHA,
};


// keep order, this is serialized
//@ enum full gpu::TextureFormat
enum class TextureFormat : u32 {
	R8,
	RG8,
	D32,
	D24S8,
	RGBA8,
	RGBA16,
	RGBA16F,
	RGBA32F,
	BGRA8,
	R16F,
	R16,
	R32F,
	RG32F,
	SRGB,
	SRGBA,
	BC1,
	BC2,
	BC3,
	BC4,
	BC5,
	R11G11B10F,
	RGB32F,
	RG16,
	RG16F
};

enum class TextureFlags : u32 {
	NONE = 0,
	NO_MIPS = 1 << 1,
	SRGB = 1 << 2,
	READBACK = 1 << 3,
	IS_3D = 1 << 4,
	IS_CUBE = 1 << 5,
	COMPUTE_WRITE = 1 << 6,
	RENDER_TARGET = 1 << 7
};

enum class BufferFlags : u32 {
	NONE = 0,
	IMMUTABLE = 1 << 0,
	SHADER_BUFFER = 1 << 1,
	MAPPABLE = 1 << 2
};

enum class DataType : u32 {
	U16,
	U32
};

struct TextureDesc {
	TextureFormat format;
	u32 width;
	u32 height;
	u32 depth;
	u32 mips;
	bool is_cubemap;
};


struct MemoryStats {
	u64 total_available_mem;
	u64 current_available_mem;
	u64 dedicated_vidmem;
	u64 render_target_mem;
	u64 buffer_mem;
	u64 texture_mem;
};

// Most common combination of arguments, can be drawn with single function call
// useful especially in debug build
struct Drawcall {
	gpu::ProgramHandle program;
	gpu::BufferHandle index_buffer;
	u32 indices_count;
	u32 instances_count;
	DataType index_type;
};

// Commands are recorded with CommandStream (see below) and sent to the gpu with execute().
// The functions here are not commands; unless stated otherwise, call them on the render thread.

void preinit(IAllocator& allocator, bool load_renderdoc);
IAllocator& getAllocator();
bool init(void* window_handle, InitFlags flags);
bool getMemoryStats(MemoryStats& stats);
u32 present();
void enableVSync(bool enable);
bool isVSyncEnabled();
void waitFrame(u32 frame);
bool frameFinished(u32 frame);
void checkThread();
void shutdown();
u32 getSize(TextureFormat format, u32 w, u32 h);
u32 getBytesPerPixel(TextureFormat format);

// using profiler::pushCounter to push some gpu stats (clocks, memory, etc)
// the stats might not be available on all platforms
void pushGPUCounters();

TextureHandle allocTextureHandle();
BufferHandle allocBufferHandle();
ProgramHandle allocProgramHandle();

BindlessHandle getBindlessHandle(BufferHandle buffer); // safe to call from any job
BindlessHandle getBindlessHandle(TextureHandle texture); // safe to call from any job
RWBindlessHandle getRWBindlessHandle(BufferHandle buffer); // safe to call from any job
RWBindlessHandle getRWBindlessHandle(TextureHandle texture); // safe to call from any job

// safe to call from any thread
// if disassembly is not available, returns false
// otherwise returns true and writes disassembly to the `output`
bool getDisassembly(ProgramHandle program, String& output);

using TextureReadCallback = Delegate<void(Span<const u8>)>;
using BufferReadCallback = Delegate<void(Span<const u8>)>;

// Immediate resource management, for buffers that must exist before a stream is executed (e.g. persistently mapped transient buffers)
void createBuffer(BufferHandle handle, BufferFlags flags, size_t size, const void* data, const char* debug_name);
void* map(BufferHandle buffer, size_t size);
void unmap(BufferHandle buffer);
void destroy(TextureHandle texture);
void destroy(BufferHandle buffer);
void destroy(ProgramHandle program);

// GPU profiler: measures the time (and the number of primitives if `stats`) between begin and end on the gpu
// and reports it to the core profiler as a GPU block. Blocks can be nested, blocks with stats can not.
// Also pushes / pops a debug group with the same name. Call on the render thread, or record with CommandStream.
void beginProfileBlock(const char* name, i64 link, bool stats = false);
void endProfileBlock();

// Native D3D12 objects, for code that has to share the GPU with the engine (upscalers, hardware video encoders).
// They return nullptr / false in other backends. The command list is the one commands are currently recorded to, use it only
// from the render thread (e.g. inside CommandStream::pushLambda) and call resetCommandList() after changing its state.
void* getDX12Device();			// ID3D12Device*
void* getDX12CommandList();		// ID3D12GraphicsCommandList*
void* getDX12Resource(TextureHandle h);	// ID3D12Resource*
void resetCommandList();		// restores root signatures and descriptor heaps after external code used the command list
// `fence` is an ID3D12Fence* that is signaled with `value` when all commands recorded in the current frame have finished on the GPU
bool getDX12FrameFence(void** fence, u64* value);
// transitions the resource immediately, for native code using the command list (see above)
void barrier(TextureHandle texture, BarrierType type);
void barrier(BufferHandle buffer, BarrierType type);

inline StateFlags getBlendStateBits(BlendFactors src_rgb, BlendFactors dst_rgb, BlendFactors src_a, BlendFactors dst_a)
{
	return StateFlags((((u64)src_rgb & 15) << 7) | (((u64)dst_rgb & 15) << 11) | (((u64)src_a & 15) << 15) | (((u64)dst_a & 15) << 19));
}

inline StateFlags getStencilStateBits(u8 write_mask, StencilFuncs func, u8 ref, u8 mask, StencilOps sfail, StencilOps dpfail, StencilOps dppass)
{
	return StateFlags(((u64)write_mask << 23) | ((u64)func << 31) | ((u64)ref << 35) | ((u64)mask << 43) | ((u64)sfail << 51) | ((u64)dpfail << 55) | ((u64)dppass << 59));
}

enum class Instruction : u8;

// Records gpu commands into a list of pages. Recording is not thread safe, use one stream per thread and merge them.
// Nothing is sent to the gpu until the stream is passed to gpu::execute, which must be called on the render thread.
// The format of the recorded commands is private to the gpu backends, see command_stream.h.
struct CommandStream {
	CommandStream(PageAllocator& allocator);
	CommandStream(CommandStream&& rhs);
	~CommandStream();

	// `src` is prefixed by the declarations of bindless resources and samplers, and then by `prefixes`, each on its own line
	void createProgram(ProgramHandle prog, StateFlags state, PrimitiveType primitive_type, const char* src, ShaderType type, const char** prefixes, u32 prefixes_count, const char* name);
	void createBuffer(BufferHandle buffer, BufferFlags flags, size_t size, const void* data, const char* debug_name);
	void createTexture(TextureHandle handle, u32 w, u32 h, u32 depth, TextureFormat format, TextureFlags flags, const char* debug_name);
	void createTextureView(TextureHandle view, TextureHandle texture, u32 layer, u32 mip);

	void destroy(TextureHandle texture);
	void destroy(BufferHandle buffer);
	void destroy(ProgramHandle program);

	void setCurrentWindow(void* window_handle);
	void setFramebuffer(const TextureHandle* attachments, u32 num, TextureHandle ds, FramebufferFlags flags);
	void setFramebufferCube(TextureHandle cube, u32 face, u32 mip);
	void viewport(u32 x, u32 y, u32 w, u32 h);
	void scissor(u32 x,u32 y,u32 w,u32 h);
	void clear(ClearFlags flags, const float* color, float depth);

	void captureFrame();
	// `msg` is not copied, it must live until the stream is executed
	void pushDebugGroup(const char* msg);
	void popDebugGroup();
	// see gpu::beginProfileBlock, `name` is copied
	void beginProfileBlock(const char* name, i64 link, bool stats = false);
	void endProfileBlock();

	void useProgram(ProgramHandle program);
	// Program will be disassembled sometime in the future, use gpu::getDisassembly to get the disassembly
	void requestDisassembly(ProgramHandle program);

	void bindIndexBuffer(BufferHandle buffer);
	void bindUniformBuffer(u32 ub_index, BufferHandle buffer, u32 offset, u32 size);
	void bindIndirectBuffer(BufferHandle buffer);
	// strides[i] is the element size of the StructuredBuffer the shader declares for slot i, 0 for a raw ByteAddressBuffer view
	void bindShaderBuffers(Span<BufferHandle> buffers, Span<const u32> strides);

	Drawcall& draw();
	void drawArrays(u32 offset, u32 count);
	// `count` commands, one after another from the offset
	void drawIndirect(DataType index_type, u32 indirect_buffer_offset, u32 count = 1);
	void drawIndirectCount(DataType index_type, u32 indirect_buffer_offset, BufferHandle count_buffer, u32 count_buffer_offset, u32 max_count);
	void drawIndexed(u32 offset, u32 count, DataType type);
	void drawArraysInstanced(u32 indices_count, u32 instances_count);
	void drawIndexedInstanced(u32 indices_count, u32 instances_count, DataType index_type);
	void dispatch(u32 num_groups_x, u32 num_groups_y, u32 num_groups_z);
	// the groups are read from the indirect buffer (bindIndirectBuffer) at the byte offset: three u32 (x, y, z)
	void dispatchIndirect(u32 indirect_buffer_offset);

	void barrier(TextureHandle texture, BarrierType type);
	void barrier(BufferHandle buffer, BarrierType type);
	void uavBarrier();

	BindlessHandle read(BufferHandle buffer) {
		if (!buffer) return INVALID_BINDLESS_HANDLE;
		barrier(buffer, BarrierType::READ);
		return getBindlessHandle(buffer);
	}
	RWBindlessHandle write(BufferHandle buffer) {
		if (!buffer) return INVALID_RW_BINDLESS_HANDLE;
		barrier(buffer, BarrierType::WRITE);
		return getRWBindlessHandle(buffer);
	}
	BindlessHandle read(TextureHandle texture) {
		if (!texture) return INVALID_BINDLESS_HANDLE;
		barrier(texture, BarrierType::READ);
		return getBindlessHandle(texture);
	}
	RWBindlessHandle write(TextureHandle texture) {
		if (!texture) return INVALID_RW_BINDLESS_HANDLE;
		barrier(texture, BarrierType::WRITE);
		return getRWBindlessHandle(texture);
	}

	void copy(BufferHandle dst, TextureHandle src);
	void copy(TextureHandle dst, TextureHandle src, u32 dst_x, u32 dst_y);
	void copy(BufferHandle dst, BufferHandle src, u32 dst_offset, u32 src_offset, u32 size);

	void readTexture(TextureHandle texture, TextureReadCallback callback);
	// Copies a part of the buffer to the CPU. The callback is called on the render thread some frames later,
	// with an empty span if the read failed.
	void readBuffer(BufferHandle buffer, u32 offset, u32 size, BufferReadCallback callback);
	void setDebugName(TextureHandle texture, const char* debug_name);

	// `buf` / `data` is not copied, it must live until the stream is executed
	void update(TextureHandle texture, u32 mip, u32 x, u32 y, u32 z, u32 w, u32 h, TextureFormat format, const void* buf, u32 size);
	void update(BufferHandle buffer, const void* data, size_t size);

	void freeMemory(void* data, IAllocator& allocator);
	void freeAlignedMemory(void* data, IAllocator& allocator);
	// `func` is called with the returned payload when the stream is executed, it's run on the render thread
	u8* pushFunction(void (*func)(void*), u32 payload_size);
	template <typename F> void pushLambda(const F& f);

	void reset();

	// merge rhs into this, rhs is left empty
	void merge(CommandStream& rhs);

	// filled by gpu::execute
	u32 num_drawcalls = 0;
	u64 upload_duration = 0;
	u64 upload_size = 0;

	struct Page;

private:
	friend void execute(CommandStream& stream);

	CommandStream(const CommandStream& rhs) = delete;
	void operator =(const CommandStream&) = delete;
	void operator =(CommandStream&&) = delete;

	LUMIX_FORCE_INLINE u8* alloc(u32 size);
	LUMIX_FORCE_INLINE void submitCached();
	// terminates the stream, it can not be recorded to anymore until reset
	const Page* finalize();

	template <typename T>
	LUMIX_FORCE_INLINE void write(Instruction instruction, const T& val) {
		u8* ptr = alloc(sizeof(val) + sizeof(instruction));
		memcpy(ptr, &instruction, sizeof(instruction));
		memcpy(ptr + sizeof(instruction), &val, sizeof(val));
	}

	PageAllocator& m_allocator;
	Page* m_first = nullptr;
	Page* m_current = nullptr;
	bool m_executed = false;
	struct Cache {
		ProgramHandle program;
		BufferHandle index_buffer;
		BufferHandle indirect_buffer;
		u32 dirty = 0;
	};

	Cache m_cache;
};

// Sends the recorded commands to the gpu, call on the render thread. The stream must be reset before it's recorded to again.
void execute(CommandStream& stream);

template <typename F>
void CommandStream::pushLambda(const F& f) {
	u8* payload = pushFunction([](void* user_ptr){
		F* f = (F*)user_ptr;
		(*f)();
		f->~F();
	}, sizeof(F));
	new (NewPlaceholder(), payload) F(f);
}

} // namespace gpu

struct TransientSlice {
	gpu::BufferHandle buffer;
	u32 offset;
	u32 size;
	u8* ptr;
};

} // namespace Lumix
