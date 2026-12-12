#include "gpu.h"
#include "command_stream.h"
#include "core/page_allocator.h"
#include "core/array.h"
#include "core/hash.h"
#include "core/hash_map.h"
#include "core/job_system.h"
#include "core/log.h"
#include "core/math.h"
#include "core/stream.h"
#include "core/sync.h"
#include "core/os.h"
#include "core/profiler.h"
#include "core/string.h"
#ifdef _WIN32
	#include <intrin.h>
#endif

namespace Lumix {

namespace gpu {

u32 getSize(TextureFormat format, u32 w, u32 h) {
	switch (format) {
		case TextureFormat::BC1:
		case TextureFormat::BC4:
			return ((w + 3) / 4) * ((h + 3) / 4) * 8;
		case TextureFormat::BC2:
		case TextureFormat::BC3:
		case TextureFormat::BC5:
			return ((w + 3) / 4) * ((h + 3) / 4) * 16;
		case TextureFormat::R8: return w * h;
		case TextureFormat::RG8: return w * h * 2;
		case TextureFormat::R16:
		case TextureFormat::R16F: return w * h * 2;
		case TextureFormat::R32F: return w * h * 4;
		case TextureFormat::D32:
		case TextureFormat::D24S8:
		case TextureFormat::RGBA8:
		case TextureFormat::BGRA8:
		case TextureFormat::SRGB:
		case TextureFormat::SRGBA: return w * h * 4;
		case TextureFormat::RGBA16:
		case TextureFormat::RGBA16F:
		case TextureFormat::RG32F: return w * h * 8;
		case TextureFormat::RGBA32F: return w * h * 16;
		case TextureFormat::RGB32F: return w * h * 12;
		case TextureFormat::R11G11B10F: return w * h * 4;
		case TextureFormat::RG16:
		case TextureFormat::RG16F: return w * h * 4;
	}
	ASSERT(false);
	return 0;
}

u32 getBytesPerPixel(gpu::TextureFormat format) {
	switch (format) {
		case gpu::TextureFormat::R8:
			return 1;

		case gpu::TextureFormat::R16F:
		case gpu::TextureFormat::R16:
			return 2;
		case gpu::TextureFormat::SRGB:
			return 3;
		case gpu::TextureFormat::R11G11B10F:
		case gpu::TextureFormat::R32F:
		case gpu::TextureFormat::SRGBA:
		case gpu::TextureFormat::RGBA8:
			return 4;
		case gpu::TextureFormat::RGBA16:
		case gpu::TextureFormat::RGBA16F:
			return 8;
		case gpu::TextureFormat::RGBA32F:
			return 16;
		default:
			ASSERT(false);
			return 0;
	}
}


namespace {

struct GPUProfiler {
	struct Query {
		StaticString<32> name;
		QueryHandle handle;
		QueryHandle stats = INVALID_QUERY;
		u64 result;
		i64 profiler_link;
		bool is_end;
		bool is_frame;
	};

	GPUProfiler(IAllocator& allocator)
		: m_queries(allocator)
		, m_pool(allocator)
		, m_stats_pool(allocator)
	{}

	~GPUProfiler() {
		ASSERT(m_pool.empty());
		ASSERT(m_queries.empty());
	}

	u64 toCPUTimestamp(u64 gpu_timestamp) const {
		return u64(gpu_timestamp * (os::Timer::getFrequency() / double(getQueryFrequency()))) + m_gpu_to_cpu_offset;
	}

	void init() {
		PROFILE_FUNCTION();
		QueryHandle q = createQuery(QueryType::TIMESTAMP);
		queryTimestamp(q);
		const u64 cpu_timestamp = os::Timer::getRawTimestamp();

		u32 try_num = 0;
		while (!isQueryReady(q) && try_num < 10) {
			present();
			++try_num;
		}
		if (try_num == 10) {
			logError("Failed to get GPU timestamp, timings are unreliable.");
			m_gpu_to_cpu_offset = 0;
		}
		else {
			const u64 gpu_timestamp = getQueryResult(q);
			m_gpu_to_cpu_offset = cpu_timestamp - u64(gpu_timestamp * (os::Timer::getFrequency() / double(getQueryFrequency())));
			destroy(q);
		}
	}

	void clear() {
		for (const Query& q : m_queries) {
			if (!q.is_frame) destroy(q.handle);
		}
		m_queries.clear();

		for (const QueryHandle h : m_pool) destroy(h);
		m_pool.clear();

		if (m_stats_query) destroy(m_stats_query);
		m_stats_query = INVALID_QUERY;

		for (const QueryHandle h : m_stats_pool) destroy(h);
		m_stats_pool.clear();
	}

	QueryHandle allocQuery() {
		if (!m_pool.empty()) {
			const QueryHandle res = m_pool.back();
			m_pool.pop();
			return res;
		}
		return createQuery(QueryType::TIMESTAMP);
	}

	void beginBlock(const char* name, i64 profiler_link, bool stats) {
		jobs::MutexGuard lock(m_mutex);
		Query& q = m_queries.emplace();
		q.profiler_link = profiler_link;
		q.name = name;
		q.is_end = false;
		q.is_frame = false;
		q.handle = allocQuery();
		queryTimestamp(q.handle);
		if (stats) {
			ASSERT(m_stats_counter == 0); // nested counters are not supported
			if (!m_stats_pool.empty()) {
				m_stats_query = m_stats_pool.back();
				m_stats_pool.pop();
			}
			else {
				m_stats_query = createQuery(QueryType::STATS);
			}
			beginQuery(m_stats_query);
			m_stats_counter = 1;
			m_stats_name = name;
		}
		else if (m_stats_counter > 0) {
			++m_stats_counter;
		}
	}

	void endBlock() {
		jobs::MutexGuard lock(m_mutex);
		Query& q = m_queries.emplace();
		q.is_end = true;
		q.is_frame = false;
		q.handle = allocQuery();
		queryTimestamp(q.handle);
		if (m_stats_counter > 0) {
			--m_stats_counter;
			if (m_stats_counter == 0) {
				endQuery(m_stats_query);
				q.stats = m_stats_query;
				q.name = m_stats_name;
				m_stats_query = INVALID_QUERY;
			}
		}
	}

	void update() {
		PROFILE_FUNCTION();
		jobs::MutexGuard lock(m_mutex);
		i32 processed = 0;
		while (processed < m_queries.size()) {
			Query q = m_queries[processed];

			if (!isQueryReady(q.handle)) break;

			if (q.is_end) {
				if (q.stats && !isQueryReady(q.stats)) break;

				const u64 timestamp = toCPUTimestamp(getQueryResult(q.handle));
				if (q.stats) {
					const u64 primitives = getQueryResult(q.stats);
					profiler::gpuStats(primitives);
					m_frame_triangles += primitives;
					// a counter for each block with stats, e.g. the geometry pass and every shadow pass have their own, "GPU triangles" is the sum
					u32 counter_idx = 0;
					while (counter_idx < m_block_counters_count && m_block_counters[counter_idx].name != q.name.data) ++counter_idx;
					if (counter_idx == m_block_counters_count && m_block_counters_count < lengthOf(m_block_counters)) {
						BlockCounter& c = m_block_counters[m_block_counters_count++];
						c.name = q.name;
						c.counter = profiler::createCounter(StaticString<64>("GPU triangles: ", q.name.data), 0);
					}
					if (counter_idx < m_block_counters_count) profiler::pushCounter(m_block_counters[counter_idx].counter, (float)primitives);
					m_stats_pool.push(q.stats);
				}
				profiler::endGPUBlock(timestamp);
				// the block "frame" is the end of the frame. Blocks with stats that are not in it, e.g. passes of the game that run before it,
				// are counted in the frame that follows them
				const bool is_frame = m_open_blocks_count > 0 && m_open_blocks_count <= lengthOf(m_open_blocks) && m_open_blocks[m_open_blocks_count - 1] == "frame";
				if (m_open_blocks_count > 0) --m_open_blocks_count;
				if (is_frame) {
					static u32 triangles_counter = profiler::createCounter("GPU triangles", 0);
					profiler::pushCounter(triangles_counter, (float)m_frame_triangles);
					m_frame_triangles = 0;
				}
			}
			else {
				const u64 timestamp = toCPUTimestamp(getQueryResult(q.handle));
				profiler::beginGPUBlock(q.name, timestamp, q.profiler_link);
				if (m_open_blocks_count < lengthOf(m_open_blocks)) m_open_blocks[m_open_blocks_count] = q.name;
				++m_open_blocks_count;
			}
			m_pool.push(q.handle);
			++processed;
		}
		if (processed > 0) {
			m_queries.eraseRange(0, processed);
		}
	}

	Array<Query> m_queries;
	Array<QueryHandle> m_pool;
	Array<QueryHandle> m_stats_pool;
	jobs::Mutex m_mutex;
	i64 m_gpu_to_cpu_offset = 0;
	u32 m_stats_counter = 0;
	QueryHandle m_stats_query = INVALID_QUERY;
	StaticString<32> m_stats_name;	// of the block with stats that is being recorded
	struct BlockCounter {
		StaticString<32> name;
		u32 counter;
	};
	BlockCounter m_block_counters[16];
	u32 m_block_counters_count = 0;
	StaticString<32> m_open_blocks[32];	// names of the GPU blocks the profiler has begun and not ended, see update()
	u32 m_open_blocks_count = 0;
	u64 m_frame_triangles = 0;		// primitives of the blocks with stats of the frame processed so far
	bool m_frame_open = false;		// the block "frame" is begun and not ended
	bool m_initialized = false;
};

GPUProfiler* g_profiler = nullptr;

} // anonymous namespace

void initProfiler() {
	ASSERT(!g_profiler);
	// created before init(), which presents
	g_profiler = LUMIX_NEW(getAllocator(), GPUProfiler)(getAllocator());
	g_profiler->init();
	g_profiler->m_initialized = true;
	g_profiler->beginBlock("frame", 0, false);
	g_profiler->m_frame_open = true;
}

void profilerBeforePresent() {
	if (!g_profiler || !g_profiler->m_frame_open) return;
	g_profiler->endBlock();
	g_profiler->m_frame_open = false;
}

void profilerAfterPresent() {
	if (!g_profiler) return;
	g_profiler->update();
	if (g_profiler->m_initialized) {
		g_profiler->beginBlock("frame", 0, false);
		g_profiler->m_frame_open = true;
	}
}

void shutdownProfiler() {
	if (!g_profiler) return;
	g_profiler->clear();
	LUMIX_DELETE(getAllocator(), g_profiler);
	g_profiler = nullptr;
}

void beginProfileBlock(const char* name, i64 link, bool stats) {
	pushDebugGroup(name);
	if (g_profiler) g_profiler->beginBlock(name, link, stats);
}

void endProfileBlock() {
	if (g_profiler) g_profiler->endBlock();
	popDebugGroup();
}

CommandStream::~CommandStream() {
	ASSERT(m_executed || !m_first || (!m_first->header.next && m_first->header.size == 0));
	while (m_first) {
		Page* next = m_first->header.next;
		m_allocator.deallocate(m_first);
		m_first = next;
	}
}

CommandStream::CommandStream(CommandStream&& rhs)
	: m_allocator(rhs.m_allocator)
{
	m_first = rhs.m_first;
	m_current = rhs.m_current;
	rhs.m_first = rhs.m_current = nullptr;
}

CommandStream::CommandStream(PageAllocator& allocator)
	: m_allocator(allocator)
{
	m_first = new (NewPlaceholder(), m_allocator.allocate()) Page;
	m_current = m_first;
}

void CommandStream::bindShaderBuffers(Span<BufferHandle> buffers, Span<const u32> strides) {
	cmd::BindShaderBuffers data;
	ASSERT(buffers.length() == lengthOf(data.buffers) && strides.length() == buffers.length());
	memcpy(data.buffers, buffers.begin(), buffers.length() * sizeof(buffers[0]));
	memcpy(data.strides, strides.begin(), strides.length() * sizeof(strides[0]));
	write(Instruction::BIND_SHADER_BUFFER, data);
}

void CommandStream::destroy(TextureHandle texture) {
	if (texture) write(Instruction::DESTROY_TEXTURE, texture);
}

void CommandStream::destroy(ProgramHandle program) {
	if (program) write(Instruction::DESTROY_PROGRAM, program);
}

void CommandStream::destroy(BufferHandle buffer) {
	if (buffer) write(Instruction::DESTROY_BUFFER, buffer);
}

void CommandStream::readTexture(TextureHandle texture, TextureReadCallback callback) {
	cmd::ReadTexture data = { texture, callback };
	write(Instruction::READ_TEXTURE, data);
}

void CommandStream::readBuffer(BufferHandle buffer, u32 offset, u32 size, BufferReadCallback callback) {
	cmd::ReadBuffer data = { buffer, offset, size, callback };
	write(Instruction::READ_BUFFER, data);
}

void CommandStream::copy(BufferHandle dst, TextureHandle src) {
	cmd::CopyTextureToBuffer data = { dst, src };
	write(Instruction::COPY_TEXTURE_TO_BUFFER, data);
}

void CommandStream::copy(TextureHandle dst, TextureHandle src, u32 dst_x, u32 dst_y) {
	cmd::CopyTexture data = {dst, src, dst_x, dst_y};
	write(Instruction::COPY_TEXTURE, data);
}

void CommandStream::copy(BufferHandle dst, BufferHandle src, u32 dst_offset, u32 src_offset, u32 size) {
	cmd::CopyBuffer data = {dst, src, dst_offset, src_offset, size};
	write(Instruction::COPY_BUFFER, data);
}

void CommandStream::dispatch(u32 num_groups_x, u32 num_groups_y, u32 num_groups_z) {
	submitCached();
	const IVec3 v(num_groups_x, num_groups_y, num_groups_z);
	write(Instruction::DISPATCH, v);
}

void CommandStream::dispatchIndirect(u32 indirect_buffer_offset) {
	submitCached();
	write(Instruction::DISPATCH_INDIRECT, indirect_buffer_offset);
}

void CommandStream::merge(CommandStream& rhs) {
	ASSERT(&m_allocator == &rhs.m_allocator);
	ASSERT(!m_executed);
	ASSERT(!rhs.m_executed);

	const Instruction end_instr = Instruction::END;
	memcpy(m_current->data + m_current->header.size, &end_instr, sizeof(end_instr));
	m_current->header.next = rhs.m_first;
	m_current = rhs.m_current;
	rhs.m_first = rhs.m_current = nullptr;
}

u8* CommandStream::alloc(u32 size) {
	u32 start = m_current->header.size;
	if (start + size > sizeof(m_current->data) - sizeof(Instruction)) {
		const Instruction end_instr = Instruction::END;
		memcpy(m_current->data + m_current->header.size, &end_instr, sizeof(end_instr));

		Page* new_page = new (NewPlaceholder(), m_allocator.allocate()) Page;
		m_current->header.next = new_page;
		m_current = new_page;
		start = 0;
		ASSERT(size < sizeof(m_current->data));
	}
	m_current->header.size += size;
	return m_current->data + start;
}

#define WRITE(val) memcpy(data, &val, sizeof(val)); data += sizeof(val);
#define WRITE_CONST(v) do { auto val = v; memcpy(data, &val, sizeof(val)); data += sizeof(val); } while(false)
#define WRITE_ARRAY(val, count) memcpy(data, val, sizeof(val[0]) * count); data += sizeof(val[0]) * count;

void CommandStream::createBuffer(BufferHandle buffer, BufferFlags flags, size_t size, const void* ptr, const char* debug_name) {
	cmd::CreateBuffer desc = {buffer, flags, size, ptr};
	const u32 len = stringLength(debug_name) + 1;
	u8* data = alloc(sizeof(Instruction) + sizeof(desc) + len + sizeof(len));
	WRITE_CONST(Instruction::CREATE_BUFFER);
	WRITE(desc);
	WRITE(len);
	WRITE_ARRAY(debug_name, len);
}

void CommandStream::createTexture(TextureHandle handle, u32 w, u32 h, u32 depth, TextureFormat format, TextureFlags flags, const char* debug_name) {
	ASSERT(debug_name);
	cmd::CreateTexture desc = {handle, w, h, depth, format, flags};
	const u32 len = stringLength(debug_name) + 1;
	u8* data = alloc(sizeof(Instruction) + sizeof(desc) + len + sizeof(len));
	ASSERT(w < 64*1024);
	ASSERT(h < 64*1024);
	WRITE_CONST(Instruction::CREATE_TEXTURE);
	WRITE(desc);
	WRITE(len);
	WRITE_ARRAY(debug_name, len);
}

void CommandStream::setDebugName(TextureHandle texture, const char* debug_name) {
	const u32 len = stringLength(debug_name) + 1;
	u8* data = alloc(sizeof(Instruction) + sizeof(texture) + len + sizeof(len));
	WRITE_CONST(Instruction::SET_TEXTURE_DEBUG_NAME);
	WRITE(texture);
	WRITE(len);
	WRITE_ARRAY(debug_name, len);
}

void CommandStream::createProgram(ProgramHandle prog
	, StateFlags state
	, PrimitiveType primitive_type
	, const char* src
	, ShaderType type
	, const char** prefixes
	, u32 prefixes_count
	, const char* name
) {
	cmd::CreateProgram* data = LUMIX_NEW(getAllocator(), cmd::CreateProgram)(getAllocator());
	data->program = prog;
	data->state = state;
	data->primitive_type = primitive_type;
	data->type = type;
	data->source = R"#(
		#define TextureHandle int
		#define RWTextureHandle int
		#define TextureCubeArrayHandle int
		#define BufferHandle uint
		#define RWBufferHandle uint

		Texture2D<float4> bindless_textures[] : register(t0, space1);
		TextureCubeArray bindless_cube_arrays[] : register(t0, space2);
		Texture2DArray bindless_2D_arrays[] : register(t0, space3);
		TextureCube bindless_cubemaps[] : register(t0, space4);
		ByteAddressBuffer bindless_buffers[] : register(t0, space5);
		RWTexture2D<float4> bindless_rw_textures[] : register(u0, space0);
		RWByteAddressBuffer bindless_rw_buffers[] : register(u0, space1);
		globallycoherent RWByteAddressBuffer bindless_coherent_buffers[] : register(u0, space2);
		ByteAddressBuffer b_material : register(t5);

		SamplerState LinearSamplerClamp : register(s0);
		SamplerState LinearSampler : register(s1);
		SamplerState NearestSamplerClamp : register(s2);
		SamplerState NearestSampler : register(s3);

		#define sampleCubeBindlessLod(sampler, index, uv, lod) bindless_cubemaps[index].Sample((sampler), (uv), (lod))
		#define sampleCubeBindless(sampler, index, uv) bindless_cubemaps[index].Sample((sampler), (uv))
		#define sampleBindless(sampler, index, uv) bindless_textures[index].Sample((sampler), (uv))
		#define sampleBindlessLod(sampler, index, uv, lod) bindless_textures[index].SampleLevel((sampler), (uv), (lod))
		#define sampleBindlessOffset(sampler, index, uv, offset) bindless_textures[index].Sample((sampler), (uv), (offset))
		#define sampleBindlessLodOffset(sampler, index, uv, lod, offset) bindless_textures[index].SampleLevel((sampler), (uv), (lod), (offset))
		#define sampleCubeArrayBindlessLod(sampler, index, uv, lod) bindless_cube_arrays[index].SampleLevel((sampler), (uv), (lod))
	)#";
	for (u32 i = 0; i < prefixes_count; ++i) {
		data->source.append(prefixes[i], "\n");
	}
	data->source.append(src);
	data->name = name;
	write(Instruction::CREATE_PROGRAM, data);
}

void CommandStream::pushDebugGroup(const char* msg) {
	write(Instruction::PUSH_DEBUG_GROUP, msg);
}

void CommandStream::createTextureView(TextureHandle view, TextureHandle texture, u32 layer, u32 mip) {
	cmd::CreateTextureView data = {view, texture, layer, mip};
	write(Instruction::CREATE_TEXTURE_VIEW, data);
}

void CommandStream::captureFrame() {
	u8* data = alloc(sizeof(Instruction));
	WRITE_CONST(Instruction::CAPTURE_FRAME);
}

void CommandStream::beginProfileBlock(const char* name, i64 link, bool stats) {
	const u32 len = stringLength(name) + 1;
	u8* data = alloc(sizeof(Instruction) + sizeof(link) + sizeof(stats) + sizeof(len) + len);
	WRITE_CONST(Instruction::BEGIN_PROFILE_BLOCK);
	WRITE(link);
	WRITE(stats);
	WRITE(len);
	WRITE_ARRAY(name, len);
}

void CommandStream::endProfileBlock() {
	u8* data = alloc(sizeof(Instruction));
	WRITE_CONST(Instruction::END_PROFILE_BLOCK);
}

void CommandStream::popDebugGroup() {
	u8* data = alloc(sizeof(Instruction));
	WRITE_CONST(Instruction::POP_DEBUG_GROUP);
}

void CommandStream::clear(ClearFlags flags, const float* color, float depth) {
	const cmd::Clear data = { flags, Vec4(color[0], color[1], color[2], color[3]), depth };
	write(Instruction::CLEAR, data);
}

void CommandStream::bindIndexBuffer(BufferHandle buffer) {
	m_cache.index_buffer = buffer;
	m_cache.dirty |= cmd::Dirty::INDEX_BUFFER;
}

void CommandStream::requestDisassembly(ProgramHandle program) {
	write(Instruction::REQUEST_DISASSEMBLY, program);
}

void CommandStream::useProgram(ProgramHandle program) {
	m_cache.program = program;
	m_cache.dirty |= cmd::Dirty::PROGRAM;
}

void CommandStream::setCurrentWindow(void* window_handle) {
	write(Instruction::SET_CURRENT_WINDOW, window_handle);
}

void CommandStream::scissor(u32 x,u32 y,u32 w,u32 h) {
	IVec4 vec(x, y, w, h);
	write(Instruction::SCISSOR, vec);
}

void CommandStream::drawIndexed(u32 offset, u32 count, DataType type) {
	submitCached();
	const cmd::DrawIndexed data = { offset, count, type };
	write(Instruction::DRAW_INDEXED, data);
}

void CommandStream::drawIndexedInstanced(u32 indices_count, u32 instances_count, DataType index_type) {
	submitCached();
	const cmd::DrawIndexedInstanced data = { indices_count, instances_count, index_type };
	write(Instruction::DRAW_INDEXED_INSTANCED, data);
}

void CommandStream::bindIndirectBuffer(BufferHandle buffer) {
	m_cache.indirect_buffer = buffer;
	m_cache.dirty |= cmd::Dirty::INDIRECT_BUFFER;
}

void CommandStream::drawIndirect(DataType index_type, u32 indirect_buffer_offset, u32 count) {
	submitCached();
	cmd::DrawIndirect data = { index_type, indirect_buffer_offset, count };
	write(Instruction::DRAW_INDIRECT, data);
}

void CommandStream::drawIndirectCount(DataType index_type, u32 indirect_buffer_offset, BufferHandle count_buffer, u32 count_buffer_offset, u32 max_count) {
	submitCached();
	cmd::DrawIndirectCount data = { index_type, indirect_buffer_offset, count_buffer, count_buffer_offset, max_count };
	write(Instruction::DRAW_INDIRECT_COUNT, data);
}

void CommandStream::barrier(TextureHandle texture, BarrierType type) {
	cmd::TextureBarrier data = {texture, type};
	write(Instruction::TEXTURE_BARRIER, data);
}

void CommandStream::barrier(BufferHandle buffer, BarrierType type) {
	cmd::BufferBarrier data = {buffer, type};
	write(Instruction::BUFFER_BARRIER, data);
}

void CommandStream::uavBarrier() {
	u8* data = alloc(sizeof(Instruction));
	WRITE_CONST(Instruction::UAV_BARRIER);
}

void CommandStream::drawArraysInstanced(u32 indices_count, u32 instances_count) {
	submitCached();
	const cmd::DrawArraysInstanced data = { indices_count, instances_count };
	write(Instruction::DRAW_ARRAYS_INSTANCED, data);
}

void CommandStream::bindUniformBuffer(u32 ub_index, BufferHandle buffer, u32 offset, u32 size) {
	const cmd::BindUniformBuffer data = { ub_index, buffer, offset, size };
	write(Instruction::BIND_UNIFORM_BUFFER, data);
}

void CommandStream::setFramebufferCube(TextureHandle cube, u32 face, u32 mip) {
	cmd::SetFramebufferCube data = {cube, face, mip};
	write(Instruction::SET_FRAMEBUFFER_CUBE, data);
}

void CommandStream::setFramebuffer(const TextureHandle* attachments, u32 num, TextureHandle ds, FramebufferFlags flags) {
	u8* data = alloc(sizeof(Instruction) + sizeof(TextureHandle) * (num + 1) + sizeof(u32) + sizeof(FramebufferFlags));

	WRITE_CONST(Instruction::SET_FRAMEBUFFER);
	WRITE(num);
	WRITE(ds);
	WRITE(flags);
	WRITE_ARRAY(attachments, num);
}

u8* CommandStream::pushFunction(void (*func)(void*), u32 payload_size) {
	u8* data = alloc(sizeof(Instruction) + sizeof(payload_size) + sizeof(func) + payload_size);
	WRITE_CONST(Instruction::FUNCTION);
	WRITE(payload_size);
	WRITE(func);
	return data;
}

#undef WRITE
#undef WRITE_CONST
#undef WRITE_ARRAY

void CommandStream::viewport(u32 x, u32 y, u32 w, u32 h) {
	const IVec4 data(x, y, w, h);
	write(Instruction::VIEWPORT, data);
}

void CommandStream::update(TextureHandle texture, u32 mip, u32 x, u32 y, u32 z, u32 w, u32 h, TextureFormat format, const void* buf, u32 size) {
	cmd::UpdateTexture data = {texture, mip, x, y, z, w, h, format, buf, size};
	write(Instruction::UPDATE_TEXTURE, data);
}

void CommandStream::update(BufferHandle buffer, const void* data, size_t size) {
	cmd::UpdateBuffer tmp = {buffer, data, size};
	write(Instruction::UPDATE_BUFFER, tmp);
}

Drawcall& CommandStream::draw() {
	submitCached();
	u8* data = alloc(sizeof(Instruction) + sizeof(Drawcall));
	const Instruction instr = Instruction::DRAW;
	memcpy(data, &instr, sizeof(instr));
	return *reinterpret_cast<Drawcall*>(data + sizeof(Instruction));
}

void CommandStream::drawArrays(u32 offset, u32 count) {
	submitCached();
	cmd::DrawArrays data = { offset, count };
	write(Instruction::DRAW_ARRAYS, data);
}

void CommandStream::freeMemory(void* ptr, IAllocator& allocator) {
	cmd::FreeMemory data = { ptr, &allocator };
	write(Instruction::FREE_MEMORY, data);
}

void CommandStream::freeAlignedMemory(void* ptr, IAllocator& allocator) {
	cmd::FreeMemory data = { ptr, &allocator };
	write(Instruction::FREE_ALIGNED_MEMORY, data);
}

void CommandStream::reset() {
	while (m_first) {
		Page* next = m_first->header.next;
		m_allocator.deallocate(m_first);
		m_first = next;
	}
	m_first = new (NewPlaceholder(), m_allocator.allocate()) Page;

	m_current = m_first;
	m_executed = false;
}

void CommandStream::submitCached() {
	const u32 dirty = m_cache.dirty;
	if (dirty == 0) return;

	m_cache.dirty = 0;
	#ifdef _WIN32
		const u32 count = __popcnt(dirty);
	#else
		const u32 count = __builtin_popcount (dirty);
	#endif
	u8* ptr = alloc(sizeof(Instruction) + sizeof(dirty) + count * sizeof(u32));
	Instruction instr = Instruction::DIRTY_CACHE;
	#define WRITE(V) do { memcpy(ptr, &V, sizeof(V)); ptr += sizeof(V); } while(false)
	WRITE(instr);
	WRITE(dirty);
	if (dirty & cmd::Dirty::PROGRAM) WRITE(m_cache.program);
	if (dirty & cmd::Dirty::INDEX_BUFFER) WRITE(m_cache.index_buffer);
	if (dirty & cmd::Dirty::INDIRECT_BUFFER) WRITE(m_cache.indirect_buffer);
	#undef WRITE
}

const CommandStream::Page* CommandStream::finalize() {
	ASSERT(!m_executed);
	const Instruction end_instr = Instruction::END;
	memcpy(m_current->data + m_current->header.size, &end_instr, sizeof(end_instr));
	m_executed = true;
	return m_first;
}

} // namespace gpu

} // namespace Lumix
