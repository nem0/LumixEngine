#ifndef CLUSTER_TREE_HLSLI
#define CLUSTER_TREE_HLSLI

// The trees of nodes over the clusters of meshes (src/renderer/mesh_clusters.h), shared by scene_cull.hlsl, which tests the roots of the trees of the visible
// instances, and cluster_cull.hlsl, which traverses the rest. Expects common.hlsli and scene_layout.hlsli, and the uniforms `u` with planes, lod_k,
// is_ortho and models (the same meaning in both shaders).
//
// The work between the two is a ring of (item, node) entries in the scratch buffer (PERSIST_NODE_RING_*). The item of an entry is the slot of a model instance or
// PERSIST_ITEM_CHUNK with the index of the chunk instance in the list of chunk tree items; its transform and mesh offsets are loaded where it is tested.

struct MeshDesc {
	uint clusters;				// byte offset in the cluster data of MeshClusterGPU[]
	uint nodes;					// byte offset in the cluster data of MeshNodeGPU[node_count], the roots are the last root_count
	uint node_count;
	uint first_root;			// the roots are the nodes from here to node_count
	uint cluster_count;
	uint mesh_index;			// in the table of models
	uint groups;				// byte offset in the cluster data of the table of groups (MeshGroupAddressGPU, 16 bytes), the flags are the last word
};

// the description of a model of the table of models of the GPU scene (GPUClusterModel), `model` is its index in the table. The nodes follow the clusters (72 bytes each),
// the roots follow the nodes (52 bytes each), see gpu_cluster_models.h
MeshDesc loadSceneDesc(uint model) {
	const ClusterModel cm = bindless_buffers[u.models].Load<ClusterModel>(model * CLUSTER_MODEL_STRIDE);
	MeshDesc r;
	r.clusters = cm.clusters;
	r.nodes = cm.clusters + cm.cluster_count * CLUSTER_STRIDE;
	r.cluster_count = cm.cluster_count;
	r.node_count = cm.node_count;
	r.first_root = cm.node_count - cm.root_count;
	r.groups = cm.group_table;
	r.mesh_index = model;
	return r;
}

// the transform of an instance, the position is relative to the camera of the culling
struct Instance {
	float4 rot;
	float3 pos;
	float3 scale;
};

// what an item is: the model, the instance and its scale
struct TreeItem {
	MeshDesc desc;
	Instance instance;
	uint slot;
	uint instance_ref;
	float max_scale;
};

// false if no cluster of the node can be selected, then the node and everything under it is skipped
bool isNodeNeeded(MeshNode node, Instance instance, float max_scale) {
	const float4 bounds = node.bounds;
	const float4 lod_bounds = node.lod_bounds;
	const bool unrefined = node.unrefined != 0;
	float3 center = instance.pos + rotateByQuat(instance.rot, bounds.xyz * instance.scale);

	// The distance of a cluster is measured from the sphere of its lod bounds (or the one of its parent), which is inside the lod sphere of the node:
	// it is not nearer than the nearest point of the node sphere and not farther than the farthest one.
	float3 lod_center = instance.pos + rotateByQuat(instance.rot, lod_bounds.xyz * instance.scale);
	float lod_radius = lod_bounds.w * max_scale;
	float to_center = length(lod_center);
	float near_dist = u.is_ortho ? 1 : max(to_center - lod_radius, 1e-4);
	float far_dist = u.is_ortho ? 1 : to_center + lod_radius;
	bool needed = insideFrustum(u.planes, center, bounds.w * max_scale);
	// none of the clusters is accurate enough (not if a cluster of the node has no loaded children: it is drawn however coarse it is)
	if (!unrefined && node.min_error * max_scale > u.lod_k * far_dist) needed = false;
	// the parents of all the clusters are accurate enough, they are drawn instead (clusters without a parent have FLT_MAX)
	if (node.max_parent_error < 1e30 && node.max_parent_error * max_scale <= u.lod_k * near_dist) needed = false;
	return needed;
}

uint ringAddress(uint index) {
	return PERSIST_NODE_RING_BASE + (index & PERSIST_NODE_RING_MASK) * 8;
}

// the .y of a ring entry for a needed node that is not a leaf (the leaves go to the list of leaves): the range of its children, so that the consumer does not load the node
uint persistEntry(uint first, uint count_and_flags) {
	return PERSIST_ENTRY_VALID | (((count_and_flags & NODE_COUNT_MASK) - 1) << PERSIST_ENTRY_COUNT_SHIFT) | first;
}

// Reserves n entries of the ring for this thread (all threads of the wave that are here): `ok` is false if they do not fit, then they are dropped (a part of the mesh is
// missing in this frame, which is better than a hang), else they are at the indices from `at`. The nodes of the ring are needed (isNodeNeeded), the producer tests them
// before it pushes them. The body of the functions that push to the ring, which differ in the types of the buffers.
// COUNTER_PERSIST_NODE_PENDING is the guard: an entry is consumed when it is done, so the pending entries are the ones in the ring. When the entries do not fit, the
// counter is restored, it does not reach 0 in the meantime: the producer of the persistent threads is pending until after it pushed.
#define RESERVE_RING(counter, n, at, ok) { \
	const uint total_ = WaveActiveSum(n); \
	uint base_ = 0; \
	uint ok_ = total_ > 0 ? 1 : 0; \
	if (WaveIsFirstLane() && total_ > 0) { \
		uint pending_; \
		counter.InterlockedAdd(COUNTER_PERSIST_NODE_PENDING, total_, pending_); \
		if (pending_ + total_ > PERSIST_RING_LIMIT) { \
			counter.InterlockedAdd(COUNTER_PERSIST_NODE_PENDING, 0u - total_, pending_); \
			ok_ = 0; \
		} \
		else counter.InterlockedAdd(COUNTER_PERSIST_NODE_WRITE, total_, base_); \
	} \
	ok = WaveReadLaneFirst(ok_) != 0; \
	at = WaveReadLaneFirst(base_) + WavePrefixSum(n); \
}

#endif
