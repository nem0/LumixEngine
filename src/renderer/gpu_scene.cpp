#include "gpu_scene.h"

#include "core/arena_allocator.h"
#include "core/hash_map.h"
#include "core/log.h"
#include "core/path.h"
#include "core/profiler.h"
#include "core/span.h"
#include "core/string.h"
#include "engine/engine.h"
#include "engine/resource_manager.h"
#include "renderer/cluster_streaming.h"
#include "renderer/draw_stream.h"
#include "renderer/material.h"
#include "renderer/mesh_clusters.h"
#include "renderer/model.h"
#include "renderer/pipeline.h"
#include "renderer/range_allocator.h"
#include "renderer/renderer.h"
#include "renderer/shader.h"

namespace Lumix {

namespace GPUSceneConst {
	constexpr u32 INITIAL_CAPACITY = 1024;
	constexpr u32 MAX_DRAW_GROUPS = 2048;
	constexpr u32 INVALID_GROUP = 0xffFFffFF;
	constexpr u32 INVALID_MODEL = 0xffFFffFF;
	constexpr u32 INVALID_SET = 0xffFFffFF;
	constexpr u32 INVALID_VARIANT = 0xffFFffFF;
	// model id: index in the table of its kind, set for models without clusters
	constexpr u32 LOD_MODEL_BIT = 0x80000000;
	constexpr double POS_UNIT = 1.0 / 1024.0;
	constexpr double POS_LIMIT = 2147483647.0 * POS_UNIT;
}

// Buffer to buffer copies, recorded by one renderer job.
struct GPUUploadQueue {
	struct Copy {
		gpu::BufferHandle dst;
		u32 dst_offset;
		gpu::BufferHandle src;
		u32 src_offset;
		u32 size;
		bool src_transient;		// slice of the transient pool, barrier before the copy
	};

	explicit GPUUploadQueue(IAllocator& allocator);
	~GPUUploadQueue();

	Array<Copy> copies;
};


GPUUploadQueue::GPUUploadQueue(IAllocator& allocator) : copies(allocator) {}
GPUUploadQueue::~GPUUploadQueue() = default;

static void queueCopy(GPUUploadQueue& queue, gpu::BufferHandle dst, u32 dst_offset, gpu::BufferHandle src, u32 src_offset, u32 size, bool src_transient) {
	if (size == 0) return;
	GPUUploadQueue::Copy& copy = queue.copies.emplace();
	copy.dst = dst;
	copy.dst_offset = dst_offset;
	copy.src = src;
	copy.src_offset = src_offset;
	copy.size = size;
	copy.src_transient = src_transient;
}

static void submitCopies(GPUUploadQueue& queue, Renderer& renderer, const char* name) {
	const u32 count = queue.copies.size();
	if (count == 0) return;
	// the job runs later, it gets its own copy of the list
	GPUUploadQueue::Copy* copies = (GPUUploadQueue::Copy*)renderer.getCurrentFrameAllocator().allocate(sizeof(GPUUploadQueue::Copy) * count, alignof(GPUUploadQueue::Copy));
	memcpy(copies, queue.copies.begin(), sizeof(GPUUploadQueue::Copy) * count);
	queue.copies.clear();
	renderer.pushJob(name, [copies, count](DrawStream& stream) {
		for (u32 i = 0; i < count; ++i) {
			const GPUUploadQueue::Copy& copy = copies[i];
			if (copy.src_transient) stream.barrier(copy.src, gpu::BarrierType::READ);
			stream.copy(copy.dst, copy.src, copy.dst_offset, copy.src_offset, copy.size);
		}
	});
}

// A GPU buffer mirrored in CPU memory. Writes mark dirty pages, mirrorUpload() sends only those.
// The buffer is recreated when too small, so its handle can change on any upload.
struct GPUMirror {
	enum : u32 {
		PAGE_SIZE = 4096,
		MIN_GPU_SIZE = 256
	};

	GPUMirror(IAllocator& allocator, const char* name) : data(allocator), dirty(allocator), name(name) {}

	Array<u8> data;
	Array<u32> dirty;		// a bit for each page
	bool any_dirty = false;
	gpu::BufferHandle buffer = gpu::INVALID_BUFFER;
	u32 gpu_size = 0;
	const char* name;
};

static void markDirty(GPUMirror& mirror, u32 offset, u32 size) {
	if (size == 0) return;
	const u32 first = offset / GPUMirror::PAGE_SIZE;
	const u32 last = (offset + size - 1) / GPUMirror::PAGE_SIZE;
	for (u32 page = first; page <= last; ++page) mirror.dirty[page >> 5] |= 1u << (page & 31);
	mirror.any_dirty = true;
}

static bool isDirty(const GPUMirror& mirror, u32 page) {
	return (mirror.dirty[page >> 5] & (1u << (page & 31))) != 0;
}

static void mirrorResize(GPUMirror& mirror, u32 bytes) {
	const u32 old_size = mirror.data.size();
	if (bytes == old_size) return;
	mirror.data.resize(bytes);
	const u32 pages = (bytes + GPUMirror::PAGE_SIZE - 1) / GPUMirror::PAGE_SIZE;
	const u32 old_words = mirror.dirty.size();
	const u32 words = (pages + 31) / 32;
	mirror.dirty.resize(words);
	for (u32 i = old_words; i < words; ++i) mirror.dirty[i] = 0;
	if (bytes > old_size) {
		// the buffer can have old data there
		memset(mirror.data.begin() + old_size, 0, bytes - old_size);
		markDirty(mirror, old_size, bytes - old_size);
	}
}

static u8* mirrorWrite(GPUMirror& mirror, u32 offset, u32 size) {
	ASSERT(offset + size <= (u32)mirror.data.size());
	markDirty(mirror, offset, size);
	return mirror.data.begin() + offset;
}

static void mirrorUpload(GPUMirror& mirror, Renderer& renderer, GPUUploadQueue& queue) {
	const u32 size = mirror.data.size();
	const u32 needed = maximum(size, (u32)GPUMirror::MIN_GPU_SIZE);
	if (!mirror.buffer || mirror.gpu_size < needed) {
		// a new buffer with the whole content
		if (mirror.buffer) renderer.getEndFrameDrawStream().destroy(mirror.buffer);
		u32 gpu_size = maximum(mirror.gpu_size, (u32)GPUMirror::MIN_GPU_SIZE);
		while (gpu_size < needed) gpu_size *= 2;
		Renderer::MemRef mem = renderer.allocate(gpu_size);
		memset(mem.data, 0, gpu_size);
		if (size) memcpy(mem.data, mirror.data.begin(), size);
		mirror.buffer = renderer.createBuffer(mem, gpu::BufferFlags::SHADER_BUFFER, mirror.name);
		mirror.gpu_size = gpu_size;
		for (u32& word : mirror.dirty) word = 0;
		mirror.any_dirty = false;
		return;
	}
	if (!mirror.any_dirty) return;

	// the runs of dirty pages
	TransientPool& pool = renderer.getTransientPool();
	const u32 pages = (size + GPUMirror::PAGE_SIZE - 1) / GPUMirror::PAGE_SIZE;
	u32 page = 0;
	while (page < pages) {
		if (!isDirty(mirror, page)) {
			++page;
			continue;
		}
		u32 end = page;
		while (end < pages && isDirty(mirror, end)) ++end;
		const u32 from = page * GPUMirror::PAGE_SIZE;
		const u32 to = minimum(end * GPUMirror::PAGE_SIZE, size);
		const TransientSlice slice = alloc(pool, to - from);
		memcpy(slice.ptr, mirror.data.begin() + from, to - from);
		queueCopy(queue, mirror.buffer, from, slice.buffer, slice.offset, to - from, true);
		page = end;
	}
	for (u32& word : mirror.dirty) word = 0;
	mirror.any_dirty = false;
}

static void mirrorDestroy(GPUMirror& mirror, Renderer& renderer) {
	if (mirror.buffer) renderer.getEndFrameDrawStream().destroy(mirror.buffer);
	mirror.buffer = gpu::INVALID_BUFFER;
	mirror.gpu_size = 0;
}

struct GPUSetEntry {
	const Material* material;	// of an own entry, the set holds no reference to it
	u32 material_index;
	u32 variant;
	bool own;
};

struct GPUMaterialSet {
	u32 model_id;	// INVALID_MODEL: the id is free
	const Model* model;
	u32 first;		// in set_entries
	u32 count;		// the meshes of the model
};

struct GPUVariant {
	u32 group;				// INVALID_GROUP: the id is free
	u32 index_in_group;
	const Mesh* mesh;		// for meshes without clusters
	u32 first_index;
	u32 base_vertex;
	u32 index_count;
	u32 refs;				// entries of sets
	u32 next_free;			// in the free list of its group or of free ids
};

static u64 hashBegin() { return 1469598103934665603ull; }
static u64 hashMix(u64 hash, u64 value) { return (hash ^ value) * 1099511628211ull; }

// What identifies a used variant: its group and mesh (nullptr for meshes with clusters).
struct VariantKey {
	u32 group;
	const Mesh* mesh;

	bool operator==(const VariantKey& o) const { return group == o.group && mesh == o.mesh; }
};

template <> struct HashFunc<VariantKey> {
	static u32 get(const VariantKey& key) {
		const u64 hash = hashMix(hashMix(hashBegin(), key.group), (u64)(uintptr)key.mesh);
		return (u32)(hash ^ (hash >> 32));
	}
};

struct GPUClusterModels;
struct GPULodModels;

// What identifies a draw group, see GPUDrawGroup.
struct DrawGroupKey {
	Shader* shader;
	u64 define_mask;
	gpu::StateFlags state;
	gpu::PrimitiveType primitive_type;
	const char* semantics_defines;
	u8 layer;
	bool lod;
	gpu::DataType index_type;

	explicit DrawGroupKey(const GPUDrawGroup& g)
		: shader(g.shader), define_mask(g.define_mask), state(g.state), primitive_type(g.primitive_type)
		, semantics_defines(g.semantics_defines ? g.semantics_defines : ""), layer(g.layer), lod(g.lod), index_type(g.index_type) {}

	bool operator==(const DrawGroupKey& o) const {
		return shader == o.shader && define_mask == o.define_mask && state == o.state && primitive_type == o.primitive_type && layer == o.layer
			&& lod == o.lod && index_type == o.index_type && equalStrings(semantics_defines, o.semantics_defines);
	}
};

template <> struct HashFunc<DrawGroupKey> {
	static u32 get(const DrawGroupKey& key) {
		u64 hash = hashBegin();
		hash = hashMix(hash, (u64)(uintptr)key.shader);
		hash = hashMix(hash, key.define_mask);
		hash = hashMix(hash, (u64)key.state);
		hash = hashMix(hash, (u64)key.primitive_type);
		hash = hashMix(hash, key.layer);
		hash = hashMix(hash, key.lod);
		hash = hashMix(hash, (u64)key.index_type);
		for (const char* c = key.semantics_defines; *c; ++c) hash = hashMix(hash, (u8)*c);
		return (u32)(hash ^ (hash >> 32));
	}
};

// Shared by the GPU scenes of all worlds, owned by the renderer: models with instances, material sets, draw groups and variants.
// Entries have stable ids while used and are written in place, flush uploads only changed pages. Main thread only.
struct GPUSceneRegistry {
	GPUSceneRegistry(Renderer& renderer, IAllocator& allocator);

	Renderer& renderer;
	IAllocator& allocator;
	u32 skinned_define_idx = 0;
	u32 reload_counter = 0;
	GPUUploadQueue queue;

	GPUClusterModels* clusters;
	GPULodModels* lod;

	Array<GPUMaterialSet> sets;
	Array<u32> free_sets;
	RangeAllocator set_ranges;
	Array<GPUSetEntry> set_entries;
	// 8 bytes per set entry: variant (INVALID_VARIANT: not drawn), material index. Holds the default set of each model
	// (GPUClusterModel::material_entry, GPULodModel::default_first) and the override sets.
	GPUMirror set_table;

	Array<GPUDrawGroup> draw_groups;
	Array<u32> free_groups;
	HashMap<DrawGroupKey, u32> draw_group_map;
	Array<GPUVariant> variants;
	u32 free_variants = GPUSceneConst::INVALID_VARIANT;	// ids without a group
	HashMap<VariantKey, u32> variant_map;
	// 16 bytes per variant: x = group | index in group << 16 (0xffffffff: free), first index, base vertex, index count
	GPUMirror variant_table;
};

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
	static constexpr u32 NO_STATE = 0xffFFffFF;	// moved_frame of a slot without a transform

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

static i32 toFixedPosition(double v) {
	ASSERT(v > -GPUSceneConst::POS_LIMIT && v < GPUSceneConst::POS_LIMIT);
	const double limit = GPUSceneConst::POS_LIMIT;
	v = v < -limit ? -limit : (v > limit ? limit : v);
	const double x = v / GPUSceneConst::POS_UNIT;
	return (i32)(x < 0 ? x - 0.5 : x + 0.5);	// round half away from zero
}

// One change of a slot, 128 bytes, layout of gpu_scene.hlsl. Only the parts in `mask` are written.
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
	u32 padding[2];
	GPUSceneBounds bounds;
	GPUSceneInstance instance;
};
static_assert(sizeof(GPUSceneEntry) == 128);

struct GPUScene {
	GPUScene(Renderer& renderer, IAllocator& allocator);

	Renderer& renderer;
	IAllocator& allocator;
	GPUSceneRegistry& registry;
	Shader* shader = nullptr;
	gpu::BufferHandle bounds = gpu::INVALID_BUFFER;		// GPUSceneBounds[capacity]
	gpu::BufferHandle instances = gpu::INVALID_BUFFER;	// GPUSceneInstance[capacity]
	u32 capacity = 0;			// slots the buffers need
	u32 gpu_capacity = 0;		// slots they have
	u32 next_slot = 0;
	Array<u32> free_slots;
	Array<GPUSceneEntry> entries;	// pending, at most one for a slot
	Array<u32> pending;				// for each slot: its index in entries or INVALID_SLOT
	Array<u32> slot_model;			// for each slot: its id in the table of models, INVALID_MODEL if the slot is free
	Array<u32> slot_set;			// for each slot: its material set or INVALID_SET
	GPUSceneFrameBones frame_bones;

	GPUUploadQueue chunk_queue;
	u32 chunk_next_slot = 0;				// chunk slots that were used, the tables have this many
	Array<u32> chunk_free_slots;
	Array<u32> chunk_slot_model;			// for each chunk slot: its id in the table of models, INVALID_MODEL if the slot is free
	Array<gpu::BufferHandle> chunk_slot_buffers;	// for each chunk slot: its buffer of instances
	Array<GPUSceneInstanceBuffer> instance_buffers;
	GPUMirror chunk_bounds;					// GPUSceneBounds[] by chunk slot
	GPUMirror chunk_table;					// GPUSceneChunk[] by chunk slot
};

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

GPUSceneView makeGPUSceneView(const DVec3& camera) {
	GPUSceneView r;
	r.cam_p[0] = toFixedPosition(camera.x);
	r.cam_p[1] = toFixedPosition(camera.y);
	r.cam_p[2] = toFixedPosition(camera.z);
	r.unit = (float)GPUSceneConst::POS_UNIT;
	// the remainder is in [-unit / 2, unit / 2], a double has the precision for it
	r.cam_frac[0] = (float)(camera.x - (double)r.cam_p[0] * GPUSceneConst::POS_UNIT);
	r.cam_frac[1] = (float)(camera.y - (double)r.cam_p[1] * GPUSceneConst::POS_UNIT);
	r.cam_frac[2] = (float)(camera.z - (double)r.cam_p[2] * GPUSceneConst::POS_UNIT);
	r.padding = 0;
	return r;
}

GPUScene::GPUScene(Renderer& renderer, IAllocator& allocator)
	: renderer(renderer)
	, allocator(allocator)
	, registry(renderer.getGPUSceneRegistry())
	, free_slots(allocator)
	, entries(allocator)
	, pending(allocator)
	, slot_model(allocator)
	, slot_set(allocator)
	, chunk_queue(allocator)
	, chunk_free_slots(allocator)
	, chunk_slot_model(allocator)
	, chunk_slot_buffers(allocator)
	, instance_buffers(allocator)
	, chunk_bounds(allocator, "gpu scene chunk bounds")
	, chunk_table(allocator, "gpu scene chunks")
{
	capacity = GPUSceneConst::INITIAL_CAPACITY;
	shader = renderer.getEngine().getResourceManager().load<Shader>(Path("engine/shaders/gpu_scene/gpu_scene.hlsl"));
}

void destroyGPUScene(GPUScene* ptr) {
	GPUScene& scene = *ptr;
	for (u32 slot = 0; slot < scene.next_slot; ++slot) {
		if (scene.slot_model[slot] == GPUSceneConst::INVALID_MODEL) continue;
		releaseGPUMaterialSet(scene.registry, scene.slot_set[slot]);
		releaseGPUModel(scene.registry, scene.slot_model[slot]);
		scene.slot_model[slot] = GPUSceneConst::INVALID_MODEL;
		scene.slot_set[slot] = GPUSceneConst::INVALID_SET;
	}
	for (u32 slot = 0; slot < scene.chunk_next_slot; ++slot) {
		if (scene.chunk_slot_model[slot] == GPUSceneConst::INVALID_MODEL) continue;
		releaseGPUModel(scene.registry, scene.chunk_slot_model[slot]);
	}
	mirrorDestroy(scene.chunk_bounds, scene.renderer);
	mirrorDestroy(scene.chunk_table, scene.renderer);
	DrawStream& stream = scene.renderer.getEndFrameDrawStream();
	if (scene.bounds) stream.destroy(scene.bounds);
	if (scene.instances) stream.destroy(scene.instances);
	scene.shader->decRefCount();
	LUMIX_DELETE(scene.allocator, ptr);
}

GPUScene* createGPUScene(Renderer& renderer, IAllocator& allocator) {
	return LUMIX_NEW(allocator, GPUScene)(renderer, allocator);
}

u32 getSceneCapacity(const GPUScene& scene) { return scene.capacity; }
gpu::BufferHandle getSceneBounds(const GPUScene& scene) { return scene.bounds; }
gpu::BufferHandle getSceneInstances(const GPUScene& scene) { return scene.instances; }
GPUSceneFrameBones& getSceneFrameBones(GPUScene& scene) { return scene.frame_bones; }
const GPUSceneFrameBones& getSceneFrameBones(const GPUScene& scene) { return scene.frame_bones; }
const GPUSceneRegistry& getSceneRegistry(const GPUScene& scene) { return scene.registry; }

static GPUSceneEntry& entryFor(GPUScene& scene, u32 slot) {
	ASSERT(slot < scene.next_slot);
	if (scene.pending[slot] != GPUSceneConst::INVALID_SLOT) return scene.entries[scene.pending[slot]];
	scene.pending[slot] = scene.entries.size();
	GPUSceneEntry& e = scene.entries.emplace();
	memset(&e, 0, sizeof(e));
	e.slot = slot;
	return e;
}

u32 allocSceneSlot(GPUScene& scene, const Model& model) {
	const u32 model_id = acquireGPUModel(scene.registry, model);

	u32 slot;
	if (!scene.free_slots.empty()) {
		slot = scene.free_slots.back();
		scene.free_slots.pop();
	}
	else {
		slot = scene.next_slot++;
		while (scene.next_slot > scene.capacity) scene.capacity *= 2;
		scene.pending.push(GPUSceneConst::INVALID_SLOT);
		scene.slot_model.push(GPUSceneConst::INVALID_MODEL);
		scene.slot_set.push(GPUSceneConst::INVALID_SET);
	}
	scene.slot_model[slot] = model_id;
	scene.slot_set[slot] = GPUSceneConst::INVALID_SET;

	// a slot that was freed and allocated again in the same frame gets a new entry, the old one is for its previous user
	GPUSceneEntry& e = entryFor(scene, slot);
	memset(&e, 0, sizeof(e));
	e.slot = slot;
	e.mask = GPUSceneEntry::DISABLE | GPUSceneEntry::FRESH | GPUSceneEntry::STATIC | GPUSceneEntry::MATERIAL_SET;
	e.bounds.radius = -1.f;
	e.instance.model = model_id;
	e.instance.material_set = GPUSceneInstance::NO_MATERIAL_SET;
	return slot;
}

void freeSceneSlot(GPUScene& scene, u32 slot) {
	ASSERT(slot < scene.next_slot && scene.slot_model[slot] != GPUSceneConst::INVALID_MODEL);
	releaseGPUMaterialSet(scene.registry, scene.slot_set[slot]);
	releaseGPUModel(scene.registry, scene.slot_model[slot]);
	scene.slot_model[slot] = GPUSceneConst::INVALID_MODEL;
	scene.slot_set[slot] = GPUSceneConst::INVALID_SET;

	GPUSceneEntry& e = entryFor(scene, slot);
	memset(&e.bounds, 0, sizeof(e.bounds));
	memset(&e.instance, 0, sizeof(e.instance));
	e.mask = GPUSceneEntry::DISABLE | GPUSceneEntry::STATIC | GPUSceneEntry::MATERIAL_SET;
	e.bounds.radius = -1.f;
	e.instance.model = GPUSceneConst::INVALID_MODEL;
	e.instance.material_set = GPUSceneInstance::NO_MATERIAL_SET;
	scene.free_slots.push(slot);
}

void setSceneTransform(GPUScene& scene, u32 slot, const Transform& tr, float radius, i32 forced_lod) {
	GPUSceneEntry& e = entryFor(scene, slot);
	e.mask = (e.mask & ~GPUSceneEntry::DISABLE) | GPUSceneEntry::TRANSFORM | GPUSceneEntry::STATIC;

	e.bounds.p[0] = toFixedPosition(tr.pos.x);
	e.bounds.p[1] = toFixedPosition(tr.pos.y);
	e.bounds.p[2] = toFixedPosition(tr.pos.z);
	e.bounds.radius = radius;

	GPUSceneInstance& p = e.instance;
	p.rot = tr.rot;
	memcpy(p.p, e.bounds.p, sizeof(p.p));
	p.scale = tr.scale;
	p.model = scene.slot_model[slot];
	p.flags = forced_lod >= 0 ? GPUSceneInstance::FORCED_LOD | (u32(minimum(forced_lod, 4)) << 1) : 0;
}

void setSceneOverrides(GPUScene& scene, u32 slot, Span<const GPUMaterialOverride> overrides) {
	ASSERT(slot < scene.next_slot);
	const u32 old = scene.slot_set[slot];
	const u32 set = updateGPUMaterialSet(scene.registry, old, scene.slot_model[slot], overrides);
	if (set == old) return;
	scene.slot_set[slot] = set;

	GPUSceneEntry& e = entryFor(scene, slot);
	e.mask |= GPUSceneEntry::MATERIAL_SET;
	e.instance.material_set = set == GPUSceneConst::INVALID_SET ? GPUSceneInstance::NO_MATERIAL_SET : scene.registry.sets[set].first;
}

bool isGPUSceneUploaded(const GPUScene& scene) {
	return scene.bounds && scene.instances && scene.entries.empty()
		&& scene.chunk_bounds.buffer && scene.chunk_table.buffer && !scene.chunk_bounds.any_dirty && !scene.chunk_table.any_dirty;
}

void uploadGPUScene(GPUScene& scene) {
	flushGPUSceneRegistry(scene.registry);
	mirrorUpload(scene.chunk_bounds, scene.renderer, scene.chunk_queue);
	mirrorUpload(scene.chunk_table, scene.renderer, scene.chunk_queue);
	submitCopies(scene.chunk_queue, scene.renderer, "gpu scene chunks");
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
	for (const GPUSceneEntry& e : scene.entries) scene.pending[e.slot] = GPUSceneConst::INVALID_SLOT;
	scene.entries.clear();

	const gpu::BufferHandle bounds = scene.bounds;
	const gpu::BufferHandle instances = scene.instances;
	const gpu::ProgramHandle program = scene.shader->getProgram(0);
	const u32 frame = renderer.frameNumber();
	renderer.pushJob("gpu scene", [=, &renderer](DrawStream& stream) {
		if (old_bounds) {
			stream.copy(bounds, old_bounds, 0, 0, old_capacity * sizeof(GPUSceneBounds));
			stream.copy(instances, old_instances, 0, 0, old_capacity * sizeof(GPUSceneInstance));
			stream.destroy(old_bounds);
			stream.destroy(old_instances);
		}
		if (count == 0) return;

		GPUSceneScatterUniforms ub;
		memset(&ub, 0, sizeof(ub));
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
		stream.memoryBarrier(bounds);
		stream.memoryBarrier(instances);
	});
}

// Static data of a model with clusters, 32 bytes. The DAG is the one of the first LOD (all submeshes baked into one). All zeros if the model can't be drawn.
// The rest is derived with the functions below (same formulas in cluster_cull.hlsl, scene_cull.hlsl, vertex_pulling.hlsli). The table of the model
// (Mesh::cluster_table_offset) is MeshClusterGPU[cluster_count], MeshLodGPU[lod_count], then 16 byte aligned MeshClusterVertexGPU[cluster_count].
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

constexpr u32 CLUSTER_GPU_SIZE = 32;		// sizeof(MeshClusterGPU)
constexpr u32 CLUSTER_LOD_GPU_SIZE = 32;	// sizeof(MeshLodGPU)
constexpr u32 CLUSTER_HEADER_GPU_SIZE = 48;	// sizeof(MeshClusterVertexGPU)

static_assert(CLUSTER_GPU_SIZE == sizeof(MeshClusterGPU));
static_assert(CLUSTER_LOD_GPU_SIZE == sizeof(MeshLodGPU));
static_assert(CLUSTER_HEADER_GPU_SIZE == sizeof(MeshClusterVertexGPU));

struct GPUClusterModelEntry {
	const Model* model;		// null: the id is free
	u32 refs;
	u32 default_set;
};

struct GPUClusterModels {
	GPUClusterModels(IAllocator& allocator);

	Array<GPUClusterModelEntry> entries;	// by id
	Array<u32> free_entries;
	HashMap<const Model*, u32> map;
	GPUMirror model_table;				// GPUClusterModel[] by id
	u32 built_count = 0;				// models of the table that are complete
};

GPUClusterModels::GPUClusterModels(IAllocator& allocator)
	: entries(allocator)
	, free_entries(allocator)
	, map(allocator)
	, model_table(allocator, "gpu scene cluster models")
{}

bool hasClusterModels(const GPUSceneRegistry& res) {
	return res.clusters->built_count > 0;
}

gpu::BufferHandle getClusterModelTable(const GPUSceneRegistry& res) {
	return res.clusters->model_table.buffer;
}

// 40 bytes, layout of scene_cull.hlsl and scene_variants.hlsl. No LODs and no default set if the model can't be drawn.
// lod[l] are the meshes of LOD l: first in the low 16 bits, last + 1 in the high 16 bits (0: none). An instance uses the first LOD with
// squared distance < lod_distance[l], or lod4 if there is none, see emitLod in scene_cull.hlsl.
struct GPULodModel {
	u32 default_first;		// first entry of the default material set (GPUSceneRegistry::set_table)
	u32 lod4;
	u32 lod[4];
	float lod_distance[4];
};
static_assert(sizeof(GPULodModel) == 40);

// the vertices and indices of a mesh, a copy in the buffer of cluster data (the model keeps its own buffers for the other uses of it)
struct GPUMeshPool {
	u32 vertex_offset;
	u32 vertex_size;
	u32 index_offset;
	u32 index_size;
};

struct GPUPoolCopy {
	gpu::BufferHandle src;
	u32 dst_offset;
	u32 size;
};

struct GPULodModelEntry {
	const Model* model;		// null: the id is free
	u32 refs;
	u32 default_set;
	GPUMeshPool* pools;		// for each mesh
	u32 pool_count;
};

struct GPULodModels {
	GPULodModels(IAllocator& allocator);

	Array<GPULodModelEntry> entries;	// by index
	Array<u32> free_entries;
	HashMap<const Model*, u32> map;
	GPUMirror model_table;				// GPULodModel[] by index
	Array<GPUPoolCopy> pool_copies;		// pending copies from the buffers of the meshes to the ranges of the pool
};

GPULodModels::GPULodModels(IAllocator& allocator)
	: entries(allocator)
	, free_entries(allocator)
	, map(allocator)
	, model_table(allocator, "gpu scene lod models")
	, pool_copies(allocator)
{}

gpu::BufferHandle getLodModelTable(const GPUSceneRegistry& res) {
	return res.lod->model_table.buffer;
}

static void freePools(GPUSceneRegistry& res, u32 index) {
	GPULodModelEntry& entry = res.lod->entries[index];
	if (!entry.pools) return;
	ClusterStreamer& streamer = res.renderer.getClusterStreamer();
	for (u32 i = 0; i < entry.pool_count; ++i) {
		streamer.freeData(entry.pools[i].vertex_offset, entry.pools[i].vertex_size);
		streamer.freeData(entry.pools[i].index_offset, entry.pools[i].index_size);
	}
	res.allocator.deallocate(entry.pools);
	entry.pools = nullptr;
	entry.pool_count = 0;
}

static bool allocPools(GPUSceneRegistry& res, u32 index, const Model& model) {
	GPULodModelEntry& entry = res.lod->entries[index];
	if (entry.pools) return true;
	const u32 count = (u32)model.getMeshCount();
	if (count == 0) return false;
	ClusterStreamer& streamer = res.renderer.getClusterStreamer();
	GPUMeshPool* pools = (GPUMeshPool*)res.allocator.allocate(sizeof(GPUMeshPool) * count, alignof(GPUMeshPool));
	u32 done = 0;
	bool ok = true;
	for (u32 i = 0; i < count && ok; ++i) {
		const Mesh& mesh = model.getMesh(i);
		GPUMeshPool& p = pools[i];
		memset(&p, 0, sizeof(p));
		p.vertex_size = mesh.vertices.size() * mesh.vb_stride;
		p.index_size = (u32)mesh.indices.size();
		// vertices are addressed by the base vertex of a command, so they start at a multiple of their size
		if (!streamer.allocRange(p.vertex_size, mesh.vb_stride, p.vertex_offset)) {
			ok = false;
		}
		else if (!streamer.allocRange(p.index_size, 4, p.index_offset)) {
			streamer.freeData(p.vertex_offset, p.vertex_size);
			ok = false;
		}
		else {
			++done;
		}
	}
	if (!ok) {
		for (u32 i = 0; i < done; ++i) {
			streamer.freeData(pools[i].vertex_offset, pools[i].vertex_size);
			streamer.freeData(pools[i].index_offset, pools[i].index_size);
		}
		res.allocator.deallocate(pools);
		logError("GPU scene: no space for the meshes of ", model.getPath(), ", it is not drawn");
		return false;
	}
	entry.pools = pools;
	entry.pool_count = count;
	for (u32 i = 0; i < count; ++i) {
		const Mesh& mesh = model.getMesh(i);
		res.lod->pool_copies.push({ mesh.vertex_buffer_handle, pools[i].vertex_offset, pools[i].vertex_size });
		res.lod->pool_copies.push({ mesh.index_buffer_handle, pools[i].index_offset, pools[i].index_size });
	}
	return true;
}

static bool isLodModelId(u32 id) { return id != GPUSceneConst::INVALID_MODEL && (id & GPUSceneConst::LOD_MODEL_BIT) != 0; }
static u32 modelIndex(u32 id) { return id & ~GPUSceneConst::LOD_MODEL_BIT; }

GPUSceneRegistry::GPUSceneRegistry(Renderer& renderer, IAllocator& allocator)
	: renderer(renderer)
	, allocator(allocator)
	, queue(allocator)
	, clusters(LUMIX_NEW(allocator, GPUClusterModels)(allocator))
	, lod(LUMIX_NEW(allocator, GPULodModels)(allocator))
	, sets(allocator)
	, free_sets(allocator)
	, set_ranges(allocator)
	, set_entries(allocator)
	, set_table(allocator, "gpu scene material sets")
	, draw_groups(allocator)
	, free_groups(allocator)
	, draw_group_map(allocator)
	, variants(allocator)
	, variant_map(allocator)
	, variant_table(allocator, "gpu scene variants")
{
	skinned_define_idx = renderer.getShaderDefineIdx("SKINNED");
	reload_counter = renderer.getMaterialReloadCounter();
}

void destroyGPUSceneRegistry(GPUSceneRegistry* ptr) {
	GPUSceneRegistry& res = *ptr;
	mirrorDestroy(res.clusters->model_table, res.renderer);
	LUMIX_DELETE(res.allocator, res.clusters);
	res.clusters = nullptr;
	for (u32 i = 0, c = res.lod->entries.size(); i < c; ++i) freePools(res, i);
	mirrorDestroy(res.lod->model_table, res.renderer);
	LUMIX_DELETE(res.allocator, res.lod);
	res.lod = nullptr;
	mirrorDestroy(res.set_table, res.renderer);
	mirrorDestroy(res.variant_table, res.renderer);
	LUMIX_DELETE(res.allocator, ptr);
}

GPUSceneRegistry* createGPUSceneRegistry(Renderer& renderer, IAllocator& allocator) {
	return LUMIX_NEW(allocator, GPUSceneRegistry)(renderer, allocator);
}

Span<const GPUDrawGroup> getDrawGroups(const GPUSceneRegistry& res) { return res.draw_groups; }
u32 getVariantCount(const GPUSceneRegistry& res) { return res.variants.size(); }
gpu::BufferHandle getSetTable(const GPUSceneRegistry& res) { return res.set_table.buffer; }
gpu::BufferHandle getVariantTable(const GPUSceneRegistry& res) { return res.variant_table.buffer; }

static void writeVariant(GPUSceneRegistry& res, u32 id) {
	const GPUVariant& v = res.variants[id];
	u32* out = (u32*)mirrorWrite(res.variant_table, id * 16, 16);
	if (v.group == GPUSceneConst::INVALID_GROUP) {
		out[0] = 0xffFFffFF;
		out[1] = out[2] = out[3] = 0;
		return;
	}
	out[0] = v.group | (v.index_in_group << 16);
	out[1] = v.first_index;
	out[2] = v.base_vertex;
	out[3] = v.index_count;
}

// A group without variants is free: its variants (all of them are in its list of free variants) become free ids, the commands of the group are gone.
static void freeDrawGroup(GPUSceneRegistry& res, u32 group_id) {
	GPUDrawGroup& group = res.draw_groups[group_id];
	ASSERT(group.live_variants == 0);
	u32 v = group.free_variants;
	while (v != GPUSceneConst::INVALID_VARIANT) {
		GPUVariant& variant = res.variants[v];
		const u32 next = variant.next_free;
		variant.group = GPUSceneConst::INVALID_GROUP;
		variant.mesh = nullptr;
		variant.next_free = res.free_variants;
		res.free_variants = v;
		writeVariant(res, v);
		v = next;
	}
	res.draw_group_map.erase(DrawGroupKey(group));
	memset(&group, 0, sizeof(group));
	group.free_variants = GPUSceneConst::INVALID_VARIANT;
	res.free_groups.push(group_id);
}

static u32 findOrAddDrawGroup(GPUSceneRegistry& res, const GPUDrawGroup& key) {
	const DrawGroupKey group_key(key);
	const auto iter = res.draw_group_map.find(group_key);
	if (iter.isValid()) return iter.value();
	u32 id;
	if (!res.free_groups.empty()) {
		id = res.free_groups.back();
		res.free_groups.pop();
	}
	else {
		if (res.draw_groups.size() >= (i32)GPUSceneConst::MAX_DRAW_GROUPS) {
			static bool reported = false;
			if (!reported) logError("GPU scene: more than ", GPUSceneConst::MAX_DRAW_GROUPS, " different programs of meshes, the meshes of the other ones are not drawn");
			reported = true;
			return GPUSceneConst::INVALID_GROUP;
		}
		id = res.draw_groups.size();
		res.draw_groups.emplace();
	}
	GPUDrawGroup& group = res.draw_groups[id];
	group = key;
	group.variant_count = 0;
	group.live_variants = 0;
	group.free_variants = GPUSceneConst::INVALID_VARIANT;
	res.draw_group_map.insert(group_key, id);
	return id;
}

// The variant (what one command of an indirect draw draws) of a mesh of a model with a material, counted.
static u32 acquireVariant(GPUSceneRegistry& res, u32 model_id, const Model& model, u32 mesh_idx, const Material* material) {
	if (!material || !material->isReady() || !material->getShader()) return GPUSceneConst::INVALID_VARIANT;
	if (mesh_idx >= (u32)model.getMeshCount()) return GPUSceneConst::INVALID_VARIANT;
	const Mesh& mesh = model.getMesh(mesh_idx);
	const bool lod = isLodModelId(model_id);
	const GPUMeshPool* pool = nullptr;
	if (lod) {
		const GPULodModelEntry& lod_entry = res.lod->entries[modelIndex(model_id)];
		if (lod_entry.pools && mesh_idx < lod_entry.pool_count) pool = &lod_entry.pools[mesh_idx];
		if (!pool) return GPUSceneConst::INVALID_VARIANT;
	}
	else if ((i32)mesh_idx > model.getClusterMeshesEnd()) {
		return GPUSceneConst::INVALID_VARIANT;
	}

	GPUDrawGroup key;
	memset(&key, 0, sizeof(key));
	key.shader = material->getShader();
	key.define_mask = material->getDefineMask();
	if (lod && mesh.type == Mesh::SKINNED) key.define_mask |= 1ull << res.skinned_define_idx;
	key.state = material->m_render_states;
	key.primitive_type = mesh.primitive_type;
	key.semantics_defines = mesh.semantics_defines;
	key.layer = (u8)material->getLayer();
	key.lod = lod;
	key.index_type = lod ? mesh.index_type : gpu::DataType::U16;
	const u32 group_id = findOrAddDrawGroup(res, key);
	if (group_id == GPUSceneConst::INVALID_GROUP) return GPUSceneConst::INVALID_VARIANT;

	// meshes with clusters share the variant of their group; its index count is not used by the draws (every selected cluster has its own command with its own
	// index count, scene_variants.hlsl)
	const Mesh* mesh_key = lod ? &mesh : nullptr;
	const u32 index_count = lod ? (u32)mesh.indices_count : 0;
	const VariantKey variant_key = { group_id, mesh_key };
	const auto iter = res.variant_map.find(variant_key);
	u32 id = GPUSceneConst::INVALID_VARIANT;
	if (iter.isValid()) {
		id = iter.value();
		GPUVariant& variant = res.variants[id];
		++variant.refs;
		if (index_count > variant.index_count) {
			variant.index_count = index_count;
			writeVariant(res, id);
		}
		return id;
	}

	// a new one: a free variant of the group keeps its command, otherwise the group gets one more command
	GPUDrawGroup& group = res.draw_groups[group_id];
	if (group.free_variants != GPUSceneConst::INVALID_VARIANT) {
		id = group.free_variants;
		group.free_variants = res.variants[id].next_free;
	}
	else {
		if (res.free_variants != GPUSceneConst::INVALID_VARIANT) {
			id = res.free_variants;
			res.free_variants = res.variants[id].next_free;
		}
		else {
			if (res.variants.size() >= (i32)GPUSceneConst::MAX_VARIANTS) {
				static bool reported = false;
				if (!reported) logError("GPU scene: more than ", GPUSceneConst::MAX_VARIANTS, " different meshes with materials, the other ones are not drawn");
				reported = true;
				if (group.live_variants == 0) freeDrawGroup(res, group_id);
				return GPUSceneConst::INVALID_VARIANT;
			}
			id = res.variants.size();
			res.variants.emplace();
			mirrorResize(res.variant_table, res.variants.size() * 16);
		}
		res.variants[id].group = group_id;
		res.variants[id].index_in_group = group.variant_count++;
	}
	GPUVariant& variant = res.variants[id];
	variant.mesh = mesh_key;
	variant.first_index = lod ? pool->index_offset / (mesh.areIndices16() ? 2 : 4) : 0;
	variant.base_vertex = lod ? pool->vertex_offset / mesh.vb_stride : 0;
	variant.index_count = index_count;
	variant.refs = 1;
	variant.next_free = GPUSceneConst::INVALID_VARIANT;
	++group.live_variants;
	res.variant_map.insert(variant_key, id);
	writeVariant(res, id);
	return id;
}

static void releaseVariant(GPUSceneRegistry& res, u32 id) {
	if (id == GPUSceneConst::INVALID_VARIANT) return;
	GPUVariant& variant = res.variants[id];
	ASSERT(variant.refs > 0);
	if (--variant.refs > 0) return;
	res.variant_map.erase(VariantKey{ variant.group, variant.mesh });
	// it keeps its command (nothing counts into it, it draws nothing) for the next variant of the group
	const u32 group_id = variant.group;
	GPUDrawGroup& group = res.draw_groups[group_id];
	variant.next_free = group.free_variants;
	group.free_variants = id;
	ASSERT(group.live_variants > 0);
	if (--group.live_variants == 0) freeDrawGroup(res, group_id);
}

// the variants of the entries of the set from their materials (the materials of the model for the entries that are not own)
static void resolveSet(GPUSceneRegistry& res, u32 set_id) {
	const GPUMaterialSet& set = res.sets[set_id];
	const Model* model = set.model;
	for (u32 i = 0; i < set.count; ++i) {
		const u32 index = set.first + i;
		GPUSetEntry& e = res.set_entries[index];
		if (!e.own) {
			const MeshMaterial& mesh_material = model->getMeshMaterial(i);
			e.material = mesh_material.material;
			e.material_index = (u32)mesh_material.material_index;
		}
		// the new one first, so that a group that both use is not freed in between
		const u32 variant = acquireVariant(res, set.model_id, *model, i, e.material);
		releaseVariant(res, e.variant);
		e.variant = variant;
		u32* out = (u32*)mirrorWrite(res.set_table, index * 8, 8);
		out[0] = variant;
		out[1] = e.material_index;
	}
}

// the entries of the set are the materials of the model, except for the overrides
static void setOverrides(GPUSceneRegistry& res, const GPUMaterialSet& set, Span<const GPUMaterialOverride> overrides) {
	for (u32 i = 0; i < set.count; ++i) {
		GPUSetEntry& e = res.set_entries[set.first + i];
		e.material = nullptr;
		e.material_index = 0;
		e.own = false;
	}
	for (const GPUMaterialOverride& o : overrides) {
		if (o.mesh >= set.count) continue;
		GPUSetEntry& e = res.set_entries[set.first + o.mesh];
		e.material = o.material;
		e.material_index = o.material_index;
		e.own = true;
	}
}

static u32 makeSet(GPUSceneRegistry& res, u32 model_id, const Model& model, Span<const GPUMaterialOverride> overrides) {
	const u32 count = (u32)model.getMeshCount();
	u32 id;
	if (!res.free_sets.empty()) {
		id = res.free_sets.back();
		res.free_sets.pop();
	}
	else {
		id = res.sets.size();
		res.sets.emplace();
	}
	GPUMaterialSet& set = res.sets[id];
	set.model_id = model_id;
	set.model = &model;
	set.first = rangeAlloc(res.set_ranges, count);
	set.count = count;
	if (res.set_ranges.size > (u32)res.set_entries.size()) {
		res.set_entries.resize(res.set_ranges.size);
		mirrorResize(res.set_table, res.set_ranges.size * 8);
	}
	for (u32 i = 0; i < count; ++i) res.set_entries[set.first + i].variant = GPUSceneConst::INVALID_VARIANT;
	setOverrides(res, set, overrides);
	resolveSet(res, id);
	return id;
}

void releaseGPUMaterialSet(GPUSceneRegistry& res, u32 set_id) {
	if (set_id == GPUSceneConst::INVALID_SET) return;
	GPUMaterialSet& set = res.sets[set_id];
	for (u32 i = 0; i < set.count; ++i) {
		const u32 index = set.first + i;
		GPUSetEntry& e = res.set_entries[index];
		releaseVariant(res, e.variant);
		e.variant = GPUSceneConst::INVALID_VARIANT;
		e.material = nullptr;
		e.own = false;
		u32* out = (u32*)mirrorWrite(res.set_table, index * 8, 8);
		out[0] = GPUSceneConst::INVALID_VARIANT;
		out[1] = 0;
	}
	rangeFree(res.set_ranges, set.first, set.count);
	set.model_id = GPUSceneConst::INVALID_MODEL;
	set.model = nullptr;
	set.count = 0;
	res.free_sets.push(set_id);
}

u32 updateGPUMaterialSet(GPUSceneRegistry& res, u32 set_id, u32 model_id, Span<const GPUMaterialOverride> overrides) {
	if (model_id == GPUSceneConst::INVALID_MODEL || overrides.length() == 0) {
		releaseGPUMaterialSet(res, set_id);
		return GPUSceneConst::INVALID_SET;
	}
	if (set_id != GPUSceneConst::INVALID_SET) {
		setOverrides(res, res.sets[set_id], overrides);
		resolveSet(res, set_id);
		return set_id;
	}
	const Model* model = isLodModelId(model_id) ? res.lod->entries[modelIndex(model_id)].model : res.clusters->entries[model_id].model;
	if (model->getMeshCount() == 0) return GPUSceneConst::INVALID_SET;
	return makeSet(res, model_id, *model, overrides);
}

u32 acquireDefaultSet(GPUSceneRegistry& res, u32 model_id, const Model& model) {
	return makeSet(res, model_id, model, Span<const GPUMaterialOverride>());
}

// models

u32 acquireGPUModel(GPUSceneRegistry& res, const Model& model) {
	// the kind of a model is the one it had when it was acquired first
	const auto cluster_iter = res.clusters->map.find(&model);
	if (cluster_iter.isValid()) {
		++res.clusters->entries[cluster_iter.value()].refs;
		return cluster_iter.value();
	}
	const auto lod_iter = res.lod->map.find(&model);
	if (lod_iter.isValid()) {
		++res.lod->entries[lod_iter.value()].refs;
		return lod_iter.value() | GPUSceneConst::LOD_MODEL_BIT;
	}
	if (model.hasClusters()) {
		GPUClusterModels& models = *res.clusters;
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

		// Writes the entry of the model in the table. A model that can not be drawn (not complete) is all zeros.
		GPUClusterModel& m = *(GPUClusterModel*)mirrorWrite(models.model_table, id * sizeof(GPUClusterModel), sizeof(GPUClusterModel));
		memset(&m, 0, sizeof(m));

		if (model.getMeshCount() == 0 || !model.isReady()) return id;
		// a model that is not complete is not in the table rather than partially
		const i32 end = model.getClusterMeshesEnd();
		if (end < 0) return id;
		const Mesh::MeshClusterData& mc = model.getMesh(0).clusters;
		if (mc.table_size == 0 || mc.cluster_count == 0 || mc.group_size == 0) return id;

		entry.default_set = acquireDefaultSet(res, id, model);
		m.clusters = mc.table_offset;
		m.group_table = mc.group_offset;
		m.cluster_count = mc.cluster_count;
		m.lod_count = mc.lod_count;
		m.material_entry = res.sets[entry.default_set].first;
		// the shaders derive these
		ASSERT(m.clusters + m.cluster_count * CLUSTER_GPU_SIZE == mc.lod_table_offset);
		ASSERT(m.clusters + ((m.cluster_count * CLUSTER_GPU_SIZE + m.lod_count * CLUSTER_LOD_GPU_SIZE + 15) & ~15u) == mc.header_offset);
		++models.built_count;
		return id;
	}

	GPULodModels& models = *res.lod;
	u32 index;
	if (!models.free_entries.empty()) {
		index = models.free_entries.back();
		models.free_entries.pop();
	}
	else {
		index = models.entries.size();
		models.entries.emplace();
		mirrorResize(models.model_table, models.entries.size() * sizeof(GPULodModel));
	}
	GPULodModelEntry& entry = models.entries[index];
	memset(&entry, 0, sizeof(entry));
	entry.model = &model;
	entry.refs = 1;
	entry.default_set = GPUSceneConst::INVALID_SET;
	models.map.insert(&model, index);

	// Writes the entry of the model. A model that can not be drawn (not complete, no room for its meshes) has no LODs.
	GPULodModel& gm = *(GPULodModel*)mirrorWrite(models.model_table, index * sizeof(GPULodModel), sizeof(GPULodModel));
	memset(&gm, 0, sizeof(gm));

	const u32 id = index | GPUSceneConst::LOD_MODEL_BIT;
	if (model.getMeshCount() == 0 || !model.isReady()) return id;
	if (!model.canUseGPUScene() || !allocPools(res, index, model)) return id;

	// the set has the variants of the meshes, which need the pools
	entry.default_set = acquireDefaultSet(res, id, model);
	gm.default_first = res.sets[entry.default_set].first;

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

void releaseGPUModel(GPUSceneRegistry& res, u32 model_id) {
	if (model_id == GPUSceneConst::INVALID_MODEL) return;
	if (isLodModelId(model_id)) {
		const u32 index = modelIndex(model_id);
		GPULodModels& models = *res.lod;
		GPULodModelEntry& entry = models.entries[index];
		ASSERT(entry.refs > 0);
		if (--entry.refs > 0) return;

		if (entry.default_set != GPUSceneConst::INVALID_SET) releaseGPUMaterialSet(res, entry.default_set);
		freePools(res, index);
		memset(mirrorWrite(models.model_table, index * sizeof(GPULodModel), sizeof(GPULodModel)), 0, sizeof(GPULodModel));
		models.map.erase(entry.model);
		memset(&entry, 0, sizeof(entry));
		entry.default_set = GPUSceneConst::INVALID_SET;
		models.free_entries.push(index);
	}
	else {
		GPUClusterModels& models = *res.clusters;
		GPUClusterModelEntry& entry = models.entries[model_id];
		ASSERT(entry.refs > 0);
		if (--entry.refs > 0) return;

		if (entry.default_set != GPUSceneConst::INVALID_SET) {	// the model was built
			ASSERT(models.built_count > 0);
			--models.built_count;
			releaseGPUMaterialSet(res, entry.default_set);
		}
		memset(mirrorWrite(models.model_table, model_id * sizeof(GPUClusterModel), sizeof(GPUClusterModel)), 0, sizeof(GPUClusterModel));
		models.map.erase(entry.model);
		memset(&entry, 0, sizeof(entry));
		entry.default_set = GPUSceneConst::INVALID_SET;
		models.free_entries.push(model_id);
	}
}

void flushGPUSceneRegistry(GPUSceneRegistry& res) {
	// a material that was unloaded (reloaded) can have another program now, the sets get the variants again (the models that depend on it are released and acquired
	// again by their instances, this is for the materials of overrides)
	const u32 reload_counter = res.renderer.getMaterialReloadCounter();
	if (reload_counter != res.reload_counter) {
		res.reload_counter = reload_counter;
		for (u32 i = 0, c = res.sets.size(); i < c; ++i) {
			if (res.sets[i].model_id != GPUSceneConst::INVALID_MODEL) resolveSet(res, i);
		}
	}

	const bool any = !res.lod->pool_copies.empty() || res.clusters->model_table.any_dirty || res.lod->model_table.any_dirty
		|| res.set_table.any_dirty || res.variant_table.any_dirty
		|| !res.clusters->model_table.buffer || !res.lod->model_table.buffer || !res.set_table.buffer || !res.variant_table.buffer;
	if (!any) return;
	PROFILE_FUNCTION();

	mirrorUpload(res.clusters->model_table, res.renderer, res.queue);
	// the copies of the vertices and indices of the meshes to the ranges of the buffer of cluster data
	const gpu::BufferHandle pool = res.renderer.getClusterStreamer().getDataBuffer();
	for (const GPUPoolCopy& copy : res.lod->pool_copies) queueCopy(res.queue, pool, copy.dst_offset, copy.src, 0, copy.size, false);
	res.lod->pool_copies.clear();
	mirrorUpload(res.lod->model_table, res.renderer, res.queue);
	mirrorUpload(res.set_table, res.renderer, res.queue);
	mirrorUpload(res.variant_table, res.renderer, res.queue);
	submitCopies(res.queue, res.renderer, "gpu resources");
}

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

static GPUSceneBounds& boundsOf(GPUScene& scene, u32 slot) {
	return *(GPUSceneBounds*)mirrorWrite(scene.chunk_bounds, slot * sizeof(GPUSceneBounds), sizeof(GPUSceneBounds));
}

static GPUSceneChunk& chunkOf(GPUScene& scene, u32 slot) {
	return *(GPUSceneChunk*)mirrorWrite(scene.chunk_table, slot * sizeof(GPUSceneChunk), sizeof(GPUSceneChunk));
}

u32 allocSceneChunk(GPUScene& scene, const Model& model, gpu::BufferHandle buffer, u32 first, u32 count) {
	ASSERT(buffer);
	const u32 model_id = acquireGPUModel(scene.registry, model);
	bool buffer_found = false;
	for (GPUSceneInstanceBuffer& ib : scene.instance_buffers) {
		if (ib.buffer != buffer) continue;
		++ib.refs;
		buffer_found = true;
		break;
	}
	if (!buffer_found) scene.instance_buffers.push({ buffer, 1 });

	u32 slot;
	if (!scene.chunk_free_slots.empty()) {
		slot = scene.chunk_free_slots.back();
		scene.chunk_free_slots.pop();
	}
	else {
		slot = scene.chunk_next_slot++;
		scene.chunk_slot_model.push(GPUSceneConst::INVALID_MODEL);
		scene.chunk_slot_buffers.push(gpu::INVALID_BUFFER);
		mirrorResize(scene.chunk_bounds, scene.chunk_next_slot * sizeof(GPUSceneBounds));
		mirrorResize(scene.chunk_table, scene.chunk_next_slot * sizeof(GPUSceneChunk));
	}
	scene.chunk_slot_model[slot] = model_id;
	scene.chunk_slot_buffers[slot] = buffer;

	GPUSceneBounds& b = boundsOf(scene, slot);
	memset(&b, 0, sizeof(b));
	b.radius = -1.f;
	GPUSceneChunk& c = chunkOf(scene, slot);
	memset(&c, 0, sizeof(c));
	c.model = model_id;
	c.instance_buffer = gpu::getBindlessHandle(buffer).value;
	c.first_instance = first;
	c.instance_count = count;
	c.instance_radius = model.getOriginBoundingRadius();
	return slot;
}

void freeSceneChunk(GPUScene& scene, u32 slot) {
	ASSERT(slot < scene.chunk_next_slot && scene.chunk_slot_model[slot] != GPUSceneConst::INVALID_MODEL);
	if (scene.chunk_slot_buffers[slot]) {
		const gpu::BufferHandle buffer = scene.chunk_slot_buffers[slot];
		bool found = false;
		for (u32 i = 0, c = scene.instance_buffers.size(); i < c; ++i) {
			if (scene.instance_buffers[i].buffer != buffer) continue;
			if (--scene.instance_buffers[i].refs == 0) scene.instance_buffers.swapAndPop(i);
			found = true;
			break;
		}
		ASSERT(found);
	}
	releaseGPUModel(scene.registry, scene.chunk_slot_model[slot]);
	scene.chunk_slot_model[slot] = GPUSceneConst::INVALID_MODEL;
	scene.chunk_slot_buffers[slot] = gpu::INVALID_BUFFER;

	GPUSceneBounds& b = boundsOf(scene, slot);
	memset(&b, 0, sizeof(b));
	b.radius = -1.f;
	memset(&chunkOf(scene, slot), 0, sizeof(GPUSceneChunk));
	scene.chunk_free_slots.push(slot);
}

void moveSceneChunk(GPUScene& scene, u32 slot, const DVec3& origin, const DVec3& bounds_center, float bounds_radius) {
	ASSERT(slot < scene.chunk_next_slot);
	GPUSceneBounds& b = boundsOf(scene, slot);
	b.p[0] = toFixedPosition(bounds_center.x);
	b.p[1] = toFixedPosition(bounds_center.y);
	b.p[2] = toFixedPosition(bounds_center.z);
	b.radius = bounds_radius;
	GPUSceneChunk& c = chunkOf(scene, slot);
	c.p[0] = toFixedPosition(origin.x);
	c.p[1] = toFixedPosition(origin.y);
	c.p[2] = toFixedPosition(origin.z);
}

gpu::BufferHandle getSceneChunkBounds(const GPUScene& scene) { return scene.chunk_bounds.buffer; }
gpu::BufferHandle getSceneChunkTable(const GPUScene& scene) { return scene.chunk_table.buffer; }
u32 getSceneChunkSlotCount(const GPUScene& scene) { return scene.chunk_next_slot; }
Span<const GPUSceneInstanceBuffer> getSceneChunkInstanceBuffers(const GPUScene& scene) { return scene.instance_buffers; }

} // namespace Lumix
