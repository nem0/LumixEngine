#pragma once

// Clusters of meshes (virtualized geometry). A mesh is a DAG of clusters of up to 128 triangles: the finest level has every triangle of the mesh, each coarser level
// simplifies groups of clusters of the level below. The culling (cluster_cull.hlsl) draws a cluster if it is accurate enough for its distance and its parent is not.
//
// The layouts of the *GPU and *File structs are shared with shaders (scene_layout.hlsli) and model files, keep them in sync.

#include "engine/lumix.h"

#include "core/array.h"
#include "core/math.h"
#include "core/span.h"

namespace Lumix {

struct ClusterStreamer;
struct Model;

// ---- the DAG ------------------------------------------------------------------------------------------------------------------------------------------------------

struct MeshClusterGPU {
	Vec3 center;				// bounding sphere
	float radius;
	u32 first_index;			// in the indices of its group; for a voxel cluster while building, its index in MeshClusters::voxel_clusters
	u32 index_count_material;	// index count (0: voxel cluster) | material << CLUSTER_MATERIAL_SHIFT
	u32 group;					// its group, in MeshClusters::groups
	u32 refined_group;			// the group of its children (the finer clusters it was simplified from), MeshClusters::NO_GROUP for the finest
};
static_assert(sizeof(MeshClusterGPU) == 32);

constexpr u32 CLUSTER_INDEX_COUNT_MASK = 0x1ffu;
constexpr u32 CLUSTER_MATERIAL_SHIFT = 9;
inline u32 clusterIndexCount(const MeshClusterGPU& c) { return c.index_count_material & CLUSTER_INDEX_COUNT_MASK; }
inline u32 clusterMaterial(const MeshClusterGPU& c) { return c.index_count_material >> CLUSTER_MATERIAL_SHIFT; }

// A group of clusters as stored in the model file. The clusters of a group share their parent (the error and sphere it is projected from).
struct MeshGroupFile {
	static constexpr u32 MAX_CLUSTERS = 255;
	static constexpr u32 MAX_STREAM_SIZE = (1u << 24) - 1;

	u32 first_cluster;
	u32 stream_offset;		// of the group's vertex stream, in bytes from the start of all streams (4-byte aligned)
	u32 cluster_count : 8;
	u32 stream_size : 24;	// the last group has some padding, shaders read two words at any bit
	Vec3 parent_center;
	float parent_radius;
	float parent_error;		// FLT_MAX if the clusters have no parent
	// culling of the whole group, see MeshGroupGPU
	Vec3 center;
	float radius;
	Vec3 lod_center;
	float lod_radius;
	float min_error;
};
static_assert(sizeof(MeshGroupFile) == 68);

// A row of the table of groups on the GPU.
struct MeshGroupGPU {
	enum Flags : u32 {
		LOADED = 1 << 0,
		UNREFINED = 1 << 1	// a cluster has children that are not loaded, so the group can not be skipped for being too coarse (set by the streaming)
	};

	u32 stream_address;		// of the group's vertex stream, see MeshClusterVertexGPU::pos_bit_offset
	u32 index_address;		// of the group's u16 indices, a cluster's are at index_address + first_index * 2
	Vec3 parent_center;
	float parent_radius;
	u32 flags;				// Flags, the streaming page above GROUP_PAGE_SHIFT
	float parent_error;
	Vec3 center;			// bounds of the clusters, for the frustum
	float radius;
	Vec3 lod_center;		// bounds of the lod and parent spheres of the clusters, the distance is measured from it
	float lod_radius;
	float min_error;		// the smallest error of a cluster
	u32 first_cluster;		// the clusters of a group are consecutive
	u32 cluster_count;
	u32 padding;
};
static_assert(sizeof(MeshGroupGPU) == 80);

// A level of the DAG, the culling skips whole levels with it.
struct MeshLodGPU {
	Vec3 lod_center;		// bounds of the lod and parent spheres of the clusters of the level
	float lod_radius;
	float min_error;		// the smallest error of a cluster
	float max_parent_error;	// the largest parent error, FLT_MAX if a cluster has no parent
	u32 first_group;
	u32 count_and_flags;	// group count (MeshClusters::COUNT_MASK) | MeshClusters::UNREFINED_FLAG
};
static_assert(sizeof(MeshLodGPU) == 32);

// ---- vertices -----------------------------------------------------------------------------------------------------------------------------------------------------
//
// Each cluster has its own vertices (at most MeshClusters::MAX_CLUSTER_VERTICES), packed relative to the cluster. They are in one bit stream, a piece for each group
// (starting at a 32-bit boundary). A vertex is:
//   - its position: integers on a lattice of the whole mesh (position = integer * pos_step, so a vertex shared by clusters is at the same place in all of them),
//     stored as integer - pos_start with pos_bits bits per axis
//   - its attributes, not aligned: the frame (32 bits), UV (uv_bits per axis), AO (8 bits), color (32 bits), the ones the mesh has (ClusterAttribute)
// Vertex `local` of a cluster starts at bit pos_bit_offset + local * (bits of x + y + z + attribute bits).
// Indices are local to the cluster: u8 in the model file, u16 on the GPU (so the cluster data can be bound as an index buffer).

// The header of a cluster's vertices, read by vertex_pulling.hlsli.
struct MeshClusterVertexGPU {
	i32 pos_start[3];		// lattice position of the cluster's minimum
	u32 pos_bits;			// bits of x | y << 8 | z << 16 | attribute bits of a vertex << 24
	u32 uv_bits;			// bits of u | v << 8
	u32 vertex_count;
	u32 pos_bit_offset;		// of the first vertex, from the start of the group's piece of the stream
	float pos_step;
	float uv_min[2];		// UVs are uv_bits integers in [uv_min, uv_min + uv_extent]
	float uv_extent[2];
};
static_assert(sizeof(MeshClusterVertexGPU) == 48);

// The attributes of a vertex, in this order after the frame. The frame is a quaternion that rotates (1, 0, 0) to the tangent and (0, 0, 1) to the normal,
// "smallest three": 10 bits for each of the three smaller components, 2 bits for the index of the largest one.
enum class ClusterAttribute : u32 {
	UV = 1 << 0,		// u16 x2
	AO = 1 << 1,		// u8, the first channel of the source
	COLOR = 1 << 2,		// u8 x4
	TANGENT = 1 << 3	// the frame has a tangent, otherwise only the normal is meaningful
};

// `count` (at most 32) bits from bit `bit` of `words`
inline u32 readClusterBits(const u32* words, u64 bit, u32 count) {
	if (count == 0) return 0;
	const u32 shift = u32(bit & 31);
	const u32* w = words + (bit >> 5);
	const u32 v = shift == 0 ? w[0] : (w[0] >> shift) | (w[1] << (32 - shift));
	return count >= 32 ? v : v & ((1u << count) - 1);
}

// position of vertex `local` of a cluster, `group_bit_base` is where the piece of its group starts in `vertex_words`
inline Vec3 decodeClusterPosition(const MeshClusterVertexGPU& header, const u32* vertex_words, u32 group_bit_base, u32 local) {
	const u32 bx = header.pos_bits & 0xff;
	const u32 by = (header.pos_bits >> 8) & 0xff;
	const u32 bz = (header.pos_bits >> 16) & 0xff;
	const u32 vertex_bits = bx + by + bz + (header.pos_bits >> 24);
	const u64 bit = u64(group_bit_base) + header.pos_bit_offset + u64(local) * vertex_bits;
	const i32 x = header.pos_start[0] + (i32)readClusterBits(vertex_words, bit, bx);
	const i32 y = header.pos_start[1] + (i32)readClusterBits(vertex_words, bit + bx, by);
	const i32 z = header.pos_start[2] + (i32)readClusterBits(vertex_words, bit + bx + by, bz);
	return Vec3((float)x, (float)y, (float)z) * header.pos_step;
}

// ---- voxel clusters -----------------------------------------------------------------------------------------------------------------------------------------------
//
// A cluster with index count 0 is made of voxels: they replace triangles that can not be simplified further (foliage, thin geometry) in the coarsest levels.
// It is a node of the DAG like any other, only its header and payload differ. The payload is brick_count bricks of 4 words, then 2 words for each voxel:
//   brick: 64-bit mask of its 4x4x4 voxels (bit x + y * 4 + z * 16), position in bricks from base_voxel (10 bits per axis, x lowest), index of its first voxel
//   voxel: frame (normal only), color rgb (8 bits each, r lowest) | AO << 24
// The voxels of a brick are in the order of the bits of its mask.

// Takes the place of MeshClusterVertexGPU for a voxel cluster. Voxel (x, y, z) has its minimum corner at grid_origin + (x, y, z) * voxel_size.
struct MeshVoxelClusterHeaderGPU {
	i32 base_voxel[3];		// minimum voxel of the bricks, in the grid of the level
	u32 padding0;
	u32 padding1;
	u32 brick_count;
	u32 payload_bit_offset;	// 32-bit aligned, in the group's stream
	float voxel_size;
	Vec3 grid_origin;
	float padding2;
};
static_assert(sizeof(MeshVoxelClusterHeaderGPU) == sizeof(MeshClusterVertexGPU));

// a voxel cluster while the clusters are built
struct MeshVoxelCluster {
	u32 first_word;			// in MeshClusters::voxel_words
	u32 word_count;
	u32 brick_count;
	i32 base[3];
	float size;
	Vec3 origin;
};

// ---- building -----------------------------------------------------------------------------------------------------------------------------------------------------

// The clusters of a mesh, made by buildMeshClusters and packClusterVertices.
struct MeshClusters {
	explicit MeshClusters(IAllocator& allocator)
		: clusters(allocator), groups(allocator), indices(allocator), index_positions(allocator), lods(allocator)
		, vertex_headers(allocator), local_indices(allocator), vertex_words(allocator), voxel_clusters(allocator), voxel_words(allocator)
	{}

	static constexpr u32 VOXEL_BRICK_SIZE = 4;
	static constexpr u32 MAX_VOXEL_BRICK_COORD = 1023;
	static constexpr u32 UNREFINED_FLAG = 0x40000000u;	// MeshLodGPU::count_and_flags: a group of the level is UNREFINED
	static constexpr u32 COUNT_MASK = 0x3fffFFFFu;
	static constexpr u32 LAYOUT_MARKER = 0x201;			// in compiled models; models without it have an older layout and must be compiled again
	static constexpr u32 MAX_CLUSTER_VERTICES = 256;
	static constexpr u32 MAX_POSITION_BITS = 25;		// per axis
	static constexpr u32 NO_GROUP = 0xffffFFFFu;

	Array<MeshClusterGPU> clusters;
	Array<MeshGroupFile> groups;
	Array<u32> indices;				// mesh vertex indices, while building (see local_indices)
	Array<Vec3> index_positions;	// position of the vertex of each index in its cluster if the borders are dilated, otherwise empty
	Array<MeshLodGPU> lods;			// a level each, the finest first
	u32 leaf_index_count = 0;		// the finest clusters come first, they have every triangle once
	u32 leaf_cluster_count = 0;		// no selection has more clusters than this

	// vertices, see MeshClusterVertexGPU
	Array<MeshClusterVertexGPU> vertex_headers;	// a header each cluster
	Array<u16> local_indices;		// `indices`, local to the cluster
	Array<u32> vertex_words;		// the packed vertices of all clusters (+ padding)
	u32 attribute_stride = 0;		// bytes of the unpacked attributes of a vertex
	u32 attribute_flags = 0;		// ClusterAttribute
	u32 vertex_count = 0;
	u32 leaf_vertex_count = 0;		// vertices of the finest clusters, which come first

	Array<MeshVoxelCluster> voxel_clusters;	// while building
	Array<u32> voxel_words;
};

// ---- streaming ----------------------------------------------------------------------------------------------------------------------------------------------------
//
// The payload of the groups (vertex streams and indices) is loaded in pages, the tables (clusters, levels, headers, groups) are always resident.
// Invariant: a group is loaded only if the groups of its parents (the groups whose clusters were refined from it) are loaded, otherwise both the group and the
// coarser clusters would be drawn. So a page loads after its parent pages and unloads only if no loaded page needs it. Permanent pages never unload.

// A page as stored in the model file (made by buildMeshPages). Its groups are consecutive; groups are ordered finest level first, so parents have higher indices.
// Its payload (the vertex streams of its groups, then their indices, padded to 16 bytes) is at `file_offset` and is copied as is to the cluster data buffer.
struct MeshPageFile {
	u32 first_group;
	u32 group_count;
	u32 permanent;		// 1 if the page is never unloaded (and is read with the model)
	u32 parent_first;	// the pages it needs: MeshPages::parents[parent_first, parent_first + parent_count)
	u32 parent_count;
	u32 child_first;	// the pages that need it: MeshPages::children[child_first, child_first + child_count)
	u32 child_count;
	u32 priority;		// float bits (compared as u32): the largest parent error it removes, bigger changes stream first. 0 in old files, 0xffFFffFF if permanent
	u64 file_offset;	// of the payload, after the compiled resource header
};
static_assert(sizeof(MeshPageFile) == 40);

// the pages of a mesh made by the importer; the loader trusts them
struct MeshPages {
	explicit MeshPages(IAllocator& allocator) : pages(allocator), parents(allocator), children(allocator) {}

	Array<MeshPageFile> pages;
	Array<u32> parents;		// of each page, no duplicates, all have a higher index than the page
	Array<u32> children;	// the same edges reversed
	u32 root_bytes = 0;		// payload of the groups without a parent, always loaded
};

// MeshPages in the memory of a loaded model file, for ClusterStream::init
struct MeshPagesView {
	const MeshPageFile* pages = nullptr;
	u32 page_count = 0;
	const u32* parents = nullptr;	// edge_count each
	const u32* children = nullptr;
	u32 edge_count = 0;
	u32 root_bytes = 0;
};

// The residency of the pages of one mesh. The GPU requests pages (cluster_cull.hlsl, Renderer::getClusterFeedbackBuffer), they are read from the model file
// (Model::requestClusterPage) and uploaded when they arrive (RendererImpl::updateClusterStreaming).
struct ClusterStream {
	static constexpr u32 NONE = 0xffFFffFFu;
	// changing these needs the models to be imported again
	static constexpr u32 PAGE_BYTES = 128 * 1024;		// payload of a page; a larger group has a page of its own
	static constexpr u32 PERMANENT_BYTES = 16 * 1024;	// the coarsest groups up to this size (at least one) are permanent

	struct PageLayout {
		u32 stream_bytes;	// vertex streams
		u32 index_count;	// cluster indices, tightly packed
		u32 file_bytes;		// 16-byte aligned, u8 indices
		u32 gpu_bytes;		// 16-byte aligned, u16 indices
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
		u32 pool_size = 0;
		u32 loaded_frame = 0;
		u32 last_used = 0;		// frame stamp of its last draw (0: never)
		u32 wanted_frame = 0;
		u32 requested = 0;		// stamp of the last feedback that needed it while not loaded (0: never)
		State state = State::UNLOADED;
		bool pending = false;	// in ClusterStreamer::m_pending
		bool permanent = false;
		u32 parent_first = 0;	// in page_parents
		u32 parent_count = 0;
		u32 child_first = 0;	// in page_children
		u32 child_count = 0;
		u64 file_offset = 0;
		u8* read_data = nullptr;	// the payload iff STAGED, owned by the stream
		u32 read_failed = 0;	// stamp of the last failed read (0: never), the page is not requested again for a while
		u32 priority = 0;		// MeshPageFile::priority: read earlier, unloaded later

		bool isLoaded() const { return state == State::LOADED; }
	};

	explicit ClusterStream(IAllocator& allocator);

	// Copies what is needed to load pages, loads nothing. Allocates the page ids of the feedback buffer (global_base). `stream_size`: the vertex streams of all groups.
	bool init(const MeshClusterGPU* cluster_array, u32 clusters, const MeshLodGPU* lod_array, u32 lods_count, const MeshGroupFile* group_array, u32 group_count
		, const MeshPagesView& page_data, u32 stream_size, ClusterStreamer& streamer);
	PageLayout pageLayout(u32 page) const;
	u32 pageBytes(u32 page) const;		// in the model file
	u32 pageGpuBytes(u32 page) const;	// in the cluster data buffer
	u32 firstMissingParentPage(u32 page) const;	// NONE if all are loaded
	void markParentPagesWanted(u32 page, u32 stamp);	// so they are not evicted in this frame
	bool canEvict(u32 page) const;
	// The parents must be loaded. `data` is the payload (pageBytes), false if there is no room. `can_reclaim`: other pages may be evicted to make room
	// (not when the streamer itself loads, it holds the lock).
	bool loadPage(ClusterStreamer& streamer, u32 page, u32 stamp, bool can_reclaim, const u8* data);
	void dropReadData(u32 page);
	// `immediate`: the range is reusable at once, see ClusterStreamer::freeData
	void evictPage(ClusterStreamer& streamer, u32 page, bool immediate = false);
	// frees everything loaded and read
	void release(ClusterStreamer& streamer);
	// recomputes MeshGroupGPU::UNREFINED and MeshClusters::UNREFINED_FLAG, uploads what changed (if the tables are uploaded)
	void refreshUnrefined(ClusterStreamer& streamer);
	bool isGroupLoaded(u32 group) const { return pages[group_page[group]].isLoaded(); }
	bool isGroupUnrefined(u32 group) const;	// a cluster has children that are not loaded
	u32 addressFlags(u32 group) const;

	IAllocator& allocator;
	Array<MeshGroupFile> groups;
	Array<u32> group_page;				// the page of each group
	Array<u32> group_index_count;		// tightly packed, without padding
	Array<u32> page_parents, page_children;	// see MeshPages
	Array<Page> pages;
	Array<MeshGroupGPU> addresses;		// the table of groups, uploaded to group_table_offset
	Array<MeshLodGPU> lods;
	Array<u32> cluster_refined;			// MeshClusterGPU::refined_group of each cluster
	u32 cluster_count = 0;
	u32 lod_count = 0;
	u32 global_base = NONE;				// the first page id in the feedback buffer
	u64 generation = 0;					// unique among registered streams (ClusterStreamer::registerStream), tells apart streams at the same address
	u32 feedback_from = 0;				// feedback before this stamp is ignored: page ids are reused, stale bits can still be in flight
	u32 group_table_offset = NONE;		// in the cluster data buffer, NONE until uploaded
	u32 lod_table_offset = NONE;
	u32 streamed_bytes = 0;				// of the loaded pages that are not permanent
	u32 staged_bytes = 0;				// of the read payloads that are not uploaded yet
	Model* owner = nullptr;				// reads the pages from its file, set when the stream is complete
	u32 mesh_index = 0;					// in `owner`
	u32 root_bytes = 0;					// see MeshPages
};

} // namespace Lumix
