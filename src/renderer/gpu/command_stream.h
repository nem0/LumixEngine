#pragma once

// Private to renderer/gpu: the binary format of CommandStream (written by command_stream.cpp, read by each backend's execute()),
// plus the backend functions and profiler hooks shared between gpu.cpp and the backends.

#include "core/page_allocator.h"
#include "core/math.h"
#include "core/string.h"
#include "gpu.h"

namespace Lumix::gpu {

struct CommandStream::Page {
	struct Header {
		Page* next = nullptr;
		u32 size = 0;
	};
	u8 data[4096 - sizeof(Header)];
	Header header;
};

static_assert(sizeof(CommandStream::Page) == PageAllocator::PAGE_SIZE);

enum class Instruction : u8 {
	END,
	DRAW,
	SCISSOR,
	DRAW_INDEXED,
	CLEAR,
	VIEWPORT,
	BIND_UNIFORM_BUFFER,
	SET_FRAMEBUFFER,
	SET_FRAMEBUFFER_CUBE,
	SET_CURRENT_WINDOW,
	CREATE_PROGRAM,
	REQUEST_DISASSEMBLY,
	DRAW_ARRAYS,
	PUSH_DEBUG_GROUP,
	POP_DEBUG_GROUP,
	DRAW_ARRAYS_INSTANCED,
	DRAW_INDEXED_INSTANCED,
	UAV_BARRIER,
	TEXTURE_BARRIER,
	BUFFER_BARRIER,
	DRAW_INDIRECT,
	DRAW_INDIRECT_COUNT,
	BIND_SHADER_BUFFER,
	DISPATCH,
	DISPATCH_INDIRECT,
	CREATE_BUFFER,
	CREATE_TEXTURE,
	COPY_TEXTURE,
	COPY_TEXTURE_TO_BUFFER,
	COPY_BUFFER,
	DESTROY_TEXTURE,
	DESTROY_BUFFER,
	DESTROY_PROGRAM,
	UPDATE_TEXTURE,
	UPDATE_BUFFER,
	FREE_MEMORY,
	FREE_ALIGNED_MEMORY,
	CAPTURE_FRAME,
	CREATE_TEXTURE_VIEW,
	DIRTY_CACHE,
	FUNCTION,
	SET_TEXTURE_DEBUG_NAME,
	READ_TEXTURE,
	READ_BUFFER,
	BEGIN_PROFILE_BLOCK,
	END_PROFILE_BLOCK
};

// payloads of the instructions
namespace cmd {

namespace Dirty {
	enum : u32 {
		PROGRAM = 0b11 << 2,
		INDEX_BUFFER = 0b11 << 4,
		INDIRECT_BUFFER = 0b11 << 6,
	};
}

struct UpdateBuffer {
	BufferHandle buffer;
	const void* data;
	size_t size;
};

struct UpdateTexture {
	TextureHandle texture;
	u32 mip;
	u32 x;
	u32 y;
	u32 z;
	u32 w;
	u32 h;
	TextureFormat format;
	const void* buf;
	u32 size;
};

struct SetFramebufferCube {
	TextureHandle cube;
	u32 face;
	u32 mip;
};

struct BindUniformBuffer {
	u32 ub_index;
	BufferHandle buffer;
	size_t offset;
	size_t size;
};

struct CreateTextureView {
	TextureHandle view;
	TextureHandle texture;
	u32 layer;
	u32 mip;
};

struct DrawIndexed {
	u32 offset;
	u32 count;
	DataType type;
};

struct DrawIndexedInstanced {
	u32 indices_count;
	u32 instances_count;
	DataType index_type;
};

struct TextureBarrier {
	TextureHandle texture;
	BarrierType type;
};

struct BufferBarrier {
	BufferHandle buffer;
	BarrierType type;
};

struct DrawIndirect {
	DataType index_type;
	u32 indirect_buffer_offset;
	u32 count;
};

struct DrawIndirectCount {
	DataType index_type;
	u32 indirect_buffer_offset;
	BufferHandle count_buffer;
	u32 count_buffer_offset;
	u32 max_count;
};

struct ReadTexture {
	TextureHandle texture;
	TextureReadCallback callback;
};

struct ReadBuffer {
	BufferHandle buffer;
	u32 offset;
	u32 size;
	BufferReadCallback callback;
};

struct CopyTexture {
	TextureHandle dst;
	TextureHandle src;
	u32 dst_x;
	u32 dst_y;
};

struct CopyTextureToBuffer {
	BufferHandle dst;
	TextureHandle src;
};

struct CopyBuffer {
	BufferHandle dst;
	BufferHandle src;
	u32 dst_offset;
	u32 src_offset;
	u32 size;
};

// followed by u32 length of the debug name and the debug name, including the terminating zero
struct CreateBuffer {
	BufferHandle buffer;
	BufferFlags flags;
	size_t size;
	const void* data;
};

// followed by u32 length of the debug name and the debug name, including the terminating zero
struct CreateTexture {
	TextureHandle handle;
	u32 w;
	u32 h;
	u32 depth;
	TextureFormat format;
	TextureFlags flags;
};

struct Clear {
	ClearFlags flags;
	Vec4 color;
	float depth;
};

struct DrawArrays {
	u32 offset;
	u32 count;
};

struct DrawArraysInstanced {
	u32 indices_count;
	u32 instances_count;
};

struct FreeMemory {
	void* ptr;
	IAllocator* allocator;
};

struct BindShaderBuffers {
	BufferHandle buffers[6];
	u32 strides[6];
};

// the stream contains a pointer to this, allocated with gpu::getAllocator(), executor deletes it
struct CreateProgram {
	CreateProgram(IAllocator& allocator)
		: source(allocator)
		, name(allocator)
	{}

	ProgramHandle program;
	StateFlags state;
	PrimitiveType primitive_type = PrimitiveType::NONE;
	ShaderType type;
	String source;
	String name;
};

} // namespace cmd

// GPU profiler, see gpu.cpp
void initProfiler();
// the profiler measures each frame as the block "frame", from one present to the next
void profilerBeforePresent();
// reports the finished blocks to the core profiler
void profilerAfterPresent();
void shutdownProfiler();

// Implemented by each backend
QueryHandle createQuery(QueryType type);
void destroy(QueryHandle query);
void queryTimestamp(QueryHandle query);
void beginQuery(QueryHandle query);
void endQuery(QueryHandle query);
u64 getQueryResult(QueryHandle query);
u64 getQueryFrequency();
bool isQueryReady(QueryHandle query);

void pushDebugGroup(const char* msg);
void popDebugGroup();

} // namespace Lumix::gpu
