#pragma once

#include "engine/lumix.h"

#include "core/array.h"
#include "core/math.h"
#include "core/span.h"
#include "renderer/gpu/gpu.h"

namespace Lumix {

struct Material;
struct Model;
struct Renderer;
struct Shader;
struct Transform;
struct GPUSceneRegistry;
struct GPUScene;

namespace GPUSceneConst {
	constexpr u32 INVALID_SLOT = 0xffFFffFF;
	constexpr u32 MAX_VARIANTS = 8192;
	constexpr u32 CHUNK_INSTANCES = 256;
}

bool hasClusterModels(const GPUSceneRegistry& res);	// some model with clusters is complete
gpu::BufferHandle getClusterModelTable(const GPUSceneRegistry& res);	// GPUClusterModel[] by id
gpu::BufferHandle getLodModelTable(const GPUSceneRegistry& res);	// GPULodModel[] by index

struct GPUMaterialOverride {
	u32 mesh;
	u32 material_index;
	const Material* material;
};

// What one indirect call draws: variants of the same program, layer and mesh kind. A free group has variant_count 0.
struct GPUDrawGroup {
	Shader* shader;
	u64 define_mask;				// of the material, plus SKINNED
	gpu::StateFlags state;			// of the material
	gpu::PrimitiveType primitive_type;
	const char* semantics_defines;
	u8 layer;
	bool lod;						// meshes without clusters, otherwise with
	gpu::DataType index_type;		// of the commands
	u32 variant_count;				// its commands are consecutive, an unused variant's command draws nothing
	u32 live_variants;				// variants that are used
	u32 free_variants;				// first unused variant (reused first, keeps its command)
};

GPUSceneRegistry* createGPUSceneRegistry(Renderer& renderer, IAllocator& allocator);
void destroyGPUSceneRegistry(GPUSceneRegistry* res);

Span<const GPUDrawGroup> getDrawGroups(const GPUSceneRegistry& res);
u32 getVariantCount(const GPUSceneRegistry& res);
gpu::BufferHandle getSetTable(const GPUSceneRegistry& res);		// 8 bytes for each entry of the sets
gpu::BufferHandle getVariantTable(const GPUSceneRegistry& res);	// 16 bytes for each variant

// The counted id of a model, valid while acquired. The model must be ready (users release it before a reload, see RenderModule::modelUnloaded).
// The kind is chosen on first acquire: LOD_MODEL_BIT is set for models without clusters.
u32 acquireGPUModel(GPUSceneRegistry& res, const Model& model);
void releaseGPUModel(GPUSceneRegistry& res, u32 model_id);

// Updates the override set of an instance: `set` is its current set (INVALID_SET: none), returns the new one (INVALID_SET: no overrides).
// A set belongs to one instance and is changed in place, so its id is stable while overrides exist.
u32 updateGPUMaterialSet(GPUSceneRegistry& res, u32 set, u32 model_id, Span<const GPUMaterialOverride> overrides);
void releaseGPUMaterialSet(GPUSceneRegistry& res, u32 set);
// The set with the model's own materials. Release with releaseGPUMaterialSet.
u32 acquireDefaultSet(GPUSceneRegistry& res, u32 model_id, const Model& model);

// Writes changes to the GPU during frame setup (every GPU scene calls it), no-op if nothing changed.
void flushGPUSceneRegistry(GPUSceneRegistry& res);

struct GPUSceneView {
	i32 cam_p[3];
	float unit;
	float cam_frac[3];
	float padding;
};

GPUSceneView makeGPUSceneView(const DVec3& camera);

struct GPUSceneFrameBones {
	u32 frame = 0xffFFffFF;
	gpu::BufferHandle bones = gpu::INVALID_BUFFER;
	u32 bones_offset = 0;
	gpu::BufferHandle table = gpu::INVALID_BUFFER;
	u32 table_offset = 0;
};

GPUScene* createGPUScene(Renderer& renderer, IAllocator& allocator);
void destroyGPUScene(GPUScene* scene);

u32 getSceneCapacity(const GPUScene& scene);				// slots the buffers hold
gpu::BufferHandle getSceneBounds(const GPUScene& scene);	// GPUSceneBounds[capacity]
gpu::BufferHandle getSceneInstances(const GPUScene& scene);	// GPUSceneInstance[capacity]
GPUSceneFrameBones& getSceneFrameBones(GPUScene& scene);
const GPUSceneFrameBones& getSceneFrameBones(const GPUScene& scene);
const GPUSceneRegistry& getSceneRegistry(const GPUScene& scene);

// A slot is valid until freed and disabled until its first transform. It holds the model until freed.
u32 allocSceneSlot(GPUScene& scene, const Model& model);
void freeSceneSlot(GPUScene& scene, u32 slot);
// `radius`: of the sphere around the instance position that contains it, world units
// `forced_lod`: LOD override (-1: by distance), only for models without clusters
void setSceneTransform(GPUScene& scene, u32 slot, const Transform& transform, float radius, i32 forced_lod);
// replaces the material overrides (sorted by mesh), none: the model's materials
void setSceneOverrides(GPUScene& scene, u32 slot, Span<const GPUMaterialOverride> overrides);

// Writes changes to the GPU buffers (also of the registry). Call during frame setup, safe to repeat in a frame.
void uploadGPUScene(GPUScene& scene);
// buffers (also of the chunks) exist and contain all changes
bool isGPUSceneUploaded(const GPUScene& scene);

// an instance buffer used by chunks, draws need a barrier for it
struct GPUSceneInstanceBuffer {
	gpu::BufferHandle buffer;
	u32 refs;
};

// A chunk of `count` instances from `first` in `buffer`, which must outlive the chunk. Not drawn until moved.
u32 allocSceneChunk(GPUScene& scene, const Model& model, gpu::BufferHandle buffer, u32 first, u32 count);
void freeSceneChunk(GPUScene& scene, u32 slot);
// sets the chunk position (no rotation or scale) and the sphere around its instances
void moveSceneChunk(GPUScene& scene, u32 slot, const DVec3& origin, const DVec3& bounds_center, float bounds_radius);

gpu::BufferHandle getSceneChunkBounds(const GPUScene& scene);	// GPUSceneBounds[] by slot
gpu::BufferHandle getSceneChunkTable(const GPUScene& scene);	// GPUSceneChunk[] by slot
u32 getSceneChunkSlotCount(const GPUScene& scene);			// slots used so far, the tables have this many
Span<const GPUSceneInstanceBuffer> getSceneChunkInstanceBuffers(const GPUScene& scene);

} // namespace Lumix
