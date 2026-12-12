#pragma once

#include "core/array.h"
#include "core/atomic.h"
#include "core/math.h"
#include "core/stream.h"
#include "engine/resource.h"
#include "engine/resource_manager.h"
#include "renderer/gpu/gpu.h"
#include "renderer/renderer.h"

namespace Lumix {

struct EvoxParticleScript;
struct EvoxContext;

struct DVec3;
struct Material;
struct Model;

// A compiled .ptx: particle emitters scripted in Evox, see data/scripts/core/particles.evox.
//@ object
struct LUMIX_RENDERER_API ParticleSystemResource final : Resource {
	// Compiled .ptx (Evox particle script): this header followed by the serialized Evox bytecode.
	struct EvoxHeader {
		static constexpr u32 MAGIC = '_LPX';
		const u32 magic = MAGIC;
		u32 version = 0;
	};

	struct Global {
		Global(IAllocator& allocator) : name(allocator) {}
		String name;
		u32 num_floats = 0;
		u32 offset = 0;
	};

	struct Emitter {
		Emitter(ParticleSystemResource& resource);
		Emitter(Emitter&& rhs);
		~Emitter();
		void setMaterial(const Path& path);
		void setModel(const Path& path);
		
		ParticleSystemResource& resource;
		u32 outputs_count = 0; // floats of the output of a particle
		u32 max_ribbons = 0; // 0 if the emitter does not draw ribbons
		u32 max_ribbon_length = 0;
		u32 init_ribbons_count = 0;
		u32 tube_segments = 0; // ribbons drawn as tubes by the material's shader, 0 for flat ribbons
		float emit_move_distance = -1;
		Material* material = nullptr;
		Model* model = nullptr;
		u32 init_emit_count = 0;
		float emit_per_second = 100;
		u32 vertex_stride = 0;

		// indices of the functions of core:particles.EmitterHandle
		u32 evox_emit = 0;
		u32 evox_update = 0;
		u32 evox_output = 0;
		u32 particle_size = 0; // bytes
		u32 input_size = 0; // bytes, 0 if the emitter is not emitted into by other emitters
	};
	
	static const ResourceType TYPE;

	ParticleSystemResource(const Path& path, ResourceManager& manager, IAllocator& allocator);

	ResourceType getType() const override { return TYPE; }
	void unload() override;
	bool load(Span<const u8> mem) override;

	Array<Emitter>& getEmitters() { return m_emitters; }
	Span<const Global> getGlobals() const { return m_globals; }
	EvoxParticleScript* getEvoxScript() const { return m_evox; }

private:
	bool loadEvox(InputMemoryStream& blob);

	Array<Emitter> m_emitters;
	Array<Global> m_globals;
	IAllocator& m_allocator;
	EvoxParticleScript* m_evox = nullptr;
};


struct ResourceManagerHub;

struct LUMIX_RENDERER_API ParticleSystem {
	struct Stats {
		AtomicI32 emitted = 0;
		AtomicI32 killed = 0;
		AtomicI32 processed = 0;
	};

	struct Ribbon {
		u32 offset;
		u32 length;
		u32 emit_index;
	};

	struct Emitter {
		Emitter(Emitter&& rhs);
		Emitter(ParticleSystem& system, ParticleSystemResource::Emitter& resource_emitter) 
			: system(&system)
			, resource_emitter(resource_emitter)
			, ribbons(system.m_allocator)
		{}
		u32 getParticlesDataSizeBytes() const;
		void fillInstanceData(float* data, PageAllocator& page_allocator) const;
		
		ParticleSystem* system;
		ParticleSystemResource::Emitter& resource_emitter;
		u32 particles_count = 0;
		Array<Ribbon> ribbons;
		u32 capacity = 0;
		float emit_timer = 0;
		u32 emit_index = 0;
		DVec3 last_emit_point;
		TransientSlice slice;
		u8* particles = nullptr; // `capacity` of them; ribbons have a block of max_ribbon_length particles for each ribbon
	};

	ParticleSystem(EntityPtr entity, struct World& world, IAllocator& allocator);
	ParticleSystem(ParticleSystem&& rhs);
	~ParticleSystem();

	void serialize(OutputMemoryStream& blob) const;
	void deserialize(InputMemoryStream& blob, bool has_autodestroy, bool emit_rate_removed, ResourceManagerHub& manager);
	void applyTransform(const Transform& new_tr);
	bool update(float dt, PageAllocator& page_allocator);
	ParticleSystemResource* getResource() const { return m_resource; }
	void setResource(ParticleSystemResource* res);
	const Emitter& getEmitter(u32 emitter_idx) const { return m_emitters[emitter_idx]; }
	const Array<Emitter>& getEmitters() const { return m_emitters; }
	void emitRibbons(u32 emitter_index, u32 num_ribbons);
	void killRibbon(u32 emitter_index, u32 ribbon_index);
	void reset();

	World& m_world;
	EntityPtr m_entity;
	bool m_autodestroy = false;
	float m_total_time = 0;
	float m_time_delta = 0;
	Stats m_last_update_stats;
	Array<float> m_globals;

private:
	void operator =(ParticleSystem&& rhs) = delete;
	void onResourceChanged(Resource::State old_state, Resource::State new_state, Resource&);
	void ensureCapacity(Emitter& emitter, u32 num_new_particles);
	// time_step: total_time of the emitted particles grows by it from one to the next
	void emit(u32 emitter_idx, Span<const u8> input, u32 count, u32 depth = 0, float time_step = 0);
	void emitRibbonPoints(u32 emitter_idx, u32 ribbon_idx, Span<const u8> input, u32 count, u32 depth = 0, float time_step = 0);
	void processEmits(const OutputMemoryStream& emits, u32 depth);
	EvoxContext makeContext(const Emitter& emitter, void* host) const;
	void updateParticles(float dt, u32 emitter_idx);
	void updateRibbons(float dt, u32 emitter_idx);
	void freeParticles(Emitter& emitter);

	IAllocator& m_allocator;
	Array<Emitter> m_emitters;
	ParticleSystemResource* m_resource = nullptr;
	Transform m_prev_frame_transform;
	u32 m_random_u; // state of the random generator of the emitters
	u32 m_random_v;
};


} // namespace Lumix