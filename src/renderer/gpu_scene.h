#pragma once

#include "engine/lumix.h"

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

enum class GPUSceneSlot : u32 {};
enum class GPUSceneChunkSlot : u32 {};

namespace GPUSceneConst {
	constexpr GPUSceneSlot INVALID_SLOT = GPUSceneSlot(0xffFFffFF);
	constexpr GPUSceneChunkSlot INVALID_CHUNK_SLOT = GPUSceneChunkSlot(0xffFFffFF);
	constexpr u32 MAX_DRAW_GROUPS = 2048;
	constexpr u32 CHUNK_INSTANCES = 256;
	constexpr double POS_UNIT = 1.0 / 1024.0;
	constexpr double POS_LIMIT = 2147483647.0 * POS_UNIT;
}

inline i32 toGPUSceneFixedPos(double v) {
	ASSERT(v > -GPUSceneConst::POS_LIMIT && v < GPUSceneConst::POS_LIMIT);
	v = clamp(v, -GPUSceneConst::POS_LIMIT, GPUSceneConst::POS_LIMIT);
	const double x = v / GPUSceneConst::POS_UNIT;
	return (i32)(x < 0 ? x - 0.5 : x + 0.5);
}

inline void toGPUSceneFixedPos(const DVec3& v, i32 (&out)[3]) {
	out[0] = toGPUSceneFixedPos(v.x);
	out[1] = toGPUSceneFixedPos(v.y);
	out[2] = toGPUSceneFixedPos(v.z);
}

bool hasClusterModels(const GPUSceneRegistry& res);	// some model with clusters is complete
gpu::BufferHandle getClusterModelTable(const GPUSceneRegistry& res);	// GPUClusterModel[] by id
gpu::BufferHandle getLodModelTable(const GPUSceneRegistry& res);	// GPULodModel[] by index
gpu::BufferHandle getLodMeshTable(const GPUSceneRegistry& res);		// GPULodMesh[] (first_index, base_vertex, index_count)

struct GPUMaterialOverride {
	u32 mesh;
	u32 material_index;
	const Material* material;
};

// What one indirect call draws: meshes of the same program, layer and mesh kind. A free group has refs 0.
struct GPUDrawGroup {
	Shader* shader;
	u64 define_mask;				// of the material, plus SKINNED
	gpu::StateFlags state;			// of the material
	gpu::PrimitiveType primitive_type;
	const char* semantics_defines;
	u8 layer;
	bool lod;						// meshes without clusters, otherwise with
	gpu::DataType index_type;		// of the commands
	u32 refs;						// set entries referencing this group (0: free)
	u32 next_free;					// next free group when refs == 0
};

GPUSceneRegistry* createGPUSceneRegistry(Renderer& renderer, IAllocator& allocator);
void destroyGPUSceneRegistry(GPUSceneRegistry* res);

Span<const GPUDrawGroup> getDrawGroups(const GPUSceneRegistry& res);
gpu::BufferHandle getSetTable(const GPUSceneRegistry& res);		// 8 bytes for each entry of the sets (group, material index)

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
GPUSceneSlot allocSceneSlot(GPUScene& scene, const Model& model);
void freeSceneSlot(GPUScene& scene, GPUSceneSlot slot);
// `radius`: of the sphere around the instance position that contains it, world units
// `forced_lod`: LOD override (-1: by distance), only for models without clusters
void setSceneTransform(GPUScene& scene, GPUSceneSlot slot, const Transform& transform, float radius, i32 forced_lod);
// replaces the material overrides (sorted by mesh), none: the model's materials
void setSceneOverrides(GPUScene& scene, GPUSceneSlot slot, Span<const GPUMaterialOverride> overrides);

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
GPUSceneChunkSlot allocSceneChunk(GPUScene& scene, const Model& model, gpu::BufferHandle buffer, u32 first, u32 count);
void freeSceneChunk(GPUScene& scene, GPUSceneChunkSlot slot);
// sets the chunk position (no rotation or scale) and the sphere around its instances
void moveSceneChunk(GPUScene& scene, GPUSceneChunkSlot slot, const DVec3& origin, const DVec3& bounds_center, float bounds_radius);

gpu::BufferHandle getSceneChunkBounds(const GPUScene& scene);	// GPUSceneBounds[] by slot
gpu::BufferHandle getSceneChunkTable(const GPUScene& scene);	// GPUSceneChunk[] by slot
u32 getSceneChunkSlotCount(const GPUScene& scene);			// slots used so far, the tables have this many
Span<const GPUSceneInstanceBuffer> getSceneChunkInstanceBuffers(const GPUScene& scene);

} // namespace Lumix
