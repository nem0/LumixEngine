#include "particle_system.h"
#include "core/crt.h"
#include "core/atomic.h"
#include "core/job_system.h"
#include "core/log.h"
#include "core/math.h"
#include "core/page_allocator.h"
#include "core/profiler.h"
#include "core/stream.h"
#include "core/sync.h"
#include "engine/component_types.h"
#include "engine/core.h"
#include "engine/resource_manager.h"
#include "renderer/material.h"
#include "renderer/model.h"
#include "renderer/render_module.h"
#include "engine/world.h"
#include "evox/capi.h"
#include "evox/arena.h"
#include "evox/evox_module.h"

namespace Lumix
{

const ResourceType ParticleSystemResource::TYPE = ResourceType("particle_emitter");

// Mirrors core:particles.Context, checked against the script's type in EvoxParticleScript::init.
struct EvoxContext {
	ex_slice globals;
	void* host;
	float time_delta;
	float total_time;
	float emit_time_step;
	u32 emit_index;
	u32 ribbon_index;
	u32 random_u;
	u32 random_v;
	Vec3 entity_position;
};

// Mirrors core:particles.Draw.
struct EvoxDraw {
	ex_slice material;
	ex_slice mesh;
	u32 max_ribbons;
	u32 max_ribbon_length;
	u32 init_ribbons_count;
	u32 tube_segments;
};

// Mirrors core:particles.EmitterHandle.
struct EvoxEmitterHandle {
	EvoxDraw draw;
	u32 init_emit_count;
	float emit_per_second;
	float emit_move_distance;
	u32 particle_size;
	u32 input_size;
	u32 output_size;
	u32 emit;
	u32 update;
	u32 output;
};


// Engine side of a call of an Evox particle function, Context.host.
struct EvoxCallHost {
	OutputMemoryStream* emits; // emits into other emitters: target emit function index, source ribbon, input size, input; null in output
	ParticleSystem* system;
	u32 ribbon_index = NO_RIBBON; // of the calling particle, emit() from a ribbon goes to the same ribbon of the target
	static constexpr u32 NO_RIBBON = 0xffFFffFF;
};

static void evoxParticlesEmit(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, EvoxCallHost*, host);
	EX_ARG(frame, u32, target);
	EX_ARG(frame, ex_slice, input);
	if (!host || !host->emits) {
		static const char message[] = "emit() is not available in this particle function";
		*frame.panic = {message, (i64)sizeof(message) - 1};
		return;
	}
	host->emits->write(target);
	host->emits->write(host->ribbon_index);
	host->emits->write((u32)input.length);
	host->emits->write(input.data, input.length);
}

// The first mesh of the model of the particle system's entity, if it has a ready one.
static const Mesh* getEntityMesh(const EvoxCallHost* host, Model** model, RenderModule** module) {
	if (!host || !host->system || !host->system->m_entity.isValid()) return nullptr;
	World& world = host->system->m_world;
	const EntityRef entity = *host->system->m_entity;
	if (!world.hasComponent(entity, types::model_instance)) return nullptr;
	*module = (RenderModule*)world.getModule(types::model_instance);
	*model = (*module)->getModelInstanceModel(entity);
	if (!*model || !(*model)->isReady() || (*model)->getMeshCount() < 1) return nullptr;
	return &(*model)->getMesh(0);
}

static void evoxParticlesMeshVertexCount(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, EvoxCallHost*, host);
	Model* model;
	RenderModule* module;
	const Mesh* mesh = getEntityMesh(host, &model, &module);
	EX_RESULT(frame, mesh ? (u32)mesh->vertices.size() : 0u);
}

static void evoxParticlesMeshVertex(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, EvoxCallHost*, host);
	EX_ARG(frame, u32, index);
	Vec3 result = Vec3::ZERO;
	Model* model;
	RenderModule* module;
	if (const Mesh* mesh = getEntityMesh(host, &model, &module)) {
		if (index < (u32)mesh->vertices.size()) {
			result = mesh->vertices[index];
			if (model->getBones().size() > 0) {
				// in the current pose
				const ModelInstance* mi = module->getModelInstance(*host->system->m_entity);
				if (mi && mi->pose) result = model->evalVertexPose(*mi->pose, 0, index);
			}
		}
	}
	EX_RESULT(frame, result);
}

static void evoxParticlesSpline(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, EvoxCallHost*, host);
	EX_ARG(frame, float, t);
	Vec3 result = Vec3::ZERO;
	if (host && host->system && host->system->m_entity.isValid()) {
		World& world = host->system->m_world;
		const EntityRef entity = *host->system->m_entity;
		if (world.hasComponent(entity, types::spline)) {
			CoreModule* core_module = (CoreModule*)world.getModule(types::spline);
			const Array<Vec3>& points = core_module->getSpline(entity).points;
			if (points.size() >= 3) {
				// quadratic segments between the midpoints of the control points, as the spline node of the particle graphs
				t *= points.size() - 2;
				const u32 segment = clamp(u32(maximum(t, 0.f)), 0, points.size() - 3);
				const float rel_t = t - segment;
				const Vec3 p0 = (points[segment] + points[segment + 1]) * 0.5f;
				const Vec3 p1 = points[segment + 1];
				const Vec3 p2 = (points[segment + 1] + points[segment + 2]) * 0.5f;
				result = lerp(lerp(p0, p1, rel_t), lerp(p1, p2, rel_t), rel_t);
			}
			else if (points.size() == 2) {
				result = lerp(points[0], points[1], clamp(t, 0.f, 1.f));
			}
			else if (points.size() == 1) {
				result = points[0];
			}
		}
	}
	EX_RESULT(frame, result);
}

static ex_native_fn resolveEvoxParticleNative(ex_runtime*, ex_native_function_desc function, void* userdata) {
	const StringView unit(function.unit_path.begin, function.unit_path.length);
	const StringView name(function.name.begin, function.name.length);
	if (unit == "core:particles") {
		if (name == "particlesEmit") return &evoxParticlesEmit;
		if (name == "particlesMeshVertexCount") return &evoxParticlesMeshVertexCount;
		if (name == "particlesMeshVertex") return &evoxParticlesMeshVertex;
		if (name == "particlesSpline") return &evoxParticlesSpline;
	}
	// natives of other units the script imports
	if (EvoxSystem* evox = (EvoxSystem*)userdata) {
		if (ex_native_fn fn = evox->getNativeFunction(unit, name)) return fn;
	}
	logError("Particle script: failed to resolve native function ", unit, ".", name);
	return nullptr;
}

// Runtime of a compiled .ptx. Particle functions of different particle systems run on several threads at once,
// each call borrows a task.
struct EvoxParticleScript {
	EvoxParticleScript(IAllocator& allocator, EvoxSystem* evox_system)
		: free_tasks(allocator)
	{
		ex_default_arena_create(&host.arena);
		// e.g. panics, also those of global initializers; particle functions run on several threads, logError is thread safe
		host.print = [](void*, ex_string_view msg) { logError(StringView(msg.begin, msg.length)); };
		host.native_resolver = &resolveEvoxParticleNative;
		host.native_resolver_userdata = evox_system;
	}

	~EvoxParticleScript() {
		for (ex_task* task : free_tasks) ex_task_destroy(task);
		if (runtime) ex_runtime_destroy(runtime);
		if (bytecode) ex_bytecode_destroy(bytecode);
		ex_default_arena_destroy(&host.arena);
	}

	// Checks that `name` is a struct with `size` bytes and the fields at the offsets the engine expects.
	static bool checkLayout(const ex_type* type, u32 size, Span<const u32> offsets) {
		if (!type || ex_type_get_kind(type) != EX_TYPE_STRUCT || ex_type_get_size(type) != size) return false;
		if (ex_type_struct_field_count(type) != offsets.length()) return false;
		for (u32 i = 0; i < offsets.length(); ++i) {
			if (ex_type_struct_field_offset(type, i) != offsets[i]) return false;
		}
		return true;
	}

	const ex_type* findType(StringView name) const {
		for (u32 i = 0, c = ex_bytecode_type_count(bytecode); i < c; ++i) {
			const ex_type* type = ex_bytecode_type(bytecode, i);
			const ex_string_view type_name = ex_type_get_name(type);
			if (StringView(type_name.begin, type_name.length) == name) return type;
		}
		return nullptr;
	}

	bool init(Span<const u8> image, const Path& path) {
		bytecode = ex_bytecode_load(&host, image.begin(), image.length());
		if (!bytecode) {
			logError(path, ": failed to load particle script bytecode");
			return false;
		}

		const u32 context_offsets[] = {
			offsetof(EvoxContext, globals), offsetof(EvoxContext, host), offsetof(EvoxContext, time_delta),
			offsetof(EvoxContext, total_time), offsetof(EvoxContext, emit_time_step), offsetof(EvoxContext, emit_index), offsetof(EvoxContext, ribbon_index),
			offsetof(EvoxContext, random_u), offsetof(EvoxContext, random_v), offsetof(EvoxContext, entity_position)
		};
		const u32 handle_offsets[] = {
			offsetof(EvoxEmitterHandle, draw), offsetof(EvoxEmitterHandle, init_emit_count), offsetof(EvoxEmitterHandle, particle_size),
			offsetof(EvoxEmitterHandle, input_size), offsetof(EvoxEmitterHandle, output_size), offsetof(EvoxEmitterHandle, emit),
			offsetof(EvoxEmitterHandle, update), offsetof(EvoxEmitterHandle, output)
		};
		const u32 draw_offsets[] = {
			offsetof(EvoxDraw, material), offsetof(EvoxDraw, mesh), offsetof(EvoxDraw, max_ribbons),
			offsetof(EvoxDraw, max_ribbon_length), offsetof(EvoxDraw, init_ribbons_count), offsetof(EvoxDraw, tube_segments)
		};
		if (!checkLayout(findType("core:particles.Context"), sizeof(EvoxContext), Span(context_offsets))
			|| !checkLayout(findType("core:particles.Draw"), sizeof(EvoxDraw), Span(draw_offsets))
			|| !checkLayout(findType("core:particles.EmitterHandle"), sizeof(EvoxEmitterHandle), Span(handle_offsets)))
		{
			logError(path, ": core:particles does not match the engine");
			return false;
		}

		// runs the global initializers, they create the emitter handles
		runtime = ex_runtime_create(bytecode, &host, nullptr);
		if (!runtime) {
			logError(path, ": failed to create particle script runtime, a global initializer probably failed");
			return false;
		}
		return true;
	}

	ex_task* acquireTask() {
		{
			MutexGuard guard(mutex);
			if (!free_tasks.empty()) {
				ex_task* task = free_tasks.back();
				free_tasks.pop();
				return task;
			}
		}
		return ex_task_create(runtime);
	}

	void releaseTask(ex_task* task) {
		MutexGuard guard(mutex);
		free_tasks.push(task);
	}

	// Calls a particle function with packed arguments, returns false (and logs) if the call fails.
	bool call(u32 function, const void* args, u32 args_size, u32* result = nullptr) {
		ex_task* task = acquireTask();
		if (!task) return false;
		const ex_call_result status = ex_call_function(task, function, args, args_size);
		if (status == EX_CALL_RESULT_OK && result) *result = ex_task_to_u32(task, -1);
		if (status != EX_CALL_RESULT_OK) {
			// a failed task can not be reused
			ex_task_destroy(task);
			if (!error_logged) {
				error_logged = true;
				logError("Particle script function failed (", (i32)status, ")");
			}
			return false;
		}
		releaseTask(task);
		return true;
	}

	ex_host host = {};
	ex_bytecode* bytecode = nullptr;
	ex_runtime* runtime = nullptr;
	Array<ex_task*> free_tasks;
	Mutex mutex;
	bool error_logged = false;
};

ParticleSystemResource::Emitter::~Emitter() {
	if (material) material->decRefCount();
	if (model) model->decRefCount();
}

ParticleSystemResource::Emitter::Emitter(ParticleSystemResource& resource)
	: resource(resource)
{
}

// the moved-from emitter is destroyed when m_emitters grows, it must not release the material and model
ParticleSystemResource::Emitter::Emitter(Emitter&& rhs)
	: resource(rhs.resource)
	, outputs_count(rhs.outputs_count)
	, max_ribbons(rhs.max_ribbons)
	, max_ribbon_length(rhs.max_ribbon_length)
	, init_ribbons_count(rhs.init_ribbons_count)
	, tube_segments(rhs.tube_segments)
	, emit_move_distance(rhs.emit_move_distance)
	, material(rhs.material)
	, model(rhs.model)
	, init_emit_count(rhs.init_emit_count)
	, emit_per_second(rhs.emit_per_second)
	, vertex_stride(rhs.vertex_stride)
	, evox_emit(rhs.evox_emit)
	, evox_update(rhs.evox_update)
	, evox_output(rhs.evox_output)
	, particle_size(rhs.particle_size)
	, input_size(rhs.input_size)
{
	rhs.material = nullptr;
	rhs.model = nullptr;
}

ParticleSystemResource::ParticleSystemResource(const Path& path
	, ResourceManager& manager
	, IAllocator& allocator
)
	: Resource(path, manager, allocator)
	, m_allocator(allocator)
	, m_emitters(allocator)
	, m_globals(allocator)
{
}


void ParticleSystemResource::unload()
{
	if (m_evox) {
		LUMIX_DELETE(m_allocator, m_evox);
		m_evox = nullptr;
	}
	for (Emitter& emitter : m_emitters) {
		if (emitter.model) {
			Model* tmp = emitter.model;
			emitter.model = nullptr;
			removeDependency(*tmp);
			tmp->decRefCount();
		}
		if (emitter.material) {
			Material* tmp = emitter.material;
			emitter.material = nullptr;
			removeDependency(*tmp);
			tmp->decRefCount();
		}
	}
	m_emitters.clear();
	m_globals.clear();
}


void ParticleSystemResource::Emitter::setMaterial(const Path& path) {
	Material* new_material = resource.m_resource_manager.getOwner().load<Material>(path);
	if (material) {
		Material* tmp = material;
		material = nullptr;
		resource.removeDependency(*tmp);
		tmp->decRefCount();
	}
	material = new_material;
	if (material) {
		resource.addDependency(*material);
		setModel(Path());
	}
}

void ParticleSystemResource::Emitter::setModel(const Path& path) {
	Model* new_model = resource.m_resource_manager.getOwner().load<Model>(path);
	if (model) {
		Model* tmp = model;
		model = nullptr;
		resource.removeDependency(*tmp);
		tmp->decRefCount();
	}
	model = new_model;
	if (model) {
		resource.addDependency(*model);
		setMaterial(Path());
	}
}

bool ParticleSystemResource::loadEvox(InputMemoryStream& blob) {
	EvoxHeader header;
	blob.read(header);
	if (header.version != 0) {
		logError("Unsupported version ", getPath());
		return false;
	}

	Engine& engine = m_resource_manager.getOwner().getEngine();
	m_evox = LUMIX_NEW(m_allocator, EvoxParticleScript)(m_allocator, (EvoxSystem*)engine.getSystemManager().getSystem("evox_system"));
	const Span<const u8> image((const u8*)blob.getData() + blob.getPosition(), (u32)blob.remaining());
	if (!m_evox->init(image, getPath())) {
		LUMIX_DELETE(m_allocator, m_evox);
		m_evox = nullptr;
		return false;
	}

	// emitters are the globals of type EmitterHandle, in declaration order
	ex_runtime* runtime = m_evox->runtime;
	for (u32 i = 0, c = ex_debug_global_count(runtime); i < c; ++i) {
		const ex_string_view type_name = ex_type_get_name(ex_debug_global_type(runtime, i));
		if (StringView(type_name.begin, type_name.length) != "core:particles.EmitterHandle") continue;

		u32 size = 0;
		const void* value = ex_debug_global_value(runtime, i, &size);
		if (!value || size != sizeof(EvoxEmitterHandle)) continue;
		EvoxEmitterHandle handle;
		memcpy(&handle, value, sizeof(handle));

		Emitter& emitter = m_emitters.emplace(*this);
		// emitter() checks that the output is packed floats
		emitter.outputs_count = handle.output_size / sizeof(float);
		emitter.vertex_stride = handle.output_size;
		emitter.max_ribbons = handle.draw.max_ribbons;
		emitter.max_ribbon_length = handle.draw.max_ribbon_length;
		emitter.init_ribbons_count = handle.draw.init_ribbons_count;
		emitter.tube_segments = handle.draw.max_ribbons > 0 ? handle.draw.tube_segments : 0;
		if (emitter.max_ribbons > 0 && emitter.max_ribbon_length == 0) {
			logError(getPath(), ": ribbons must have a max length");
			return false;
		}
		emitter.init_emit_count = handle.init_emit_count;
		emitter.emit_per_second = handle.emit_per_second;
		emitter.emit_move_distance = handle.emit_move_distance > 0 ? handle.emit_move_distance : -1;
		emitter.evox_emit = handle.emit;
		emitter.evox_update = handle.update;
		emitter.evox_output = handle.output;
		emitter.particle_size = handle.particle_size;
		emitter.input_size = handle.input_size;
		const EvoxDraw& draw = handle.draw;
		if (draw.mesh.length > 0) emitter.setModel(Path(StringView((const char*)draw.mesh.data, (u32)draw.mesh.length)));
		else emitter.setMaterial(Path(StringView((const char*)draw.material.data, (u32)draw.material.length)));
	}
	if (m_emitters.empty()) {
		logError(getPath(), ": no emitters, declare them as globals, e.g. `var sparks = emitter(...)`");
		return false;
	}

	// optional `struct Globals` of the script, per particle system values settable from outside
	const StaticString<MAX_PATH + 16> globals_name(getPath().c_str(), ".Globals");
	if (const ex_type* globals = m_evox->findType(globals_name)) {
		for (u32 i = 0, c = ex_type_struct_field_count(globals); i < c; ++i) {
			const ex_type* field_type = ex_type_struct_field_type(globals, i);
			const ex_string_view field_type_name = ex_type_get_name(field_type);
			const StringView ftn(field_type_name.begin, field_type_name.length);
			const ex_string_view field_name = ex_type_struct_field_name(globals, i);
			if (ex_type_get_kind(field_type) != EX_TYPE_F32 && ftn != "core:vec3.Vec3" && ftn != "core:vec4.Vec4") {
				logError(getPath(), ": Globals.", StringView(field_name.begin, field_name.length), " must be f32, Vec3 or Vec4");
				return false;
			}
			Global& global = m_globals.emplace(m_allocator);
			global.name = StringView(field_name.begin, field_name.length);
			global.num_floats = ex_type_get_size(field_type) / sizeof(float);
			global.offset = ex_type_struct_field_offset(globals, i) / sizeof(float);
		}
	}
	return true;
}

bool ParticleSystemResource::load(Span<const u8> mem) {
	u32 magic = 0;
	if (mem.length() >= sizeof(magic)) memcpy(&magic, mem.begin(), sizeof(magic));
	if (magic != EvoxHeader::MAGIC) {
		logError(getPath(), ": not a compiled particle script (.ptx), .pat and .par are not supported anymore");
		return false;
	}
	InputMemoryStream blob(mem);
	return loadEvox(blob);
}

ParticleSystem::ParticleSystem(EntityPtr entity, World& world, IAllocator& allocator)
	: m_allocator(allocator)
	, m_world(world)
	, m_entity(entity)
	, m_emitters(allocator)
	, m_globals(allocator)
{
	m_random_u = rand() | 1;
	m_random_v = rand() | 1;
}

ParticleSystem::Emitter::Emitter(ParticleSystem::Emitter&& rhs)
	: system(rhs.system)
	, resource_emitter(rhs.resource_emitter)
	, ribbons(static_cast<Array<Ribbon>&&>(rhs.ribbons))
{
	particles = rhs.particles;
	rhs.particles = nullptr;
}

ParticleSystem::ParticleSystem(ParticleSystem&& rhs)
	: m_allocator(rhs.m_allocator)
	, m_world(rhs.m_world)
	, m_emitters(rhs.m_emitters.move())
	, m_resource(rhs.m_resource)
	, m_entity(rhs.m_entity)
	, m_autodestroy(rhs.m_autodestroy)
	, m_total_time(rhs.m_total_time)
	, m_time_delta(rhs.m_time_delta)
	, m_prev_frame_transform(rhs.m_prev_frame_transform)
	, m_last_update_stats(rhs.m_last_update_stats)
	, m_globals(rhs.m_globals.move())
	, m_random_u(rhs.m_random_u)
	, m_random_v(rhs.m_random_v)
{
	for (Emitter& emitter : m_emitters) emitter.system = this;
	
	if (rhs.m_resource) {
		rhs.m_resource->getObserverCb().unbind<&ParticleSystem::onResourceChanged>(&rhs);
	}
	rhs.m_resource = nullptr;
	if (m_resource) {
		m_resource->getObserverCb().bind<&ParticleSystem::onResourceChanged>(this);
	}
}

ParticleSystem::~ParticleSystem()
{
	setResource(nullptr);
	for (Emitter& emitter : m_emitters) freeParticles(emitter);
}

void ParticleSystem::freeParticles(Emitter& emitter) {
	m_allocator.deallocate(emitter.particles);
	emitter.particles = nullptr;
	emitter.capacity = 0;
	emitter.particles_count = 0;
}

void ParticleSystem::reset() {
	m_total_time = 0;
	for (Emitter& emitter : m_emitters) {
		emitter.particles_count = 0;
		emitter.emit_index = 0;
		emitter.emit_timer = 0;
		emitter.ribbons.clear();
	}
}

void ParticleSystem::onResourceChanged(Resource::State old_state, Resource::State new_state, Resource&) {
	if (new_state == Resource::State::EMPTY) {
		for (Emitter& emitter : m_emitters) freeParticles(emitter);
		m_emitters.clear();
	}
	else if (new_state == Resource::State::READY) {
		for (Emitter& emitter : m_emitters) freeParticles(emitter);
		u32 nun_float_globals = 0;
		for (const auto& p : m_resource->getGlobals()) {
			nun_float_globals += p.num_floats;
		}
		m_globals.resize(nun_float_globals);
		if (nun_float_globals > 0) {
			memset(m_globals.begin(), 0, m_globals.byte_size());
		}
		m_emitters.clear();
		for (u32 i = 0, c = m_resource->getEmitters().size(); i < c; ++i) {
			m_emitters.emplace(*this, m_resource->getEmitters()[i]);
		}
	}

	m_total_time = 0;
	for (Emitter& emitter : m_emitters) {
		emitter.emit_timer = 0;
		freeParticles(emitter);
	}
}

void ParticleSystem::setResource(ParticleSystemResource* res)
{
	if (m_resource) {
		m_resource->getObserverCb().unbind<&ParticleSystem::onResourceChanged>(this);
		m_resource->decRefCount();
	}
	m_resource = res;
	if (m_resource) {
		m_resource->onLoaded<&ParticleSystem::onResourceChanged>(this);
	}
}

void ParticleSystem::ensureCapacity(Emitter& emitter, u32 num_new_particles) {
	u32 new_capacity = num_new_particles + emitter.particles_count;
	if (new_capacity <= emitter.capacity) return;
	new_capacity = maximum(16, new_capacity, emitter.capacity * 3 / 2);
	const u32 particle_size = emitter.resource_emitter.particle_size;
	emitter.particles = (u8*)m_allocator.reallocate(emitter.particles, new_capacity * particle_size, emitter.capacity * particle_size, 16);
	emitter.capacity = new_capacity;
}


EvoxContext ParticleSystem::makeContext(const Emitter& emitter, void* host) const {
	const DVec3 pos = m_world.getPosition(*m_entity);
	EvoxContext ctx;
	ctx.globals = {(u8*)m_globals.begin(), (i64)m_globals.byte_size()};
	ctx.host = host;
	ctx.time_delta = m_time_delta;
	ctx.total_time = m_total_time;
	ctx.emit_time_step = 0;
	ctx.emit_index = emitter.emit_index;
	ctx.ribbon_index = 0;
	ctx.random_u = m_random_u;
	ctx.random_v = m_random_v;
	ctx.entity_position = Vec3((float)pos.x, (float)pos.y, (float)pos.z);
	return ctx;
}

// Emits from particle functions into other emitters, see evoxParticlesEmit.
void ParticleSystem::processEmits(const OutputMemoryStream& emits, u32 depth) {
	// emitters emitting into each other would never stop
	if (depth > 8) {
		logError(m_resource->getPath(), ": emitters emit into each other too deep");
		return;
	}
	InputMemoryStream blob(emits);
	while (blob.getPosition() < blob.size()) {
		const u32 target = blob.read<u32>();
		const u32 src_ribbon = blob.read<u32>();
		const u32 input_size = blob.read<u32>();
		const u8* input = (const u8*)blob.skip(input_size);
		for (i32 i = 0; i < m_emitters.size(); ++i) {
			const ParticleSystemResource::Emitter& dst = m_emitters[i].resource_emitter;
			if (dst.evox_emit != target) continue;
			if (dst.input_size != input_size) {
				logError(m_resource->getPath(), ": emit() input does not match the input of the target emitter");
				break;
			}
			if (dst.max_ribbons > 0) {
				// one point, into the ribbon with the index of the emitting one
				if (src_ribbon == EvoxCallHost::NO_RIBBON) {
					logError(m_resource->getPath(), ": emit() into a ribbon emitter must come from a ribbon emitter");
					break;
				}
				emitRibbonPoints(i, src_ribbon, Span(input, input_size), 1, depth + 1);
				break;
			}
			emit(i, Span(input, input_size), dst.init_emit_count, depth + 1);
			break;
		}
	}
}

void ParticleSystem::emit(u32 emitter_idx, Span<const u8> input, u32 count, u32 depth, float time_step) {
	if (count == 0) return;
	Emitter& emitter = m_emitters[emitter_idx];
	const ParticleSystemResource::Emitter& res_emitter = emitter.resource_emitter;
	// an emitter with an input emits only from emit(), its spawn has no input to give
	if (input.length() != res_emitter.input_size) return;
	const u32 particle_size = res_emitter.particle_size;
	ensureCapacity(emitter, count);

	OutputMemoryStream emits(m_allocator);
	EvoxCallHost host = { &emits, this };
	EvoxContext ctx = makeContext(emitter, &host);
	ctx.emit_time_step = time_step;
	struct {
		ex_slice particles;
		ex_slice input;
		EvoxContext* ctx;
	} args = {
		{emitter.particles + emitter.particles_count * particle_size, (i64)count * particle_size},
		{(u8*)input.begin(), (i64)input.length()},
		&ctx
	};
	static_assert(sizeof(args) == 40, "packed arguments of EmitterHandle.emit");
	if (!m_resource->getEvoxScript()->call(res_emitter.evox_emit, &args, sizeof(args))) return;

	m_random_u = ctx.random_u;
	m_random_v = ctx.random_v;
	emitter.particles_count += count;
	emitter.emit_index += count;
	m_last_update_stats.emitted.add(count);
	processEmits(emits, depth);
}

// Each ribbon is a ring of max_ribbon_length points at ribbon_idx * max_ribbon_length in particles: `length` points
// from slot `offset`, oldest first. These are its points as at most two runs of slots.
static u32 getRibbonRuns(const ParticleSystem::Ribbon& ribbon, u32 max_len, u32 (&runs)[2][2]) {
	const u32 len0 = minimum(ribbon.length, max_len - ribbon.offset);
	runs[0][0] = ribbon.offset;
	runs[0][1] = len0;
	runs[1][0] = 0;
	runs[1][1] = ribbon.length - len0;
	return runs[1][1] > 0 ? 2 : (len0 > 0 ? 1 : 0);
}

void ParticleSystem::emitRibbonPoints(u32 emitter_idx, u32 ribbon_idx, Span<const u8> input, u32 count, u32 depth, float time_step) {
	Emitter& emitter = m_emitters[emitter_idx];
	const ParticleSystemResource::Emitter& res_emitter = emitter.resource_emitter;
	if (count == 0 || ribbon_idx >= (u32)emitter.ribbons.size()) return;
	if (input.length() != res_emitter.input_size) return; // see emit
	const u32 max_len = res_emitter.max_ribbon_length;
	const u32 particle_size = res_emitter.particle_size;
	EvoxParticleScript* script = m_resource->getEvoxScript();

	OutputMemoryStream emits(m_allocator);
	EvoxCallHost host = { &emits, this, ribbon_idx };
	EvoxContext ctx = makeContext(emitter, &host);
	ctx.ribbon_index = ribbon_idx;
	u32 emitted = 0;
	for (u32 i = 0; i < count; ++i) {
		Ribbon& ribbon = emitter.ribbons[ribbon_idx];
		const Ribbon prev = ribbon;
		u32 slot;
		if (ribbon.length < max_len) {
			slot = (ribbon.offset + ribbon.length) % max_len;
			++ribbon.length;
		}
		else {
			// full, the new point replaces the oldest one
			slot = ribbon.offset;
			ribbon.offset = (ribbon.offset + 1) % max_len;
		}
		ctx.emit_index = ribbon.emit_index;
		ctx.total_time = m_total_time + i * time_step;
		struct {
			ex_slice particles;
			ex_slice input;
			EvoxContext* ctx;
		} args = {
			{emitter.particles + (ribbon_idx * max_len + slot) * particle_size, (i64)particle_size},
			{(u8*)input.begin(), (i64)input.length()},
			&ctx
		};
		static_assert(sizeof(args) == 40, "packed arguments of EmitterHandle.emit");
		if (!script->call(res_emitter.evox_emit, &args, sizeof(args))) {
			emitter.ribbons[ribbon_idx] = prev;
			break;
		}
		if (ribbon.length > prev.length) ++emitter.particles_count;
		++ribbon.emit_index;
		++emitted;
	}

	m_random_u = ctx.random_u;
	m_random_v = ctx.random_v;
	m_last_update_stats.emitted.add(emitted);
	processEmits(emits, depth);
}

// Like updateParticles, but the points stay in place and only the tail of a ribbon expires.
void ParticleSystem::updateRibbons(float dt, u32 emitter_idx) {
	Emitter& emitter = m_emitters[emitter_idx];
	const ParticleSystemResource::Emitter& res_emitter = emitter.resource_emitter;

	if (res_emitter.emit_per_second > 0) {
		emitter.emit_timer += dt;
		const float d = 1.f / res_emitter.emit_per_second;
		const u32 count = u32(floorf(emitter.emit_timer / d));
		for (u32 r = 0, c = emitter.ribbons.size(); r < c; ++r) emitRibbonPoints(emitter_idx, r, {}, count, 0, d);
		emitter.emit_timer -= d * count;
	}

	if (emitter.particles_count == 0) return;

	const u32 max_len = res_emitter.max_ribbon_length;
	const u32 particle_size = res_emitter.particle_size;
	EvoxParticleScript* script = m_resource->getEvoxScript();
	OutputMemoryStream emits(m_allocator);
	EvoxCallHost host = { &emits, this };
	EvoxContext ctx = makeContext(emitter, &host);
	m_last_update_stats.processed.add(emitter.particles_count);
	for (u32 r = 0, c = emitter.ribbons.size(); r < c; ++r) {
		Ribbon& ribbon = emitter.ribbons[r];
		host.ribbon_index = r;
		ctx.ribbon_index = r;
		u32 runs[2][2];
		const u32 runs_count = getRibbonRuns(ribbon, max_len, runs);
		u32 expired = 0;
		bool tail = true;
		for (u32 i = 0; i < runs_count; ++i) {
			const u32 run_length = runs[i][1];
			struct {
				ex_slice particles;
				EvoxContext* ctx;
			} args = {
				{emitter.particles + (r * max_len + runs[i][0]) * particle_size, (i64)run_length * particle_size},
				&ctx
			};
			static_assert(sizeof(args) == 24, "packed arguments of EmitterHandle.update");
			u32 alive = run_length;
			if (!script->call(res_emitter.evox_update, &args, sizeof(args), &alive)) alive = run_length;
			alive = minimum(alive, run_length);
			// the expired tail of a later run counts only if the whole earlier run expired
			if (tail) {
				expired += run_length - alive;
				tail = alive == 0;
			}
		}
		ribbon.offset = expired == ribbon.length ? 0 : (ribbon.offset + expired) % max_len;
		ribbon.length -= expired;
		emitter.particles_count -= expired;
		m_last_update_stats.killed.add(expired);
	}

	m_random_u = ctx.random_u;
	m_random_v = ctx.random_v;
	processEmits(emits, 0);
}

void ParticleSystem::updateParticles(float dt, u32 emitter_idx) {
	Emitter& emitter = m_emitters[emitter_idx];
	const ParticleSystemResource::Emitter& res_emitter = emitter.resource_emitter;

	if (res_emitter.emit_per_second > 0) {
		emitter.emit_timer += dt;
		const float d = 1.f / res_emitter.emit_per_second;
		const u32 count = u32(floorf(emitter.emit_timer / d));
		emit(emitter_idx, {}, count, 0, d);
		emitter.emit_timer -= d * count;
	}

	if (emitter.particles_count == 0) return;

	OutputMemoryStream emits(m_allocator);
	EvoxCallHost host = { &emits, this };
	EvoxContext ctx = makeContext(emitter, &host);
	struct {
		ex_slice particles;
		EvoxContext* ctx;
	} args = {
		{emitter.particles, (i64)emitter.particles_count * res_emitter.particle_size},
		&ctx
	};
	static_assert(sizeof(args) == 24, "packed arguments of EmitterHandle.update");
	u32 alive = 0;
	m_last_update_stats.processed.add(emitter.particles_count);
	if (!m_resource->getEvoxScript()->call(res_emitter.evox_update, &args, sizeof(args), &alive)) alive = 0;
	alive = minimum(alive, emitter.particles_count);

	m_random_u = ctx.random_u;
	m_random_v = ctx.random_v;
	m_last_update_stats.killed.add(emitter.particles_count - alive);
	emitter.particles_count = alive;
	processEmits(emits, 0);
}

void ParticleSystem::serialize(OutputMemoryStream& blob) const
{
	blob.write(m_entity);
	blob.write(m_autodestroy);
	blob.writeString(m_resource ? m_resource->getPath().c_str() : "");
}


void ParticleSystem::deserialize(InputMemoryStream& blob, bool has_autodestroy, bool emit_rate_removed, ResourceManagerHub& manager)
{
	blob.read(m_entity);
	if (!emit_rate_removed) {
		u32 emit_rate;
		blob.read(emit_rate);
	}
	m_autodestroy = false;
	if (has_autodestroy) blob.read(m_autodestroy);
	const char* path = blob.readString();
	auto* res = manager.load<ParticleSystemResource>(Path(path));
	setResource(res);
}

void ParticleSystem::applyTransform(const Transform& new_tr) {
	PROFILE_FUNCTION();
	if (m_total_time == 0) {
		m_prev_frame_transform = new_tr;
	}
	const Transform delta_tr = Transform::computeLocal(new_tr, m_prev_frame_transform);
	for (i32 emitter_idx = 0; emitter_idx < m_emitters.size(); ++emitter_idx) {
		Emitter& emitter = m_emitters[emitter_idx];
		float emit_move_dist = emitter.resource_emitter.emit_move_distance;
		if (emit_move_dist > 0) {
			const bool moved = squaredLength(new_tr.pos - emitter.last_emit_point) > emit_move_dist;
			if (moved) {
				emitter.last_emit_point = new_tr.pos;
				if (emitter.resource_emitter.max_ribbons > 0) {
					for (u32 i = 0, c = emitter.ribbons.size(); i < c; ++i) emitRibbonPoints(emitter_idx, i, {}, 1);
				}
				else {
					emit(emitter_idx, {}, 1);
				}
			}
		}
	}
	m_prev_frame_transform = new_tr;
}


void ParticleSystem::killRibbon(u32 emitter_idx, u32 ribbon_index) {
	Emitter& emitter = m_emitters[emitter_idx];
	if (ribbon_index >= (u32)emitter.ribbons.size()) return;

	const u32 length = emitter.ribbons[ribbon_index].length;

	// the blocks of the later ribbons move down
	const u32 block_size = emitter.resource_emitter.max_ribbon_length * emitter.resource_emitter.particle_size;
	const u32 num_to_shift = emitter.ribbons.size() - ribbon_index - 1;
	if (num_to_shift > 0) {
		memmove(emitter.particles + ribbon_index * block_size, emitter.particles + (ribbon_index + 1) * block_size, num_to_shift * block_size);
	}

	emitter.ribbons.erase(ribbon_index);
	emitter.particles_count -= length;
}

void ParticleSystem::emitRibbons(u32 emitter_idx, u32 num_ribbons) {
	Emitter& emitter = m_emitters[emitter_idx];
	i32 prev_num_ribbons = emitter.ribbons.size();
	
	if (!emitter.particles) {
		// a block of max_ribbon_length particles for each ribbon
		emitter.capacity = emitter.resource_emitter.max_ribbons * emitter.resource_emitter.max_ribbon_length;
		emitter.particles = (u8*)m_allocator.allocate(emitter.capacity * emitter.resource_emitter.particle_size, 16);
	}

	emitter.ribbons.reserve(emitter.resource_emitter.max_ribbons);
	num_ribbons = minimum(num_ribbons, emitter.resource_emitter.max_ribbons - prev_num_ribbons);
	if (num_ribbons == 0) return;

	emitter.ribbons.resize(prev_num_ribbons + num_ribbons);
	for (u32 i = prev_num_ribbons; i < prev_num_ribbons + num_ribbons; ++i) {
		emitter.ribbons[i].length = 0;
		emitter.ribbons[i].offset = 0;
		emitter.ribbons[i].emit_index = 0;
		emitRibbonPoints(emitter_idx, i, {}, emitter.resource_emitter.init_emit_count);
	}
}

bool ParticleSystem::update(float dt, PageAllocator& page_allocator)
{
	PROFILE_FUNCTION();
	m_last_update_stats = {};
	if (!m_resource || !m_resource->isReady()) return false;
	
	m_time_delta = dt;
	if (m_total_time == 0) {
		for (i32 emitter_idx = 0; emitter_idx < m_emitters.size(); ++emitter_idx) {
			const ParticleSystemResource::Emitter& emitter = m_resource->getEmitters()[emitter_idx];
			if (emitter.max_ribbons > 0) emitRibbons(emitter_idx, emitter.init_ribbons_count);
			else emit(emitter_idx, {}, emitter.init_emit_count);
		}
	}

	m_total_time += dt;

	for (i32 emitter_idx = 0; emitter_idx < m_emitters.size(); ++emitter_idx) {
		if (m_emitters[emitter_idx].resource_emitter.max_ribbons > 0) updateRibbons(dt, emitter_idx);
		else updateParticles(dt, emitter_idx);
	}

	u32 c = 0;
	for (const Emitter& emitter : m_emitters) {
		c += emitter.particles_count;
	}
	return c == 0 && m_autodestroy;
}


u32 ParticleSystem::Emitter::getParticlesDataSizeBytes() const {
	return ((particles_count + 3) & ~3) * resource_emitter.outputs_count * sizeof(float);
}


void ParticleSystem::Emitter::fillInstanceData(float* data, PageAllocator& page_allocator) const {
	if (particles_count == 0) return;
	EvoxParticleScript* script = resource_emitter.resource.getEvoxScript();
	if (!script) return;

	PROFILE_BLOCK("fill particle gpu data");
	// no emits from output (host without emits), a copy of the context: outputs of several cameras can be filled at once
	EvoxCallHost host = { nullptr, system };
	EvoxContext ctx = system->makeContext(*this, &host);
	struct Args {
		ex_slice particles;
		ex_slice out;
		EvoxContext* ctx;
	};
	static_assert(sizeof(Args) == 40, "packed arguments of EmitterHandle.output");
	if (resource_emitter.max_ribbons > 0) {
		// the points of each ribbon, oldest first, after the points of the previous ribbon; see drawParticles
		const u32 max_len = resource_emitter.max_ribbon_length;
		const u32 particle_size = resource_emitter.particle_size;
		const u32 stride = resource_emitter.vertex_stride;
		u8* out = (u8*)data;
		for (u32 r = 0, c = ribbons.size(); r < c; ++r) {
			ctx.ribbon_index = r;
			u32 runs[2][2];
			const u32 runs_count = getRibbonRuns(ribbons[r], max_len, runs);
			for (u32 i = 0; i < runs_count; ++i) {
				Args args = {
					{particles + (r * max_len + runs[i][0]) * particle_size, (i64)runs[i][1] * particle_size},
					{out, (i64)runs[i][1] * stride},
					&ctx
				};
				script->call(resource_emitter.evox_output, &args, sizeof(args));
				out += runs[i][1] * stride;
			}
		}
		return;
	}
	Args args = {
		{particles, (i64)particles_count * resource_emitter.particle_size},
		{(u8*)data, (i64)particles_count * resource_emitter.vertex_stride},
		&ctx
	};
	script->call(resource_emitter.evox_output, &args, sizeof(args));
}

} // namespace Lumix
