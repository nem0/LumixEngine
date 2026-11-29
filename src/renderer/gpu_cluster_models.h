#pragma once

#include "engine/lumix.h"

#include "core/array.h"
#include "core/hash_map.h"
#include "renderer/gpu_table.h"

namespace Lumix {

struct GPUSceneRegistry;
struct Model;

// Models with clusters (Model::hasClusters) of the GPU scene: their meshes are DAGs of clusters, which scene_cull.hlsl and cluster_cull.hlsl select from, see
// mesh_clusters.h. The ids of these models are the indices of GPUClusterModels::entries. Models without clusters are in gpu_lod_models.h.

// Static data of a model with clusters, 32 bytes, read by the passes that select clusters and by the draws. The model has the DAG of clusters of its first LOD (all
// its submeshes baked into one). A model that can not be drawn is all zeros.
// Everything else that the shaders need is derived from these, with the functions below (the same formulas are in cluster_cull.hlsl, scene_cull.hlsl and
// vertex_pulling.hlsli): the table of the model (Mesh::cluster_table_offset) is MeshClusterGPU[cluster_count], MeshNodeGPU[node_count] (the roots are the last root_count), and then,
// 16 byte aligned, MeshClusterVertexGPU[cluster_count] (the headers of the clusters, vertex_pulling.hlsli).
struct GPUClusterModel {
	u32 clusters;			// byte offset in the buffer of cluster data (ClusterStreamer::getDataBuffer) of the table of the model
	u32 group_table;		// byte offset in the same buffer of MeshGroupAddressGPU[], where the vertices and the u16 indices (local to a cluster, tightly packed, see MeshClusterGPU::first_index) of the clusters of each group are
	u32 cluster_count;
	u32 node_count;
	u32 root_count;
	u32 padding0;
	u32 material_entry;		// the first entry of the default material set of the model (GPUSceneRegistry::set_table), the entry of a cluster is material_entry + its material index
	u32 padding1;
};
static_assert(sizeof(GPUClusterModel) == 32);

constexpr u32 CLUSTER_GPU_SIZE = 72;		// sizeof(MeshClusterGPU)
constexpr u32 CLUSTER_NODE_GPU_SIZE = 52;	// sizeof(MeshNodeGPU)
constexpr u32 CLUSTER_HEADER_GPU_SIZE = 48;	// sizeof(MeshClusterVertexGPU)

inline u32 clusterNodesOffset(const GPUClusterModel& m) { return m.clusters + m.cluster_count * CLUSTER_GPU_SIZE; }
inline u32 clusterHeadersOffset(const GPUClusterModel& m) {
	return m.clusters + ((m.cluster_count * CLUSTER_GPU_SIZE + m.node_count * CLUSTER_NODE_GPU_SIZE + 15) & ~15u);
}

struct GPUClusterModelEntry {
	const Model* model;		// null: the id is free
	u32 refs;
	u32 default_set;
	u32 tree_depth;			// the depth of its tree
};

struct GPUClusterModels {
	GPUClusterModels(IAllocator& allocator);

	Array<GPUClusterModelEntry> entries;	// by id
	Array<u32> free_entries;
	HashMap<const Model*, u32> map;
	GPUMirror model_table;				// GPUClusterModel[] by id
	Array<u32> depth_counts;			// models whose deepest tree has each depth
};

// The id of the model if it is there (it is not counted), INVALID_MODEL if it is not
u32 findClusterModel(const GPUClusterModels& models, const Model& model);
// The model gets an id, counted once, its entry is written when it is complete (a model that is not complete is all zeros).
u32 addClusterModel(GPUSceneRegistry& res, const Model& model);
void releaseClusterModel(GPUSceneRegistry& res, u32 id);
// true if the mesh of the model is one of the meshes of its first LOD that have clusters in the table, see Model::getClusterMeshesEnd
bool isClusterMeshDrawn(const Model& model, u32 mesh_index);

void flushClusterModels(GPUSceneRegistry& res);
void destroyClusterModels(GPUSceneRegistry& res);
u32 getMaxTreeDepth(const GPUClusterModels& models);	// of the models of the table

} // namespace Lumix
