#pragma once

#include "engine/lumix.h"

#include "core/array.h"
#include "core/job_system.h"
#include "core/span.h"
#include "core/sync.h"
#include "renderer/gpu/gpu.h"
#include "renderer/mesh_clusters.h"
#include "renderer/range_allocator.h"

namespace Lumix {

namespace gpu { struct CommandStream; }
struct ClusterStreamer;
struct Model;
struct Renderer;

// MeshPages in the memory of a loaded model file, for ClusterStream::init.
struct MeshPagesView {
	const MeshPageFile* pages = nullptr;
	u32 page_count = 0;
	const u32* parents = nullptr;	// edge_count each
	const u32* children = nullptr;
	u32 edge_count = 0;
};

// The tables and page residency of a model's cluster DAG. The tables (clusters, levels, headers, groups) are always resident in the shared cluster data buffer;
// the payload of the groups (vertex streams and indices) is paged in and out.
// Invariant: a group is loaded only if the groups of its parents (the groups whose clusters were refined from it) are loaded, otherwise both the group and the
// coarser clusters would be drawn. So a page loads after its parent pages and unloads only if no loaded page needs it. Permanent pages never unload.
struct ClusterStream {
	static constexpr u32 NONE = 0xffFFffFFu;

	struct Group {
		u32 page;
		u32 stream_offset;
		u32 index_count;
	};

	struct Page {
		enum class State : u8 {
			UNLOADED,
			READING,	// the file read is in flight
			STAGED,		// read, waiting for its parents or for room in the buffer
			LOADED
		};

		u32 first_group = 0;
		u32 group_count = 0;
		u32 stream_bytes = 0;
		u32 index_count = 0;
		u32 pool_offset = 0;	// of the payload in the cluster data buffer, if LOADED
		u32 loaded_frame = 0;
		u32 last_used = 0;		// frame stamp of its last draw (0: never)
		u32 wanted_frame = 0;
		u32 requested = 0;		// stamp of the last feedback that needed it while not loaded (0: never)
		u32 read_failed = 0;	// stamp of the last failed read (0: never), the page is not requested again for a while
		u32 priority = 0;		// MeshPageFile::priority: read earlier, unloaded later
		u32 parent_first = 0;	// in page_parents
		u32 parent_count = 0;
		u32 child_first = 0;	// in page_children
		u32 child_count = 0;
		u64 file_offset = 0;
		u8* read_data = nullptr;	// the payload iff STAGED, owned by the stream
		State state = State::UNLOADED;
		bool pending = false;	// in ClusterStreamer::m_pending
		bool permanent = false;

		bool isLoaded() const { return state == State::LOADED; }
		u32 fileBytes() const { return (stream_bytes + index_count + 15) & ~15u; }
		u32 gpuBytes() const { return (stream_bytes + index_count * 2 + 15) & ~15u; }
	};

	explicit ClusterStream(IAllocator& allocator);

	// Copies what is needed to load pages, loads nothing. Allocates the page ids of the feedback buffer (global_base).
	bool init(const MeshClusterGPU* cluster_array, u32 clusters, const MeshLodGPU* lod_array, u32 lods_count, const MeshGroupFile* group_array, u32 group_count
		, const MeshPagesView& page_data, u32 stream_size, ClusterStreamer& streamer);
	// Uploads the always-resident cluster/LOD/header table and group table to the shared cluster data pool.
	bool uploadTables(ClusterStreamer& streamer, const MeshClusterGPU* clusters, const MeshClusterVertexGPU* headers);
	u32 firstMissingParentPage(u32 page) const;	// NONE if all are loaded
	void markParentPagesWanted(u32 page, u32 stamp);	// so they are not evicted in this frame
	bool canEvict(u32 page) const;
	// The parents must be loaded. `data` is the payload (Page::fileBytes), false if there is no room. `can_reclaim`: other pages may be evicted to make room
	// (not when the streamer itself loads, it holds the lock).
	bool loadPage(ClusterStreamer& streamer, u32 page, u32 stamp, bool can_reclaim, const u8* data);
	void dropReadData(u32 page);
	// `immediate`: the range is reusable at once, see ClusterStreamer::freeData
	void evictPage(ClusterStreamer& streamer, u32 page, bool immediate = false);
	// frees tables, loaded pages, and staged reads
	void release(ClusterStreamer& streamer);
	// recomputes MeshGroupGPU::LOADED/UNREFINED and MeshLodGPU::UNREFINED_FLAG, uploads changed ranges (if the tables are uploaded)
	void syncTables(ClusterStreamer& streamer, u32 dirty_first = NONE, u32 dirty_count = 0);
	bool isGroupLoaded(u32 group) const { return pages[groups[group].page].isLoaded(); }
	bool isGroupUnrefined(u32 group) const;	// a cluster has children that are not loaded
	u32 addressFlags(u32 group) const;
	u32 clusterCount() const { return (u32)cluster_refined.size(); }
	u32 lodCount() const { return (u32)lods.size(); }

	IAllocator& allocator;
	Array<Group> groups;
	Array<u32> page_parents, page_children;
	Array<Page> pages;
	Array<MeshGroupGPU> addresses;		// the table of groups, uploaded to group_table_offset
	Array<MeshLodGPU> lods;
	Array<u32> cluster_refined;			// MeshClusterGPU::refined_group of each cluster
	u32 global_base = NONE;				// the first page id in the feedback buffer
	u64 generation = 0;					// unique among registered streams (ClusterStreamer::registerStream), tells apart streams at the same address
	u32 feedback_from = 0;				// feedback before this stamp is ignored: page ids are reused, stale bits can still be in flight
	u32 table_offset = NONE;			// clusters, levels, and 16-byte aligned headers in the cluster data buffer
	u32 table_size = 0;
	u32 group_table_offset = NONE;		// MeshGroupGPU[] in the cluster data buffer, NONE until uploaded
	u32 streamed_bytes = 0;				// of the loaded pages that are not permanent
	u32 staged_bytes = 0;				// of the read payloads that are not uploaded yet
	Model* owner = nullptr;				// reads the pages from its file, set when the stream is complete

	u32 leaf_cluster_count = 0;
	u32 voxel_cluster_count = 0;
	u32 voxel_brick_count = 0;
	u32 voxel_count = 0;
	float voxel_min_size = 0.f;
};

// Owns the shared GPU cluster data pool, shared culling scratch buffer, and page streaming state.
struct LUMIX_RENDERER_API ClusterStreamer {
	static constexpr u32 DATA_POOL_SIZE = 256 * 1024 * 1024;
	static constexpr u32 DATA_ALIGN = 16;
	static constexpr u32 DATA_FREE_DELAY = 4;				// frames
	static constexpr u32 SCRATCH_CAPACITY = 3 << 20;		// u32 in the scratch buffer of the culling of trees (12 MB)

	static constexpr u32 STREAM_MAX_GROUPS = 1 << 20;		// pages with ids in the feedback buffer, 128 KB (1 bit each)
	static constexpr u32 STREAM_LOADS_PER_FRAME = 16;		// pages uploaded to the buffer of cluster data in a frame
	static constexpr u32 STREAM_READS_IN_FLIGHT = 64;		// pages that are being read from the files
	static constexpr u32 STREAM_RETRY_FRAMES = 120;			// frames before retrying a failed read
	static constexpr u32 STREAM_READBACK_PERIOD = 1;		// frames
	static constexpr u32 STREAM_REQUEST_FRAMES = 16;		// frames a GPU request stays active
	static constexpr u32 STREAM_MIN_RESIDENCY = 30;			// frames a loaded page stays unless nothing else can be evicted
	static constexpr u64 STREAM_BUDGET = 96ull << 20;
	static constexpr u64 STREAM_STAGING_BYTES = 64ull << 20;
	static constexpr u64 STREAM_HEADROOM = 32ull << 20;

	ClusterStreamer(Renderer& renderer, IAllocator& allocator);
	void destroy(gpu::CommandStream& stream);

	// Shared GPU cluster data pool (ranges are DATA_ALIGN-aligned, freed ranges are reused after DATA_FREE_DELAY frames).
	bool allocData(const void* data, u32 size, u32& offset);
	bool allocRange(u32 size, u32& offset, bool reclaim = true);
	void freeData(u32 offset, u32 size, bool immediate = false);
	void updateData(u32 offset, const void* data, u32 size);

	gpu::BufferHandle getDataBuffer() const { return m_data_buffer; }
	gpu::BufferHandle getScratchBuffer();
	u32 getScratchCapacity() const { return SCRATCH_CAPACITY; }

	// Page streaming lifecycle.
	u32 allocStreamIds(u32 count);
	void registerStream(ClusterStream* stream);
	void unregisterStream(ClusterStream* stream);
	void onPageRead(ClusterStream* stream, u64 generation, u32 page_index, Span<const u8> data, bool success);
	gpu::BufferHandle getFeedbackBuffer() const { return m_feedback_buffer; }
	u32 getFeedbackCapacity() const { return m_feedback_buffer ? STREAM_MAX_GROUPS : 0; }
	void update();

private:
	struct PendingRange {
		u32 offset;
		u32 size;
		u32 frame;
	};
	struct StreamRef {
		ClusterStream* stream;
		u32 page;
	};

	void releaseDataRange(u32 offset, u32 size);
	bool tryAllocRange(u32 size, u32& offset);
	u32 getLargestFreeRange();
	void flushPendingData();
	bool reclaimData(u32 size);
	u64 getDataFreeBytes();

	void onFeedback(Span<const u8> data);
	u64 getStagedBytes() const;
	bool requestPage(ClusterStream& stream, u32 page_index, u32 stamp);
	void sortStreamRefs(Array<StreamRef>& refs);
	void uploadReadPages(u32 stamp);
	bool evictLeastRecentlyUsedPage(u32 stamp, bool emergency);
	bool makeStreamRoom(u32 bytes, u32 stamp);
	void processFeedback(u32 stamp);

	Renderer& m_renderer;
	IAllocator& m_allocator;

	jobs::Mutex m_data_mutex;
	gpu::BufferHandle m_data_buffer = gpu::INVALID_BUFFER;
	gpu::BufferHandle m_scratch_buffer = gpu::INVALID_BUFFER;
	Array<RangeAllocator::Range> m_data_free;
	Array<PendingRange> m_data_pending;

	jobs::Mutex m_stream_mutex;
	Array<ClusterStream*> m_streams;
	RangeAllocator m_id_ranges;
	Array<StreamRef> m_pending;
	Array<StreamRef> m_ready;
	u64 m_generation = 0;
	u32 m_reads = 0;
	u32 m_loads = 0;
	u32 m_evictions = 0;
	gpu::BufferHandle m_feedback_buffer = gpu::INVALID_BUFFER;
	Mutex m_feedback_mutex;
	Array<u8> m_feedback_incoming;
	Array<u8> m_feedback_local;
};

} // namespace Lumix
