#include "engine/shaders/common/common.hlsli"
#include "engine/shaders/gpu_scene/scene_layout.hlsli"
#include "engine/shaders/gpu_scene/hzb_common.hlsli"

struct UniformData {
	float4 planes[6];
	float4 cull_offset;				// xyz: the camera of the drawing - the camera of the culling, for the depth bins (the positions of the tests are relative to the camera of the culling)
	float lod_k;					// cluster is accurate enough if error <= lod_k * distance
	uint is_ortho;
	BufferHandle items;				// the chunk tree items of scene_cull.hlsl (ChunkTreeItem, 16 B: model, chunk slot, 1 + instance, padding)
	uint padding_items;
	int3 cam_p;						// the camera of the culling in the fixed point of the GPU scene, the positions of instances are relative to it
	uint selected_capacity;			// entries of selected and of voxel_clusters
	float3 cam_frac;				// the camera - cam_p * POS_UNIT, subtracted from the positions of the instances
	RWBufferHandle scratch;			// the list of ranges of groups (GROUP_ENTRY_BASE) and the list of candidate clusters (at the start)
	RWBufferHandle selected;		// selected clusters: the count at SELECTED_COUNT, the entries of 16 bytes from SELECTED_HEADER (slot, mesh, cluster | depth_bin << SELECTED_DEPTH_BIN_SHIFT, instance_ref)
	BufferHandle models;			// GPUClusterModel[], 32 bytes
	BufferHandle instances;			// the model instances of the GPU scene, 96 bytes
	BufferHandle chunks;			// the chunks of instanced models (GPUSceneChunk, 32 bytes)
	BufferHandle cluster_data;		// the buffer with the clusters and nodes of all meshes, see MeshDesc
	RWBufferHandle counts;			// counters of scene_cull.hlsl and GROUP_CULL
	RWBufferHandle feedback;		// one bit for each page of the meshes that stream, the CPU clears the bits after reading them
	RWBufferHandle occluded;		// occluded clusters from pass 1, laid out like selected, an entry per cluster (slot, mesh, cluster, instance_ref)
	uint feedback_capacity;			// page ids (bits) in feedback, 0 if there is none
	uint occluded_capacity;			// entries of occluded
	RWBufferHandle args;			// indirect dispatch args, ARGS_GROUPS (GROUP_ARGS), ARGS_LEAVES (LEAF_ARGS) and ARGS_POST (POST_ARGS)
	RWBufferHandle voxel_clusters;	// selected voxel clusters (index_count == 0), laid out like selected; 0: they go to selected
	HZBUniforms hzb;
};
ConstantBuffer<UniformData> u : register(b4);

#define GROUP_SIZE 64

#include "engine/shaders/gpu_scene/cluster_tree.hlsli"

Instance loadInstance(uint slot, uint instance) {
	Instance r;
	loadSceneTransform(u.instances, u.chunks, u.cam_p, u.cam_frac, slot, instance, r.rot, r.pos, r.scale);
	return r;
}

bool isErrorSmall(float error, float3 center, float radius) {
	float dist = u.is_ortho ? 1 : max(length(center) - radius, 1e-4);
	// clusters without a parent have FLT_MAX error
	return error < 1e30 && error <= u.lod_k * dist;
}

void markFeedback(RWByteAddressBuffer feedback, uint id) {
	const uint address = (id >> 5) * 4;
	const uint bit = 1u << (id & 31);
	if ((feedback.Load(address) & bit) == 0) feedback.InterlockedOr(address, bit);
}

uint computeDepthBin(float3 center) {
	const float dist2 = dot(center, center);
	const float b = (log2(max(dist2, 0.25)) + 2.0) * (31.0 / 18.0);
	return (uint)clamp(b, 0.0, 31.0);
}

void reportStreamFeedback(uint own_flags, uint child_flags, bool error_small) {
	RWByteAddressBuffer feedback = bindless_rw_buffers[u.feedback];
	const uint own_id = own_flags >> GROUP_PAGE_SHIFT;
	if (own_id < u.feedback_capacity) markFeedback(feedback, own_id);

	const bool refined = (child_flags & GROUP_FLAG_LOADED) != 0;
	const uint child_id = child_flags >> GROUP_PAGE_SHIFT;
	if (!refined && !error_small && child_id < u.feedback_capacity) markFeedback(feedback, child_id);
}

// `center` is relative to the camera of the culling, the depth bin is relative to the camera of the drawing (they differ if the culling camera is frozen)
void appendSelectedCluster(bool is_voxel, uint instance_idx, uint mesh_index, uint cluster, float3 center, uint instance_ref) {
	const uint packed = cluster | (computeDepthBin(center - u.cull_offset.xyz) << SELECTED_DEPTH_BIN_SHIFT);
	// the whole wave appends to both lists (with a count of 0 for the lanes of the other one), so the index of each buffer stays uniform
	const bool to_voxels = is_voxel && u.voxel_clusters != 0;
	RWByteAddressBuffer voxels = bindless_rw_buffers[u.voxel_clusters];
	RWByteAddressBuffer selected = bindless_rw_buffers[u.selected];
	const uint voxel_at = waveAppend(voxels, SELECTED_COUNT, to_voxels ? 1 : 0);
	const uint selected_at = waveAppend(selected, SELECTED_COUNT, to_voxels ? 0 : 1);
	const uint4 value = uint4(instance_idx, mesh_index, packed, instance_ref);
	if (to_voxels) {
		if (voxel_at < u.selected_capacity) voxels.Store4(SELECTED_HEADER + voxel_at * SELECTED_STRIDE, value);
	}
	else if (selected_at < u.selected_capacity) selected.Store4(SELECTED_HEADER + selected_at * SELECTED_STRIDE, value);
}

// The clusters of a needed group (any number of them) are candidates: scene_cull.hlsl and GROUP_CULL write one entry (item, cluster) for each
// to a list, and LEAF_CULL tests them, a thread each.
// The occlusion culling is in two passes. The first one appends the clusters hidden by the previous frame to u.occluded instead of drawing them, an entry each;
// the second pass (POST_OCCLUDED) tests the clusters of u.occluded against the depth pyramid of the first one, there is no second traversal of the trees.

#if defined GROUP_CULL || defined LEAF_CULL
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

#endif

[numthreads(GROUP_SIZE, 1, 1)]
void main(uint3 group_id : SV_GroupID, uint3 group_thread_id : SV_GroupThreadID) {
	#if defined GROUP_ARGS
		if (group_thread_id.x == 0) {
			const uint count = min(bindless_rw_buffers[u.counts].Load(COUNTER_GROUP_ENTRIES), GROUP_ENTRY_CAP);
			bindless_rw_buffers[u.args].Store3(ARGS_GROUPS, dispatchGroups(count));
		}
	#elif defined GROUP_CULL
		// a thread group an entry of the list of ranges of groups (scene_cull.hlsl), a thread a group of the range. The clusters of a needed group are appended to the list of
		// candidates that LEAF_CULL tests. No thread returns before the wave intrinsics.
		const uint entry_index = group_id.y * MAX_GROUPS_X + group_id.x;
		uint item_index = 0;
		uint leaf_first = 0;
		uint leaf_count = 0;	// the clusters of the group if it is needed
		if (entry_index < min(bindless_rw_buffers[u.counts].Load(COUNTER_GROUP_ENTRIES), GROUP_ENTRY_CAP)) {
			const uint2 entry = bindless_rw_buffers[u.scratch].Load2(groupEntryAddress(entry_index));	// item + 1, groupEntry
			item_index = entry.x - 1;
			const uint first = entry.y & GROUP_ENTRY_FIRST_MASK;
			const uint count = (entry.y >> GROUP_ENTRY_COUNT_SHIFT) + 1;
			if (group_thread_id.x < count) {
				const TreeItem item = loadItem(item_index);
				ByteAddressBuffer data = bindless_buffers[u.cluster_data];
				const uint row = item.desc.groups + (first + group_thread_id.x) * GROUP_STRIDE;
				const MeshGroupNode node = data.Load<MeshGroupNode>(row + GROUP_NODE_OFFSET);
				const uint flags = data.Load(row + GROUP_FLAGS);
				const float parent_error = asfloat(data.Load(row + GROUP_PARENT_ERROR));
				// the error of the parent is scaled with the instance (clusters without a parent have FLT_MAX)
				if (isGroupNeeded(node, flags, parent_error, item.instance, item.max_scale)) {
					leaf_first = node.first_cluster;
					leaf_count = node.cluster_count;
				}
			}
		}
		RWByteAddressBuffer leaf_counts = bindless_rw_buffers[u.counts];	// only atomics on COUNTER_CANDIDATES, nothing reads it in this pass
		RWByteAddressBuffer scratch = bindless_rw_buffers[u.scratch];
		const uint candidate_at = waveAppend(leaf_counts, COUNTER_CANDIDATES, leaf_count);
		for (uint k = 0; k < leaf_count && candidate_at + k < CANDIDATE_LIST_CAP; ++k) {
			scratch.Store2((candidate_at + k) * 8, uint2(item_index, leaf_first + k));
		}
	#elif defined LEAF_ARGS
		if (group_thread_id.x == 0) {
			const uint count = min(bindless_rw_buffers[u.counts].Load(COUNTER_CANDIDATES), CANDIDATE_LIST_CAP);
			bindless_rw_buffers[u.args].Store3(ARGS_LEAVES, dispatchGroups((count + GROUP_SIZE - 1) / GROUP_SIZE));
		}
	#elif defined LEAF_CULL
		// a thread a candidate cluster of the list of candidates. No thread returns before the wave intrinsics.
		const uint idx = (group_id.y * MAX_GROUPS_X + group_id.x) * GROUP_SIZE + group_thread_id.x;
		TreeItem item = (TreeItem)0;
		uint cluster = 0;
		bool selected = false;				// it is drawn, unless it is occluded
		bool error_small = false;
		bool is_voxel = false;
		uint own_flags = 0;					// of its group
		uint child_flags = GROUP_FLAG_LOADED;	// of the group of its children, GROUP_FLAG_LOADED if they do not matter
		float3 center = 0;					// relative to the camera of the culling
		float radius = 0;
		if (idx < min(bindless_rw_buffers[u.counts].Load(COUNTER_CANDIDATES), CANDIDATE_LIST_CAP)) {
			const uint2 entry = bindless_rw_buffers[u.scratch].Load2(idx * 8);	// item, cluster
			cluster = entry.y;
			{
				// the tests before the occlusion: the level of detail, the frustum and streaming
				item = loadItem(entry.x);
				const Instance instance = item.instance;
				const float max_scale = item.max_scale;
				ByteAddressBuffer clusters = bindless_buffers[u.cluster_data];
				const MeshCluster cl = clusters.Load<MeshCluster>(item.desc.clusters + cluster * CLUSTER_STRIDE);
				// the parent is the same for the clusters of a group, it is in the table of groups. Clusters without a parent have FLT_MAX error
				const MeshGroupAddress group = clusters.Load<MeshGroupAddress>(item.desc.groups + cl.group * GROUP_STRIDE);
				// the error of the cluster and the sphere that it is projected from are the parent error and sphere of the group that it was refined from (the finest clusters have error 0).
				// The row is loaded together with the one of the group of the cluster (the address is known from the cluster), it also has the flags of the children.
				const bool finest = cl.refined_group == NO_GROUP;
				const MeshGroupAddress lod_row = clusters.Load<MeshGroupAddress>(item.desc.groups + (finest ? cl.group : cl.refined_group) * GROUP_STRIDE);
				const float parent_error = group.parent_error < 1e30 ? group.parent_error * max_scale : group.parent_error;

				// the cluster is drawn if it is accurate enough and its parent is not. The tests that need no loads of the flags of the group are first, the clusters they reject do not load them.
				const float3 parent_center = instance.pos + rotateByQuat(instance.rot, group.parent_center * instance.scale);
				if (!isErrorSmall(parent_error, parent_center, group.parent_radius * max_scale)) {
					center = instance.pos + rotateByQuat(instance.rot, cl.bounds.xyz * instance.scale);
					radius = cl.bounds.w * max_scale;
					if (insideFrustum(u.planes, center, radius)) {
						const float3 lod_center = instance.pos + rotateByQuat(instance.rot, lod_row.parent_center * instance.scale);
						error_small = finest || isErrorSmall(lod_row.parent_error * max_scale, lod_center, lod_row.parent_radius * max_scale);

						// Streaming: the clusters of a group that is not loaded are not drawn. A cluster whose children (the group it was refined to) are not loaded is drawn
						// as if it was accurate enough, if its parent is not drawn instead. The parent decides the same for all clusters of the group, so there are no holes and
						// no overlaps. The children only matter if the cluster is not accurate enough (to reject it, or to request them in the feedback).
						own_flags = group.flags;
						if (own_flags & GROUP_FLAG_LOADED) {
							if (!error_small && !finest) child_flags = lod_row.flags;
							const bool refined = (child_flags & GROUP_FLAG_LOADED) != 0;
							selected = error_small || !refined;
							is_voxel = (cl.index_count_material & CLUSTER_INDEX_COUNT_MASK) == 0;
						}
					}
				}
			}
		}

		const bool occluded = selected && u.hzb.mode == 1 && isOccludedHZB(u.hzb, center, radius, true);
		// one entry of u.occluded for each occluded cluster
		RWByteAddressBuffer occluded_list = bindless_rw_buffers[u.occluded];
		const uint occluded_at = waveAppend(occluded_list, SELECTED_COUNT, occluded ? 1 : 0);
		if (occluded && occluded_at < u.occluded_capacity) {
			occluded_list.Store4(SELECTED_HEADER + occluded_at * SELECTED_STRIDE, uint4(item.slot, item.desc.mesh_index, cluster, item.instance_ref));
		}
		if (selected && !occluded) {
			reportStreamFeedback(own_flags, child_flags, error_small);
			appendSelectedCluster(is_voxel, item.slot, item.desc.mesh_index, cluster, center, item.instance_ref);
		}
	#elif defined POST_ARGS
		if (group_thread_id.x == 0) {
			bindless_rw_buffers[u.selected].Store4(SELECTED_COUNT, uint4(0, 0, 0, 0));
			if (u.voxel_clusters != 0) bindless_rw_buffers[u.voxel_clusters].Store4(SELECTED_COUNT, uint4(0, 0, 0, 0));
			const uint count = min(bindless_rw_buffers[u.occluded].Load(SELECTED_COUNT), u.occluded_capacity);
			const uint groups = (count + GROUP_SIZE - 1) / GROUP_SIZE;
			bindless_rw_buffers[u.args].Store3(ARGS_POST, dispatchGroups(groups));
		}
	#elif defined POST_OCCLUDED
		// a thread an entry of u.occluded (a cluster)
		const uint idx = (group_id.y * MAX_GROUPS_X + group_id.x) * GROUP_SIZE + group_thread_id.x;
		RWByteAddressBuffer occluded = bindless_rw_buffers[u.occluded];
		const uint count = min(occluded.Load(SELECTED_COUNT), u.occluded_capacity);
		if (idx >= count) return;

		const uint4 entry = occluded.Load4(SELECTED_HEADER + idx * SELECTED_STRIDE);	// slot, model, cluster, instance_ref
		const uint instance_idx = entry.x;
		const uint mesh_index = entry.y;
		const uint cluster = entry.z;
		const uint instance_ref = entry.w;

		const MeshDesc desc = loadSceneDesc(mesh_index);
		const Instance instance = loadInstance(instance_idx, instance_ref);
		const float max_scale = max(instance.scale.x, max(instance.scale.y, instance.scale.z));

		// the cluster passed the other tests in the first pass, only the occlusion is left
		ByteAddressBuffer clusters = bindless_buffers[u.cluster_data];
		const MeshCluster cl = clusters.Load<MeshCluster>(desc.clusters + cluster * CLUSTER_STRIDE);
		const float3 center = instance.pos + rotateByQuat(instance.rot, cl.bounds.xyz * instance.scale);
		if (isOccludedHZB(u.hzb, center, cl.bounds.w * max_scale, false)) return;

		const bool finest = cl.refined_group == NO_GROUP;
		const MeshGroupAddress lod_row = clusters.Load<MeshGroupAddress>(desc.groups + (finest ? cl.group : cl.refined_group) * GROUP_STRIDE);
		const float3 lod_center = instance.pos + rotateByQuat(instance.rot, lod_row.parent_center * instance.scale);
		const bool error_small = finest || isErrorSmall(lod_row.parent_error * max_scale, lod_center, lod_row.parent_radius * max_scale);
		if (u.feedback_capacity != 0) {
			const uint own_flags = clusters.Load(desc.groups + cl.group * GROUP_STRIDE + GROUP_FLAGS);
			// the children are only requested if the cluster is not accurate enough
			uint child_flags = GROUP_FLAG_LOADED;
			if (!error_small && !finest) child_flags = lod_row.flags;
			reportStreamFeedback(own_flags, child_flags, error_small);
		}
		appendSelectedCluster((cl.index_count_material & CLUSTER_INDEX_COUNT_MASK) == 0, instance_idx, mesh_index, cluster, center, instance_ref);
	#endif
}
