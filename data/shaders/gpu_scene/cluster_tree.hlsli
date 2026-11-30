#ifndef CLUSTER_TREE_HLSLI
#define CLUSTER_TREE_HLSLI

// What the culling tests before the clusters (src/renderer/mesh_clusters.h): a record for each level of the DAG (MeshLodGPU), and the groups of the level (MeshGroupGPU, consecutive).
// Shared by scene_cull.hlsl, which tests the levels of the visible instances, and cluster_cull.hlsl, which tests the groups of the needed levels. Expects common.hlsli and
// scene_layout.hlsli, and the uniforms `u` with planes, lod_k, is_ortho and models (the same meaning in both shaders).
//
// The work between the two is a list of entries in the scratch buffer (GROUP_ENTRY_*): (item, a range of up to GROUP_ENTRY_SIZE groups). The item of an entry is the slot of
// a model instance or ITEM_CHUNK with the index of the chunk instance in the list of chunk tree items; its transform and mesh offsets are loaded where it is tested.

struct MeshDesc {
	uint clusters;				// byte offset in the cluster data of MeshClusterGPU[]
	uint lods;					// byte offset in the cluster data of MeshLodGPU[lod_count]
	uint lod_count;
	uint cluster_count;
	uint mesh_index;			// in the table of models
	uint groups;				// byte offset in the cluster data of the table of groups (MeshGroupGPU, GROUP_STRIDE bytes): addresses, flags, the parent of the clusters of the group and what GROUP_CULL tests
};

// the description of a model of the table of models of the GPU scene (GPUClusterModel), `model` is its index in the table. The levels follow the clusters (CLUSTER_STRIDE bytes each),
// see gpu_cluster_models.h
MeshDesc loadSceneDesc(uint model) {
	const ClusterModel cm = bindless_buffers[u.models].Load<ClusterModel>(model * CLUSTER_MODEL_STRIDE);
	MeshDesc r;
	r.clusters = cm.clusters;
	r.lods = cm.clusters + cm.cluster_count * CLUSTER_STRIDE;
	r.lod_count = cm.lod_count;
	r.cluster_count = cm.cluster_count;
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

// false if no cluster of a level or of a group can be selected, then the level or the group is skipped with all its clusters. `bounds` is the sphere around the clusters, `lod_bounds`
// the sphere that the distance is measured from: the spheres of lod and parent bounds of the clusters, which are inside it. `unrefined`: a cluster has children that are not loaded.
bool isNeeded(float4 bounds, float4 lod_bounds, float min_error, float max_parent_error, bool unrefined, Instance instance, float max_scale) {
	float3 center = instance.pos + rotateByQuat(instance.rot, bounds.xyz * instance.scale);

	// The distance of a cluster is measured from the sphere of its lod bounds (or the one of its parent), which is inside the lod sphere:
	// it is not nearer than the nearest point of the sphere and not farther than the farthest one.
	float3 lod_center = instance.pos + rotateByQuat(instance.rot, lod_bounds.xyz * instance.scale);
	float lod_radius = lod_bounds.w * max_scale;
	float to_center = length(lod_center);
	float near_dist = u.is_ortho ? 1 : max(to_center - lod_radius, 1e-4);
	float far_dist = u.is_ortho ? 1 : to_center + lod_radius;
	bool needed = insideFrustum(u.planes, center, bounds.w * max_scale);
	// none of the clusters is accurate enough (not if a cluster has no loaded children: it is drawn however coarse it is)
	if (!unrefined && min_error * max_scale > u.lod_k * far_dist) needed = false;
	// the parents of all the clusters are accurate enough, they are drawn instead (clusters without a parent have FLT_MAX)
	if (max_parent_error < 1e30 && max_parent_error * max_scale <= u.lod_k * near_dist) needed = false;
	return needed;
}

bool isLodNeeded(MeshLod lod, Instance instance, float max_scale) {
	return isNeeded(lod.bounds, lod.lod_bounds, lod.min_error, lod.max_parent_error, (lod.count_and_flags & LOD_UNREFINED_BIT) != 0, instance, max_scale);
}

// the node is the part of the row of the group that follows MeshGroupAddress, `address_flags` and `parent_error` are of the first part
bool isGroupNeeded(MeshGroupNode node, uint address_flags, float parent_error, Instance instance, float max_scale) {
	return isNeeded(node.bounds, node.lod_bounds, node.min_error, parent_error, (address_flags & GROUP_FLAG_UNREFINED) != 0, instance, max_scale);
}

uint groupEntryAddress(uint index) {
	return GROUP_ENTRY_BASE + index * 8;
}

// the .y of an entry of the list of ranges of groups: `count` groups from `first`
uint groupEntry(uint first, uint count) {
	return ((count - 1) << GROUP_ENTRY_COUNT_SHIFT) | first;
}

// Reserves n entries of the list for this thread (all threads of the wave that are here): `ok` is false if they do not fit, then they are dropped (a part of the mesh is
// missing in this frame, which is better than a hang), else they are at the indices from `at`. The counter does not go over the capacity: the reservation that does not fit
// gives its entries back, so the entries up to the counter are all written.
#define RESERVE_GROUP_ENTRIES(counter, n, at, ok) { \
	const uint total_ = WaveActiveSum(n); \
	uint base_ = 0; \
	uint ok_ = total_ > 0 ? 1 : 0; \
	if (WaveIsFirstLane() && total_ > 0) { \
		counter.InterlockedAdd(COUNTER_GROUP_ENTRIES, total_, base_); \
		if (base_ + total_ > GROUP_ENTRY_CAP) { \
			uint over_; \
			counter.InterlockedAdd(COUNTER_GROUP_ENTRIES, 0u - total_, over_); \
			ok_ = 0; \
		} \
	} \
	ok = WaveReadLaneFirst(ok_) != 0; \
	at = WaveReadLaneFirst(base_) + WavePrefixSum(n); \
}

#endif
