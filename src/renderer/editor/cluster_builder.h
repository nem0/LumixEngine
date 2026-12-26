#pragma once

#include "engine/lumix.h"

#include "core/array.h"
#include "core/span.h"
#include "renderer/mesh_clusters.h"

namespace Lumix {

// a voxel cluster while the clusters are built
struct MeshVoxelCluster {
	u32 first_word;			// in MeshClusters::voxel_words
	u32 word_count;
	u32 brick_count;
	i32 base[3];
	float size;
	Vec3 origin;
};

// The clusters of a mesh while building, made by buildMeshClusters and packClusterVertices.
struct MeshClusters {
	explicit MeshClusters(IAllocator& allocator)
		: clusters(allocator)
		, groups(allocator)
		, indices(allocator)
		, index_positions(allocator)
		, lods(allocator)
		, vertex_headers(allocator)
		, local_indices(allocator)
		, group_index_offsets(allocator)
		, vertex_words(allocator)
		, voxel_clusters(allocator)
		, voxel_words(allocator)
	{}

	Array<MeshClusterGPU> clusters;
	Array<MeshGroupFile> groups;
	Array<u32> indices;				// mesh vertex indices, while building (see local_indices)
	Array<Vec3> index_positions;	// position of the vertex of each index in its cluster if the borders are dilated, otherwise empty
	Array<MeshLodGPU> lods;			// a level each, the finest first
	u32 leaf_cluster_count = 0;		// the finest clusters come first, they have every triangle once

	// packed vertices and group-relative u8 indices, filled by packClusterVertices
	Array<MeshClusterVertexGPU> vertex_headers;	// a header per cluster
	Array<u8> local_indices;					// cluster-local u8 indices, tightly packed in group order
	Array<u32> group_index_offsets;				// [group_count + 1]: group `g`'s indices are local_indices[group_index_offsets[g] .. group_index_offsets[g + 1])
	Array<u32> vertex_words;					// the packed vertices of all clusters (+ padding)
	u32 attribute_stride = 0;					// bytes of the unpacked attributes of a vertex
	u32 attribute_flags = 0;					// ClusterAttribute

	Array<MeshVoxelCluster> voxel_clusters;
	Array<u32> voxel_words;
};

// the pages of a mesh made by the importer; the loader trusts them
struct MeshPages {
	explicit MeshPages(IAllocator& allocator) : pages(allocator), parents(allocator), children(allocator) {}

	Array<MeshPageFile> pages;
	Array<u32> parents;		// of each page, no duplicates, all have a higher index than the page
	Array<u32> children;	// the same edges reversed
	u32 root_bytes = 0;		// payload of the groups without a parent, always loaded
};

// Splits the triangles into clusters of up to 128 triangles, then repeatedly groups neighbouring clusters,
// simplifies each group to half the triangles and splits the result into new clusters, until one cluster is left
// (or the simplification gets stuck). Used by the model importer, the result is stored in the compiled model.
// `normals` and `uvs` (of the vertices, they can be empty) are used to measure how much the attributes of a simplified group differ from the original.
// `dilate_borders`: the open borders of simplified clusters grow to keep the area of the surface that simplification removes (for foliage, where the pieces are
// loose leaves). Then the vertices of a cluster are not the ones of the mesh, they have the positions of MeshClusters::index_positions.
// `voxels`: if not null, each group switches from triangles to voxels independently when simplification stalls or its error reaches the threshold;
// voxelized groups are then merged and downsampled upward.
struct ClusterVoxelSource {
	float error = 0.01f;			// a fraction of the diagonal of the mesh (0 = automatic, half average triangle edge length)
	float min_coverage = 0.25f;		// minimum accumulated surface area / (size * size) for a voxel to survive filtering
	float downsample_scale = 0.25f;	// child coverage multiplier when downsampling 2x coarser (0.25 preserves 2D area, 0.5 preserves 1D twigs)
	float stall_threshold = 0.65f;	// switch a group to voxels if simplification leaves more than this fraction of its triangles
	u32 max_resolution = 4000;		// maximum voxels along the longest axis of the mesh (clamped to [64, 4000])
	const u32* colors = nullptr;	// optional, 4 bytes (u8 x4) of each vertex, the voxels have the average (without the alpha)
	const u32* ao = nullptr;		// optional, 4 bytes (u8 x4) of each vertex, only the first one is used
};

struct ClusterSubmesh {
	Span<const u32> indices;
	u32 material = 0;
};

bool buildMeshClusters(Span<const Vec3> positions, Span<const Vec3> normals, Span<const Vec2> uvs, Span<const ClusterSubmesh> submeshes, bool dilate_borders, MeshClusters& out, IAllocator& allocator, const ClusterVoxelSource* voxels = nullptr);

// The vertices of a mesh, as the importer has them.
struct ClusterVertexSource {
	u32 vertex_count = 0;
	const Vec3* positions = nullptr;
	const Vec3* normals = nullptr;		// required
	const Vec3* tangents = nullptr;		// optional
	const Vec2* uvs = nullptr;			// optional
	const u32* ao = nullptr;			// optional, 4 bytes (u8 x4) of each vertex
	const u32* colors = nullptr;		// optional, 4 bytes (u8 x4) of each vertex
};

// Gives each cluster of `out` (made by buildMeshClusters) its own vertices and packs them, see MeshClusterVertexGPU. Fills vertex_headers, local_indices,
// group_index_offsets, vertex_words, and rewrites MeshClusterGPU::first_index to be group-relative. Positions are rounded to a mesh-wide lattice.
bool packClusterVertices(const ClusterVertexSource& source, MeshClusters& out, IAllocator& allocator);

// Makes the pages (streaming units made of groups, see MeshPageFile) of a mesh.
// False if the groups and the clusters are not valid (a group is not refined from a group with a lower number).
bool buildMeshPages(const MeshClusterGPU* clusters, u32 cluster_count, const MeshGroupFile* groups, u32 group_count, MeshPages& out, IAllocator& allocator);

} // namespace Lumix
