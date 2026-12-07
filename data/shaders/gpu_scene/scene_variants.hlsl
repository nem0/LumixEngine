// Turns the selected clusters and meshes of a view (u.selected, from cluster_cull.hlsl) into the instances and commands of indirect draws.
//
// Every selected entry is drawn by a draw group. The instances of the draws of all the views of a frame are
// in u.out_buffer, each view takes the next range of it (COUNTERS_OUT_CURSOR_AT).
//
//   FRAME_CLEAR             at the start of a frame: u.out_buffer is free
//   CLEAR                   the counters of the draw groups and of the depth bins, and the dispatch of COUNT and SCATTER (a thread for each selected entry)
//   COUNT                   finds the draw group and the material of each entry (cached in u.scratch for SCATTER) and counts the entries of each group and depth bin
//   SCAN                    gives each draw group (and depth bin) its range of u.out_buffer and writes its draw count, a thread for each draw group
//   SCATTER                 writes each entry to a free slot of the range of its draw group (or depth bin), and writes DrawIndexedIndirect commands directly
//
// Depth bins: in the main view the clusters of a cluster draw group are sorted front to back into DEPTH_BINS bins (the bin is in the selected entry, see cluster_cull.hlsl),
// each bin has its own range in the range of the draw group.

#include "engine/shaders/common/common.hlsli"
#include "engine/shaders/gpu_scene/scene_layout.hlsli"

struct UniformData {
	uint selected_capacity;			// entries of selected
	uint out_capacity;				// instances in out_buffer
	RWBufferHandle selected;		// cluster_cull.hlsl: the count at SELECTED_COUNT, the entries (slot, model, cluster | depth bin, instance_ref) from SELECTED_HEADER
	BufferHandle instances;			// the model instances of the GPU scene
	RWBufferHandle counters;		// COUNTERS_*
	RWBufferHandle commands;		// draw counts per group (u32 each), from command_base
	BufferHandle models;			// GPUClusterModel[]
	BufferHandle lod_meshes;		// GPULodMesh[], 12 bytes each: first index, base vertex, index count
	uint group_count;
	BufferHandle group_base;		// a u32 for each draw group (GROUP_BASE_*), from group_base_offset
	uint group_base_offset;			// in bytes
	RWBufferHandle out_buffer;		// the instances of the draws, DRAW_INSTANCE_STRIDE bytes each
	RWBufferHandle args;			// ARGS_BIN
	BufferHandle bone_table;		// a u32 for each slot: the byte offset of its bones (0: none), 0 if there are no bones
	BufferHandle material_sets;		// SET_ENTRY_STRIDE bytes each: group, material
	BufferHandle lod_models;		// GPULodModel[]
	uint command_base;				// byte offset of the command counts of the view in commands
	uint bone_table_offset;			// in bytes
	BufferHandle chunks;			// GPUSceneChunk[]
	BufferHandle cluster_data;		// the clusters and groups of all meshes (ClusterStreamer::getDataBuffer)
	uint draw_cmd_capacity;			// commands per slice in draw_commands
	uint depth_bin_groups;			// drawn groups that are depth binned (0: none, e.g. shadow views)
	RWBufferHandle scratch;			// uint2 for each selected entry: what COUNT found for SCATTER
	RWBufferHandle draw_commands;	// DrawIndexedIndirect commands for all draw groups (slices of draw_cmd_capacity commands)
	uint draw_cmd_first_slice;		// first slice index in draw_commands for this view's draw groups
	uint draw_cmd_slice_mask;		// (slice count - 1), power of two
	uint padding0;
	uint padding1;
};
ConstantBuffer<UniformData> u : register(b4);

// a command of an indirect draw in u.commands / u.cluster_commands: draw id, index count, instance count, first index, base vertex, base instance
#define COMMAND_STRIDE 24
#define COMMAND_BASE_VERTEX 16

// what COUNT stores in u.scratch for an entry: uint2(variant | cluster_group << 16, or BINNED | depth bin key, material), or NOT_DRAWN
#define NOT_DRAWN 0xffffffffu
#define BINNED 0x80000000u

#define NO_BIN_GROUP 0xffffffffu

#define GROUP_SIZE 64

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
	for (uint g = thread; g < u.group_count; g += GROUP_SIZE) {
		counters.Store(COUNTERS_COUNTS_AT + g * 4, 0);
		counters.Store(COUNTERS_CURSORS_AT + g * 4, 0);
		counters.Store(COUNTERS_BASES_AT + g * 4, 0);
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

// The draw group and the material that a selected entry is drawn with, from the material set of its instance (or the default set of its model).
uint2 resolveGroup(uint4 entry) {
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
	return bindless_buffers[u.material_sets].Load2(set_entry * SET_ENTRY_STRIDE);	// group, material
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
		const uint2 group_material = resolveGroup(entry);
		const uint group = group_material.x;
		uint2 cached = uint2(NOT_DRAWN, 0);
		if (group != NO_GROUP) {
			const uint group_info = bindless_buffers[u.group_base].Load(u.group_base_offset + group * 4);
			if (group_info != NO_COMMAND_GROUP) {
				bin_group = group_info & GROUP_BASE_INDEX_MASK;
				bin = entry.z >> SELECTED_DEPTH_BIN_SHIFT;
				binned = (group_info & GROUP_BASE_CLUSTER_BIT) != 0 && entry.z != NO_CLUSTER && bin_group < u.depth_bin_groups && bin_group < MAX_DEPTH_BIN_GROUPS;
				waveIncrement(counters, COUNTERS_COUNTS_AT + group * 4);
				cached = uint2(binned ? (BINNED | (bin_group * DEPTH_BINS + bin)) : (group | (bin_group << 16)), group_material.y);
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

// a mesh without clusters writes its instance and its DrawIndexedIndirect command directly into the draw group's slice of u.draw_commands
void writeMeshInstance(RWByteAddressBuffer output, uint o, uint slot, uint draw_group, uint cmd_idx, uint4 entry, uint material) {
	const uint model = entry.w != 0
		? bindless_buffers[u.chunks].Load(entry.x * CHUNK_STRIDE + CHUNK_MODEL)
		: bindless_buffers[u.instances].Load(entry.x * INSTANCE_STRIDE + INSTANCE_MODEL);
	const uint first_mesh = bindless_buffers[u.lod_models].Load((model & ~MODEL_LOD_BIT) * LOD_MODEL_STRIDE + LOD_MODEL_FIRST_MESH);
	const uint3 mesh_info = bindless_buffers[u.lod_meshes].Load3((first_mesh + entry.y) * LOD_MESH_STRIDE);	// first_index, base_vertex, index_count
	uint bones = 0;
	if (entry.w == 0 && u.bone_table != 0) bones = bindless_buffers[u.bone_table].Load(u.bone_table_offset + entry.x * 4);
	output.Store4(o + DRAW_INSTANCE_SLOT, uint4(entry.x, entry.w, material, mesh_info.y));
	output.Store(o + DRAW_INSTANCE_BONES, bones);

	const uint slice = (u.draw_cmd_first_slice + draw_group) & u.draw_cmd_slice_mask;
	const uint cmd_at = (slice * u.draw_cmd_capacity + cmd_idx) * COMMAND_STRIDE;
	RWByteAddressBuffer cmds = bindless_rw_buffers[u.draw_commands];
	cmds.Store4(cmd_at, uint4(slot, mesh_info.z, 1u, mesh_info.x));	// draw id, index count, instance count, first index
	cmds.Store2(cmd_at + COMMAND_BASE_VERTEX, uint2(mesh_info.y, slot));	// base vertex, base instance (= draw id for Vulkan)
}

// the addresses of the stream, the indices and the header of a cluster are resolved once here, so the vertex pulling skips the chain of loads,
// and the DrawIndexedIndirect command is written directly into the draw group's slice of u.draw_commands
void writeClusterInstance(RWByteAddressBuffer output, uint o, uint slot, uint draw_group, uint cmd_idx, uint4 entry, uint material) {
	const uint cluster = entry.z & SELECTED_CLUSTER_MASK;
	const ClusterModel cm = bindless_buffers[u.models].Load<ClusterModel>(entry.y * CLUSTER_MODEL_STRIDE);
	ByteAddressBuffer data = bindless_buffers[u.cluster_data];
	const uint cluster_at = cm.clusters + cluster * CLUSTER_STRIDE;
	const uint group = data.Load(cluster_at + CLUSTER_GROUP);
	const uint2 group_address = data.Load2(cm.group_table + group * GROUP_STRIDE);	// stream, indices
	const uint2 indices = data.Load2(cluster_at + CLUSTER_FIRST_INDEX);				// first index, index count | material
	const uint index_address = group_address.y + indices.x * 2;
	const uint header_address = clusterHeadersOffset(cm) + cluster * CLUSTER_HEADER_STRIDE;
	const uint index_count = indices.y & CLUSTER_INDEX_COUNT_MASK;
	output.Store4(o + DRAW_INSTANCE_SLOT, uint4(entry.x, entry.w, material, cluster));
	output.Store4(o + DRAW_INSTANCE_CLUSTER_DATA, uint4(group_address.x, index_address, header_address, index_count));

	const uint slice = (u.draw_cmd_first_slice + draw_group) & u.draw_cmd_slice_mask;
	const uint cmd_at = (slice * u.draw_cmd_capacity + cmd_idx) * COMMAND_STRIDE;
	RWByteAddressBuffer cmds = bindless_rw_buffers[u.draw_commands];
	cmds.Store4(cmd_at, uint4(slot, index_count, 1u, index_address >> 1));	// draw id, index count, instance count, first index
	cmds.Store2(cmd_at + COMMAND_BASE_VERTEX, uint2(0u, slot));				// base vertex, base instance (= draw id for Vulkan)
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
	uint cmd_idx;
	uint cluster_group;
	if (binned) {
		uint rank;
		if (in_shared_group) rank = g_bin_bases[bin] + local_rank;
		else rank = waveIncrement(counters, COUNTERS_BIN_CURSORS_AT + key * 4);
		if (rank >= counters.Load(COUNTERS_BIN_COUNTS_AT + key * 4)) return;	// did not fit
		slot = counters.Load(COUNTERS_BIN_OFFSETS_AT + key * 4) + rank;
		cmd_idx = slot - counters.Load(COUNTERS_BIN_OFFSETS_AT + (bin_group * DEPTH_BINS) * 4);
		cluster_group = bin_group;
	}
	else {
		cluster_group = key >> 16;
		key &= 0xffffu;
		const uint rank = waveIncrement(counters, COUNTERS_CURSORS_AT + key * 4);
		if (rank >= counters.Load(COUNTERS_COUNTS_AT + key * 4)) return;	// did not fit
		slot = counters.Load(COUNTERS_BASES_AT + key * 4) + rank;
		cmd_idx = rank;
	}

	RWByteAddressBuffer output = bindless_rw_buffers[u.out_buffer];
	const uint o = slot * DRAW_INSTANCE_STRIDE;
	if (entry.z == NO_CLUSTER) writeMeshInstance(output, o, slot, cluster_group, cmd_idx, entry, material);
	else writeClusterInstance(output, o, slot, cluster_group, cmd_idx, entry, material);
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

// A thread for each draw group (ceil(group_count / GROUP_SIZE) groups). Each wave takes the slots of its groups from the out cursor with a single atomic.
void scan(uint g) {
	RWByteAddressBuffer counters = bindless_rw_buffers[u.counters];
	RWByteAddressBuffer commands = bindless_rw_buffers[u.commands];

	uint group_info = NO_COMMAND_GROUP;
	uint size = 0;
	if (g < u.group_count) {
		group_info = bindless_buffers[u.group_base].Load(u.group_base_offset + g * 4);	// NO_COMMAND_GROUP if the group is not drawn in this view
		if (group_info != NO_COMMAND_GROUP) {
			size = min(counters.Load(COUNTERS_COUNTS_AT + g * 4), u.draw_cmd_capacity);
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
	const uint view_group = group_info & GROUP_BASE_INDEX_MASK;
	placeBins(counters, is_cluster && view_group < u.depth_bin_groups && view_group < MAX_DEPTH_BIN_GROUPS, view_group, base, kept);
	if (group_info == NO_COMMAND_GROUP) return;

	commands.Store(u.command_base + view_group * 4, kept);
	counters.Store(COUNTERS_COUNTS_AT + g * 4, kept);
	counters.Store(COUNTERS_BASES_AT + g * 4, base);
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
	#endif
}
