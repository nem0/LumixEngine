// Turns the selected clusters and meshes of a view (u.selected, from cluster_cull.hlsl) into the instances and commands of indirect draws.
//
// Every selected entry is drawn by a variant (a draw command: a mesh with a shader variant) of a draw group. The instances of the draws of all the views of a frame are
// in u.out_buffer, each view takes the next range of it (COUNTERS_OUT_CURSOR_AT).
//
//   FRAME_CLEAR             at the start of a frame: u.out_buffer is free
//   CLEAR                   the counters of the variants and of the depth bins, and the dispatch of COUNT and SCATTER (a thread for each selected entry)
//   COUNT                   finds the variant and the material of each entry (cached in u.scratch for SCATTER) and counts the entries of each variant and depth bin
//   SCAN                    gives each variant (and depth bin) its range of u.out_buffer and writes the draw commands, a thread for each variant
//   SCATTER                 writes each entry to a free slot of the range of its variant (or depth bin)
//   EMIT_CLUSTER_COMMANDS   a draw command for each instance of a cluster draw group (the clusters are drawn by ExecuteIndirect with a count)
//
// Depth bins: in the main view the clusters of a cluster draw group are sorted front to back into DEPTH_BINS bins (the bin is in the selected entry, see cluster_cull.hlsl),
// each bin has its own range in the range of the variant (a cluster draw group has a single variant).

#include "engine/shaders/common/common.hlsli"
#include "engine/shaders/gpu_scene/scene_layout.hlsli"

#ifdef EMIT_CLUSTER_COMMANDS
	struct EmitClusterCommandsUniforms {
		BufferHandle out_buffer;		// the instances of the draws, DRAW_INSTANCE_STRIDE bytes each
		BufferHandle commands;			// the commands of the variants, see SCAN
		uint command_offset;			// the command of the cluster draw group in commands
		RWBufferHandle cluster_commands;	// a DrawIndexedIndirect command for each cluster, COMMAND_STRIDE bytes
	};
	ConstantBuffer<EmitClusterCommandsUniforms> u : register(b4);
#else
	struct UniformData {
		uint selected_capacity;			// entries of selected
		uint out_capacity;				// instances in out_buffer
		RWBufferHandle selected;		// cluster_cull.hlsl: the count at SELECTED_COUNT, the entries (slot, model, cluster | depth bin, instance_ref) from SELECTED_HEADER
		BufferHandle instances;			// the model instances of the GPU scene
		RWBufferHandle counters;		// COUNTERS_*
		RWBufferHandle commands;		// the commands of the variants, from command_base
		BufferHandle models;			// GPUClusterModel[]
		BufferHandle variants;			// VARIANT_STRIDE bytes each: group | index in the group << VARIANT_INDEX_SHIFT, first index, base vertex, index count
		uint variant_count;
		BufferHandle group_base;		// a u32 for each draw group (GROUP_BASE_*), from group_base_offset
		uint group_base_offset;			// in bytes
		RWBufferHandle out_buffer;		// the instances of the draws, DRAW_INSTANCE_STRIDE bytes each
		RWBufferHandle args;			// ARGS_BIN
		BufferHandle bone_table;		// a u32 for each slot: the byte offset of its bones (0: none), 0 if there are no bones
		BufferHandle material_sets;		// SET_ENTRY_STRIDE bytes each: variant, material
		BufferHandle lod_models;		// GPULodModel[]
		uint command_base;				// byte offset of the commands of the view in commands
		uint bone_table_offset;			// in bytes
		BufferHandle chunks;			// GPUSceneChunk[]
		BufferHandle cluster_data;		// the clusters and groups of all meshes (ClusterStreamer::getDataBuffer)
		uint cluster_cmd_capacity;		// the most clusters a cluster draw group can draw (ClusterStreamer::getCommandsCapacity)
		uint depth_bin_groups;			// cluster draw groups that are depth binned (0: none, e.g. shadow views)
		RWBufferHandle scratch;			// uint2 for each selected entry: what COUNT found for SCATTER
		uint padding0;
	};
	ConstantBuffer<UniformData> u : register(b4);
#endif

// a command of an indirect draw in u.commands: draw id, index count, instance count, first index, base vertex, base instance
#define COMMAND_STRIDE 24
#define COMMAND_BASE_VERTEX 16

// a command of a cluster draw group in u.commands: count (for ExecuteIndirect), first instance, the dispatch args of EMIT_CLUSTER_COMMANDS
#define EMIT_GROUP_SIZE 64

// what COUNT stores in u.scratch for an entry: uint2(variant or BINNED | depth bin key, material), or NOT_DRAWN
#define NOT_DRAWN 0xffffffffu
#define BINNED 0x80000000u

#define NO_BIN_GROUP 0xffffffffu

#define GROUP_SIZE EMIT_GROUP_SIZE

#if defined COUNT || defined SCATTER
	// the depth bins of one cluster draw group (the lowest one in the thread group) are counted in groupshared memory, with a single global atomic for each bin
	groupshared uint g_bin_counts[DEPTH_BINS];
	groupshared uint g_bin_bases[DEPTH_BINS];
	groupshared uint g_bin_group;
#endif

// ---- helpers ----------------------------------------------------------------------------------------------------------------------------------------------------

// Increments the counter at `address`, returns its value before. One atomic for the wave if all its active lanes increment the same counter.
uint waveIncrement(RWByteAddressBuffer buffer, uint address) {
	uint result = 0;
	if (WaveActiveAllEqual(address)) {
		const uint total = WaveActiveCountBits(true);	// outside of the branch below, where only the first lane is active
		uint base = 0;
		if (WaveIsFirstLane()) buffer.InterlockedAdd(address, total, base);
		result = WaveReadLaneFirst(base) + WavePrefixCountBits(true);
	}
	else {
		buffer.InterlockedAdd(address, 1, result);
	}
	return result;
}

// ---- passes -----------------------------------------------------------------------------------------------------------------------------------------------------

#if defined FRAME_CLEAR

void frameClear(uint thread) {
	if (thread == 0) bindless_rw_buffers[u.counters].Store(COUNTERS_OUT_CURSOR_AT, 0);
}

#elif defined CLEAR

void clear(uint thread) {
	if (thread == 0) {
		const uint selected_count = min(bindless_rw_buffers[u.selected].Load(SELECTED_COUNT), u.selected_capacity);
		bindless_rw_buffers[u.args].Store3(ARGS_BIN, dispatchGroups((selected_count + GROUP_SIZE - 1) / GROUP_SIZE));
	}
	RWByteAddressBuffer counters = bindless_rw_buffers[u.counters];
	for (uint v = thread; v < u.variant_count; v += GROUP_SIZE) {
		counters.Store(COUNTERS_COUNTS_AT + v * 4, 0);
		counters.Store(COUNTERS_CURSORS_AT + v * 4, 0);
		counters.Store(COUNTERS_BASES_AT + v * 4, 0);
	}
	const uint bin_count = min(u.depth_bin_groups, (uint)MAX_DEPTH_BIN_GROUPS) * DEPTH_BINS;
	for (uint b = thread; b < bin_count; b += GROUP_SIZE) {
		counters.Store(COUNTERS_BIN_COUNTS_AT + b * 4, 0);
		counters.Store(COUNTERS_BIN_CURSORS_AT + b * 4, 0);
	}
}

#elif defined COUNT || defined SCATTER

void beginGroupBins(uint lane) {
	if (lane < DEPTH_BINS) g_bin_counts[lane] = 0;
	if (lane == 0) g_bin_group = NO_BIN_GROUP;
	GroupMemoryBarrierWithGroupSync();
}

// The cluster draw group whose bins are counted in groupshared memory: the lowest of the binned entries of the thread group, NO_BIN_GROUP if there is none.
uint findGroupBinGroup(bool binned, uint bin_group) {
	if (binned) InterlockedMin(g_bin_group, bin_group);
	GroupMemoryBarrierWithGroupSync();
	return g_bin_group;
}

#if defined COUNT

// The variant and the material that a selected entry is drawn with, from the material set of its instance (or the default set of its model).
uint2 resolveVariant(uint4 entry) {
	const bool in_chunk = entry.w != 0;
	uint set_entry;
	uint mesh;		// the mesh of a model without clusters, the material of a cluster
	if (entry.z == NO_CLUSTER) {
		const uint model = in_chunk
			? bindless_buffers[u.chunks].Load(entry.x * CHUNK_STRIDE + CHUNK_MODEL)
			: bindless_buffers[u.instances].Load(entry.x * INSTANCE_STRIDE + INSTANCE_MODEL);
		mesh = entry.y;
		set_entry = bindless_buffers[u.lod_models].Load((model & ~MODEL_LOD_BIT) * LOD_MODEL_STRIDE + LOD_MODEL_FIRST_SET) + mesh;
	}
	else {
		const uint cluster = entry.z & SELECTED_CLUSTER_MASK;
		const uint clusters = bindless_buffers[u.models].Load(entry.y * CLUSTER_MODEL_STRIDE);
		mesh = bindless_buffers[u.cluster_data].Load(clusters + cluster * CLUSTER_STRIDE + CLUSTER_INDEX_COUNT) >> CLUSTER_MATERIAL_SHIFT;
		set_entry = bindless_buffers[u.models].Load(entry.y * CLUSTER_MODEL_STRIDE + CLUSTER_MODEL_SET) + mesh;
	}
	const uint instance_set = in_chunk ? NO_MATERIAL_SET : bindless_buffers[u.instances].Load(entry.x * INSTANCE_STRIDE + INSTANCE_MATERIAL_SET);
	if (instance_set != NO_MATERIAL_SET) set_entry = instance_set + mesh;
	return bindless_buffers[u.material_sets].Load2(set_entry * SET_ENTRY_STRIDE);	// variant, material
}

void count(uint index, uint lane) {
	RWByteAddressBuffer counters = bindless_rw_buffers[u.counters];
	// the selected list and its count before the barrier, so their latencies overlap it
	RWByteAddressBuffer selected = bindless_rw_buffers[u.selected];
	const uint selected_count = min(selected.Load(SELECTED_COUNT), u.selected_capacity);
	beginGroupBins(lane);

	bool binned = false;
	uint bin_group = 0;
	uint bin = 0;
	if (index < selected_count) {
		const uint4 entry = selected.Load4(SELECTED_HEADER + index * SELECTED_STRIDE);	// slot, model (mesh index for NO_CLUSTER), cluster | depth bin, instance_ref
		const uint2 variant_material = resolveVariant(entry);
		const uint variant = variant_material.x;
		uint2 cached = uint2(NOT_DRAWN, 0);
		if (variant != NO_VARIANT) {
			const uint variant_header = bindless_buffers[u.variants].Load(variant * VARIANT_STRIDE);
			const uint group_info = bindless_buffers[u.group_base].Load(u.group_base_offset + (variant_header & VARIANT_GROUP_MASK) * 4);
			if (group_info != NO_COMMAND_GROUP) {
				bin_group = (group_info >> GROUP_BASE_CLUSTER_IDX_SHIFT) & GROUP_BASE_CLUSTER_IDX_MASK;
				bin = entry.z >> SELECTED_DEPTH_BIN_SHIFT;
				binned = (group_info & GROUP_BASE_CLUSTER_BIT) != 0 && entry.z != NO_CLUSTER && bin_group < u.depth_bin_groups && bin_group < MAX_DEPTH_BIN_GROUPS;
				waveIncrement(counters, COUNTERS_COUNTS_AT + variant * 4);
				cached = uint2(binned ? BINNED | (bin_group * DEPTH_BINS + bin) : variant, variant_material.y);
			}
		}
		bindless_rw_buffers[u.scratch].Store2(index * 8, cached);
	}

	const uint shared_group = findGroupBinGroup(binned, bin_group);
	if (binned) {
		if (bin_group == shared_group) InterlockedAdd(g_bin_counts[bin], 1);
		else waveIncrement(counters, COUNTERS_BIN_COUNTS_AT + (bin_group * DEPTH_BINS + bin) * 4);
	}
	GroupMemoryBarrierWithGroupSync();
	if (shared_group != NO_BIN_GROUP && lane < DEPTH_BINS && g_bin_counts[lane] > 0) {
		counters.InterlockedAdd(COUNTERS_BIN_COUNTS_AT + (shared_group * DEPTH_BINS + lane) * 4, g_bin_counts[lane]);
	}
}

#else // SCATTER

// a mesh without clusters is drawn with the first index of its variant, its vertices are found by the base vertex of the instance (POOLED_VERTICES)
void writeMeshInstance(RWByteAddressBuffer output, uint o, uint4 entry, uint variant, uint material) {
	const uint base_vertex = bindless_buffers[u.variants].Load(variant * VARIANT_STRIDE + VARIANT_BASE_VERTEX);
	uint bones = 0;
	if (entry.w == 0 && u.bone_table != 0) bones = bindless_buffers[u.bone_table].Load(u.bone_table_offset + entry.x * 4);
	output.Store4(o + DRAW_INSTANCE_SLOT, uint4(entry.x, entry.w, material, base_vertex));
	output.Store(o + DRAW_INSTANCE_BONES, bones);
}

// the addresses of the stream, the indices and the header of a cluster are resolved once here, so the vertex pulling skips the chain of loads
void writeClusterInstance(RWByteAddressBuffer output, uint o, uint4 entry, uint material) {
	const uint cluster = entry.z & SELECTED_CLUSTER_MASK;
	const ClusterModel cm = bindless_buffers[u.models].Load<ClusterModel>(entry.y * CLUSTER_MODEL_STRIDE);
	ByteAddressBuffer data = bindless_buffers[u.cluster_data];
	const uint cluster_at = cm.clusters + cluster * CLUSTER_STRIDE;
	const uint group = data.Load(cluster_at + CLUSTER_GROUP);
	const uint2 group_address = data.Load2(cm.group_table + group * GROUP_STRIDE);	// stream, indices
	const uint2 indices = data.Load2(cluster_at + CLUSTER_FIRST_INDEX);				// first index, index count | material
	const uint index_address = group_address.y + indices.x * 2;
	const uint header_address = clusterHeadersOffset(cm) + cluster * CLUSTER_HEADER_STRIDE;
	output.Store4(o + DRAW_INSTANCE_SLOT, uint4(entry.x, entry.w, material, cluster));
	output.Store4(o + DRAW_INSTANCE_CLUSTER_DATA, uint4(group_address.x, index_address, header_address, indices.y & CLUSTER_INDEX_COUNT_MASK));
}

void scatter(uint index, uint lane) {
	RWByteAddressBuffer counters = bindless_rw_buffers[u.counters];
	// the selected list and its count before the barrier, so their latencies overlap it
	RWByteAddressBuffer selected = bindless_rw_buffers[u.selected];
	const uint selected_count = min(selected.Load(SELECTED_COUNT), u.selected_capacity);
	beginGroupBins(lane);

	bool drawn = false;
	bool binned = false;
	uint key = 0;			// the variant, or the key of the depth bin
	uint material = 0;
	uint bin_group = 0;
	uint bin = 0;
	uint4 entry = 0;	// slot, model (mesh index for NO_CLUSTER), cluster | depth bin, instance_ref; loaded before the barriers, so its latency overlaps them
	if (index < selected_count) {
		entry = selected.Load4(SELECTED_HEADER + index * SELECTED_STRIDE);
		const uint2 cached = bindless_rw_buffers[u.scratch].Load2(index * 8);
		if (cached.x != NOT_DRAWN) {
			drawn = true;
			binned = (cached.x & BINNED) != 0;
			key = cached.x & ~BINNED;
			material = cached.y;
			if (binned) {
				bin_group = key / DEPTH_BINS;
				bin = key % DEPTH_BINS;
			}
		}
	}

	// the ranks in the bins of the shared group: a groupshared atomic for each entry, then one global atomic for each bin
	const uint shared_group = findGroupBinGroup(binned, bin_group);
	const bool in_shared_group = binned && bin_group == shared_group;
	uint local_rank = 0;
	if (in_shared_group) InterlockedAdd(g_bin_counts[bin], 1, local_rank);
	GroupMemoryBarrierWithGroupSync();
	if (shared_group != NO_BIN_GROUP && lane < DEPTH_BINS && g_bin_counts[lane] > 0) {
		uint base;
		counters.InterlockedAdd(COUNTERS_BIN_CURSORS_AT + (shared_group * DEPTH_BINS + lane) * 4, g_bin_counts[lane], base);
		g_bin_bases[lane] = base;
	}
	GroupMemoryBarrierWithGroupSync();

	if (!drawn) return;

	// the next slot of the range of the depth bin or of the variant, if it is not full
	uint slot;
	if (binned) {
		uint rank;
		if (in_shared_group) rank = g_bin_bases[bin] + local_rank;
		else rank = waveIncrement(counters, COUNTERS_BIN_CURSORS_AT + key * 4);
		if (rank >= counters.Load(COUNTERS_BIN_COUNTS_AT + key * 4)) return;	// did not fit
		slot = counters.Load(COUNTERS_BIN_OFFSETS_AT + key * 4) + rank;
	}
	else {
		const uint rank = waveIncrement(counters, COUNTERS_CURSORS_AT + key * 4);
		if (rank >= counters.Load(COUNTERS_COUNTS_AT + key * 4)) return;	// did not fit
		slot = counters.Load(COUNTERS_BASES_AT + key * 4) + rank;
	}

	RWByteAddressBuffer output = bindless_rw_buffers[u.out_buffer];
	const uint o = slot * DRAW_INSTANCE_STRIDE;
	if (entry.z == NO_CLUSTER) writeMeshInstance(output, o, entry, key, material);
	else writeClusterInstance(output, o, entry, material);
}

#endif // COUNT, SCATTER

#elif defined SCAN

// the index of the lowest set bit of a ballot, `mask` must not be 0
uint firstLane(uint4 mask) {
	if (mask.x != 0) return firstbitlow(mask.x);
	if (mask.y != 0) return 32 + firstbitlow(mask.y);
	if (mask.z != 0) return 64 + firstbitlow(mask.z);
	return 96 + firstbitlow(mask.w);
}

// Gives the depth bins of the cluster draw groups of the lanes with `has_bins` their ranges in the ranges of their variants (`base`, `count`), in order; the bins
// that do not fit are cut. The whole wave places the bins of one group after another, a lane for each bin: a bin starts after the bins before it (a prefix sum),
// cut at `count`. Called by all the lanes of the wave.
void placeBins(RWByteAddressBuffer counters, bool has_bins, uint cluster_group, uint base, uint count) {
	const uint lanes = WaveGetLaneCount();
	const uint lane = WaveGetLaneIndex();
	bool pending = has_bins;
	while (WaveActiveAnyTrue(pending)) {
		const uint leader = firstLane(WaveActiveBallot(pending));
		const uint group = WaveReadLaneAt(cluster_group, leader);
		const uint group_base = WaveReadLaneAt(base, leader);
		const uint group_count = WaveReadLaneAt(count, leader);
		if (lane == leader) pending = false;

		uint carry = 0;	// the entries of the bins of the iterations before
		for (uint b0 = 0; b0 < DEPTH_BINS; b0 += lanes) {
			const uint b = b0 + lane;
			const uint key = group * DEPTH_BINS + b;
			const uint n = b < DEPTH_BINS ? counters.Load(COUNTERS_BIN_COUNTS_AT + key * 4) : 0;
			const uint before = min(carry + WavePrefixSum(n), group_count);
			if (b < DEPTH_BINS) {
				counters.Store(COUNTERS_BIN_COUNTS_AT + key * 4, min(n, group_count - before));
				counters.Store(COUNTERS_BIN_OFFSETS_AT + key * 4, group_base + before);
			}
			carry += WaveActiveSum(n);
		}
	}
}

// A thread for each variant (ceil(variant_count / GROUP_SIZE) groups). The ranges of the variants do not need to be in any order (the commands are at fixed places,
// a range is only referenced by its command and by the cursors of SCATTER), so each wave takes the slots of its variants from the out cursor with a single atomic
// (the cursor is shared by the views of the frame, what the views before took is behind it). What does not fit into u.out_buffer is cut, the cursor can go past
// the capacity.
void scan(uint w) {
	RWByteAddressBuffer counters = bindless_rw_buffers[u.counters];
	RWByteAddressBuffer commands = bindless_rw_buffers[u.commands];

	// the entries of the variant, 0 if there is no such variant, it is free or its draw group is not drawn in this view
	uint4 v = uint4(NO_VARIANT, 0, 0, 0);	// group | index << VARIANT_INDEX_SHIFT, first index, base vertex, index count
	uint group_info = NO_COMMAND_GROUP;
	uint size = 0;
	if (w < u.variant_count) {
		v = bindless_buffers[u.variants].Load4(w * VARIANT_STRIDE);
		if (v.x != NO_VARIANT) {
			group_info = bindless_buffers[u.group_base].Load(u.group_base_offset + (v.x & VARIANT_GROUP_MASK) * 4);	// NO_COMMAND_GROUP if the variant is not drawn in this view
			if (group_info != NO_COMMAND_GROUP) {
				size = counters.Load(COUNTERS_COUNTS_AT + w * 4);
				if ((group_info & GROUP_BASE_CLUSTER_BIT) != 0) size = min(size, u.cluster_cmd_capacity);
			}
		}
	}

	// all the lanes of the wave are active here
	const uint wave_size = WaveActiveSum(size);
	uint wave_base = 0;
	if (WaveIsFirstLane() && wave_size > 0) counters.InterlockedAdd(COUNTERS_OUT_CURSOR_AT, wave_size, wave_base);
	const uint base = WaveReadLaneFirst(wave_base) + WavePrefixSum(size);
	const uint kept = base < u.out_capacity ? min(size, u.out_capacity - base) : 0;

	// still all the lanes of the wave
	const bool is_cluster = group_info != NO_COMMAND_GROUP && (group_info & GROUP_BASE_CLUSTER_BIT) != 0;
	const uint cluster_group = (group_info >> GROUP_BASE_CLUSTER_IDX_SHIFT) & GROUP_BASE_CLUSTER_IDX_MASK;
	placeBins(counters, is_cluster && cluster_group < u.depth_bin_groups && cluster_group < MAX_DEPTH_BIN_GROUPS, cluster_group, base, kept);
	if (group_info == NO_COMMAND_GROUP) return;

	const uint command = u.command_base + ((group_info & GROUP_BASE_COMMAND_MASK) + (v.x >> VARIANT_INDEX_SHIFT)) * COMMAND_STRIDE;
	if (is_cluster) {
		const uint emit_groups = (kept + EMIT_GROUP_SIZE - 1) / EMIT_GROUP_SIZE;
		commands.Store4(command, uint4(kept, base, min(emit_groups, MAX_GROUPS_X), (emit_groups + MAX_GROUPS_X - 1) / MAX_GROUPS_X));
		commands.Store(command + 16, 1u);
	}
	else {
		commands.Store4(command, uint4(base, v.w, kept, v.y));				// draw id, index count, instance count, first index
		commands.Store2(command + COMMAND_BASE_VERTEX, uint2(v.z, 0));		// base vertex, base instance
	}
	counters.Store(COUNTERS_COUNTS_AT + w * 4, kept);
	counters.Store(COUNTERS_BASES_AT + w * 4, base);
}

#elif defined EMIT_CLUSTER_COMMANDS

// A thread for each instance of a cluster draw group: a DrawIndexedIndirect of the cluster on its u16 indices in the cluster data, the draw id is the slot of the instance.
void emitClusterCommands(uint index) {
	const uint2 count_base = bindless_buffers[u.commands].Load2(u.command_offset);
	if (index >= count_base.x) return;
	const uint slot = count_base.y + index;
	const uint4 cluster = bindless_buffers[u.out_buffer].Load4(slot * DRAW_INSTANCE_STRIDE + DRAW_INSTANCE_CLUSTER_DATA);	// stream, index address, header, index count
	RWByteAddressBuffer commands = bindless_rw_buffers[u.cluster_commands];
	commands.Store4(index * COMMAND_STRIDE, uint4(slot, cluster.w, 1u, cluster.y >> 1));	// draw id, index count, instance count, first index
	commands.Store2(index * COMMAND_STRIDE + COMMAND_BASE_VERTEX, uint2(0u, 0u));			// base vertex, base instance
}

#endif

[numthreads(GROUP_SIZE, 1, 1)]
void main(uint3 thread_id : SV_DispatchThreadID, uint3 group_thread_id : SV_GroupThreadID) {
	const uint lane = group_thread_id.x;
	#if defined FRAME_CLEAR
		frameClear(thread_id.x);
	#elif defined CLEAR
		clear(thread_id.x);
	#elif defined COUNT
		count(thread_id.y * MAX_GROUPS_X * GROUP_SIZE + thread_id.x, lane);
	#elif defined SCAN
		scan(thread_id.x);
	#elif defined SCATTER
		scatter(thread_id.y * MAX_GROUPS_X * GROUP_SIZE + thread_id.x, lane);
	#elif defined EMIT_CLUSTER_COMMANDS
		emitClusterCommands(thread_id.y * MAX_GROUPS_X * GROUP_SIZE + thread_id.x);
	#endif
}
