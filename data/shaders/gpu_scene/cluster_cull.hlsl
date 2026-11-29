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
	RWBufferHandle scratch;			// the ring of (item, node) pairs of the persistent threads (PERSIST_NODE_RING_BASE) and the list of leaves (at the start)
	RWBufferHandle selected;		// selected clusters: the count at SELECTED_COUNT, the entries of 16 bytes from SELECTED_HEADER (slot, mesh, cluster | depth_bin << SELECTED_DEPTH_BIN_SHIFT, instance_ref)
	BufferHandle models;			// GPUClusterModel[], 32 bytes
	BufferHandle instances;			// the model instances of the GPU scene, 96 bytes
	BufferHandle chunks;			// the chunks of instanced models (GPUSceneChunk, 32 bytes)
	BufferHandle cluster_data;		// the buffer with the clusters and nodes of all meshes, see MeshDesc
	RWBufferHandle counts;			// counters of scene_cull.hlsl and of the persistent threads
	RWBufferHandle feedback;		// one bit for each page of the meshes that stream, the CPU clears the bits after reading them
	RWBufferHandle occluded;		// occluded clusters from pass 1, laid out like selected, an entry per leaf (slot, mesh | mask << OCCLUDED_MASK_SHIFT, first cluster, instance_ref)
	uint feedback_capacity;			// page ids (bits) in feedback, 0 if there is none
	uint occluded_capacity;			// entries of occluded
	RWBufferHandle args;			// indirect dispatch args, ARGS_LEAVES (LEAF_ARGS) and ARGS_POST (POST_ARGS)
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

// The clusters of a leaf are tested by LEAF_LANES consecutive lanes, lane c the cluster first + c (the leaves have up to MeshClusters::NODE_FANOUT clusters).
// The occlusion culling is in two passes. The first one appends the clusters hidden by the previous frame to u.occluded instead of drawing them, one entry for the
// occluded clusters of a leaf (a mask); the second pass (POST_OCCLUDED) tests the clusters of u.occluded against the depth pyramid of the first one, there is no second
// traversal of the trees.
#define LEAF_LANES 8

// the bits of the lanes of this leaf (LEAF_LANES consecutive lanes, aligned) where `value` is true; the wave has a multiple of 32 lanes
uint leafBallot(bool value) {
	const uint4 ballot = WaveActiveBallot(value);
	const uint lane = WaveGetLaneIndex();
	return (ballot[lane >> 5] >> (lane & 24)) & 0xff;
}

#if defined PERSISTENT_CULL || defined LEAF_CULL
// Persistent threads: a fixed number of groups takes work until there is none. The work is the (item, node) entries of the ring in u.scratch, the first ones are written
// by scene_cull.hlsl (the needed roots of the visible instances). The nodes of the ring are needed, the producer tests them before it pushes them, so the rejected
// nodes never take a ring entry and the leaves never go through the ring. An entry is the range of the children of its node (persistEntry),
// the consumer does not load the node. A group claims a window of PERSIST_WINDOW indices of the ring
// (COUNTER_PERSIST_NODE_READ), whether they are written yet or not, and NODE_FANOUT consecutive threads (in one wave) poll each index until the entry is there (an
// entry is non-zero when written, see PERSIST_ENTRY_VALID). They consume it (the first one clears it), thread c tests the child c and the needed children are
// appended: the nodes to the ring, the leaves to the list of leaves
// (at the start of u.scratch, COUNTER_PERSIST_LEAVES, LEAF_ENTRY_COUNT_SHIFT). The clusters of that list are tested by LEAF_CULL, a dispatch of its own (see LEAF_LANES).
// The group keeps the window until all of its entries are consumed. Only the first thread of the group touches the counters of the ring, so the polling costs little
// (claiming per wave, by the idle lanes, measured 15% slower).
// COUNTER_PERSIST_NODE_PENDING is the number of ring entries that are not done, a producer adds its children before it subtracts itself, so it is 0 only when everything
// is done: the groups stop then, the indices of their windows that are not written never will be.
// An empty entry is 0, the scratch buffer is created zeroed and the consumers clear what they read, so the ring is empty after every dispatch.
// Measured against testing the node in the consumer (64 entries per window, all children pushed): one thread testing all the children of its node 73-85% slower
// (persistent cull), the children spread over the group with group barriers and groupshared 12% slower, or 78% with windows of 64 entries (far fewer groups had work).
// A window larger than PERSIST_WINDOW when the ring is long (the share of a group of its entries, up to 64) measured no faster.
// Packing the children of the entries of a wave to its lanes (no idle lanes for nodes with fewer than NODE_FANOUT children; the owner of a child found by a loop of
// WaveReadLaneAt) measured 18-46% slower: the search is on the critical path of every hop.
#define PERSIST_WINDOW (GROUP_SIZE / NODE_FANOUT)
#define WORK_WAIT 0			// nothing to take now
#define WORK_DONE 1
#define WORK_WINDOW 2		// consume the entries of the window of the group
#define WORK_NEW_WINDOW 3	// the same, the group took a new window, at g_base
groupshared uint g_work;
groupshared uint g_base;
groupshared uint g_progress;	// entries done by the group in an iteration; read and reset by the first thread before the first barrier, added to after it

// the item of an entry: the slot of a model instance, or with PERSIST_ITEM_CHUNK the index of a chunk instance in the list of chunk tree items (see scene_cull.hlsl)
TreeItem loadItem(uint item) {
	TreeItem r;
	uint model;
	if (item & PERSIST_ITEM_CHUNK) {
		const ChunkTreeItem chunk_item = bindless_buffers[u.items].Load<ChunkTreeItem>((item & PERSIST_ITEM_INDEX_MASK) * CHUNK_TREE_ITEM_STRIDE);
		model = chunk_item.model;
		r.slot = chunk_item.slot;
		r.instance_ref = chunk_item.instance;
		loadChunkInstanceTransform(u.chunks, u.cam_p, u.cam_frac, r.slot, r.instance_ref, r.instance.rot, r.instance.pos, r.instance.scale);
	}
	else {
		r.slot = item & PERSIST_ITEM_INDEX_MASK;
		r.instance_ref = 0;
		loadModelInstanceTransform(u.instances, u.cam_p, u.cam_frac, r.slot, r.instance.rot, r.instance.pos, r.instance.scale, model);
	}
	r.desc = loadSceneDesc(model);
	r.max_scale = max(r.instance.scale.x, max(r.instance.scale.y, r.instance.scale.z));
	return r;
}

// appends the entry (item, value), value from persistEntry, to the ring if `push` (all threads of the wave that are here), see RESERVE_RING
void pushRing(globallycoherent RWByteAddressBuffer counts, globallycoherent RWByteAddressBuffer scratch, uint item, uint value, bool push) {
	uint at;
	bool ok;
	RESERVE_RING(counts, push ? 1 : 0, at, ok)
	if (ok && push) scratch.Store2(ringAddress(at), uint2(item + 1, value));
}

#endif

[numthreads(GROUP_SIZE, 1, 1)]
void main(uint3 group_id : SV_GroupID, uint3 group_thread_id : SV_GroupThreadID) {
	#if defined PERSISTENT_CULL
		globallycoherent RWByteAddressBuffer counts = bindless_coherent_buffers[u.counts];
		globallycoherent RWByteAddressBuffer scratch = bindless_coherent_buffers[u.scratch];
		RWByteAddressBuffer leaf_counts = bindless_rw_buffers[u.counts];	// only atomics on COUNTER_PERSIST_LEAVES, nothing reads it in this pass
		ByteAddressBuffer nodes = bindless_buffers[u.cluster_data];

		const uint gtid = group_thread_id.x;
		uint window_left = 0;
		bool my_open = false;
		uint my_index = 0;
		if (gtid == 0) g_progress = 0;
		GroupMemoryBarrierWithGroupSync();

		[loop]
		for (;;) {
			if (gtid == 0) {
				const uint progress = g_progress;
				window_left -= min(window_left, progress);
				uint work;
				if (window_left > 0) {
					// the entries that are not there yet are written by groups that are working now, unless nothing is pending any more
					work = progress > 0 || counts.Load(COUNTER_PERSIST_NODE_PENDING) != 0 ? WORK_WINDOW : WORK_DONE;
				}
				else {
					const uint read = counts.Load(COUNTER_PERSIST_NODE_READ);
					const uint write = counts.Load(COUNTER_PERSIST_NODE_WRITE);
					if (read < write) {
						// a new window, if there is at least one entry for it (written or being written)
						uint base;
						counts.InterlockedAdd(COUNTER_PERSIST_NODE_READ, PERSIST_WINDOW, base);
						g_base = base;
						window_left = PERSIST_WINDOW;
						work = WORK_NEW_WINDOW;
					}
					else {
						work = counts.Load(COUNTER_PERSIST_NODE_PENDING) == 0 ? WORK_DONE : WORK_WAIT;
					}
				}
				g_work = work;
				g_progress = 0;
			}
			GroupMemoryBarrierWithGroupSync();
			const uint work = g_work;
			if (work == WORK_DONE) break;
			if (work == WORK_NEW_WINDOW) {
				my_index = g_base + gtid / NODE_FANOUT;
				my_open = true;
			}

			// consume the entry, if it is there: the NODE_FANOUT threads of the entry load it in the same instruction (the same wave), so they agree on it.
			// Thread c tests the child c of the node (the nodes of the ring are not leaves).
			const uint c = gtid % NODE_FANOUT;
			uint item_index = 0;
			uint push_value = 0;
			bool push = false;
			bool leaf = false;
			uint leaf_value = 0;	// first cluster | (count - 1) << LEAF_ENTRY_COUNT_SHIFT
			uint done = 0;
			if (my_open) {
				const uint address = ringAddress(my_index);
				const uint2 entry = scratch.Load2(address);	// item + 1, persistEntry
				if (entry.x != 0 && entry.y != 0) {
					if (c == 0) {
						scratch.Store2(address, uint2(0, 0));
						done = 1;
					}
					my_open = false;
					item_index = entry.x - 1;
					const uint first = entry.y & PERSIST_ENTRY_FIRST_MASK;
					const uint count = ((entry.y >> PERSIST_ENTRY_COUNT_SHIFT) & 7) + 1;
					if (c < count) {
						const TreeItem item = loadItem(item_index);
						const MeshNode child = nodes.Load<MeshNode>(item.desc.nodes + (first + c) * NODE_STRIDE);
						if (isNodeNeeded(child, item.instance, item.max_scale)) {
							if (child.count_and_flags & NODE_LEAF_BIT) {
								leaf = true;
								leaf_value = child.first | (((child.count_and_flags & NODE_COUNT_MASK) - 1) << LEAF_ENTRY_COUNT_SHIFT);
							}
							else {
								push = true;
								push_value = persistEntry(child.first, child.count_and_flags);
							}
						}
					}
				}
			}

			// the needed child nodes to the ring, the needed leaves to the list that LEAF_CULL tests (the ones that do not fit are dropped)
			pushRing(counts, scratch, item_index, push_value, push);
			const uint leaf_at = waveAppend(leaf_counts, COUNTER_PERSIST_LEAVES, leaf ? 1 : 0);
			if (leaf && leaf_at < LEAF_LIST_CAP) scratch.Store2(leaf_at * 8, uint2(item_index, leaf_value));

			// after the children are pending, the work that produced them is not
			const uint wave_done = WaveActiveSum(done);
			if (WaveIsFirstLane() && wave_done > 0) {
				counts.InterlockedAdd(COUNTER_PERSIST_NODE_PENDING, 0u - wave_done);
				InterlockedAdd(g_progress, wave_done);
			}
			GroupMemoryBarrierWithGroupSync();
		}
	#elif defined LEAF_ARGS
		if (group_thread_id.x == 0) {
			const uint count = min(bindless_rw_buffers[u.counts].Load(COUNTER_PERSIST_LEAVES), LEAF_LIST_CAP);
			bindless_rw_buffers[u.args].Store3(ARGS_LEAVES, dispatchGroups((count * LEAF_LANES + GROUP_SIZE - 1) / GROUP_SIZE));
		}
	#elif defined LEAF_CULL
		// LEAF_LANES threads a leaf of the list of the persistent threads, see LEAF_LANES. No thread returns before leafBallot.
		const uint idx = (group_id.y * MAX_GROUPS_X + group_id.x) * GROUP_SIZE + group_thread_id.x;
		const uint leaf_index = idx / LEAF_LANES;
		const uint c = idx % LEAF_LANES;
		TreeItem item = (TreeItem)0;
		uint first = 0;
		bool selected = false;				// it is drawn, unless it is occluded
		bool error_small = false;
		bool is_voxel = false;
		uint own_flags = 0;					// of its group
		uint child_flags = GROUP_FLAG_LOADED;	// of the group of its children, GROUP_FLAG_LOADED if they do not matter
		float3 center = 0;					// relative to the camera of the culling
		float radius = 0;
		if (leaf_index < min(bindless_rw_buffers[u.counts].Load(COUNTER_PERSIST_LEAVES), LEAF_LIST_CAP)) {
			const uint2 entry = bindless_rw_buffers[u.scratch].Load2(leaf_index * 8);	// item, first | (count - 1) << LEAF_ENTRY_COUNT_SHIFT
			first = entry.y & LEAF_ENTRY_FIRST_MASK;
			if (c <= (entry.y >> LEAF_ENTRY_COUNT_SHIFT)) {
				// the tests before the occlusion: the level of detail, the frustum and streaming
				item = loadItem(entry.x);
				const Instance instance = item.instance;
				const float max_scale = item.max_scale;
				ByteAddressBuffer clusters = bindless_buffers[u.cluster_data];
				const MeshCluster cl = clusters.Load<MeshCluster>(item.desc.clusters + (first + c) * CLUSTER_STRIDE);
				// clusters without a parent have FLT_MAX error
				const float parent_error = cl.parent_error < 1e30 ? cl.parent_error * max_scale : cl.parent_error;

				// the cluster is drawn if it is accurate enough and its parent is not. The tests that need no loads are first, the clusters they reject do not load their groups.
				const float3 parent_center = instance.pos + rotateByQuat(instance.rot, cl.parent_bounds.xyz * instance.scale);
				if (!isErrorSmall(parent_error, parent_center, cl.parent_bounds.w * max_scale)) {
					center = instance.pos + rotateByQuat(instance.rot, cl.bounds.xyz * instance.scale);
					radius = cl.bounds.w * max_scale;
					if (insideFrustum(u.planes, center, radius)) {
						const float3 lod_center = instance.pos + rotateByQuat(instance.rot, cl.lod_bounds.xyz * instance.scale);
						error_small = isErrorSmall(cl.error * max_scale, lod_center, cl.lod_bounds.w * max_scale);

						// Streaming: the clusters of a group that is not loaded are not drawn. A cluster whose children (the group it was refined to) are not loaded is drawn
						// as if it was accurate enough, if its parent is not drawn instead. The parent decides the same for all clusters of the group, so there are no holes and
						// no overlaps. The children only matter if the cluster is not accurate enough (to reject it, or to request them in the feedback).
						own_flags = clusters.Load(item.desc.groups + cl.group * GROUP_STRIDE + GROUP_FLAGS);
						if (own_flags & GROUP_FLAG_LOADED) {
							if (!error_small && cl.refined_group != NO_GROUP) child_flags = clusters.Load(item.desc.groups + cl.refined_group * GROUP_STRIDE + GROUP_FLAGS);
							const bool refined = (child_flags & GROUP_FLAG_LOADED) != 0;
							selected = error_small || !refined;
							is_voxel = (cl.index_count & CLUSTER_INDEX_COUNT_MASK) == 0;
						}
					}
				}
			}
		}

		const bool occluded = selected && u.hzb.mode == 1 && isOccludedHZB(u.hzb, center, radius, true);
		// one entry of u.occluded for the occluded clusters of the leaf, written by the first of them
		const uint occluded_mask = leafBallot(occluded);
		const bool write_occluded = occluded && c == firstbitlow(occluded_mask);
		RWByteAddressBuffer occluded_list = bindless_rw_buffers[u.occluded];
		const uint occluded_at = waveAppend(occluded_list, SELECTED_COUNT, write_occluded ? 1 : 0);
		if (write_occluded && occluded_at < u.occluded_capacity) {
			occluded_list.Store4(SELECTED_HEADER + occluded_at * SELECTED_STRIDE, uint4(item.slot, item.desc.mesh_index | (occluded_mask << OCCLUDED_MASK_SHIFT), first, item.instance_ref));
		}
		if (selected && !occluded) {
			reportStreamFeedback(own_flags, child_flags, error_small);
			appendSelectedCluster(is_voxel, item.slot, item.desc.mesh_index, first + c, center, item.instance_ref);
		}
	#elif defined POST_ARGS
		if (group_thread_id.x == 0) {
			bindless_rw_buffers[u.selected].Store4(SELECTED_COUNT, uint4(0, 0, 0, 0));
			if (u.voxel_clusters != 0) bindless_rw_buffers[u.voxel_clusters].Store4(SELECTED_COUNT, uint4(0, 0, 0, 0));
			const uint count = min(bindless_rw_buffers[u.occluded].Load(SELECTED_COUNT), u.occluded_capacity);
			const uint groups = (count * LEAF_LANES + GROUP_SIZE - 1) / GROUP_SIZE;
			bindless_rw_buffers[u.args].Store3(ARGS_POST, dispatchGroups(groups));
		}
	#elif defined POST_OCCLUDED
		// LEAF_LANES threads an entry of u.occluded, thread c tests the cluster first + c if it is in the mask
		const uint idx = (group_id.y * MAX_GROUPS_X + group_id.x) * GROUP_SIZE + group_thread_id.x;
		RWByteAddressBuffer occluded = bindless_rw_buffers[u.occluded];
		const uint count = min(occluded.Load(SELECTED_COUNT), u.occluded_capacity);
		if (idx / LEAF_LANES >= count) return;

		const uint4 entry = occluded.Load4(SELECTED_HEADER + (idx / LEAF_LANES) * SELECTED_STRIDE);	// slot, model | mask << OCCLUDED_MASK_SHIFT, first, instance_ref
		if (((entry.y >> OCCLUDED_MASK_SHIFT) & (1u << (idx % LEAF_LANES))) == 0) return;
		const uint instance_idx = entry.x;
		const uint mesh_index = entry.y & OCCLUDED_MODEL_MASK;
		const uint cluster = entry.z + idx % LEAF_LANES;
		const uint instance_ref = entry.w;

		const MeshDesc desc = loadSceneDesc(mesh_index);
		const Instance instance = loadInstance(instance_idx, instance_ref);
		const float max_scale = max(instance.scale.x, max(instance.scale.y, instance.scale.z));

		// the cluster passed the other tests in the first pass, only the occlusion is left
		ByteAddressBuffer clusters = bindless_buffers[u.cluster_data];
		const MeshCluster cl = clusters.Load<MeshCluster>(desc.clusters + cluster * CLUSTER_STRIDE);
		const float3 center = instance.pos + rotateByQuat(instance.rot, cl.bounds.xyz * instance.scale);
		if (isOccludedHZB(u.hzb, center, cl.bounds.w * max_scale, false)) return;

		const float3 lod_center = instance.pos + rotateByQuat(instance.rot, cl.lod_bounds.xyz * instance.scale);
		const bool error_small = isErrorSmall(cl.error * max_scale, lod_center, cl.lod_bounds.w * max_scale);
		if (u.feedback_capacity != 0) {
			const uint own_flags = clusters.Load(desc.groups + cl.group * GROUP_STRIDE + GROUP_FLAGS);
			// the children are only requested if the cluster is not accurate enough
			uint child_flags = GROUP_FLAG_LOADED;
			if (!error_small && cl.refined_group != NO_GROUP) child_flags = clusters.Load(desc.groups + cl.refined_group * GROUP_STRIDE + GROUP_FLAGS);
			reportStreamFeedback(own_flags, child_flags, error_small);
		}
		appendSelectedCluster((cl.index_count & CLUSTER_INDEX_COUNT_MASK) == 0, instance_idx, mesh_index, cluster, center, instance_ref);
	#endif
}
