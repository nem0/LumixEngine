// Culling of the clusters of the DAGs of the visible instances (the second half of the culling, after scene_cull.hlsl).
//
// Pass 1 (tested against the HZB of the previous frame, if there is one):
//   GROUP_ARGS    the dispatch of GROUP_CULL, a thread group for each entry of the list of ranges of groups (written by scene_cull.hlsl)
//   GROUP_CULL    a thread for each group of a range: frustum, lod and HZB test, the clusters of a needed group go to the list of candidates
//   LEAF_ARGS     the dispatch of LEAF_CULL, a thread for each candidate
//   LEAF_CULL     a thread for each candidate cluster: lod, frustum, streaming and HZB test, the drawn clusters go to u.selected (or u.voxel_clusters)
// What the HZB of the previous frame hides (instances, see scene_cull.hlsl, groups and clusters) goes to u.occluded.
// GROUP_CULL and LEAF_CULL test the HZB only with HZB_OCCLUSION (the main view with a valid HZB of the previous frame, the same as INSTANCE_OCCLUSION of scene_cull.hlsl).
//
// Pass 2 (PASS2, tested against the HZB of this frame, built from what pass 1 drew):
//   POST_ARGS        resets the lists, the dispatch of POST_OCCLUDED, a thread for each entry of u.occluded
//   POST_OCCLUDED    retests the entries of u.occluded: a visible cluster is selected, a visible group adds its clusters to the candidates
//                    and a visible instance adds its levels (ranges of groups, candidates) as scene_cull.hlsl does
//   GROUP_ARGS, GROUP_CULL_POST, LEAF_ARGS, LEAF_CULL_POST   as in pass 1, the item of an entry is the index of an entry of u.occluded
//
// The selected clusters are entries of 16 bytes: slot, mesh, cluster | depth_bin << SELECTED_DEPTH_BIN_SHIFT, instance_ref.

#include "engine/shaders/common/common.hlsli"
#include "engine/shaders/gpu_scene/scene_layout.hlsli"
#include "engine/shaders/gpu_scene/hzb_common.hlsli"

struct UniformData {
	float4 planes[6];
	float4 cull_offset;				// xyz: the camera of the drawing - the camera of the culling, for the depth bins (the tested positions are relative to the camera of the culling)
	float lod_k;					// a cluster is accurate enough if its error <= lod_k * distance
	uint is_ortho;
	BufferHandle items;				// ChunkTreeItem[] of scene_cull.hlsl (model, chunk slot, 1 + instance)
	uint selected_capacity;			// entries of selected and of voxel_clusters
	int3 cam_p;						// the camera of the culling in the fixed point of the GPU scene, positions of instances are relative to it
	RWBufferHandle scratch;			// the list of candidate clusters (at the start) and the list of ranges of groups (GROUP_ENTRY_BASE)
	float3 cam_frac;				// the camera - cam_p * POS_UNIT
	RWBufferHandle selected;		// the count at SELECTED_COUNT, the entries from SELECTED_HEADER
	BufferHandle models;			// GPUClusterModel[]
	BufferHandle instances;			// the model instances of the GPU scene
	BufferHandle chunks;			// GPUSceneChunk[]
	BufferHandle cluster_data;		// the clusters, levels and groups of all meshes, see MeshDesc
	RWBufferHandle counts;			// COUNTER_GROUP_ENTRIES, COUNTER_CANDIDATES, ...
	RWBufferHandle feedback;		// a bit for each page of the streamed meshes, the CPU clears them after reading
	RWBufferHandle occluded;		// what pass 1 found hidden, laid out like selected: slot, mesh, cluster (or a group / instance flag), instance_ref
	RWBufferHandle args;			// indirect dispatch args: ARGS_GROUPS, ARGS_LEAVES, ARGS_POST
	RWBufferHandle voxel_clusters;	// the selected voxel clusters, laid out like selected; 0: they go to selected
	BufferHandle occluded_ro;		// read-only view of occluded, for the passes that only read it
	uint feedback_capacity;			// pages (bits) in feedback, 0 if there is none
	uint occluded_capacity;			// entries of occluded
	BufferHandle bounds;			// GPUSceneBounds[] of the model instances, retested by POST_OCCLUDED
	uint padding0;
	uint padding1;
	uint padding2;
	HZBUniforms hzb;
};
ConstantBuffer<UniformData> u : register(b4);

#define GROUP_SIZE 64

#if defined POST_OCCLUDED || defined GROUP_CULL_POST || defined LEAF_CULL_POST
	#define PASS2
#endif

#include "engine/shaders/gpu_scene/cluster_tree.hlsli"

struct MeshCluster {
	float4 bounds;				// center, radius
	uint first_index;
	uint index_count_material;	// lower 9 bits: index count (0 for a voxel cluster), upper 23 bits: material
	uint group;					// the group of the cluster
	uint children_group;		// the group of its children, NO_GROUP for the finest clusters
};

// The first 32 bytes of a row of the table of groups (MeshGroupGPU). The parent of a group is the coarser cluster its clusters were made from, so the parent
// error of the group of a cluster's children is the error of the cluster itself.
struct MeshGroupRow {
	uint stream_address;
	uint index_address;
	float3 parent_center;
	float parent_radius;
	uint flags;					// GROUP_FLAG_*, the streaming page above GROUP_PAGE_SHIFT
	float parent_error;			// FLT_MAX if the group has no parent
};

// What GROUP_CULL reads from a row of the table of groups, from GROUP_FLAGS.
struct MeshGroupCull {
	uint flags;
	float parent_error;
	float4 bounds;				// center, radius
	float4 lod_bounds;
	float min_error;
	uint first_cluster;
	uint cluster_count;
	uint padding;
};

// ---- items ------------------------------------------------------------------------------------------------------------------------------------------------------

float3 toView(Instance instance, float3 local_pos) {
	return instance.pos + rotateByQuat(instance.rot, local_pos * instance.scale);
}

float maxScale(float3 scale) {
	return max(scale.x, max(scale.y, scale.z));
}

// An item of pass 1: the slot of a model instance, or with ITEM_CHUNK the index of a chunk instance in u.items.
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
	r.max_scale = maxScale(r.instance.scale);
	return r;
}

// An entry of u.occluded: slot, mesh, cluster or flags, instance_ref.
uint4 loadOccludedEntry(uint index) {
	return bindless_buffers[u.occluded_ro].Load4(SELECTED_HEADER + index * SELECTED_STRIDE);
}

TreeItem loadOccludedItem(uint4 entry) {
	TreeItem r;
	r.slot = entry.x;
	r.instance_ref = entry.w;
	r.desc = loadSceneDesc(entry.y);
	loadSceneTransform(u.instances, u.chunks, u.cam_p, u.cam_frac, r.slot, r.instance_ref, r.instance.rot, r.instance.pos, r.instance.scale);
	r.max_scale = maxScale(r.instance.scale);
	return r;
}

// The item of an entry of the list of ranges of groups or of the list of candidates. In pass 2 it is the index of an entry of u.occluded, because
// u.items is overwritten by the culling of other views.
TreeItem loadListItem(uint item) {
	#ifdef PASS2
		return loadOccludedItem(loadOccludedEntry(item));
	#else
		return loadItem(item);
	#endif
}

// ---- tests ------------------------------------------------------------------------------------------------------------------------------------------------------

// Whether `error` of the sphere (center, radius) is small enough at the sphere's distance. All in the space of the mesh, FLT_MAX error means there is no parent.
bool isAccurateEnough(TreeItem item, float error, float3 center, float radius) {
	if (error >= 1e30) return false;
	const float3 view_center = toView(item.instance, center);
	const float dist = u.is_ortho ? 1 : max(length(view_center) - radius * item.max_scale, 1e-4);
	return error * item.max_scale <= u.lod_k * dist;
}

// Pass 1 tests against the HZB of the previous frame (with HZB_OCCLUSION), pass 2 and single-pass HZB_CURRENT against the HZB of this frame.
bool isOccluded(float3 center, float radius) {
	#if defined PASS2 || defined HZB_CURRENT
		return isOccludedHZB(u.hzb, center, radius, false);
	#elif defined HZB_OCCLUSION
		return isOccludedHZB(u.hzb, center, radius, true);
	#else
		return false;
	#endif
}

bool isGroupNeeded(MeshGroupCull group, TreeItem item) {
	const float3 center = toView(item.instance, group.bounds.xyz);
	if (!insideFrustum(u.planes, center, group.bounds.w * item.max_scale)) return false;
	const bool unrefined = (group.flags & GROUP_FLAG_UNREFINED) != 0;
	return isErrorNeeded(group.lod_bounds, group.min_error, group.parent_error, unrefined, item.instance, item.max_scale);
}

// ---- level of detail of a cluster -------------------------------------------------------------------------------------------------------------------------------

// The rows of the two groups that decide about a cluster: its own group (the error of its parent, the flags of the cluster) and the group of its children
// (the error of the cluster, whether the children are loaded). The finest clusters have no children, `children` is then their own group again.
struct ClusterRows {
	MeshGroupRow own;
	MeshGroupRow children;
	bool finest;
};

ClusterRows loadClusterRows(ByteAddressBuffer data, MeshDesc desc, MeshCluster cluster) {
	ClusterRows r;
	r.finest = cluster.children_group == NO_GROUP;
	r.own = data.Load<MeshGroupRow>(desc.groups + cluster.group * GROUP_STRIDE);
	r.children = data.Load<MeshGroupRow>(desc.groups + (r.finest ? cluster.group : cluster.children_group) * GROUP_STRIDE);
	return r;
}

struct ClusterLod {
	bool accurate;				// the cluster is accurate enough, or it is one of the finest
	uint children_flags;		// the flags of the group of its children, GROUP_FLAG_LOADED if they do not matter (the cluster is accurate)
};

ClusterLod computeClusterLod(TreeItem item, ClusterRows rows) {
	ClusterLod r;
	r.accurate = rows.finest || isAccurateEnough(item, rows.children.parent_error, rows.children.parent_center, rows.children.parent_radius);
	r.children_flags = r.accurate ? GROUP_FLAG_LOADED : rows.children.flags;
	return r;
}

bool areChildrenLoaded(ClusterLod lod) {
	return (lod.children_flags & GROUP_FLAG_LOADED) != 0;
}

void markFeedback(RWByteAddressBuffer feedback, uint page) {
	if (page >= u.feedback_capacity) return;
	const uint address = (page >> 5) * 4;
	const uint bit = 1u << (page & 31);
	if ((feedback.Load(address) & bit) == 0) feedback.InterlockedOr(address, bit);
}

// A drawn cluster keeps the page of its group loaded, and requests the page of its children if it is not accurate enough.
void reportStreamFeedback(uint own_flags, ClusterLod lod) {
	if (u.feedback_capacity == 0) return;
	RWByteAddressBuffer feedback = bindless_rw_buffers[u.feedback];
	markFeedback(feedback, own_flags >> GROUP_PAGE_SHIFT);
	if (!areChildrenLoaded(lod)) markFeedback(feedback, lod.children_flags >> GROUP_PAGE_SHIFT);
}

// ---- output lists -----------------------------------------------------------------------------------------------------------------------------------------------
// The functions with wave operations are called by all the lanes of a wave, the inactive ones append nothing.

// the depth bin is relative to the camera of the drawing, `center` to the camera of the culling (they differ if the culling camera is frozen)
uint computeDepthBin(float3 center) {
	const float3 c = center - u.cull_offset.xyz;
	const float b = (log2(max(dot(c, c), 0.25)) + 2.0) * (31.0 / 18.0);
	return (uint)clamp(b, 0.0, 31.0);
}

// Appends to u.selected, or a voxel cluster to u.voxel_clusters if there is that list.
void appendSelected(bool active, bool is_voxel, TreeItem item, uint cluster, float3 center) {
	if (!WaveActiveAnyTrue(active)) return;

	const bool to_voxels = active && is_voxel && u.voxel_clusters != 0;
	const bool to_selected = active && !to_voxels;
	RWByteAddressBuffer voxels = bindless_rw_buffers[u.voxel_clusters];
	RWByteAddressBuffer selected = bindless_rw_buffers[u.selected];
	const uint voxel_at = waveAppend(voxels, SELECTED_COUNT, to_voxels ? 1 : 0);
	const uint selected_at = waveAppend(selected, SELECTED_COUNT, to_selected ? 1 : 0);

	const uint4 value = uint4(item.slot, item.desc.mesh_index, cluster | (computeDepthBin(center) << SELECTED_DEPTH_BIN_SHIFT), item.instance_ref);
	if (to_voxels) {
		if (voxel_at < u.selected_capacity) voxels.Store4(SELECTED_HEADER + voxel_at * SELECTED_STRIDE, value);
	}
	else if (to_selected) {
		if (selected_at < u.selected_capacity) selected.Store4(SELECTED_HEADER + selected_at * SELECTED_STRIDE, value);
	}
}

// Appends to u.occluded, for pass 2. `cluster` is a cluster or a group with OCCLUDED_GROUP_FLAG.
void appendOccluded(bool active, TreeItem item, uint cluster) {
	RWByteAddressBuffer list = bindless_rw_buffers[u.occluded];
	const uint at = waveAppend(list, SELECTED_COUNT, active ? 1 : 0);
	if (active && at < u.occluded_capacity) {
		list.Store4(SELECTED_HEADER + at * SELECTED_STRIDE, uint4(item.slot, item.desc.mesh_index, cluster, item.instance_ref));
	}
}

// Appends `count` clusters from `first` of the item `item` to the list of candidates.
void appendCandidates(uint item, uint first, uint count) {
	RWByteAddressBuffer candidates = bindless_rw_buffers[u.scratch];
	const uint at = waveAppend(bindless_rw_buffers[u.counts], COUNTER_CANDIDATES, count);
	for (uint k = 0; k < count && at + k < CANDIDATE_LIST_CAP; ++k) {
		candidates.Store2((at + k) * 8, uint2(item, first + k));
	}
}

// ---- passes -----------------------------------------------------------------------------------------------------------------------------------------------------

void groupArgs() {
	const uint count = min(bindless_rw_buffers[u.counts].Load(COUNTER_GROUP_ENTRIES), GROUP_ENTRY_CAP);
	bindless_rw_buffers[u.args].Store3(ARGS_GROUPS, dispatchGroups(count));
}

void leafArgs() {
	const uint count = min(bindless_rw_buffers[u.counts].Load(COUNTER_CANDIDATES), CANDIDATE_LIST_CAP);
	bindless_rw_buffers[u.args].Store3(ARGS_LEAVES, dispatchGroups((count + GROUP_SIZE - 1) / GROUP_SIZE));
}

void postArgs() {
	bindless_rw_buffers[u.selected].Store4(SELECTED_COUNT, uint4(0, 0, 0, 0));
	if (u.voxel_clusters != 0) bindless_rw_buffers[u.voxel_clusters].Store4(SELECTED_COUNT, uint4(0, 0, 0, 0));
	// POST_OCCLUDED adds the candidates and the ranges of groups of what is visible now
	bindless_rw_buffers[u.counts].Store(COUNTER_CANDIDATES, 0);
	bindless_rw_buffers[u.counts].Store(COUNTER_GROUP_ENTRIES, 0);
	const uint count = min(bindless_rw_buffers[u.occluded].Load(SELECTED_COUNT), u.occluded_capacity);
	bindless_rw_buffers[u.args].Store3(ARGS_POST, dispatchGroups((count + GROUP_SIZE - 1) / GROUP_SIZE));
}

// A thread group for each entry of the list of ranges of groups, a thread for each group of the range.
// In pass 1 a needed group that the HZB hides goes to u.occluded instead of its clusters to the candidates.
void groupCull(uint entry_index, uint lane) {
	uint item_index = 0;
	TreeItem item = (TreeItem)0;
	uint group_index = 0;
	uint first_cluster = 0;
	uint cluster_count = 0;
	bool hidden = false;

	// loaded before the count check so the latencies overlap, the scratch buffer is larger than the list
	const uint2 entry = bindless_rw_buffers[u.scratch].Load2(GROUP_ENTRY_BASE + entry_index * 8);	// item + 1, groupEntry()
	const uint entry_count = min(bindless_rw_buffers[u.counts].Load(COUNTER_GROUP_ENTRIES), GROUP_ENTRY_CAP);
	const uint range_count = (entry.y >> GROUP_ENTRY_COUNT_SHIFT) + 1;
	if (entry_index < entry_count && lane < range_count) {
		item_index = entry.x - 1;
		item = loadListItem(item_index);
		group_index = (entry.y & GROUP_ENTRY_FIRST_MASK) + lane;
		const MeshGroupCull group = bindless_buffers[u.cluster_data].Load<MeshGroupCull>(item.desc.groups + group_index * GROUP_STRIDE + GROUP_FLAGS);
		if (isGroupNeeded(group, item)) {
			if (isOccluded(toView(item.instance, group.bounds.xyz), group.bounds.w * item.max_scale)) {
				hidden = group.cluster_count > 0;
			}
			else {
				first_cluster = group.first_cluster;
				cluster_count = group.cluster_count;
			}
		}
	}

	#if defined HZB_OCCLUSION && !defined PASS2
		appendOccluded(hidden, item, group_index | OCCLUDED_GROUP_FLAG);
	#endif
	appendCandidates(item_index, first_cluster, cluster_count);
}

// What LEAF_CULL decides about a cluster before the HZB test.
struct ClusterSelection {
	bool selected;
	bool is_voxel;
	float3 center;				// view space
	float radius;
	uint own_flags;				// the flags of the cluster's group
	ClusterLod lod;
};

// A cluster is selected if it is accurate enough and its parent is not, it is in the frustum and its group is loaded.
ClusterSelection selectCluster(TreeItem item, uint cluster_index) {
	ClusterSelection s = (ClusterSelection)0;
	s.lod.children_flags = GROUP_FLAG_LOADED;

	ByteAddressBuffer data = bindless_buffers[u.cluster_data];
	const MeshCluster cluster = data.Load<MeshCluster>(item.desc.clusters + cluster_index * CLUSTER_STRIDE);
	const ClusterRows rows = loadClusterRows(data, item.desc, cluster);

	// the parent is drawn instead
	if (isAccurateEnough(item, rows.own.parent_error, rows.own.parent_center, rows.own.parent_radius)) return s;	

	s.center = toView(item.instance, cluster.bounds.xyz);
	s.radius = cluster.bounds.w * item.max_scale;
	// not in frustum
	if (!insideFrustum(u.planes, s.center, s.radius)) return s;

	s.own_flags = rows.own.flags;
	// not loaded
	if ((s.own_flags & GROUP_FLAG_LOADED) == 0) return s;

	s.lod = computeClusterLod(item, rows);
	s.selected = s.lod.accurate || !areChildrenLoaded(s.lod);
	s.is_voxel = (cluster.index_count_material & CLUSTER_INDEX_COUNT_MASK) == 0;
	return s;
}

// A thread for each candidate cluster. In pass 1 a selected cluster that the HZB hides goes to u.occluded.
void leafCull(uint index) {
	TreeItem item = (TreeItem)0;
	uint cluster = 0;
	ClusterSelection s = (ClusterSelection)0;

	// loaded before the count check so the latencies overlap, the scratch buffer is larger than the list by more than a thread group
	const uint2 entry = bindless_rw_buffers[u.scratch].Load2(index * 8);	// item, cluster
	if (index < min(bindless_rw_buffers[u.counts].Load(COUNTER_CANDIDATES), CANDIDATE_LIST_CAP)) {
		cluster = entry.y;
		item = loadListItem(entry.x);
		s = selectCluster(item, cluster);
	}

	const bool hidden = s.selected && isOccluded(s.center, s.radius);
	#if defined HZB_OCCLUSION && !defined PASS2
		appendOccluded(hidden, item, cluster);
	#endif
	const bool drawn = s.selected && !hidden;
	if (drawn) reportStreamFeedback(s.own_flags, s.lod);
	appendSelected(drawn, s.is_voxel, item, cluster, s.center);
}

// An instance that pass 1 found hidden: the sphere that scene_cull.hlsl tested (the bounds of a model instance, the sphere of a chunk instance). If it is visible now,
// its levels go to the lists as in scene_cull.hlsl, GROUP_CULL_POST and LEAF_CULL_POST test them.
void retestInstance(TreeItem item, uint entry_index) {
	float3 center;
	float radius;
	if (item.instance_ref == 0) {
		const uint4 b = bindless_buffers[u.bounds].Load4(item.slot * BOUNDS_STRIDE);
		center = float3(asint(b.xyz) - u.cam_p) * SCENE_POS_UNIT - u.cam_frac;
		radius = asfloat(b.w);
	}
	else {
		center = item.instance.pos;
		radius = asfloat(bindless_buffers[u.chunks].Load(item.slot * CHUNK_STRIDE + CHUNK_INSTANCE_RADIUS)) * item.instance.scale.x;
	}
	if (!isOccluded(center, radius)) emitClusterCullWorkForLevels(bindless_rw_buffers[u.counts], item, entry_index);
}

// A group that pass 1 found hidden (it passed the frustum and lod tests). If it is visible now, its clusters are candidates of LEAF_CULL_POST.
void retestGroup(TreeItem item, uint group_index, out uint first_cluster, out uint cluster_count) {
	const MeshGroupCull group = bindless_buffers[u.cluster_data].Load<MeshGroupCull>(item.desc.groups + group_index * GROUP_STRIDE + GROUP_FLAGS);
	const bool visible = !isOccluded(toView(item.instance, group.bounds.xyz), group.bounds.w * item.max_scale);
	first_cluster = visible ? group.first_cluster : 0;
	cluster_count = visible ? group.cluster_count : 0;
}

// A cluster that pass 1 selected and found hidden, only the HZB test is left.
bool retestCluster(TreeItem item, uint cluster_index, out float3 center, out bool is_voxel) {
	ByteAddressBuffer data = bindless_buffers[u.cluster_data];
	const MeshCluster cluster = data.Load<MeshCluster>(item.desc.clusters + cluster_index * CLUSTER_STRIDE);
	center = toView(item.instance, cluster.bounds.xyz);
	is_voxel = false;
	if (isOccluded(center, cluster.bounds.w * item.max_scale)) return false;

	const ClusterRows rows = loadClusterRows(data, item.desc, cluster);
	reportStreamFeedback(rows.own.flags, computeClusterLod(item, rows));
	is_voxel = (cluster.index_count_material & CLUSTER_INDEX_COUNT_MASK) == 0;
	return true;
}

// A thread for each entry of u.occluded.
void postOccluded(uint index) {
	TreeItem item = (TreeItem)0;
	uint cluster = 0;
	bool drawn = false;
	bool is_voxel = false;
	float3 center = 0;
	uint first_cluster = 0;
	uint cluster_count = 0;

	// loaded before the count check so the latencies overlap, the buffer is padded by a thread group (pipeline.cpp)
	const uint4 entry = loadOccludedEntry(index);
	if (index < min(bindless_buffers[u.occluded_ro].Load(SELECTED_COUNT), u.occluded_capacity)) {
		item = loadOccludedItem(entry);
		if (entry.z & OCCLUDED_INSTANCE_FLAG) {
			retestInstance(item, index);
		}
		else if (entry.z & OCCLUDED_GROUP_FLAG) {
			retestGroup(item, entry.z & ~OCCLUDED_GROUP_FLAG, first_cluster, cluster_count);
		}
		else {
			cluster = entry.z;
			drawn = retestCluster(item, cluster, center, is_voxel);
		}
	}

	appendSelected(drawn, is_voxel, item, cluster, center);
	appendCandidates(index, first_cluster, cluster_count);	// the item of the candidates is the entry of the group in u.occluded
}

[numthreads(GROUP_SIZE, 1, 1)]
void main(uint3 group_id : SV_GroupID, uint3 group_thread_id : SV_GroupThreadID) {
	const uint lane = group_thread_id.x;
	const uint thread_index = (group_id.y * MAX_GROUPS_X + group_id.x) * GROUP_SIZE + lane;
	#if defined GROUP_ARGS
		if (lane == 0) groupArgs();
	#elif defined GROUP_CULL || defined GROUP_CULL_POST
		groupCull(group_id.y * MAX_GROUPS_X + group_id.x, lane);
	#elif defined LEAF_ARGS
		if (lane == 0) leafArgs();
	#elif defined LEAF_CULL || defined LEAF_CULL_POST
		leafCull(thread_index);
	#elif defined POST_ARGS
		if (lane == 0) postArgs();
	#elif defined POST_OCCLUDED
		postOccluded(thread_index);
	#endif
}
