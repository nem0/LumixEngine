#include "engine/shaders/common/common.hlsli"
#include "engine/shaders/gpu_scene/scene_layout.hlsli"
#include "engine/shaders/gpu_scene/hzb_common.hlsli"

struct UniformData {
	float4 planes[6];
	float4 cull_offset;				// xyz: the camera of the drawing - the camera of the culling, for the depth bins (the positions of the tests are relative to the camera of the culling)
	float lod_k;					// cluster is accurate enough if error <= lod_k * distance
	uint is_ortho;
	BufferHandle items;				// the chunk tree items of scene_cull.hlsl (ChunkTreeItem, 16 B: model, chunk slot, 1 + instance, padding)
	uint selected_capacity;			// entries of selected and of voxel_clusters
	int3 cam_p;						// the camera of the culling in the fixed point of the GPU scene, the positions of instances are relative to it
	RWBufferHandle scratch;			// the list of ranges of groups (GROUP_ENTRY_BASE) and the list of candidate clusters (at the start)
	float3 cam_frac;				// the camera - cam_p * POS_UNIT, subtracted from the positions of the instances
	RWBufferHandle selected;		// selected clusters: the count at SELECTED_COUNT, the entries of 16 bytes from SELECTED_HEADER (slot, mesh, cluster | depth_bin << SELECTED_DEPTH_BIN_SHIFT, instance_ref)
	BufferHandle models;			// GPUClusterModel[], 32 bytes
	BufferHandle instances;			// the model instances of the GPU scene, 96 bytes
	BufferHandle chunks;			// the chunks of instanced models (GPUSceneChunk, 32 bytes)
	BufferHandle cluster_data;		// the buffer with the clusters and nodes of all meshes, see MeshDesc
	RWBufferHandle counts;			// counters of scene_cull.hlsl and GROUP_CULL
	RWBufferHandle feedback;		// one bit for each page of the meshes that stream, the CPU clears the bits after reading them
	RWBufferHandle occluded;		// occluded clusters from pass 1, laid out like selected, an entry per cluster (slot, mesh, cluster, instance_ref)
	RWBufferHandle args;			// indirect dispatch args, ARGS_GROUPS (GROUP_ARGS), ARGS_LEAVES (LEAF_ARGS) and ARGS_POST (POST_ARGS)
	RWBufferHandle voxel_clusters;	// selected voxel clusters (index_count == 0), laid out like selected; 0: they go to selected
	BufferHandle occluded_ro;		// read-only view of occluded, for the passes that only read it (POST_OCCLUDED)
	uint feedback_capacity;			// page ids (bits) in feedback, 0 if there is none
	uint occluded_capacity;			// entries of occluded
	BufferHandle bounds;			// GPUSceneBounds[] of the model instances (the sphere of an instance that is retested in POST_OCCLUDED)
	uint padding0;
	uint padding1;
	uint padding2;
	HZBUniforms hzb;
};
ConstantBuffer<UniformData> u : register(b4);

#define GROUP_SIZE 64

#include "engine/shaders/gpu_scene/cluster_tree.hlsli"

// ---- helpers ----------------------------------------------------------------------------------------------------------------------------------------------------

uint threadIndex(uint3 group_id, uint3 group_thread_id) {
	return (group_id.y * MAX_GROUPS_X + group_id.x) * GROUP_SIZE + group_thread_id.x;
}

float3 toView(Instance instance, float3 local_pos) {
	return instance.pos + rotateByQuat(instance.rot, local_pos * instance.scale);
}

// the item of an entry: the slot of a model instance, or with ITEM_CHUNK the index of a chunk instance in the list of chunk tree items (see scene_cull.hlsl)
TreeItem loadItem(uint item) {
	TreeItem r;
	uint model;
	if (item & ITEM_CHUNK) {
		const ChunkTreeItem chunk_item = bindless_buffers[u.items].Load<ChunkTreeItem>((item & ITEM_INDEX_MASK) * CHUNK_TREE_ITEM_STRIDE);
		model = chunk_item.model;
		r.slot = chunk_item.slot;
		r.instance_ref = chunk_item.instance;
		loadChunkInstanceTransform(u.chunks, u.cam_p, u.cam_frac, r.slot, r.instance_ref, r.instance.rot, r.instance.pos, r.instance.scale);
	}
	else {
		r.slot = item & ITEM_INDEX_MASK;
		r.instance_ref = 0;
		loadModelInstanceTransform(u.instances, u.cam_p, u.cam_frac, r.slot, r.instance.rot, r.instance.pos, r.instance.scale, model);
	}
	r.desc = loadSceneDesc(model);
	r.max_scale = max(r.instance.scale.x, max(r.instance.scale.y, r.instance.scale.z));
	return r;
}

// the item of an entry of u.occluded, which has the slot and instance of the item
TreeItem loadOccludedItem(uint slot, uint mesh_index, uint instance_ref) {
	TreeItem r;
	r.slot = slot;
	r.instance_ref = instance_ref;
	r.desc = loadSceneDesc(mesh_index);
	loadSceneTransform(u.instances, u.chunks, u.cam_p, u.cam_frac, slot, instance_ref, r.instance.rot, r.instance.pos, r.instance.scale);
	r.max_scale = max(r.instance.scale.x, max(r.instance.scale.y, r.instance.scale.z));
	return r;
}

// `error` is in the space of the mesh (scaled by the caller). Clusters without a parent have FLT_MAX error.
bool isErrorSmall(float error, float3 center, float radius) {
	const float dist = u.is_ortho ? 1 : max(length(center) - radius, 1e-4);
	return error < 1e30 && error <= u.lod_k * dist;
}

// the depth bin is relative to the camera of the drawing, `center` to the camera of the culling (they differ if the culling camera is frozen)
uint computeDepthBin(float3 center) {
	const float3 c = center - u.cull_offset.xyz;
	const float b = (log2(max(dot(c, c), 0.25)) + 2.0) * (31.0 / 18.0);
	return (uint)clamp(b, 0.0, 31.0);
}

void markFeedback(RWByteAddressBuffer feedback, uint page) {
	const uint address = (page >> 5) * 4;
	const uint bit = 1u << (page & 31);
	if ((feedback.Load(address) & bit) == 0) feedback.InterlockedOr(address, bit);
}

// ---- the cluster ------------------------------------------------------------------------------------------------------------------------------------------------

// What a cluster is drawn with. The error of a cluster and the sphere that it is projected from are the parent error and sphere of the group that it was refined from
// (the finest clusters have error 0), its children are in that group. The row of that group is loaded together with the one of the group of the cluster,
// where the flags of the cluster are.
struct ClusterLod {
	bool finest;
	bool error_small;			// accurate enough
	uint children_flags;		// of the group of the children, GROUP_FLAG_LOADED if they do not matter (finest or error_small)
};

MeshGroupAddress loadRefinedRow(ByteAddressBuffer data, MeshDesc desc, MeshCluster cl, out bool finest) {
	finest = cl.refined_group == NO_GROUP;
	return data.Load<MeshGroupAddress>(desc.groups + (finest ? cl.group : cl.refined_group) * GROUP_STRIDE);
}

ClusterLod computeClusterLod(TreeItem item, MeshGroupAddress refined_row, bool finest) {
	ClusterLod r;
	r.finest = finest;
	r.error_small = finest || isErrorSmall(refined_row.parent_error * item.max_scale, toView(item.instance, refined_row.parent_center), refined_row.parent_radius * item.max_scale);
	// the children only matter if the cluster is not accurate enough (to reject it, or to request them in the feedback)
	r.children_flags = (r.error_small || finest) ? GROUP_FLAG_LOADED : refined_row.flags;
	return r;
}

// Streaming: the clusters of a group that is not loaded are not drawn. A cluster whose children are not loaded is drawn as if it was accurate enough, if its parent is not drawn
// instead. The parent decides the same for all clusters of the group, so there are no holes and no overlaps.
bool isDrawn(ClusterLod lod) {
	return lod.error_small || (lod.children_flags & GROUP_FLAG_LOADED) == 0;
}

void reportStreamFeedback(uint own_flags, ClusterLod lod) {
	if (u.feedback_capacity == 0) return;
	RWByteAddressBuffer feedback = bindless_rw_buffers[u.feedback];
	const uint own_page = own_flags >> GROUP_PAGE_SHIFT;
	if (own_page < u.feedback_capacity) markFeedback(feedback, own_page);

	const uint child_page = lod.children_flags >> GROUP_PAGE_SHIFT;
	const bool wants_children = (lod.children_flags & GROUP_FLAG_LOADED) == 0 && !lod.error_small;
	if (wants_children && child_page < u.feedback_capacity) markFeedback(feedback, child_page);
}

// Appends to u.selected, or to u.voxel_clusters for voxel clusters. The whole wave appends to both lists (with a count of 0 for the lanes of the other one),
// so the index of each buffer stays uniform.
void appendSelected(bool active, bool is_voxel, TreeItem item, uint cluster, float3 center) {
	if (!WaveActiveAnyTrue(active)) return;	// nothing to append in this wave
	const uint packed = cluster | (computeDepthBin(center) << SELECTED_DEPTH_BIN_SHIFT);
	const uint4 value = uint4(item.slot, item.desc.mesh_index, packed, item.instance_ref);
	const bool to_voxels = active && is_voxel && u.voxel_clusters != 0;
	const bool to_selected = active && !to_voxels;
	RWByteAddressBuffer voxels = bindless_rw_buffers[u.voxel_clusters];
	RWByteAddressBuffer selected = bindless_rw_buffers[u.selected];
	const uint voxel_at = waveAppend(voxels, SELECTED_COUNT, to_voxels ? 1 : 0);
	const uint selected_at = waveAppend(selected, SELECTED_COUNT, to_selected ? 1 : 0);
	if (to_voxels) {
		if (voxel_at < u.selected_capacity) voxels.Store4(SELECTED_HEADER + voxel_at * SELECTED_STRIDE, value);
	}
	else if (to_selected && selected_at < u.selected_capacity) selected.Store4(SELECTED_HEADER + selected_at * SELECTED_STRIDE, value);
}

// one entry of u.occluded for each occluded cluster
void appendOccluded(bool occluded, TreeItem item, uint cluster) {
	RWByteAddressBuffer list = bindless_rw_buffers[u.occluded];
	const uint at = waveAppend(list, SELECTED_COUNT, occluded ? 1 : 0);
	if (occluded && at < u.occluded_capacity) {
		list.Store4(SELECTED_HEADER + at * SELECTED_STRIDE, uint4(item.slot, item.desc.mesh_index, cluster, item.instance_ref));
	}
}

bool isVoxelCluster(MeshCluster cl) {
	return (cl.index_count_material & CLUSTER_INDEX_COUNT_MASK) == 0;
}

// ---- passes -----------------------------------------------------------------------------------------------------------------------------------------------------

[numthreads(GROUP_SIZE, 1, 1)]
void main(uint3 group_id : SV_GroupID, uint3 group_thread_id : SV_GroupThreadID) {
	#if defined GROUP_ARGS
		if (group_thread_id.x == 0) {
			const uint count = min(bindless_rw_buffers[u.counts].Load(COUNTER_GROUP_ENTRIES), GROUP_ENTRY_CAP);
			bindless_rw_buffers[u.args].Store3(ARGS_GROUPS, dispatchGroups(count));
		}

	#elif defined GROUP_CULL || defined GROUP_CULL_POST
		// GROUP_CULL_POST tests the groups of the instances that were hidden in pass 1 and are not in pass 2 (POST_OCCLUDED): the item of an entry is the index of the entry of the instance
		// in the list of occluded entries, and the HZB is the one of this frame.
		const uint entry_index = group_id.y * MAX_GROUPS_X + group_id.x;
		uint item_index = 0;
		uint leaf_first = 0;
		uint leaf_count = 0;
		uint occluded_clusters = 0;	// clusters of the group if the HZB hides it
		TreeItem hidden_item = (TreeItem)0;
		uint hidden_group = 0;
		// loaded before the count check so the latencies overlap (the scratch buffer is larger than the list of ranges)
		const uint2 entry = bindless_rw_buffers[u.scratch].Load2(GROUP_ENTRY_BASE + entry_index * 8);	// item + 1, groupEntry
		if (entry_index < min(bindless_rw_buffers[u.counts].Load(COUNTER_GROUP_ENTRIES), GROUP_ENTRY_CAP)) {
			item_index = entry.x - 1;
			const uint first = entry.y & GROUP_ENTRY_FIRST_MASK;
			const uint count = (entry.y >> GROUP_ENTRY_COUNT_SHIFT) + 1;
			if (group_thread_id.x < count) {
				#if defined GROUP_CULL_POST
					const uint4 occluded_entry = bindless_buffers[u.occluded_ro].Load4(SELECTED_HEADER + item_index * SELECTED_STRIDE);	// slot, mesh, flag, instance_ref
					const TreeItem item = loadOccludedItem(occluded_entry.x, occluded_entry.y, occluded_entry.w);
				#else
					const TreeItem item = loadItem(item_index);
				#endif
				ByteAddressBuffer data = bindless_buffers[u.cluster_data];
				const uint row = item.desc.groups + (first + group_thread_id.x) * GROUP_STRIDE;
				const MeshGroupCull g = data.Load<MeshGroupCull>(row + GROUP_FLAGS);
				// the error of the parent is scaled with the instance (clusters without a parent have FLT_MAX)
				if (isGroupNeeded(g.node, g.flags, g.parent_error, item.instance, item.max_scale)) {
					leaf_first = g.node.first_cluster;
					leaf_count = g.node.cluster_count;
					#if defined GROUP_CULL_POST
					{
						const float3 gc = toView(item.instance, g.node.bounds.xyz);
						if (isOccludedHZB(u.hzb, gc, g.node.bounds.w * item.max_scale, false)) leaf_count = 0;
					}
					#else
					if (u.hzb.mode == 1) {
						const float3 gc = toView(item.instance, g.node.bounds.xyz);
						if (isOccludedHZB(u.hzb, gc, g.node.bounds.w * item.max_scale, true)) {
							occluded_clusters = leaf_count;
							hidden_item = item;
							hidden_group = first + group_thread_id.x;
							// the clusters of a hidden group are not tested in this pass. The group goes to the list of occluded entries, POST_OCCLUDED tests it
							// again with the HZB of this frame and LEAF_CULL_POST tests the clusters of a group that is not hidden any more.
							leaf_count = 0;
						}
					}
					#endif
				}
			}
		}
		#ifndef GROUP_CULL_POST
		{
			RWByteAddressBuffer stat_counter = bindless_rw_buffers[u.counts];
			waveAppend(stat_counter, COUNTER_GROUPS_OCCLUDED, occluded_clusters > 0 ? 1 : 0);
			waveAppend(stat_counter, COUNTER_GROUP_CLUSTERS_OCCLUDED, occluded_clusters);
		}
		#endif
		#ifndef GROUP_CULL_POST
			appendOccluded(occluded_clusters > 0, hidden_item, hidden_group | OCCLUDED_GROUP_FLAG);
		#endif
		RWByteAddressBuffer candidate_counter = bindless_rw_buffers[u.counts];
		RWByteAddressBuffer candidates = bindless_rw_buffers[u.scratch];
		const uint candidate_at = waveAppend(candidate_counter, COUNTER_CANDIDATES, leaf_count);
		for (uint k = 0; k < leaf_count && candidate_at + k < CANDIDATE_LIST_CAP; ++k) {
			candidates.Store2((candidate_at + k) * 8, uint2(item_index, leaf_first + k));
		}

	#elif defined LEAF_ARGS
		if (group_thread_id.x == 0) {
			const uint count = min(bindless_rw_buffers[u.counts].Load(COUNTER_CANDIDATES), CANDIDATE_LIST_CAP);
			bindless_rw_buffers[u.args].Store3(ARGS_LEAVES, dispatchGroups((count + GROUP_SIZE - 1) / GROUP_SIZE));
		}

	#elif defined LEAF_CULL || defined LEAF_CULL_POST
		// LEAF_CULL_POST tests the clusters of the groups that were hidden in pass 1 and are not in pass 2 (POST_OCCLUDED): the item of a candidate is the index of its
		// entry in the list of occluded entries (the tree items are overwritten by the culling of other views), and the HZB is the one of this frame.
		const uint idx = threadIndex(group_id, group_thread_id);
		TreeItem item = (TreeItem)0;
		uint cluster = 0;
		bool selected = false;
		bool is_voxel = false;
		uint own_flags = 0;
		ClusterLod lod = (ClusterLod)0;
		lod.children_flags = GROUP_FLAG_LOADED;
		float3 center = 0;
		float radius = 0;

		// loaded before the count check so the latencies overlap; in bounds because the scratch buffer (SCRATCH_CAPACITY, 12 MB) is larger than the list (CANDIDATE_LIST_CAP * 8 bytes) by more than a group
		const uint2 entry = bindless_rw_buffers[u.scratch].Load2(idx * 8);	// item, cluster
		if (idx < min(bindless_rw_buffers[u.counts].Load(COUNTER_CANDIDATES), CANDIDATE_LIST_CAP)) {
			cluster = entry.y;
			#if defined LEAF_CULL_POST
				const uint4 occluded_entry = bindless_buffers[u.occluded_ro].Load4(SELECTED_HEADER + entry.x * SELECTED_STRIDE);	// slot, mesh, group, instance_ref
				item = loadOccludedItem(occluded_entry.x, occluded_entry.y, occluded_entry.w);
			#else
				item = loadItem(entry.x);
			#endif
			ByteAddressBuffer data = bindless_buffers[u.cluster_data];
			const MeshCluster cl = data.Load<MeshCluster>(item.desc.clusters + cluster * CLUSTER_STRIDE);
			// the parent is the same for the clusters of a group, it is in the table of groups
			const MeshGroupAddress group = data.Load<MeshGroupAddress>(item.desc.groups + cl.group * GROUP_STRIDE);
			bool finest;
			const MeshGroupAddress refined_row = loadRefinedRow(data, item.desc, cl, finest);

			// A cluster is drawn if it is accurate enough and its parent is not. The tests that need no flags of the group are first, the clusters they reject do not load them.
			const float parent_error = group.parent_error < 1e30 ? group.parent_error * item.max_scale : group.parent_error;
			const bool parent_small = isErrorSmall(parent_error, toView(item.instance, group.parent_center), group.parent_radius * item.max_scale);
			if (!parent_small) {
				center = toView(item.instance, cl.bounds.xyz);
				radius = cl.bounds.w * item.max_scale;
				if (insideFrustum(u.planes, center, radius)) {
					own_flags = group.flags;
					if (own_flags & GROUP_FLAG_LOADED) {
						lod = computeClusterLod(item, refined_row, finest);
						selected = isDrawn(lod);
						is_voxel = isVoxelCluster(cl);
					}
				}
			}
		}

		#if defined LEAF_CULL_POST
			const bool occluded = selected && isOccludedHZB(u.hzb, center, radius, false);
		#else
			const bool occluded = selected && u.hzb.mode == 1 && isOccludedHZB(u.hzb, center, radius, true);
			appendOccluded(occluded, item, cluster);
		#endif
		const bool drawn = selected && !occluded;
		if (drawn) reportStreamFeedback(own_flags, lod);
		appendSelected(drawn, is_voxel, item, cluster, center);

	#elif defined POST_ARGS
		if (group_thread_id.x == 0) {
			bindless_rw_buffers[u.selected].Store4(SELECTED_COUNT, uint4(0, 0, 0, 0));
			if (u.voxel_clusters != 0) bindless_rw_buffers[u.voxel_clusters].Store4(SELECTED_COUNT, uint4(0, 0, 0, 0));
			bindless_rw_buffers[u.counts].Store(COUNTER_CANDIDATES, 0);	// POST_OCCLUDED adds the clusters of the groups and the instances that are visible now
			bindless_rw_buffers[u.counts].Store(COUNTER_GROUP_ENTRIES, 0);	// and the ranges of groups of the instances
			const uint count = min(bindless_rw_buffers[u.occluded].Load(SELECTED_COUNT), u.occluded_capacity);
			bindless_rw_buffers[u.args].Store3(ARGS_POST, dispatchGroups((count + GROUP_SIZE - 1) / GROUP_SIZE));
		}

	#elif defined POST_OCCLUDED
		const uint idx = threadIndex(group_id, group_thread_id);
		ByteAddressBuffer occluded_list = bindless_buffers[u.occluded_ro];
		TreeItem item = (TreeItem)0;
		uint cluster = 0;
		bool drawn = false;
		bool is_voxel = false;
		float3 center = 0;
		uint leaf_first = 0;
		uint leaf_count = 0;
		// issue both loads up front so their latencies overlap; in bounds because the buffer is padded by one group (pipeline.cpp)
		const uint4 entry = occluded_list.Load4(SELECTED_HEADER + idx * SELECTED_STRIDE);	// slot, mesh, cluster (a group with OCCLUDED_GROUP_FLAG), instance_ref
		if (idx < min(occluded_list.Load(SELECTED_COUNT), u.occluded_capacity)) {
			item = loadOccludedItem(entry.x, entry.y, entry.w);
			ByteAddressBuffer data = bindless_buffers[u.cluster_data];
			if (entry.z & OCCLUDED_INSTANCE_FLAG) {
				// an instance that pass 1 found hidden: the sphere that scene_cull.hlsl tested (the bounds of a model instance, the sphere of a chunk instance), then, if it is visible now,
				// what scene_cull.hlsl does for an instance: the levels of its DAG, their groups are tested by GROUP_CULL_POST and the clusters by LEAF_CULL_POST
				float3 sphere_center;
				float sphere_radius;
				if (entry.w == 0) {
					const uint4 b = bindless_buffers[u.bounds].Load4(entry.x * BOUNDS_STRIDE);
					sphere_center = float3(asint(b.xyz) - u.cam_p) * SCENE_POS_UNIT - u.cam_frac;
					sphere_radius = asfloat(b.w);
				}
				else {
					sphere_center = item.instance.pos;
					sphere_radius = asfloat(bindless_buffers[u.chunks].Load(entry.x * CHUNK_STRIDE + CHUNK_INSTANCE_RADIUS)) * item.instance.scale.x;
				}
				if (!isOccludedHZB(u.hzb, sphere_center, sphere_radius, false)) {
					emitClusterCullWorkForLevels(bindless_rw_buffers[u.counts], item, idx);
				}
			}
			else if (entry.z & OCCLUDED_GROUP_FLAG) {
				// a group that pass 1 found hidden (it passed the frustum and lod tests): if it is visible now, LEAF_CULL_POST tests its clusters
				const uint row = item.desc.groups + (entry.z & ~OCCLUDED_GROUP_FLAG) * GROUP_STRIDE;
				const MeshGroupCull g = data.Load<MeshGroupCull>(row + GROUP_FLAGS);
				const float3 group_center = toView(item.instance, g.node.bounds.xyz);
				if (!isOccludedHZB(u.hzb, group_center, g.node.bounds.w * item.max_scale, false)) {
					leaf_first = g.node.first_cluster;
					leaf_count = g.node.cluster_count;
				}
			}
			else {
				// the cluster passed the other tests in pass 1, only the occlusion is left
				cluster = entry.z;
				const MeshCluster cl = data.Load<MeshCluster>(item.desc.clusters + cluster * CLUSTER_STRIDE);
				center = toView(item.instance, cl.bounds.xyz);
				drawn = !isOccludedHZB(u.hzb, center, cl.bounds.w * item.max_scale, false);
				if (drawn) {
					bool finest;
					const MeshGroupAddress refined_row = loadRefinedRow(data, item.desc, cl, finest);
					reportStreamFeedback(data.Load(item.desc.groups + cl.group * GROUP_STRIDE + GROUP_FLAGS), computeClusterLod(item, refined_row, finest));
					is_voxel = isVoxelCluster(cl);
				}
			}
		}
		appendSelected(drawn, is_voxel, item, cluster, center);
		{
			RWByteAddressBuffer candidate_counter = bindless_rw_buffers[u.counts];
			RWByteAddressBuffer candidates = bindless_rw_buffers[u.scratch];
			const uint candidate_at = waveAppend(candidate_counter, COUNTER_CANDIDATES, leaf_count);
			for (uint k = 0; k < leaf_count && candidate_at + k < CANDIDATE_LIST_CAP; ++k) {
				candidates.Store2((candidate_at + k) * 8, uint2(idx, leaf_first + k));	// the entry of the group in the list of occluded entries, the cluster
			}
		}
	#endif
}
