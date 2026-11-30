#include "gpu_cluster_models.h"

#include "core/span.h"
#include "renderer/gpu_scene_registry.h"
#include "renderer/mesh_clusters.h"
#include "renderer/model.h"
#include "renderer/renderer.h"

namespace Lumix {

static_assert(CLUSTER_GPU_SIZE == sizeof(MeshClusterGPU));
static_assert(CLUSTER_LOD_GPU_SIZE == sizeof(MeshLodGPU));
static_assert(CLUSTER_HEADER_GPU_SIZE == sizeof(MeshClusterVertexGPU));

GPUClusterModels::GPUClusterModels(IAllocator& allocator)
	: entries(allocator)
	, free_entries(allocator)
	, map(allocator)
	, model_table(allocator, "gpu scene cluster models")
{}

bool hasClusterModels(const GPUClusterModels& models) {
	return models.built_count > 0;
}

bool isClusterMeshDrawn(const Model& model, u32 mesh_index) {
	return (i32)mesh_index <= model.getClusterMeshesEnd();
}

u32 findClusterModel(const GPUClusterModels& models, const Model& model) {
	const auto iter = models.map.find(&model);
	return iter.isValid() ? iter.value() : GPUSceneConst::INVALID_MODEL;
}

// Writes the entry of the model in the table. A model that can not be drawn (not complete) is all zeros.
static void buildClusterModel(GPUSceneRegistry& res, u32 id) {
	GPUClusterModels& models = res.clusters;
	GPUClusterModelEntry& entry = models.entries[id];
	const Model& model = *entry.model;
	GPUClusterModel& m = *(GPUClusterModel*)mirrorWrite(models.model_table, id * sizeof(GPUClusterModel), sizeof(GPUClusterModel));
	memset(&m, 0, sizeof(m));

	if (model.getMeshCount() == 0 || !model.isReady()) return;
	// a model that is not complete is not in the table rather than partially
	const i32 end = model.getClusterMeshesEnd();
	if (end < 0) return;
	const Mesh::MeshClusterData& mc = model.getMesh(0).clusters;
	if (mc.table_size == 0 || mc.cluster_count == 0 || mc.group_size == 0) return;

	entry.default_set = acquireDefaultSet(res, id, model);
	m.clusters = mc.table_offset;
	m.group_table = mc.group_offset;
	m.cluster_count = mc.cluster_count;
	m.lod_count = mc.lod_count;
	m.material_entry = res.sets[entry.default_set].first;
	// the shaders derive these
	ASSERT(clusterLodsOffset(m) == mc.lod_table_offset);
	ASSERT(clusterHeadersOffset(m) == mc.header_offset);
	++models.built_count;
}

u32 addClusterModel(GPUSceneRegistry& res, const Model& model) {
	GPUClusterModels& models = res.clusters;
	u32 id;
	if (!models.free_entries.empty()) {
		id = models.free_entries.back();
		models.free_entries.pop();
	}
	else {
		id = models.entries.size();
		models.entries.emplace();
		mirrorResize(models.model_table, models.entries.size() * sizeof(GPUClusterModel));
	}
	GPUClusterModelEntry& entry = models.entries[id];
	memset(&entry, 0, sizeof(entry));
	entry.model = &model;
	entry.refs = 1;
	entry.default_set = GPUSceneConst::INVALID_SET;
	models.map.insert(&model, id);
	buildClusterModel(res, id);
	return id;
}

void releaseClusterModel(GPUSceneRegistry& res, u32 id) {
	GPUClusterModels& models = res.clusters;
	GPUClusterModelEntry& entry = models.entries[id];
	ASSERT(entry.refs > 0);
	if (--entry.refs > 0) return;

	if (entry.default_set != GPUSceneConst::INVALID_SET) {	// the model was built
		ASSERT(models.built_count > 0);
		--models.built_count;
		releaseGPUMaterialSet(res, entry.default_set);
	}
	memset(mirrorWrite(models.model_table, id * sizeof(GPUClusterModel), sizeof(GPUClusterModel)), 0, sizeof(GPUClusterModel));
	models.map.erase(entry.model);
	memset(&entry, 0, sizeof(entry));
	entry.default_set = GPUSceneConst::INVALID_SET;
	models.free_entries.push(id);
}

void flushClusterModels(GPUSceneRegistry& res) {
	mirrorUpload(res.clusters.model_table, res.renderer, res.queue);
}

void destroyClusterModels(GPUSceneRegistry& res) {
	mirrorDestroy(res.clusters.model_table, res.renderer);
}

} // namespace Lumix
