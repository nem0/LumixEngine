#include "gpu_scene.h"

#include "core/array.h"
#include "core/hash_map.h"
#include "core/log.h"
#include "core/path.h"
#include "core/profiler.h"
#include "core/string.h"
#include "engine/engine.h"
#include "engine/resource_manager.h"
#include "renderer/cluster_streaming.h"
#include "renderer/gpu/gpu.h"
#include "renderer/material.h"
#include "renderer/mesh_clusters.h"
#include "renderer/model.h"
#include "renderer/pipeline.h"
#include "renderer/range_allocator.h"
#include "renderer/renderer.h"
#include "renderer/shader.h"

namespace Lumix {

using GPUSceneConst::INVALID_SLOT;
using GPUSceneConst::INVALID_CHUNK_SLOT;
using GPUSceneConst::MAX_DRAW_GROUPS;

enum class GPUModelHandle : u32 {};
enum class GPUMaterialSetHandle : u32 {};
enum class GPUDrawGroupHandle : u32 {};

static constexpr u32 INITIAL_CAPACITY = 1024;
static constexpr u32 NO_PENDING = 0xffFFffFF;
static constexpr GPUDrawGroupHandle INVALID_GROUP = GPUDrawGroupHandle(0xffFFffFF);
static constexpr GPUModelHandle INVALID_MODEL = GPUModelHandle(0xffFFffFF);
static constexpr GPUMaterialSetHandle INVALID_SET = GPUMaterialSetHandle(0xffFFffFF);
// model handle: index in the table of its kind, set for models without clusters
static constexpr u32 LOD_MODEL_BIT = 0x80000000;
static bool isLodModel(GPUModelHandle id) {
	ASSERT(id != INVALID_MODEL);
	return ((u32)id & LOD_MODEL_BIT) != 0;
}
static u32 modelIndex(GPUModelHandle id) { return (u32)id & ~LOD_MODEL_BIT; }

template <typename T>
static u32 allocFromPool(Array<T>& items, u32& free_head) {
	if (free_head != 0xffFFffFF) {
		const u32 id = free_head;
		free_head = items[id].next_free;
		return id;
	}
	const u32 id = items.size();
	items.emplace();
	return id;
}

// A small GPU buffer backed by a CPU array. Tracks a dirty range and uploads via Renderer::uploadToBuffer.
// The buffer is recreated when too small, so its handle can change on any upload.
template <typename T>
struct GPUTable {
	static_assert(sizeof(T) % 4 == 0);
	static constexpr u32 MIN_GPU_SIZE = 256;

	GPUTable(IAllocator& allocator, const char* name) : data(allocator), name(name) {}

	void resize(u32 count) {
		const u32 old_count = data.size();
		ASSERT(count >= old_count);
		if (count == old_count) return;
		data.resize(count);
		memset(data.begin() + old_count, 0, (count - old_count) * sizeof(T));
		dirty_begin = minimum(dirty_begin, old_count);
		dirty_end = maximum(dirty_end, count);
	}

	T& write(u32 index) {
		dirty_begin = minimum(dirty_begin, index);
		dirty_end = maximum(dirty_end, index + 1);
		return data[index];
	}

	bool needsUpload() const { return !buffer || dirty_begin < dirty_end; }

	void upload(Renderer& renderer) {
		const u32 size = data.size() * sizeof(T);
		const u32 needed = maximum(size, MIN_GPU_SIZE);
		if (!buffer || gpu_size < needed) {
			if (buffer) renderer.getEndFrameDrawStream().destroy(buffer);
			u32 new_gpu_size = maximum(gpu_size, MIN_GPU_SIZE);
			while (new_gpu_size < needed) new_gpu_size *= 2;
			Renderer::MemRef mem = renderer.allocate(new_gpu_size);
			memset(mem.data, 0, new_gpu_size);
			if (size) memcpy(mem.data, data.begin(), size);
			buffer = renderer.createBuffer(mem, gpu::BufferFlags::SHADER_BUFFER, name);
			gpu_size = new_gpu_size;
		}
		else if (dirty_begin < dirty_end) {
			const u32 offset = dirty_begin * sizeof(T);
			const u32 bytes = (dirty_end - dirty_begin) * sizeof(T);
			renderer.uploadToBuffer(buffer, offset, data.begin() + dirty_begin, bytes, bytes);
		}
		dirty_begin = 0xffFFffFF;
		dirty_end = 0;
	}

	void destroy(Renderer& renderer) {
		if (buffer) renderer.getEndFrameDrawStream().destroy(buffer);
		buffer = gpu::INVALID_BUFFER;
		gpu_size = 0;
	}

	Array<T> data;
	u32 dirty_begin = 0xffFFffFF;
	u32 dirty_end = 0;
	gpu::BufferHandle buffer = gpu::INVALID_BUFFER;
	u32 gpu_size = 0;
	const char* name;
};

// Registry

struct GPUSetTableEntry {
	GPUDrawGroupHandle group;
	u32 material_index;
};
static_assert(sizeof(GPUSetTableEntry) == 8);

struct GPUMaterialSet {
	GPUModelHandle model_id;	// INVALID_MODEL: the id is free
	const Model* model;
	union {
		u32 first;		// in set_table (when used)
		u32 next_free;	// in free_sets (when free)
	};
	u32 count;		// the meshes of the model
};

// Static data of a model with clusters, 32 bytes. The DAG is the one of the first LOD (all submeshes baked into one). All zeros if the model can't be drawn.
// The table of the model (Mesh::cluster_table_offset) is MeshClusterGPU[cluster_count], MeshLodGPU[lod_count], then 16 byte aligned MeshClusterVertexGPU[cluster_count].
struct GPUClusterModel {
	u32 clusters;			// byte offset of the table of the model in the cluster data buffer (ClusterStreamer::getDataBuffer)
	u32 group_table;		// byte offset of MeshGroupGPU[] in the same buffer (vertices and cluster local u16 indices of each group, see MeshClusterGPU::first_index)
	u32 cluster_count;
	u32 lod_count;			// levels of the DAG
	u32 padding0;
	u32 padding1;
	u32 material_entry;		// first entry of the default material set (GPUSceneRegistry::set_table), a cluster uses material_entry + its material index
	u32 padding2;
};
static_assert(sizeof(GPUClusterModel) == 32);
static_assert(sizeof(MeshClusterGPU) == 32);
static_assert(sizeof(MeshLodGPU) == 32);
static_assert(sizeof(MeshClusterVertexGPU) == 48);

// 48 bytes, layout of scene_cull.hlsl and scene_variants.hlsl. No LODs and no default set if the model can't be drawn.
// lod[l] are the meshes of LOD l: first in the low 16 bits, last + 1 in the high 16 bits (0: none). An instance uses the first LOD with
// squared distance < lod_distance[l], or lod4 if there is none, see emitLod in scene_cull.hlsl.
struct GPULodModel {
	u32 default_first;		// first entry of the default material set (GPUSceneRegistry::set_table)
	u32 first_mesh;			// first entry in GPUSceneRegistry::lod_meshes
	u32 lod4;
	u32 lod[4];
	float lod_distance[4];
	u32 padding;
};
static_assert(sizeof(GPULodModel) == 48);

// 12 bytes, layout of scene_variants.hlsl: geometry slice of one mesh of a LOD model in ClusterStreamer::getDataBuffer().
struct GPULodMesh {
	u32 first_index;
	u32 base_vertex;
	u32 index_count;
};
static_assert(sizeof(GPULodMesh) == 12);

struct GPUClusterModelEntry {
	const Model* model;		// null: the id is free
	union {
		u32 refs;
		u32 next_free;
	};
	GPUMaterialSetHandle default_set;
};

struct GPULodModelEntry {
	const Model* model;		// null: the id is free
	union {
		u32 refs;
		u32 next_free;
	};
	GPUMaterialSetHandle default_set;
	u32 pool_offset;		// in ClusterStreamer::getDataBuffer()
	u32 pool_size;
	u32 first_mesh;			// in GPUSceneRegistry::lod_meshes
	u32 mesh_count;
};

template <typename Entry, typename GPUData>
struct GPUModelTable {
	GPUModelTable(IAllocator& allocator, const char* name)
		: entries(allocator), model_table(allocator, name) {}

	u32 alloc(const Model& model) {
		const u32 id = allocFromPool(entries, free_entries);
		model_table.resize(entries.size());
		Entry& entry = entries[id];
		entry = {};
		entry.model = &model;
		entry.refs = 1;
		entry.default_set = INVALID_SET;
		model_table.write(id) = {};
		return id;
	}

	void free(u32 id) {
		model_table.write(id) = {};
		entries[id] = {};
		entries[id].default_set = INVALID_SET;
		entries[id].next_free = free_entries;
		free_entries = id;
	}

	Array<Entry> entries;
	u32 free_entries = 0xffFFffFF;
	GPUTable<GPUData> model_table;
};

// Shared by the GPU scenes of all worlds, owned by the renderer: models with instances, material sets and draw groups.
// Entries have stable ids while used and are written in place, flush uploads only changed ranges. Main thread only.
struct GPUSceneRegistry {
	GPUSceneRegistry(Renderer& renderer, IAllocator& allocator)
		: renderer(renderer)
		, allocator(allocator)
		, model_map(allocator)
		, clusters(allocator, "gpu scene cluster models")
		, lod(allocator, "gpu scene lod models")
		, lod_mesh_ranges(allocator)
		, lod_meshes(allocator, "gpu scene lod meshes")
		, sets(allocator)
		, set_ranges(allocator)
		, set_override_materials(allocator)
		, set_table(allocator, "gpu scene material sets")
		, draw_groups(allocator)
	{
		skinned_define_idx = renderer.getShaderDefineIdx("SKINNED");
		reload_counter = renderer.getMaterialReloadCounter();
	}

	Renderer& renderer;
	IAllocator& allocator;
	u32 skinned_define_idx = 0;
	u32 reload_counter = 0;

	HashMap<const Model*, GPUModelHandle> model_map;	// model -> model_id (LOD_MODEL_BIT for models without clusters)
	GPUModelTable<GPUClusterModelEntry, GPUClusterModel> clusters;
	u32 built_cluster_models = 0;			// models of the cluster table that are complete
	GPUModelTable<GPULodModelEntry, GPULodModel> lod;
	RangeAllocator lod_mesh_ranges;
	GPUTable<GPULodMesh> lod_meshes;

	Array<GPUMaterialSet> sets;
	u32 free_sets = 0xffFFffFF;
	RangeAllocator set_ranges;
	Array<const Material*> set_override_materials;	// non-null: override (no reference held), null: model's mesh material
	// 8 bytes per set entry: group (INVALID_GROUP: not drawn), material index. Holds the default set of each model
	// (GPUClusterModel::material_entry, GPULodModel::default_first) and the override sets.
	GPUTable<GPUSetTableEntry> set_table;

	Array<GPUDrawGroup> draw_groups;
	u32 free_groups = 0xffFFffFF;
};

static void freePools(GPUSceneRegistry& res, GPULodModelEntry& entry) {
	if (entry.pool_size == 0) return;

	res.renderer.getClusterStreamer().freeData(entry.pool_offset, entry.pool_size);
	rangeFree(res.lod_mesh_ranges, entry.first_mesh, entry.mesh_count);
	entry.pool_offset = 0;
	entry.pool_size = 0;
	entry.first_mesh = 0;
	entry.mesh_count = 0;
}

static bool allocPools(GPUSceneRegistry& res, GPULodModelEntry& entry, const Model& model) {
	ASSERT(entry.pool_size == 0 && model.getMeshCount() > 0);
	const u32 count = (u32)model.getMeshCount();
	u32 total_size = 0;
	for (u32 i = 0; i < count; ++i) {
		const Mesh& mesh = model.getMesh(i);
		ASSERT(mesh.vb_stride > 0 && mesh.vertices.size() > 0 && mesh.indices.size() > 0);
		total_size += (mesh.vb_stride - 1) + mesh.vertices.size() * mesh.vb_stride;
		total_size += 3 + (u32)mesh.indices.size();
	}

	ClusterStreamer& streamer = res.renderer.getClusterStreamer();
	if (!streamer.allocRange(total_size, entry.pool_offset)) {
		logError("GPU scene: no space for the meshes of ", model.getPath(), ", it is not drawn");
		return false;
	}
	entry.pool_size = total_size;
	entry.mesh_count = count;
	entry.first_mesh = rangeAlloc(res.lod_mesh_ranges, count);
	if (res.lod_mesh_ranges.size > (u32)res.lod_meshes.data.size()) res.lod_meshes.resize(res.lod_mesh_ranges.size);

	gpu::CommandStream& stream = res.renderer.getDrawStream();
	const gpu::BufferHandle pool = streamer.getDataBuffer();
	u32 cursor = entry.pool_offset;
	for (u32 i = 0; i < count; ++i) {
		const Mesh& mesh = model.getMesh(i);
		const u32 vertex_size = mesh.vertices.size() * mesh.vb_stride;
		const u32 index_size = (u32)mesh.indices.size();
		// vertices are addressed by the base vertex of a command, so they start at a multiple of their stride
		const u32 vertex_offset = ((cursor + mesh.vb_stride - 1) / mesh.vb_stride) * mesh.vb_stride;
		cursor = vertex_offset + vertex_size;
		const u32 index_offset = (cursor + 3u) & ~3u;
		cursor = index_offset + index_size;

		stream.copy(pool, mesh.vertex_buffer_handle, vertex_offset, 0, vertex_size);
		stream.copy(pool, mesh.index_buffer_handle, index_offset, 0, index_size);
		res.lod_meshes.write(entry.first_mesh + i) = {
			index_offset / (mesh.areIndices16() ? 2 : 4),
			vertex_offset / mesh.vb_stride,
			(u32)mesh.indices_count
		};
	}
	ASSERT(cursor <= entry.pool_offset + entry.pool_size);
	return true;
}

GPUSceneRegistry* createGPUSceneRegistry(Renderer& renderer, IAllocator& allocator) {
	return LUMIX_NEW(allocator, GPUSceneRegistry)(renderer, allocator);
}

void destroyGPUSceneRegistry(GPUSceneRegistry* ptr) {
	GPUSceneRegistry& res = *ptr;
	res.clusters.model_table.destroy(res.renderer);
	for (GPULodModelEntry& entry : res.lod.entries) freePools(res, entry);
	res.lod.model_table.destroy(res.renderer);
	res.lod_meshes.destroy(res.renderer);
	res.set_table.destroy(res.renderer);
	LUMIX_DELETE(res.allocator, ptr);
}

bool hasClusterModels(const GPUSceneRegistry& res) { return res.built_cluster_models > 0; }
gpu::BufferHandle getClusterModelTable(const GPUSceneRegistry& res) { return res.clusters.model_table.buffer; }
gpu::BufferHandle getLodModelTable(const GPUSceneRegistry& res) { return res.lod.model_table.buffer; }
gpu::BufferHandle getLodMeshTable(const GPUSceneRegistry& res) { return res.lod_meshes.buffer; }
Span<const GPUDrawGroup> getDrawGroups(const GPUSceneRegistry& res) { return res.draw_groups; }
gpu::BufferHandle getSetTable(const GPUSceneRegistry& res) { return res.set_table.buffer; }

static GPUDrawGroupHandle acquireDrawGroup(GPUSceneRegistry& res, GPUModelHandle model_id, const Model& model, u32 mesh_idx, const Material* material) {
	if (!material || !material->isReady() || !material->getShader()) return INVALID_GROUP;
	ASSERT(mesh_idx < (u32)model.getMeshCount());

	const Mesh& mesh = model.getMesh(mesh_idx);
	const bool lod = isLodModel(model_id);
	if (lod) {
		const GPULodModelEntry& lod_entry = res.lod.entries[modelIndex(model_id)];
		if (lod_entry.pool_size == 0) return INVALID_GROUP;
		ASSERT(mesh_idx < lod_entry.mesh_count);
	}
	else if ((i32)mesh_idx > model.getClusterMeshesEnd()) {
		return INVALID_GROUP;
	}

	Shader* shader = material->getShader();
	u64 define_mask = material->getDefineMask();
	if (lod && mesh.type == Mesh::SKINNED) define_mask |= 1ull << res.skinned_define_idx;
	const gpu::StateFlags state = material->m_render_states;
	const gpu::PrimitiveType primitive_type = mesh.primitive_type;
	const char* semantics_defines = mesh.semantics_defines ? mesh.semantics_defines : "";
	const u8 layer = (u8)material->getLayer();
	const gpu::DataType index_type = lod ? mesh.index_type : gpu::DataType::U16;

	for (u32 i = 0, c = res.draw_groups.size(); i < c; ++i) {
		GPUDrawGroup& g = res.draw_groups[i];
		if (g.refs == 0) continue;
		if (g.shader == shader && g.define_mask == define_mask && g.state == state && g.primitive_type == primitive_type
			&& g.layer == layer && g.lod == lod && g.index_type == index_type && equalStrings(g.semantics_defines, semantics_defines)) {
			++g.refs;
			return GPUDrawGroupHandle(i);
		}
	}

	if (res.free_groups == 0xffFFffFF && res.draw_groups.size() >= (i32)MAX_DRAW_GROUPS) {
		static bool reported = false;
		if (!reported) logError("GPU scene: more than ", MAX_DRAW_GROUPS, " different programs of meshes, the meshes of the other ones are not drawn");
		reported = true;
		return INVALID_GROUP;
	}

	const u32 id = allocFromPool(res.draw_groups, res.free_groups);
	GPUDrawGroup& group = res.draw_groups[id];
	group = {};
	group.shader = shader;
	group.define_mask = define_mask;
	group.state = state;
	group.primitive_type = primitive_type;
	group.semantics_defines = semantics_defines;
	group.layer = layer;
	group.lod = lod;
	group.index_type = index_type;
	group.refs = 1;
	return GPUDrawGroupHandle(id);
}

static void releaseDrawGroup(GPUSceneRegistry& res, GPUDrawGroupHandle id) {
	if (id == INVALID_GROUP) return;

	GPUDrawGroup& group = res.draw_groups[(u32)id];
	ASSERT(group.refs > 0);
	if (--group.refs > 0) return;

	group = {};
	group.next_free = res.free_groups;
	res.free_groups = (u32)id;
}

// the draw groups of the entries of the set from their materials (the materials of the model for entries without an override)
static void resolveMaterialSet(GPUSceneRegistry& res, GPUMaterialSetHandle set_id) {
	const GPUMaterialSet& set = res.sets[(u32)set_id];
	const Model* model = set.model;
	for (u32 i = 0; i < set.count; ++i) {
		const u32 index = set.first + i;
		const Material* material = res.set_override_materials[index];
		u32 material_index = res.set_table.data[index].material_index;
		if (!material) {
			const MeshMaterial& mesh_material = model->getMeshMaterial(i);
			material = mesh_material.material;
			material_index = (u32)mesh_material.material_index;
		}
		// the new one first, so that a group that both use is not freed in between
		const GPUDrawGroupHandle group = acquireDrawGroup(res, set.model_id, *model, i, material);
		releaseDrawGroup(res, res.set_table.data[index].group);
		res.set_table.write(index) = { group, material_index };
	}
}

static GPUMaterialSetHandle createMaterialSet(GPUSceneRegistry& res, GPUModelHandle model_id, const Model& model) {
	const u32 count = (u32)model.getMeshCount();
	const u32 id = allocFromPool(res.sets, res.free_sets);
	GPUMaterialSet& set = res.sets[id];
	set.model_id = model_id;
	set.model = &model;
	set.first = rangeAlloc(res.set_ranges, count);
	set.count = count;
	if (res.set_ranges.size > (u32)res.set_override_materials.size()) {
		res.set_override_materials.resize(res.set_ranges.size);
		res.set_table.resize(res.set_ranges.size);
	}
	for (u32 i = 0; i < count; ++i) {
		res.set_override_materials[set.first + i] = nullptr;
		res.set_table.data[set.first + i] = { INVALID_GROUP, 0 };
	}
	return GPUMaterialSetHandle(id);
}

static void releaseMaterialSet(GPUSceneRegistry& res, GPUMaterialSetHandle set_id) {
	if (set_id == INVALID_SET) return;

	GPUMaterialSet& set = res.sets[(u32)set_id];
	for (u32 i = 0; i < set.count; ++i) {
		const u32 index = set.first + i;
		releaseDrawGroup(res, res.set_table.data[index].group);
		res.set_override_materials[index] = nullptr;
		res.set_table.write(index) = { INVALID_GROUP, 0 };
	}
	rangeFree(res.set_ranges, set.first, set.count);
	set.model_id = INVALID_MODEL;
	set.model = nullptr;
	set.count = 0;
	res.sets[(u32)set_id].next_free = res.free_sets;
	res.free_sets = (u32)set_id;
}

static GPUModelHandle acquireGPUModel(GPUSceneRegistry& res, const Model& model) {
	ASSERT(model.isReady() && model.canUseGPUScene() && model.getMeshCount() > 0);
	// the kind of a model is the one it had when it was acquired first
	const auto iter = res.model_map.find(&model);
	if (iter.isValid()) {
		const GPUModelHandle id = iter.value();
		if (isLodModel(id)) ++res.lod.entries[modelIndex(id)].refs;
		else ++res.clusters.entries[(u32)id].refs;
		return id;
	}

	// clustered models
	if (model.hasClusters()) {
		ASSERT(model.getClusterMeshesEnd() >= 0);
		const Mesh::MeshClusterData& mc = model.getMesh(0).clusters;
		ASSERT(mc.table_size > 0 && mc.cluster_count > 0 && mc.group_size > 0);

		const u32 index = res.clusters.alloc(model);
		const GPUModelHandle id = GPUModelHandle(index);
		res.model_map.insert(&model, id);

		GPUClusterModelEntry& entry = res.clusters.entries[index];
		entry.default_set = createMaterialSet(res, id, model);
		resolveMaterialSet(res, entry.default_set);
		GPUClusterModel& m = res.clusters.model_table.write(index);
		m.clusters = mc.table_offset;
		m.group_table = mc.group_offset;
		m.cluster_count = mc.cluster_count;
		m.lod_count = mc.lod_count;
		m.material_entry = res.sets[(u32)entry.default_set].first;
		// the shaders derive these
		ASSERT(m.clusters + m.cluster_count * sizeof(MeshClusterGPU) == mc.lod_table_offset);
		ASSERT(m.clusters + ((m.cluster_count * sizeof(MeshClusterGPU) + m.lod_count * sizeof(MeshLodGPU) + 15) & ~15u) == mc.header_offset);
		++res.built_cluster_models;
		return id;
	}

	// lod models
	const u32 index = res.lod.alloc(model);
	const GPUModelHandle id = GPUModelHandle(index | LOD_MODEL_BIT);
	res.model_map.insert(&model, id);
	GPULodModelEntry& entry = res.lod.entries[index];
	if (!allocPools(res, entry, model)) return id;

	// the set has the draw groups of the meshes, which need the pools
	entry.default_set = createMaterialSet(res, id, model);
	resolveMaterialSet(res, entry.default_set);
	GPULodModel& gm = res.lod.model_table.write(index);
	gm.default_first = res.sets[(u32)entry.default_set].first;
	gm.first_mesh = entry.first_mesh;
	// all the meshes of all the LODs
	const LODMeshIndices* lods = model.getLODIndices();
	auto pack = [&](u32 l) { return lods[l].to >= lods[l].from && lods[l].from >= 0 ? u32(lods[l].from) | (u32(lods[l].to + 1) << 16) : 0u; };
	for (u32 l = 0; l < 4; ++l) {
		gm.lod[l] = pack(l);
		gm.lod_distance[l] = model.getLODDistances()[l];
	}
	gm.lod4 = pack(4);
	return id;
}

static void releaseGPUModel(GPUSceneRegistry& res, GPUModelHandle model_id) {
	ASSERT(model_id != INVALID_MODEL);
	if (isLodModel(model_id)) {
		const u32 index = modelIndex(model_id);
		GPULodModelEntry& entry = res.lod.entries[index];
		ASSERT(entry.refs > 0);
		--entry.refs;
		if (entry.refs > 0) return;

		releaseMaterialSet(res, entry.default_set);
		freePools(res, entry);
		res.model_map.erase(entry.model);
		res.lod.free(index);
		return;
	}

	const u32 index = (u32)model_id;
	GPUClusterModelEntry& entry = res.clusters.entries[index];
	ASSERT(entry.refs > 0);
	--entry.refs;
	if (entry.refs > 0) return;

	ASSERT(entry.default_set != INVALID_SET && res.built_cluster_models > 0);
	--res.built_cluster_models;
	releaseMaterialSet(res, entry.default_set);
	res.model_map.erase(entry.model);
	res.clusters.free(index);
}

static void flushGPUSceneRegistry(GPUSceneRegistry& res) {
	// a material that was unloaded (reloaded) can have another program now, the sets get the draw groups again (the models that depend on it are released and acquired
	// again by their instances, this is for the materials of overrides)
	const u32 reload_counter = res.renderer.getMaterialReloadCounter();
	if (reload_counter != res.reload_counter) {
		res.reload_counter = reload_counter;
		for (u32 i = 0, c = res.sets.size(); i < c; ++i) {
			if (res.sets[i].model_id != INVALID_MODEL) resolveMaterialSet(res, GPUMaterialSetHandle(i));
		}
	}

	if (!res.clusters.model_table.needsUpload() && !res.lod.model_table.needsUpload() && !res.lod_meshes.needsUpload() && !res.set_table.needsUpload()) {
		return;
	}

	PROFILE_FUNCTION();

	res.clusters.model_table.upload(res.renderer);
	res.lod.model_table.upload(res.renderer);
	res.lod_meshes.upload(res.renderer);
	res.set_table.upload(res.renderer);
}

// Hot part of a model instance, read for every instance: the sphere around all of it. radius < 0: free or disabled slot.
// Same layout in gpu_scene.hlsl and scene_cull.hlsl.
struct GPUSceneBounds {
	i32 p[3];
	float radius;
};
static_assert(sizeof(GPUSceneBounds) == 16);

// Cold part of a model instance, 96 bytes, read for visible instances only. Same layout in gpu_scene.hlsl, scene_cull.hlsl, cluster_cull.hlsl, scene_variants.hlsl.
// prev_* is valid only if moved_frame is the current frame, otherwise the instance didn't move and the current transform applies.
struct GPUSceneInstance {
	enum Flags : u32 {
		FORCED_LOD = 1 << 0		// the LOD is in bits 1..3
	};
	static constexpr u32 NO_MATERIAL_SET = 0xffFFffFF;

	Quat rot;
	i32 p[3];
	Vec3 scale;
	u32 model;				// model id (acquireGPUModel)
	u32 flags;
	Quat prev_rot;
	i32 prev_p[3];
	Vec3 prev_scale;
	u32 material_set;		// first entry of the material set (GPUSceneRegistry::set_table), NO_MATERIAL_SET: the model's materials
	u32 moved_frame;		// frame of the last transform change
};
static_assert(sizeof(GPUSceneInstance) == 96);

// One change of a slot, 64 bytes, layout of gpu_scene.hlsl. Only the parts in `mask` are written.
struct GPUSceneEntry {
	enum Mask : u32 {
		TRANSFORM = 1 << 0,		// bounds, rot, p, scale (the old transform becomes previous)
		FRESH = 1 << 1,			// no transform yet: the next one is also the previous
		MATERIAL_SET = 1 << 2,	// material_set
		STATIC = 1 << 3,		// model, flags
		DISABLE = 1 << 4		// the slot is not drawn (radius < 0)
	};
	u32 slot;
	u32 mask;
	u32 model;
	u32 flags;
	Quat rot;
	i32 p[3];					// also GPUSceneBounds::p
	float radius;				// GPUSceneBounds::radius
	Vec3 scale;
	u32 material_set;
};
static_assert(sizeof(GPUSceneEntry) == 64);

// The hot part of a chunk is GPUSceneBounds, the sphere around its instances, radius < 0: free chunk. Same layout in scene_cull.hlsl, cluster_cull.hlsl, scene_variants.hlsl.
struct GPUSceneChunk {
	i32 p[3];				// chunk position, fixed point (instances are relative to it)
	u32 model;				// model id (acquireGPUModel)
	u32 instance_buffer;	// bindless handle of the instance buffer
	u32 first_instance;		// instances are [first_instance, first_instance + instance_count) of the buffer
	u32 instance_count;
	float instance_radius;	// of the sphere around an instance origin, for scale 1
};
static_assert(sizeof(GPUSceneChunk) == 32);

struct GPUSceneScatterUniforms {
	gpu::BindlessHandle entries;
	u32 entries_offset;
	u32 entry_count;
	gpu::RWBindlessHandle bounds;
	gpu::RWBindlessHandle instances;
	u32 frame;
	u32 padding[2];
};
static_assert(sizeof(GPUSceneScatterUniforms) == 32);

struct GPUScene {
	struct Slot {
		GPUModelHandle model = INVALID_MODEL;	// id in the table of models, INVALID_MODEL if the slot is free
		union {
			GPUMaterialSetHandle set = INVALID_SET;	// material set or INVALID_SET (when used)
			u32 next_free;							// in free_slots (when free)
		};
		u32 pending = NO_PENDING;					// index in entries or NO_PENDING
	};
	struct ChunkSlot {
		GPUModelHandle model = INVALID_MODEL;
		union {
			gpu::BufferHandle buffer = gpu::INVALID_BUFFER;
			u32 next_free;
		};
	};

	GPUScene(Renderer& renderer, IAllocator& allocator)
		: renderer(renderer)
		, allocator(allocator)
		, registry(renderer.getGPUSceneRegistry())
		, entries(allocator)
		, slots(allocator)
		, chunk_slots(allocator)
		, instance_buffers(allocator)
		, chunk_bounds(allocator, "gpu scene chunk bounds")
		, chunk_table(allocator, "gpu scene chunks")
	{
		shader = renderer.getEngine().getResourceManager().load<Shader>(Path("engine/shaders/gpu_scene/gpu_scene.hlsl"));
	}

	Renderer& renderer;
	IAllocator& allocator;
	GPUSceneRegistry& registry;
	Shader* shader = nullptr;
	gpu::BufferHandle bounds = gpu::INVALID_BUFFER;		// GPUSceneBounds[capacity]
	gpu::BufferHandle instances = gpu::INVALID_BUFFER;	// GPUSceneInstance[capacity]
	u32 capacity = INITIAL_CAPACITY;	// slots the buffers need
	u32 gpu_capacity = 0;				// slots they have
	u32 free_slots = 0xffFFffFF;
	Array<GPUSceneEntry> entries;		// pending, at most one for a slot
	Array<Slot> slots;
	GPUSceneFrameBones frame_bones;

	u32 chunk_free_slots = 0xffFFffFF;
	Array<ChunkSlot> chunk_slots;
	Array<GPUSceneInstanceBuffer> instance_buffers;
	GPUTable<GPUSceneBounds> chunk_bounds;	// GPUSceneBounds[] by chunk slot
	GPUTable<GPUSceneChunk> chunk_table;	// GPUSceneChunk[] by chunk slot
};

GPUSceneView makeGPUSceneView(const DVec3& camera) {
	GPUSceneView r = {};
	toGPUSceneFixedPos(camera, r.cam_p);
	r.unit = (float)GPUSceneConst::POS_UNIT;
	// the remainder is in [-unit / 2, unit / 2], a double has the precision for it
	r.cam_frac[0] = (float)(camera.x - (double)r.cam_p[0] * GPUSceneConst::POS_UNIT);
	r.cam_frac[1] = (float)(camera.y - (double)r.cam_p[1] * GPUSceneConst::POS_UNIT);
	r.cam_frac[2] = (float)(camera.z - (double)r.cam_p[2] * GPUSceneConst::POS_UNIT);
	return r;
}

GPUScene* createGPUScene(Renderer& renderer, IAllocator& allocator) {
	return LUMIX_NEW(allocator, GPUScene)(renderer, allocator);
}

void destroyGPUScene(GPUScene* ptr) {
	GPUScene& scene = *ptr;
	for (const GPUScene::Slot& s : scene.slots) {
		if (s.model == INVALID_MODEL) continue;
		releaseMaterialSet(scene.registry, s.set);
		releaseGPUModel(scene.registry, s.model);
	}
	for (const GPUScene::ChunkSlot& c : scene.chunk_slots) {
		if (c.model != INVALID_MODEL) releaseGPUModel(scene.registry, c.model);
	}
	scene.chunk_bounds.destroy(scene.renderer);
	scene.chunk_table.destroy(scene.renderer);
	gpu::CommandStream& stream = scene.renderer.getEndFrameDrawStream();
	if (scene.bounds) stream.destroy(scene.bounds);
	if (scene.instances) stream.destroy(scene.instances);
	scene.shader->decRefCount();
	LUMIX_DELETE(scene.allocator, ptr);
}

u32 getSceneCapacity(const GPUScene& scene) { return scene.capacity; }
gpu::BufferHandle getSceneBounds(const GPUScene& scene) { return scene.bounds; }
gpu::BufferHandle getSceneInstances(const GPUScene& scene) { return scene.instances; }
GPUSceneFrameBones& getSceneFrameBones(GPUScene& scene) { return scene.frame_bones; }
const GPUSceneFrameBones& getSceneFrameBones(const GPUScene& scene) { return scene.frame_bones; }
const GPUSceneRegistry& getSceneRegistry(const GPUScene& scene) { return scene.registry; }

static GPUSceneEntry& entryFor(GPUScene& scene, GPUSceneSlot slot) {
	GPUScene::Slot& s = scene.slots[(u32)slot];
	if (s.pending != NO_PENDING) return scene.entries[s.pending];
	s.pending = scene.entries.size();
	GPUSceneEntry& e = scene.entries.emplace();
	e = {};
	e.slot = (u32)slot;
	return e;
}

GPUSceneSlot allocSceneSlot(GPUScene& scene, const Model& model) {
	const GPUModelHandle model_id = acquireGPUModel(scene.registry, model);
	const u32 index = allocFromPool(scene.slots, scene.free_slots);
	const GPUSceneSlot slot = GPUSceneSlot(index);
	while ((u32)scene.slots.size() > scene.capacity) scene.capacity *= 2;
	scene.slots[index].model = model_id;
	scene.slots[index].set = INVALID_SET;

	// a slot that was freed and allocated again in the same frame gets a new entry, the old one is for its previous user
	GPUSceneEntry& e = entryFor(scene, slot);
	e = {};
	e.slot = index;
	e.mask = GPUSceneEntry::DISABLE | GPUSceneEntry::FRESH | GPUSceneEntry::STATIC | GPUSceneEntry::MATERIAL_SET;
	e.model = (u32)model_id;
	e.material_set = GPUSceneInstance::NO_MATERIAL_SET;
	return slot;
}

void freeSceneSlot(GPUScene& scene, GPUSceneSlot slot) {
	const u32 index = (u32)slot;
	GPUScene::Slot& s = scene.slots[index];
	ASSERT(s.model != INVALID_MODEL);
	releaseMaterialSet(scene.registry, s.set);
	releaseGPUModel(scene.registry, s.model);
	s.model = INVALID_MODEL;

	entryFor(scene, slot).mask = GPUSceneEntry::DISABLE;
	scene.slots[index].next_free = scene.free_slots;
	scene.free_slots = index;
}

void setSceneTransform(GPUScene& scene, GPUSceneSlot slot, const Transform& tr, float radius, i32 forced_lod) {
	GPUSceneEntry& e = entryFor(scene, slot);
	e.mask = (e.mask & ~GPUSceneEntry::DISABLE) | GPUSceneEntry::TRANSFORM | GPUSceneEntry::STATIC;
	e.rot = tr.rot;
	toGPUSceneFixedPos(tr.pos, e.p);
	e.radius = radius;
	e.scale = tr.scale;
	e.model = (u32)scene.slots[(u32)slot].model;
	e.flags = forced_lod >= 0 ? GPUSceneInstance::FORCED_LOD | (u32(minimum(forced_lod, 4)) << 1) : 0;
}

void setSceneOverrides(GPUScene& scene, GPUSceneSlot slot, Span<const GPUMaterialOverride> overrides) {
	GPUScene::Slot& s = scene.slots[(u32)slot];
	ASSERT(s.model != INVALID_MODEL);
	GPUSceneRegistry& res = scene.registry;
	GPUMaterialSetHandle set_id = s.set;
	if (overrides.length() == 0) {
		releaseMaterialSet(res, set_id);
		set_id = INVALID_SET;
	}
	else {
		if (set_id == INVALID_SET) {
			const Model* model = isLodModel(s.model) ? res.lod.entries[modelIndex(s.model)].model : res.clusters.entries[(u32)s.model].model;
			ASSERT(model->getMeshCount() > 0);
			set_id = createMaterialSet(res, s.model, *model);
		}

		const GPUMaterialSet& set = res.sets[(u32)set_id];
		for (u32 i = 0; i < set.count; ++i) {
			const u32 index = set.first + i;
			res.set_override_materials[index] = nullptr;
			res.set_table.data[index].material_index = 0;
		}

		for (const GPUMaterialOverride& o : overrides) {
			ASSERT(o.material && o.mesh < set.count);

			const u32 index = set.first + o.mesh;
			res.set_override_materials[index] = o.material;
			res.set_table.data[index].material_index = o.material_index;
		}

		resolveMaterialSet(res, set_id);
	}
	if (set_id == s.set) return;

	s.set = set_id;

	GPUSceneEntry& e = entryFor(scene, slot);
	e.mask |= GPUSceneEntry::MATERIAL_SET;
	e.material_set = set_id == INVALID_SET ? GPUSceneInstance::NO_MATERIAL_SET : res.sets[(u32)set_id].first;
}

bool isGPUSceneUploaded(const GPUScene& scene) {
	return scene.bounds && scene.instances && scene.entries.empty() && !scene.chunk_bounds.needsUpload() && !scene.chunk_table.needsUpload();
}

void uploadGPUScene(GPUScene& scene) {
	flushGPUSceneRegistry(scene.registry);
	scene.chunk_bounds.upload(scene.renderer);
	scene.chunk_table.upload(scene.renderer);
	if (!scene.shader->isReady()) return;

	const bool grown = scene.gpu_capacity != scene.capacity;
	if (scene.entries.empty() && !grown) return;

	PROFILE_FUNCTION();
	Renderer& renderer = scene.renderer;

	gpu::BufferHandle old_bounds = gpu::INVALID_BUFFER;
	gpu::BufferHandle old_instances = gpu::INVALID_BUFFER;
	const u32 old_capacity = scene.gpu_capacity;
	if (grown) {
		old_bounds = scene.bounds;
		old_instances = scene.instances;

		// free slots must have radius < 0, so the bounds are not left uninitialized
		Renderer::MemRef bounds_mem = renderer.allocate(scene.capacity * sizeof(GPUSceneBounds));
		memset(bounds_mem.data, 0, bounds_mem.size);
		GPUSceneBounds* b = (GPUSceneBounds*)bounds_mem.data;
		for (u32 i = 0; i < scene.capacity; ++i) b[i].radius = -1.f;
		scene.bounds = renderer.createBuffer(bounds_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene bounds");

		Renderer::MemRef instances_mem = renderer.allocate(scene.capacity * sizeof(GPUSceneInstance));
		memset(instances_mem.data, 0, instances_mem.size);
		scene.instances = renderer.createBuffer(instances_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene instances");
		scene.gpu_capacity = scene.capacity;
	}

	TransientSlice slice = {};
	const u32 count = scene.entries.size();
	if (count) {
		slice = alloc(renderer.getTransientPool(), count * sizeof(GPUSceneEntry));
		memcpy(slice.ptr, scene.entries.begin(), count * sizeof(GPUSceneEntry));
	}
	for (const GPUSceneEntry& e : scene.entries) scene.slots[e.slot].pending = NO_PENDING;
	scene.entries.clear();

	const gpu::BufferHandle bounds = scene.bounds;
	const gpu::BufferHandle instances = scene.instances;
	const gpu::ProgramHandle program = scene.shader->getProgram(0);
	const u32 frame = renderer.frameNumber();
	gpu::CommandStream& stream = renderer.getDrawStream();
	stream.beginProfileBlock("gpu scene", 0, false);
	if (old_bounds) {
		stream.copy(bounds, old_bounds, 0, 0, old_capacity * sizeof(GPUSceneBounds));
		stream.copy(instances, old_instances, 0, 0, old_capacity * sizeof(GPUSceneInstance));
		stream.destroy(old_bounds);
		stream.destroy(old_instances);
	}
	if (count > 0) {
		GPUSceneScatterUniforms ub = {};
		ub.entries = gpu::getBindlessHandle(slice.buffer);
		ub.entries_offset = slice.offset;
		ub.entry_count = count;
		ub.bounds = gpu::getRWBindlessHandle(bounds);
		ub.instances = gpu::getRWBindlessHandle(instances);
		ub.frame = frame;
		const TransientSlice ub_slice = alloc(renderer.getUniformPool(), &ub, sizeof(ub));

		stream.barrier(slice.buffer, gpu::BarrierType::READ);
		stream.barrier(bounds, gpu::BarrierType::WRITE);
		stream.barrier(instances, gpu::BarrierType::WRITE);
		stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub_slice.buffer, ub_slice.offset, sizeof(ub));
		stream.useProgram(program);
		const u32 groups = (count + 63) / 64;
		stream.dispatch(minimum(groups, 65535u), (groups + 65534) / 65535, 1);
		stream.uavBarrier();
	}
	stream.endProfileBlock();
}

GPUSceneChunkSlot allocSceneChunk(GPUScene& scene, const Model& model, gpu::BufferHandle buffer, u32 first, u32 count) {
	ASSERT(buffer);
	const GPUModelHandle model_id = acquireGPUModel(scene.registry, model);
	GPUSceneInstanceBuffer* ib = nullptr;
	for (GPUSceneInstanceBuffer& cur : scene.instance_buffers) {
		if (cur.buffer == buffer) {
			ib = &cur;
			break;
		}
	}
	if (ib) ++ib->refs;
	else scene.instance_buffers.push({ buffer, 1 });

	const u32 index = allocFromPool(scene.chunk_slots, scene.chunk_free_slots);
	scene.chunk_bounds.resize(scene.chunk_slots.size());
	scene.chunk_table.resize(scene.chunk_slots.size());
	scene.chunk_slots[index] = { model_id, buffer };

	GPUSceneBounds& b = scene.chunk_bounds.write(index);
	b = {};
	b.radius = -1.f;
	GPUSceneChunk& c = scene.chunk_table.write(index);
	c = {};
	c.model = (u32)model_id;
	c.instance_buffer = gpu::getBindlessHandle(buffer).value;
	c.first_instance = first;
	c.instance_count = count;
	c.instance_radius = model.getOriginBoundingRadius();
	return GPUSceneChunkSlot(index);
}

void freeSceneChunk(GPUScene& scene, GPUSceneChunkSlot slot) {
	const u32 index = (u32)slot;
	GPUScene::ChunkSlot& cs = scene.chunk_slots[index];
	ASSERT(cs.model != INVALID_MODEL && cs.buffer);
	bool found = false;
	for (u32 i = 0, c = scene.instance_buffers.size(); i < c; ++i) {
		if (scene.instance_buffers[i].buffer != cs.buffer) continue;
		if (--scene.instance_buffers[i].refs == 0) scene.instance_buffers.swapAndPop(i);
		found = true;
		break;
	}
	ASSERT(found);
	releaseGPUModel(scene.registry, cs.model);
	cs = {};

	GPUSceneBounds& b = scene.chunk_bounds.write(index);
	b = {};
	b.radius = -1.f;
	scene.chunk_table.write(index) = {};
	scene.chunk_slots[index].next_free = scene.chunk_free_slots;
	scene.chunk_free_slots = index;
}

void moveSceneChunk(GPUScene& scene, GPUSceneChunkSlot slot, const DVec3& origin, const DVec3& bounds_center, float bounds_radius) {
	const u32 index = (u32)slot;
	GPUSceneBounds& b = scene.chunk_bounds.write(index);
	toGPUSceneFixedPos(bounds_center, b.p);
	b.radius = bounds_radius;
	toGPUSceneFixedPos(origin, scene.chunk_table.write(index).p);
}

gpu::BufferHandle getSceneChunkBounds(const GPUScene& scene) { return scene.chunk_bounds.buffer; }
gpu::BufferHandle getSceneChunkTable(const GPUScene& scene) { return scene.chunk_table.buffer; }
u32 getSceneChunkSlotCount(const GPUScene& scene) { return scene.chunk_slots.size(); }
Span<const GPUSceneInstanceBuffer> getSceneChunkInstanceBuffers(const GPUScene& scene) { return scene.instance_buffers; }

} // namespace Lumix
