#include "engine/shaders/common/common.hlsli"
#include "engine/shaders/gpu_scene/scene_layout.hlsli"

struct UniformData {
	float4			planes[6];
	int3			cam_p;
	float			unit;
	float3			cam_frac;
	uint			capacity;
	BufferHandle	bounds;				// GPUSceneBounds[]
	RWBufferHandle	counter;			// four u32
	RWBufferHandle	args;				// the groups of the indirect dispatches
	uint			selected_capacity;	// entries of the list of selected clusters
	BufferHandle	instances;			// GPUSceneInstance[]
	BufferHandle	models;				// GPUClusterModel[]
	RWBufferHandle	tree_items;			// chunk tree items (16 B: model, chunk_slot, instance, 0)
	uint			item_capacity;		// the chunk tree items are item_capacity / 2
	uint			clear_occluded;		// 1 in the first pass of occlusion culling: PASS0 clears u.occluded
	RWBufferHandle	selected;			// the list of selected clusters of cluster_cull.hlsl
	RWBufferHandle	chunk_items;		// 16 bytes: slot, first instance, count, 0
	uint			chunk_capacity;
	BufferHandle	lod_models;			// GPULodModel[], 40 bytes
	float3			lod_ref;			// the point the LODs are chosen from, relative to the camera of the culling
	float			lod_scale;			// squared distances are multiplied by it
	BufferHandle	filter;				// a bit for each slot (FILTER)
	uint			filter_offset;		// in bytes
	RWBufferHandle	occluded;			// list of occluded clusters written by pass 1 of cluster_cull.hlsl
	BufferHandle	chunk_bounds;		// 16 bytes per chunk, like u.bounds (CHUNK_CULL)
	BufferHandle	chunks;				// GPUSceneChunk[], 32 bytes: int3 p, model, instance buffer, first instance, instance count, float instance radius
	uint			chunk_slots;		// the chunks the tables have
	RWBufferHandle	voxel_clusters;		// list of selected voxel clusters written by cluster_cull.hlsl
	// the tests of the levels of the DAG of clusters (cluster_tree.hlsli), the same as the ones of cluster_cull.hlsl
	float			lod_k;				// a cluster is accurate enough if error <= lod_k * distance
	uint			is_ortho;
	BufferHandle	cluster_data;		// the clusters and nodes of all meshes
	RWBufferHandle	scratch;			// the ring of (item, node) entries and the cull records of cluster_cull.hlsl
};
ConstantBuffer<UniformData> u : register(b4);

#include "engine/shaders/gpu_scene/cluster_tree.hlsli"

#define GROUP_THREADS 64

void emitLod(uint model, uint slot, float3 center, uint flags, uint instance) {
	ByteAddressBuffer models = bindless_buffers[u.lod_models];
	const LodModel lm = models.Load<LodModel>(model * LOD_MODEL_STRIDE);
	const uint far_range = lm.far_range;
	const uint4 lods = lm.lods;
	const float4 distances = lm.distances;
	const float3 d = center - u.lod_ref;
	const float d2 = dot(d, d) * u.lod_scale;
	uint range = far_range;
	if ((flags & INSTANCE_FORCED_LOD) != 0) {
		const uint lod = (flags >> INSTANCE_FORCED_LOD_SHIFT) & INSTANCE_FORCED_LOD_MASK;
		if (lod == 0) range = lods.x;
		else if (lod == 1) range = lods.y;
		else if (lod == 2) range = lods.z;
		else if (lod == 3) range = lods.w;
	}
	else if (d2 < distances.x) range = lods.x;
	else if (d2 < distances.y) range = lods.y;
	else if (d2 < distances.z) range = lods.z;
	else if (d2 < distances.w) range = lods.w;
	const uint first = range & 0xffff;
	const uint end = range >> 16;
	RWByteAddressBuffer selected = bindless_rw_buffers[u.selected];
	for (uint mesh = first; mesh < end; ++mesh) {
		uint at;
		selected.InterlockedAdd(SELECTED_COUNT, 1, at);
		if (at < u.selected_capacity) selected.Store4(SELECTED_HEADER + at * SELECTED_STRIDE, uint4(slot, mesh, NO_CLUSTER, instance));
	}
}

void emitTree(RWByteAddressBuffer counter, uint model, uint slot, uint instance) {
	uint item;
	TreeItem r;
	if (instance == 0) {
		item = slot;
		loadModelInstanceTransform(u.instances, u.cam_p, u.cam_frac, slot, r.instance.rot, r.instance.pos, r.instance.scale);
	}
	else {
		uint at;
		counter.InterlockedAdd(COUNTER_CHUNK_TREE, 1, at);
		if (at >= (u.item_capacity >> 1)) return;
	
		ChunkTreeItem tree_item;
		tree_item.model = model;
		tree_item.slot = slot;
		tree_item.instance = instance;
		tree_item.padding = 0;
		bindless_rw_buffers[u.tree_items].Store<ChunkTreeItem>(at * CHUNK_TREE_ITEM_STRIDE, tree_item);
		item = ITEM_CHUNK | at;
		loadChunkInstanceTransform(u.chunks, u.cam_p, u.cam_frac, slot, instance, r.instance.rot, r.instance.pos, r.instance.scale);
	}
	r.desc = loadSceneDesc(model);
	r.max_scale = max(r.instance.scale.x, max(r.instance.scale.y, r.instance.scale.z));

	ByteAddressBuffer lods = bindless_buffers[u.cluster_data];
	// The records of the levels of the DAG are tested here, the groups of a needed level are tested by GROUP_CULL of cluster_cull.hlsl: they go to the list of ranges of groups,
	// GROUP_ENTRY_SIZE of them in an entry. The clusters of a needed level that has one group (the coarsest levels, the ones that the instances far away need) go to the list of
	// candidates (LEAF_CULL of cluster_cull.hlsl) directly: the test of the level is the test of its group, and an entry for it would take a thread group to test one group.
	// The levels are tested in chunks of 32, the ones of a chunk are appended with one reservation of the list of ranges and one of the list of candidates: an append per level,
	// with the atomics returning one after another, was measured 15-30% slower (scene instance cull).
	RWByteAddressBuffer scratch = bindless_rw_buffers[u.scratch];
	for (uint chunk = 0; chunk < r.desc.lod_count; chunk += 32) {
		const uint chunk_count = min(32, r.desc.lod_count - chunk);
		uint needed_mask = 0;
		for (uint i = 0; i < chunk_count; ++i) {
			const MeshLod lod = lods.Load<MeshLod>(r.desc.lods + (chunk + i) * LOD_STRIDE);
			if (isLodNeeded(lod, r.instance, r.max_scale)) needed_mask |= 1u << i;
		}

		uint entries = 0;
		uint single_mask = 0;			// the needed levels that have one group
		uint single_clusters = 0;
		for (uint cm = needed_mask; cm != 0; cm &= cm - 1) {
			const uint2 lod = lods.Load2(r.desc.lods + (chunk + firstbitlow(cm)) * LOD_STRIDE + LOD_FIRST_OFFSET);	// first_group, count_and_flags
			const uint group_count = lod.y & LOD_COUNT_MASK;
			if (group_count == 1) {
				single_mask |= 1u << firstbitlow(cm);
				single_clusters += lods.Load(r.desc.groups + lod.x * GROUP_STRIDE + GROUP_FIRST_CLUSTER + 4);	// cluster_count
			}
			else {
				entries += (group_count + GROUP_ENTRY_SIZE - 1) / GROUP_ENTRY_SIZE;
			}
		}
		uint at;
		bool ok;
		RESERVE_GROUP_ENTRIES(counter, entries, at, ok)
		if (ok) {
			for (uint m = needed_mask & ~single_mask; m != 0; m &= m - 1) {
				const uint2 lod = lods.Load2(r.desc.lods + (chunk + firstbitlow(m)) * LOD_STRIDE + LOD_FIRST_OFFSET);	// first_group, count_and_flags
				const uint group_count = lod.y & LOD_COUNT_MASK;
				for (uint k = 0; k < group_count; k += GROUP_ENTRY_SIZE) {
					scratch.Store2(groupEntryAddress(at), uint2(item + 1, groupEntry(lod.x + k, min((uint)GROUP_ENTRY_SIZE, group_count - k))));
					++at;
				}
			}
		}
		uint candidate_at = waveAppend(counter, COUNTER_CANDIDATES, single_clusters);
		for (uint sm = single_mask; sm != 0; sm &= sm - 1) {
			const uint first_group = lods.Load(r.desc.lods + (chunk + firstbitlow(sm)) * LOD_STRIDE + LOD_FIRST_OFFSET);
			const uint2 group = lods.Load2(r.desc.groups + first_group * GROUP_STRIDE + GROUP_FIRST_CLUSTER);	// first_cluster, cluster_count
			for (uint k = 0; k < group.y; ++k) {
				if (candidate_at < CANDIDATE_LIST_CAP) scratch.Store2(candidate_at * 8, uint2(item, group.x + k));
				++candidate_at;
			}
		}
	}
}

void emit(RWByteAddressBuffer counter, uint model, uint slot, float3 center, uint flags, uint instance) {
	if ((model & MODEL_LOD_BIT) != 0) {
		const uint index = model & ~MODEL_LOD_BIT;
		emitLod(index, slot, center, flags, instance);
	}
	else {
		emitTree(counter, model, slot, instance);
	}
}

[numthreads(GROUP_THREADS, 1, 1)]
void main(uint3 thread_id : SV_DispatchThreadID, uint3 group_id : SV_GroupID, uint3 group_thread_id : SV_GroupThreadID) {
	RWByteAddressBuffer counter = bindless_rw_buffers[u.counter];
	#if defined PASS0 // clears the counters
		if (thread_id.x < COUNTER_COUNT) counter.Store(thread_id.x * 4, 0);
		if (thread_id.x == 0) {
			bindless_rw_buffers[u.selected].Store4(SELECTED_COUNT, uint4(0, 0, 0, 0));
			if (u.voxel_clusters != 0) bindless_rw_buffers[u.voxel_clusters].Store4(SELECTED_COUNT, uint4(0, 0, 0, 0));
			if (u.clear_occluded != 0) bindless_rw_buffers[u.occluded].Store4(SELECTED_COUNT, uint4(0, 0, 0, 0));
			const uint groups = (u.capacity + GROUP_THREADS - 1) / GROUP_THREADS;
			bindless_rw_buffers[u.args].Store3(ARGS_MODEL_INSTANCES, dispatchGroups(groups));
		}
	#elif defined CHUNK_INSTANCE_ARGS
		if (thread_id.x == 0) {
			const uint chunk_items = min(counter.Load(COUNTER_CHUNK), u.chunk_capacity);
			bindless_rw_buffers[u.args].Store3(ARGS_CHUNK_INSTANCES, dispatchGroups(chunk_items));
		}
	#elif defined CHUNK_CULL
		const uint slot = thread_id.y * MAX_GROUPS_X * GROUP_THREADS + thread_id.x;
		if (slot >= u.chunk_slots) return;
		const uint4 b = bindless_buffers[u.chunk_bounds].Load4(slot * BOUNDS_STRIDE);
		const float radius = asfloat(b.w);
		if (radius < 0) return;
		const float3 center = float3(asint(b.xyz) - u.cam_p) * u.unit - u.cam_frac;
		if (!insideFrustum(u.planes, center, radius)) return;

		const uint2 range = bindless_buffers[u.chunks].Load2(slot * CHUNK_STRIDE + CHUNK_INSTANCE_RANGE);
		RWByteAddressBuffer chunk_items = bindless_rw_buffers[u.chunk_items];
		for (uint first = 0; first < range.y; first += GROUP_THREADS) {
			uint at;
			counter.InterlockedAdd(COUNTER_CHUNK, 1, at);
			if (at < u.chunk_capacity) {
				ChunkItem chunk_item;
				chunk_item.slot = slot;
				chunk_item.first_instance = range.x + first;
				chunk_item.count = min((uint)GROUP_THREADS, range.y - first);
				chunk_item.padding = 0;
				chunk_items.Store<ChunkItem>(at * ITEM_STRIDE, chunk_item);
			}
		}
	#elif defined CHUNK_INSTANCE_CULL
		const uint item_index = group_id.y * MAX_GROUPS_X + group_id.x;
		if (item_index >= min(counter.Load(COUNTER_CHUNK), u.chunk_capacity)) return;

		const ChunkItem item = bindless_rw_buffers[u.chunk_items].Load<ChunkItem>(item_index * ITEM_STRIDE);

		if (group_thread_id.x >= item.count) return;
		const uint slot = item.slot;
		const uint instance = item.first_instance + group_thread_id.x;

		ByteAddressBuffer chunks = bindless_buffers[u.chunks];
		const SceneChunk chunk = chunks.Load<SceneChunk>(slot * CHUNK_STRIDE);
		const float4 pos_scale = asfloat(bindless_buffers[NonUniformResourceIndex(chunk.instance_buffer)].Load4(instance * CHUNK_INSTANCE_STRIDE + CHUNK_INSTANCE_POS_SCALE));
		const float3 center = float3(chunk.p - u.cam_p) * u.unit - u.cam_frac + pos_scale.xyz;
		if (!insideFrustum(u.planes, center, chunk.instance_radius * pos_scale.w)) return;

		emit(counter, chunk.model, slot, center, 0, instance + 1);
	#else // cull model instances
		const uint slot = thread_id.y * MAX_GROUPS_X * GROUP_THREADS + thread_id.x;
		if (slot >= u.capacity) return;

		#ifdef FILTER
			if ((bindless_buffers[u.filter].Load(u.filter_offset + (slot >> 5) * 4) & (1u << (slot & 31))) == 0) return;
		#endif

		const uint4 b = bindless_buffers[u.bounds].Load4(slot * BOUNDS_STRIDE);
		const float radius = asfloat(b.w);
		if (radius < 0) return;

		const float3 center = float3(asint(b.xyz) - u.cam_p) * u.unit - u.cam_frac;
		if (!insideFrustum(u.planes, center, radius)) return;

		ByteAddressBuffer instances = bindless_buffers[u.instances];
		const uint2 model_flags = instances.Load2(slot * INSTANCE_STRIDE + INSTANCE_MODEL);
		emit(counter, model_flags.x, slot, center, model_flags.y, 0);
	#endif
}
