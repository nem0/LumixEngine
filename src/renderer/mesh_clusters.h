#pragma once

// Clusters of meshes (virtualized geometry). A mesh is a DAG of clusters of up to 128 triangles: the finest level has every triangle of the mesh, each coarser level
// simplifies groups of clusters of the level below. The culling (cluster_cull.hlsl) draws a cluster if it is accurate enough for its distance and its parent is not.
//
// The layouts of the *GPU and *File structs are shared with shaders (scene_layout.hlsli) and model files, keep them in sync.

#include "engine/lumix.h"
#include "core/math.h"

namespace Lumix {

constexpr u32 CLUSTER_LAYOUT_MARKER = 0x201;	// in compiled models; models without it have an older layout and must be compiled again
constexpr u32 MAX_CLUSTER_VERTICES = 256;
constexpr u32 MAX_CLUSTER_POSITION_BITS = 25;	// per axis
constexpr u32 MAX_VOXEL_BRICK_COORD = 1023;
constexpr u32 CLUSTER_INDEX_COUNT_MASK = 0x1ffu;
constexpr u32 CLUSTER_MATERIAL_SHIFT = 9;

struct MeshClusterGPU {
	static constexpr u32 NO_GROUP = 0xffffFFFFu;

	Vec3 center;				// bounding sphere
	float radius;
	u32 first_index;			// in the indices of its group; for a voxel cluster while building, its index in MeshClusters::voxel_clusters
	u32 index_count_material;	// index count (0: voxel cluster) | material << CLUSTER_MATERIAL_SHIFT
	u32 group;					// its group
	u32 refined_group;			// the group of its children (the finer clusters it was simplified from), NO_GROUP for the finest
};
static_assert(sizeof(MeshClusterGPU) == 32);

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
	static constexpr u32 UNREFINED_FLAG = 0x40000000u;	// count_and_flags: a group of the level is UNREFINED
	static constexpr u32 COUNT_MASK = 0x3fffFFFFu;

	Vec3 lod_center;		// bounds of the lod and parent spheres of the clusters of the level
	float lod_radius;
	float min_error;		// the smallest error of a cluster
	float max_parent_error;	// the largest parent error, FLT_MAX if a cluster has no parent
	u32 first_group;
	u32 count_and_flags;	// group count (COUNT_MASK) | UNREFINED_FLAG
};
static_assert(sizeof(MeshLodGPU) == 32);

// Each cluster has its own vertices (at most MAX_CLUSTER_VERTICES), packed relative to the cluster. They are in one bit stream, a piece for each group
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

// A page as stored in the model file (made by buildMeshPages). Its groups are consecutive; groups are ordered finest level first, so parents have higher indices.
// Its payload (the vertex streams of its groups, then their u8 indices, padded to 16 bytes) is at `file_offset` and is copied to the cluster data buffer.
struct MeshPageFile {
	// changing these needs the models to be imported again
	static constexpr u32 PAGE_BYTES = 128 * 1024;		// payload of a page; a larger group has a page of its own
	static constexpr u32 PERMANENT_BYTES = 16 * 1024;	// the coarsest groups up to this size (at least one) are permanent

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

} // namespace Lumix
