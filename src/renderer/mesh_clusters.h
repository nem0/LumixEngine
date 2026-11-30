#pragma once

#include "engine/lumix.h"

#include "core/array.h"
#include "core/math.h"
#include "core/span.h"

namespace Lumix {

struct MeshClusterGPU {
	Vec3 center;
	float radius;
	u32 first_index;
	u32 index_count_material;	// lower 9 bits: index count (0 for a voxel cluster); upper 23 bits: sub-mesh / material index in the model
	u32 group;					// the group of this cluster, an index into MeshClusters::groups
	u32 refined_group;			// the group of clusters that were simplified to make this cluster (the finer ones, "children"), MeshClusters::NO_GROUP for the finest clusters
};
static_assert(sizeof(MeshClusterGPU) == 32);

constexpr u32 CLUSTER_INDEX_COUNT_MASK = 0x1ffu;
constexpr u32 CLUSTER_MATERIAL_SHIFT = 9;
inline u32 clusterIndexCount(const MeshClusterGPU& c) { return c.index_count_material & CLUSTER_INDEX_COUNT_MASK; }
inline u32 clusterMaterial(const MeshClusterGPU& c) { return c.index_count_material >> CLUSTER_MATERIAL_SHIFT; }

struct MeshGroupFile {
	static constexpr u32 MAX_CLUSTERS = 255;
	static constexpr u32 MAX_STREAM_SIZE = (1u << 24) - 1;
	u32 first_cluster;
	u32 stream_offset;		// byte offset of the part of the vertex stream of the group, from the start of the stream (4 byte aligned, the stream has no headers)
	u32 cluster_count : 8;
	u32 stream_size : 24;	// bytes of it (the last group has some bytes of padding more, shaders read two words at any bit)
	Vec3 parent_center;		// bounding sphere used to project `parent_error`, the same for all clusters of the group
	float parent_radius;
	float parent_error;		// the error of the parent of the clusters of the group, FLT_MAX if they have no parent
	// what the culling tests before the clusters of the group, see MeshGroupGPU
	Vec3 center;			// sphere around the clusters of the group, for the frustum
	float radius;
	Vec3 lod_center;		// sphere around the spheres of lod and parent bounds of the clusters, the distance to the group is measured from it
	float lod_radius;
	float min_error;		// the smallest error of a cluster of the group
};
static_assert(sizeof(MeshGroupFile) == 68);

// A row of the table of groups in the GPU cluster data buffer (80 bytes, read by data/shaders/gpu_scene: the first 32 bytes by the tests of the clusters and by the draws, the
// rest by GROUP_CULL of cluster_cull.hlsl). A group is the unit of streaming (MeshGroupFile) and also what the culling tests before its clusters: the shader skips the group, with
// all its clusters, if none of them can be selected: its smallest error is too large for the distance, or the error of its parent is small enough to be drawn instead of any of them.
struct MeshGroupGPU {
	enum Flags : u32 {
		LOADED = 1 << 0,
		UNREFINED = 1 << 1	// a cluster of the group has children that are not loaded: the group can not be skipped because its clusters are too coarse for the distance (set by the streaming)
	};
	u32 stream_address;		// of the vertex stream of the group, positions and attributes of its clusters, see MeshClusterVertexGPU::pos_bit_offset
	u32 index_address;		// byte address of the u16 indices of the group, a cluster's indices are at index_address + its first_index * 2
	u32 flags;
	Vec3 parent_center;
	float parent_radius;
	float parent_error;
	Vec3 center;			// sphere around the clusters of the group, for the frustum
	float radius;
	Vec3 lod_center;		// sphere around the spheres of lod and parent bounds of the clusters, the distance to the group is measured from it
	float lod_radius;
	float min_error;		// the smallest error of a cluster of the group (the parent_error of the groups that the clusters were refined from)
	u32 first_cluster;		// the clusters of the group are consecutive
	u32 cluster_count;
	u32 padding;
};
static_assert(sizeof(MeshGroupGPU) == 80);

// A level of the DAG of a mesh (48 bytes, the GPU layout, read by data/shaders/gpu_scene/scene_cull.hlsl): its groups are consecutive in the table of groups. The instance cull skips
// the level, with all its groups, if no cluster of it can be selected. The records are in the order of the levels, the finest first.
struct MeshLodGPU {
	Vec3 center;			// sphere around the clusters of the level, for the frustum
	float radius;
	Vec3 lod_center;		// sphere around the spheres of lod and parent bounds of the clusters, the distance to the level is measured from it
	float lod_radius;
	float min_error;		// the smallest error of a cluster of the level
	float max_parent_error;	// the largest error of a parent of a cluster of the level, FLT_MAX if a cluster has no parent
	u32 first_group;
	u32 count_and_flags;	// number of groups (COUNT_MASK), UNREFINED_FLAG if a group of the level is unrefined (MeshGroupGPU::UNREFINED)
};
static_assert(sizeof(MeshLodGPU) == 48);

// Vertices of clusters are not shared between clusters, each cluster has its own (at most MeshClusters::MAX_CLUSTER_VERTICES), so that they can be
// packed relative to the cluster. The header of a cluster (44 bytes, the GPU layout, read by vertex_pulling.hlsli) says where they are.
// Vertices are interleaved in one bit stream, in a piece for each group (MeshGroupFile, a piece starts at a 32 bit boundary), the headers are separate, a vertex is
//   - its position: integers of a lattice of the whole mesh (position = integer * pos_step), the same for every cluster, so that a vertex that is
//     in more clusters is at the same place in all of them. A cluster stores `integer - pos_start` with pos_bits bits per axis, bit packed,
//   - then its attributes, not aligned: the frame (normal and tangent, 32 bits), the UV (uv_bits per axis), AO (8 bits) and color (32 bits), if the mesh has them
// so the vertex `local` of a cluster starts at the bit `pos_bit_offset + local * (bits of x + y + z + attribute bits)`, where the number of the
// attribute bits is in the top byte of pos_bits.
// The indices of the clusters are local to the cluster: u16 while they are built, bytes in the model file, u16 again on the GPU (widened on upload,
// so the buffer of cluster data can be bound as a U16 index buffer).
struct MeshClusterVertexGPU {
	i32 pos_start[3];		// lattice position of the minimum of the cluster
	u32 pos_bits;			// bits of x | bits of y << 8 | bits of z << 16 | bits of attributes of a vertex << 24
	u32 uv_bits;			// bits of u | bits of v << 8
	u32 vertex_count;
	u32 pos_bit_offset;		// of the first vertex, from the start of the piece of the stream that the cluster's group has
	float pos_step;
	float uv_min[2];		// UVs are stored as uv_bits integers in [uv_min, uv_min + uv_extent]
	float uv_extent[2];
};
static_assert(sizeof(MeshClusterVertexGPU) == 48);

// layout of the attribute stream, the order of the attributes is fixed
enum class ClusterAttribute : u32 {
	UV = 1 << 0,		// u16 x2
	AO = 1 << 1,		// u8 (normalized), only the first of the 4 channels of the source
	COLOR = 1 << 2,		// u8 x4 (normalized)
	TANGENT = 1 << 3	// the frame has a tangent, otherwise only a normal (the tangent is any perpendicular vector)
};
// The first u32 of every vertex is the tangent frame: a quaternion that rotates (1, 0, 0) to the tangent and (0, 0, 1) to the normal, 10 bits for
// each of the three smaller components and 2 bits for the index of the largest one (smallest three).

// reads `count` (at most 32) bits from bit `bit` of `words`
inline u32 readClusterBits(const u32* words, u64 bit, u32 count) {
	if (count == 0) return 0;
	const u32 shift = u32(bit & 31);
	const u32* w = words + (bit >> 5);
	u32 v = shift == 0 ? w[0] : (w[0] >> shift) | (w[1] << (32 - shift));
	return count >= 32 ? v : v & ((1u << count) - 1);
}

// Voxel clusters. A cluster with index_count == 0 is a cluster of voxels (the coarsest levels of a mesh that has them, the voxels replace the triangles that can not be simplified
// further, for foliage and thin geometry). It is the same node of the DAG as the clusters of triangles (bounds, errors, groups); its 48-byte header slot stores
// MeshVoxelClusterHeaderGPU instead of MeshClusterVertexGPU, so the minimum corner of a voxel (x, y, z) is grid_origin + (x, y, z) * voxel_size.
// The payload is brick_count bricks of 4 words, then the attributes of the voxels, 2 words each:
//   brick: mask (low 32 bits), mask (high 32 bits) of the voxels of the 4 x 4 x 4 brick (bit x + y * 4 + z * 16), the position of the brick in bricks from base_voxel (10 bits
//          each of x, y, z, x in the lowest), the index of the first voxel of the brick in the attributes. The voxels of a brick are in the order of the bits of the mask.
//   voxel: the frame (packClusterFrame, only the normal), the color (r, g, b, 8 bits each, the lowest first) with the AO in the top 8 bits.
// While the clusters are built `first_index` of a voxel cluster is its index in MeshClusters::voxel_clusters.
struct MeshVoxelClusterHeaderGPU {
	i32 base_voxel[3];		// minimum brick voxel coord in the grid of its level
	u32 padding0;
	u32 padding1;
	u32 brick_count;		// number of 4x4x4 bricks in the cluster
	u32 payload_bit_offset;	// 32-bit aligned bit offset of the payload in the cluster's group stream
	float voxel_size;		// object-space size of a voxel
	Vec3 grid_origin;		// object-space position of voxel (0, 0, 0) of the grid
	float padding2;
};
static_assert(sizeof(MeshVoxelClusterHeaderGPU) == sizeof(MeshClusterVertexGPU));

struct MeshVoxelCluster {
	u32 first_word;			// in MeshClusters::voxel_words
	u32 word_count;
	u32 brick_count;
	i32 base[3];
	float size;
	Vec3 origin;
};

struct MeshClusters {
	explicit MeshClusters(IAllocator& allocator)
		: clusters(allocator), groups(allocator), indices(allocator), index_positions(allocator), lods(allocator)
		, vertex_headers(allocator), local_indices(allocator), vertex_words(allocator), voxel_clusters(allocator), voxel_words(allocator)
	{}

	static constexpr u32 VOXEL_BRICK_SIZE = 4;
	static constexpr u32 MAX_VOXEL_BRICK_COORD = 1023;

	static constexpr u32 UNREFINED_FLAG = 0x40000000u;	// set by the streaming, see MeshLodGPU::count_and_flags
	static constexpr u32 COUNT_MASK = 0x3fffFFFFu;
	// stored in the compiled model: the groups have the data that the culling tests (MeshGroupFile) and the levels have records (MeshLodGPU). A model without it has an older layout, it
	// has to be compiled again
	static constexpr u32 LAYOUT_MARKER = 0x200;
	static constexpr u32 MAX_CLUSTER_VERTICES = 256;
	static constexpr u32 MAX_POSITION_BITS = 25;	// per axis of a cluster
	static constexpr u32 NO_GROUP = 0xffffFFFFu;

	Array<MeshClusterGPU> clusters;
	Array<MeshGroupFile> groups;	// by MeshClusterGPU::group, filled by buildMeshClusters
	Array<u32> indices;			// indices of vertices of the mesh, used while the clusters are built. See local_indices
	Array<Vec3> index_positions;	// if the borders of the clusters are dilated (see buildMeshClusters): the position that the vertex of each entry of `indices` has in its cluster, otherwise empty
	Array<MeshLodGPU> lods;		// one for each level of the DAG, the finest first, filled by buildMeshClusters
	u32 leaf_index_count = 0; // the first leaf_index_count indices are the finest clusters, they contain every triangle once
	u32 leaf_cluster_count = 0; // the finest clusters are the first ones, a selection can not have more clusters than that

	// vertices of clusters, see MeshClusterVertexGPU. Made by packClusterVertices
	Array<MeshClusterVertexGPU> vertex_headers;	// for each cluster
	Array<u16> local_indices;	// the same as `indices`, but local to the vertices of the cluster
	Array<u32> vertex_words;	// packed positions and attributes of all vertices, the clusters one after another (+ padding at the end)
	u32 attribute_stride = 0;	// bytes of attributes of each vertex if they were not packed, the layout of vertex pulling defines
	u32 attribute_flags = 0;	// ClusterAttribute
	u32 vertex_count = 0;
	u32 leaf_vertex_count = 0;	// vertices of the finest clusters, they are the first ones

	// voxel clusters, while the clusters are built, see MeshVoxelCluster
	Array<MeshVoxelCluster> voxel_clusters;
	Array<u32> voxel_words;
};

// position of vertex `local` of the cluster `header`, from the vertex stream in which the piece of the group of the cluster starts at the bit `group_bit_base`
inline Vec3 decodeClusterPosition(const MeshClusterVertexGPU& header, const u32* vertex_words, u32 group_bit_base, u32 local) {
	const u32 bx = header.pos_bits & 0xff, by = (header.pos_bits >> 8) & 0xff, bz = (header.pos_bits >> 16) & 0xff;
	const u64 bit = u64(group_bit_base) + header.pos_bit_offset + u64(local) * (bx + by + bz + (header.pos_bits >> 24));
	const i32 x = header.pos_start[0] + (i32)readClusterBits(vertex_words, bit, bx);
	const i32 y = header.pos_start[1] + (i32)readClusterBits(vertex_words, bit + bx, by);
	const i32 z = header.pos_start[2] + (i32)readClusterBits(vertex_words, bit + bx + by, bz);
	return Vec3((float)x, (float)y, (float)z) * header.pos_step;
}

struct ClusterStreamer;
struct Model;

// The pages of a mesh as they are in the model file, made by the importer (buildMeshPages). A page is the unit of loading and unloading, it has consecutive groups. The groups
// are in the order of the levels (the finest first), so a group that a group is refined to (its "parent", coarser) has a higher number, and so has its page.
// The payload of a page (the vertex streams of its groups, then the indices of their clusters, padded to 16 bytes, see ClusterStream::pageBytes) is in the model file at
// `file_offset` (from the start of the file, after the compiled resource header), the permanent ones are in the part of the file that is read with the model,
// the others are read when the renderer needs them (Model::requestClusterPage). The payload is exactly what is copied to the buffer of cluster data.
struct MeshPageFile {
	u32 first_group;
	u32 group_count;
	u32 permanent;		// 1 if the page is never unloaded, 0 otherwise
	u32 parent_first;	// the pages that the page needs (they are loaded first) are MeshPages::parents[parent_first .. parent_first + parent_count)
	u32 parent_count;
	u32 child_first;	// the pages that need the page are MeshPages::children[child_first .. child_first + child_count)
	u32 child_count;
	u32 priority;		// static, the bits of a float (they compare as integers): the largest error that the page removes (the parent error of its clusters), so a page that makes a bigger visible change is streamed first. 0 in old files, 0xffFFffFF for permanent pages
	u64 file_offset;	// of the payload in the model file, set when the importer writes the payloads (they follow the tables)
};
static_assert(sizeof(MeshPageFile) == 40);

// The importer makes valid pages, the loader does not check them.
struct MeshPages {
	explicit MeshPages(IAllocator& allocator) : pages(allocator), parents(allocator), children(allocator) {}

	Array<MeshPageFile> pages;
	Array<u32> parents;		// of each page, the other pages that have a group with a cluster refined from a group of the page. No duplicates, all have a higher index than the page
	Array<u32> children;	// the same edges the other way round, as many as `parents`
	u32 root_bytes = 0;		// payload of the groups that have no parent, they are always loaded: the least that a mesh needs
};

// The pages as they are in the memory of the model file, what the loader gives to ClusterStream::init
struct MeshPagesView {
	const MeshPageFile* pages = nullptr;
	u32 page_count = 0;
	const u32* parents = nullptr;	// edge_count of them, see MeshPages
	const u32* children = nullptr;	// edge_count of them
	u32 edge_count = 0;
	u32 root_bytes = 0;
};

// The residency of the groups of one mesh with clusters. The tables (clusters, levels, headers, the table of groups) of a mesh are always in the buffer of cluster data, the
// payload of the groups (vertex stream and indices) is loaded and unloaded in pages (ClusterStream::Page) while the game runs. The GPU says which ones it needs (see cluster_cull.hlsl and
// Renderer::getClusterFeedbackBuffer), the renderer reads them from the model file (Model::requestClusterPage, the payload is not kept in memory) and uploads them when they
// arrive (RendererImpl::updateClusterStreaming).
//
// Invariant: a group is loaded only if every group that has a cluster refined from it (MeshClusterGPU::refined_group == the group) is loaded, the groups of its "parents". Without it
// both the clusters of the group and the coarser ones would be drawn, see processCluster in cluster_cull.hlsl. So a page is loaded after the pages of its parents, and a page is unloaded only
// if the groups that it has are not parents of loaded groups of other pages. The groups of permanent pages never unload.
struct ClusterStream {
	static constexpr u32 NONE = 0xffFFffFFu;
	// The pages are made by the importer (buildMeshPages) and are in the model file, so changing these needs the models to be imported again
	static constexpr u32 PAGE_BYTES = 128 * 1024;		// payload of a page, a group that is larger has a page of its own
	static constexpr u32 PERMANENT_BYTES = 16 * 1024;	// the coarsest groups up to this payload (at least one group) are never unloaded

	struct PageLayout {
		u32 stream_bytes;	// vertex streams of the page's groups
		u32 index_count;	// total tightly-packed cluster indices of the page's groups
		u32 file_bytes;		// 16-byte aligned size in model file (u8 indices)
		u32 gpu_bytes;		// 16-byte aligned size in GPU buffer (u16 indices)
	};

	struct Page {
		enum class State : u8 {
			UNLOADED,
			READING,	// async file read in flight (Model::requestClusterPage)
			STAGED,		// read_data allocated, waiting for parent pages / GPU pool room
			LOADED		// resident in GPU cluster data buffer
		};

		u32 first_group = 0;
		u32 group_count = 0;
		u32 stream_bytes = 0;	// vertex streams of the page's groups
		u32 index_count = 0;	// total tightly-packed cluster indices of the page's groups
		u32 pool_offset = 0;	// of the range of the payload of the page in the buffer of cluster data, if LOADED
		u32 pool_size = 0;
		u32 loaded_frame = 0;
		u32 last_used = 0;		// the frame stamp of the last time a cluster of a group of the page was drawn (zero: never)
		u32 wanted_frame = 0;
		u32 requested = 0;		// the stamp of the last feedback in which a group of the page was needed while not loaded (zero: never)
		State state = State::UNLOADED;
		bool pending = false;	// queued in ClusterStreamer::m_pending
		bool permanent = false;
		u32 parent_first = 0;	// the pages that this page needs (see ClusterStream::page_parents) are page_parents[parent_first .. parent_first + parent_count)
		u32 parent_count = 0;
		u32 child_first = 0;	// the pages that need this page, in page_children
		u32 child_count = 0;
		u64 file_offset = 0;	// of the payload in the model file, see MeshPageFile
		u8* read_data = nullptr;	// non-null iff state == State::STAGED, owned by the stream (allocator)
		u32 read_failed = 0;	// the frame stamp of the last failed read (zero: never), the page is not requested again for a while
		u32 priority = 0;		// see MeshPageFile::priority, the higher it is the earlier the page is read and the later it is unloaded

		bool isLoaded() const { return state == State::LOADED; }
	};

	explicit ClusterStream(IAllocator& allocator);

	// Copies everything that is needed to load pages, nothing is loaded. Allocates the ids of the pages in the feedback buffer (`global_base` is the first, or NONE).
	// The pages are not checked, the importer made them. `stream_size` is the size of the vertex streams of all groups (in the pages).
	bool init(const MeshClusterGPU* cluster_array, u32 clusters, const MeshLodGPU* lod_array, u32 lods_count, const MeshGroupFile* group_array, u32 group_count
		, const MeshPagesView& page_data, u32 stream_size, ClusterStreamer& streamer);
	PageLayout pageLayout(u32 page) const;
	// bytes of the range of a page in the model file (u8 indices)
	u32 pageBytes(u32 page) const;
	// bytes of the range of a page in the GPU cluster data buffer (u16 indices)
	u32 pageGpuBytes(u32 page) const;
	// the first parent page (see page_parents) that is not loaded, or NONE
	u32 firstMissingParentPage(u32 page) const;
	// sets wanted_frame of the parent pages, so that they are not evicted in this frame
	void markParentPagesWanted(u32 page, u32 stamp);
	bool canEvict(u32 page) const;
	// the pages of the parents must be loaded, false if there is no room in the buffer
	// `data` is the payload of the page, pageBytes(page) bytes (the same as in the model file), it is copied to the buffer
	// `can_reclaim`: if there is no room in the buffer the streamer may unload other pages (not when the streamer loads, it does it itself and holds its lock)
	bool loadPage(ClusterStreamer& streamer, u32 page, u32 stamp, bool can_reclaim, const u8* data);
	// frees the payload that was read for the page, if there is one
	void dropReadData(u32 page);
	// `immediate`: the range of the page is reusable at once, see ClusterStreamer::freeData
	void evictPage(ClusterStreamer& streamer, u32 page, bool immediate = false);
	// frees everything that is loaded and the payloads that were read
	void release(ClusterStreamer& streamer);
	// recomputes MeshGroupGPU::UNREFINED and MeshLodGPU::UNREFINED_FLAG and uploads the rows and records that changed (if the tables are uploaded: group_table_offset, lod_table_offset)
	void refreshUnrefined(ClusterStreamer& streamer);
	bool isGroupLoaded(u32 group) const { return pages[group_page[group]].isLoaded(); }
	// a cluster of the group has children (the group it was refined from) that are not loaded
	bool isGroupUnrefined(u32 group) const;
	u32 addressFlags(u32 group) const;

	IAllocator& allocator;
	Array<MeshGroupFile> groups;
	Array<u32> group_page;							// of each group, its index in `pages`
	Array<u32> group_index_count;					// exact tightly-packed index count of each group (no degenerate padding)
	// of each page, the other pages that have a group with a cluster refined from a group of the page (the coarser ones) and the pages of the groups that its clusters are
	// refined from (the finer ones), without duplicates (lists, made from MeshPages in ClusterStream::init)
	Array<u32> page_parents, page_children;
	Array<Page> pages;
	Array<MeshGroupGPU> addresses;					// the table of groups of the GPU, uploaded to group_table_offset
	Array<MeshLodGPU> lods;
	Array<u32> cluster_refined;						// MeshClusterGPU::refined_group of each cluster
	u32 cluster_count = 0;
	u32 lod_count = 0;
	u32 global_base = NONE;
	u64 generation = 0;								// unique among all registered streams (set by ClusterStreamer::registerStream), tells a stream from another one that has the same address
	u32 feedback_from = 0;						// the feedback is ignored before this frame stamp: ids are reused, the bits of the stream that had them before can still be in the buffer or in a readback that is on its way
	u32 group_table_offset = NONE;					// in the buffer of cluster data, NONE until the table is uploaded (0 is a valid offset)
	u32 lod_table_offset = NONE;					// the same for the levels
	u32 streamed_bytes = 0;							// of the loaded pages that are not permanent
	u32 staged_bytes = 0;							// of the payloads that were read and are not uploaded yet (Page::read_data)
	Model* owner = nullptr;							// reads the pages from its file, set when the stream is complete
	u32 mesh_index = 0;								// of the mesh in `owner`
	u32 root_bytes = 0;								// payload of the groups that have no parent, they are always loaded: the least that a mesh needs
};

} // namespace Lumix
