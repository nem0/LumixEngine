#include "core/log.h"
#include "core/stream.h"
#include "core/string.h"
#include "engine/component_types.h"
#include "engine/core.h"
#include "engine/engine.h"
#include "engine/file_system.h"
#include "engine/resource.h"
#include "engine/resource_manager.h"
#include "engine/world.h"
#include "renderer/editor/particle_editor.h"
#include "renderer/particle_system.h"
#include "tests/common.h"

using namespace Lumix;

namespace {

// Serves one compiled resource through the asynchronous loading path.
struct CompiledFileSystem : FileSystem {
	OutputMemoryStream content{getGlobalAllocator()};
	ContentCallback pending;

	bool saveContentSync(const Path&, Span<const u8>) override { return true; }
	bool getContentSync(const Path&, OutputMemoryStream&) override { return false; }
	const char* getEngineDataDir() override { return ""; }
	u64 getLastModified(StringView) override { return 0; }
	bool copyFile(StringView, StringView) override { return false; }
	bool moveFile(StringView, StringView) override { return false; }
	bool deleteFile(StringView) override { return false; }
	bool fileExists(StringView) override { return false; }
	bool dirExists(StringView) override { return false; }
	FileIterator* createFileIterator(StringView) override { return nullptr; }
	bool open(StringView, os::InputFile&) override { return false; }
	bool open(StringView, os::OutputFile&) override { return false; }
	void mount(StringView, StringView) override {}
	bool getFullPath(StringView path, Path& out) const override { out = Path(path); return true; }
	void processCallbacks() override { pending.invoke(Span((const u8*)content.data(), (u32)content.size()), true); }
	bool hasWork() override { return false; }
	AsyncHandle getContent(const Path&, const ContentCallback& callback) override {
		pending = callback;
		return AsyncHandle(0);
	}
	void cancel(AsyncHandle) override {}
	StreamHandle openStreaming(const Path&) override { return {}; }
	void stream(StreamHandle, u64, u64, u64, StreamCallback) override {}
	void close(StreamHandle) override {}
};

struct ParticleManager : ResourceManager {
	ParticleManager(IAllocator& allocator) : ResourceManager(allocator) {}
	Resource* createResource(const Path& path) override { return LUMIX_NEW(m_allocator, ParticleSystemResource)(path, *this, m_allocator); }
	void destroyResource(Resource& resource) override { LUMIX_DELETE(m_allocator, &resource); }
};

// Compiles a .ptx with the real core:particles and runs `body` with a particle system using it.
template <typename F>
bool withParticleSystem(const char* source, F&& body) {
	IAllocator& allocator = getGlobalAllocator();
	const Path path("test.ptx");

	OutputMemoryStream compiled(allocator);
	{
		UniquePtr<FileSystem> disk = FileSystem::create(".", allocator);
		disk->mount(".", "");
		String error(allocator);
		if (!compileParticleEvox(*disk, path, StringView(source), compiled, error, allocator)) {
			logError("test.ptx failed to compile: ", error);
			return false;
		}
	}

	auto fs = UniquePtr<CompiledFileSystem>::create(allocator);
	CompiledFileSystem* compiled_fs = fs.get();
	fs->content.write(CompiledResourceHeader());
	fs->content.write(compiled.data(), compiled.size());

	const char* plugins[] = {"none"};
	Engine::InitArgs args;
	args.static_plugins = plugins;
	args.file_system = fs.move();
	auto engine = Engine::create(static_cast<Engine::InitArgs&&>(args), allocator);
	ParticleManager manager(allocator);
	manager.create(ParticleSystemResource::TYPE, engine->getResourceManager());
	World& world = engine->createWorld();

	bool passed = false;
	{
		ParticleSystemResource* resource = engine->getResourceManager().load<ParticleSystemResource>(path);
		compiled_fs->processCallbacks();
		if (resource && resource->isReady()) {
			const EntityRef entity = world.createEntity(DVec3(0, 0, 0), Quat::IDENTITY);
			ParticleSystem system(entity, world, allocator);
			system.setResource(resource);
			passed = body(*resource, system, *engine);
			world.destroyEntity(entity);
		}
		else {
			logError("test.ptx failed to load");
			if (resource) resource->decRefCount();
		}
	}
	engine->destroyWorld(world);
	manager.destroy();
	return passed;
}

// BuiltinOut is 11 floats: position, scale, color, rot, frame, emission.
static constexpr u32 OUT_FLOATS = 11;

bool testEvoxParticleEmitUpdateKill() {
	return withParticleSystem(R"(
import "core:particles"
import "core:vec3"
import "core:vec4"

struct Spark { t : f32; x : f32; }
struct SparkInput { x : f32; }

var sparks = emitter(Spark, SparkInput, BuiltinOut, {
	.draw = material(""),
	.spawn = burst(3),
	.emit = fn(p : *Spark, input : SparkInput, ctx : *Context) : void { p.t = 0.0; p.x = input.x + (ctx.emit_index as f32); },
	.update = fn(p : *Spark, ctx : *Context) : bool { p.t += ctx.time_delta; return p.t < 0.3; },
	.output = fn(p : *const Spark, o : *BuiltinOut, ctx : *Context) : void {
		o.position = { p.x, p.t, 0.0 };
		o.scale = 1.0;
		o.color = { 0.0, 0.0, 0.0, 0.0 };
		o.rot = 0.0;
		o.frame = 0.0;
		o.emission = 0.0;
	},
});

struct Rocket { t : f32; }

var rockets = emitter(Rocket, NoInput, BuiltinOut, {
	.draw = material(""),
	.spawn = rate(10.0),
	.emit = fn(p : *Rocket, input : NoInput, ctx : *Context) : void { p.t = 0.0; },
	.update = fn(p : *Rocket, ctx : *Context) : bool {
		p.t += ctx.time_delta;
		if p.t > 0.2 {
			ctx.emit(sparks, SparkInput { 10.0 });
			return false;
		}
		return true;
	},
	.output = fn(p : *const Rocket, o : *BuiltinOut, ctx : *Context) : void {
		o.position = { 0.0, 0.0, 0.0 };
		o.scale = 1.0;
		o.color = { 0.0, 0.0, 0.0, 0.0 };
		o.rot = 0.0;
		o.frame = 0.0;
		o.emission = 0.0;
	},
});
)", [](ParticleSystemResource& resource, ParticleSystem& system, Engine& engine) {
		ASSERT_EQ(2, resource.getEmitters().size());
		ASSERT_TRUE(resource.getEvoxScript() != nullptr);
		const ParticleSystem::Emitter& sparks = system.getEmitter(0);
		const ParticleSystem::Emitter& rockets = system.getEmitter(1);

		// 2 rockets are emitted, both pass 0.2s in the same update and emit 3 sparks each
		ASSERT_TRUE(!system.update(0.25f, engine.getPageAllocator()));
		ASSERT_EQ(0u, rockets.particles_count);
		ASSERT_EQ(6u, sparks.particles_count);

		float out[6 * OUT_FLOATS] = {};
		sparks.fillInstanceData(out, engine.getPageAllocator());
		for (u32 i = 0; i < 6; ++i) {
			ASSERT_EQ(10.f + i, out[i * OUT_FLOATS + 0]); // input.x + emit_index
			ASSERT_EQ(0.f, out[i * OUT_FLOATS + 1]); // not updated yet
			ASSERT_EQ(1.f, out[i * OUT_FLOATS + 3]);
		}

		// sparks age, one more rocket
		system.update(0.1f, engine.getPageAllocator());
		ASSERT_EQ(6u, sparks.particles_count);
		ASSERT_EQ(1u, rockets.particles_count);

		// all sparks die, 3 new rockets and the old one explode into 12 sparks
		system.update(0.25f, engine.getPageAllocator());
		ASSERT_EQ(0u, rockets.particles_count);
		ASSERT_EQ(12u, sparks.particles_count);
		return true;
	});
}

bool testEvoxParticleGlobals() {
	return withParticleSystem(R"(
import "core:particles"
import "core:vec3"
import "core:vec4"

struct Globals { offset : Vec3; scale : f32; }

struct P { i : f32; }

var ps = emitter(P, NoInput, BuiltinOut, {
	.draw = material(""),
	.spawn = burst(2),
	.emit = fn(p : *P, input : NoInput, ctx : *Context) : void { p.i = ctx.emit_index as f32; },
	.update = fn(p : *P, ctx : *Context) : bool { return true; },
	.output = fn(p : *const P, o : *BuiltinOut, ctx : *Context) : void {
		const g = ctx.global(Globals);
		o.position = g.offset;
		o.scale = g.scale + p.i;
		o.color = { 0.0, 0.0, 0.0, 0.0 };
		o.rot = 0.0;
		o.frame = 0.0;
		o.emission = 0.0;
	},
});
)", [](ParticleSystemResource& resource, ParticleSystem& system, Engine& engine) {
		const Span<const ParticleSystemResource::Global> globals = resource.getGlobals();
		ASSERT_EQ(2u, globals.length());
		ASSERT_TRUE(globals[0].name == "offset");
		ASSERT_EQ(3u, globals[0].num_floats);
		ASSERT_EQ(0u, globals[0].offset);
		ASSERT_TRUE(globals[1].name == "scale");
		ASSERT_EQ(1u, globals[1].num_floats);
		ASSERT_EQ(3u, globals[1].offset);
		ASSERT_EQ(4, system.m_globals.size());

		system.m_globals[0] = 1;
		system.m_globals[1] = 2;
		system.m_globals[2] = 3;
		system.m_globals[3] = 5;
		system.update(0.1f, engine.getPageAllocator());
		ASSERT_EQ(2u, system.getEmitter(0).particles_count);

		float out[2 * OUT_FLOATS] = {};
		system.getEmitter(0).fillInstanceData(out, engine.getPageAllocator());
		ASSERT_EQ(1.f, out[0]);
		ASSERT_EQ(2.f, out[1]);
		ASSERT_EQ(3.f, out[2]);
		ASSERT_EQ(5.f, out[3]);
		ASSERT_EQ(6.f, out[OUT_FLOATS + 3]);
		return true;
	});
}

// The script defines the output, e.g. for a material whose shader reads mesh particles.
bool testEvoxParticleCustomOutput() {
	return withParticleSystem(R"(
import "core:particles"
import "core:vec3"
import "core:vec4"

struct MeshOut { rot_lod : Vec4; pos_scale : Vec4; }

struct P { i : f32; }

var ps = emitter(P, NoInput, MeshOut, {
	.draw = material(""),
	.spawn = burst(2),
	.emit = fn(p : *P, input : NoInput, ctx : *Context) : void { p.i = ctx.emit_index as f32; },
	.update = fn(p : *P, ctx : *Context) : bool { return true; },
	.output = fn(p : *const P, o : *MeshOut, ctx : *Context) : void {
		o.rot_lod = { 0.0, 0.0, 0.0, 1.0 };
		o.pos_scale = { p.i, 0.0, 0.0, 0.5 };
	},
});
)", [](ParticleSystemResource& resource, ParticleSystem& system, Engine& engine) {
		const ParticleSystemResource::Emitter& res_emitter = resource.getEmitters()[0];
		ASSERT_EQ(8u, res_emitter.outputs_count);
		ASSERT_EQ(32u, res_emitter.vertex_stride);

		system.update(0.1f, engine.getPageAllocator());
		ASSERT_EQ(2u, system.getEmitter(0).particles_count);

		float out[2 * 8] = {};
		system.getEmitter(0).fillInstanceData(out, engine.getPageAllocator());
		ASSERT_EQ(1.f, out[3]);
		ASSERT_EQ(0.f, out[4]);
		ASSERT_EQ(0.5f, out[7]);
		ASSERT_EQ(1.f, out[8 + 4]);
		return true;
	});
}

// An output field the GPU can not read as floats fails the load.
bool testEvoxParticleOutputNotFloats() {
	const bool loaded = withParticleSystem(R"(
import "core:particles"

struct BadOut { value : u32; }

struct P { i : f32; }

var ps = emitter(P, NoInput, BadOut, {
	.draw = material(""),
	.spawn = burst(1),
	.emit = fn(p : *P, input : NoInput, ctx : *Context) : void {},
	.update = fn(p : *P, ctx : *Context) : bool { return true; },
	.output = fn(p : *const P, o : *BadOut, ctx : *Context) : void { o.value = 1; },
});
)", [](ParticleSystemResource&, ParticleSystem&, Engine&) { return true; });
	ASSERT_TRUE(!loaded);
	return true;
}

// BuiltinRibbonOut is 9 floats: position, scale, color, emission.
static constexpr u32 RIBBON_OUT_FLOATS = 9;

// Points go into a ring per ribbon, the output is each ribbon's points oldest first; killRibbon moves the later ribbons.
bool testEvoxRibbons() {
	return withParticleSystem(R"(
import "core:particles"
import "core:vec3"
import "core:vec4"

struct P { i : f32; r : f32; }

var rb = emitter(P, NoInput, BuiltinRibbonOut, {
	.draw = ribbons("", 3, 4, 2),
	.spawn = { 3, 10.0, 0.0 }, // 3 points in a new ribbon, 10 per second in each
	.emit = fn(p : *P, input : NoInput, ctx : *Context) : void {
		p.i = ctx.emit_index as f32;
		p.r = ctx.ribbon_index as f32;
	},
	.update = fn(p : *P, ctx : *Context) : bool { return true; },
	.output = fn(p : *const P, o : *BuiltinRibbonOut, ctx : *Context) : void {
		o.position = { p.i, p.r, ctx.ribbon_index as f32 };
		o.scale = 0.0;
		o.color = { 0.0, 0.0, 0.0, 0.0 };
		o.emission = 0.0;
	},
});
)", [](ParticleSystemResource& resource, ParticleSystem& system, Engine& engine) {
		const ParticleSystemResource::Emitter& res_emitter = resource.getEmitters()[0];
		ASSERT_EQ(3u, res_emitter.max_ribbons);
		ASSERT_EQ(4u, res_emitter.max_ribbon_length);
		ASSERT_EQ(36u, res_emitter.vertex_stride);
		const ParticleSystem::Emitter& emitter = system.getEmitter(0);

		// 2 ribbons with 3 points, then 2 more points each: 5 in a ring of 4, the first point is replaced
		system.update(0.25f, engine.getPageAllocator());
		ASSERT_EQ(2, emitter.ribbons.size());
		ASSERT_EQ(4u, emitter.ribbons[0].length);
		ASSERT_EQ(1u, emitter.ribbons[0].offset);
		ASSERT_EQ(8u, emitter.particles_count);

		float out[12 * RIBBON_OUT_FLOATS] = {};
		emitter.fillInstanceData(out, engine.getPageAllocator());
		for (u32 r = 0; r < 2; ++r) {
			for (u32 i = 0; i < 4; ++i) {
				const float* point = out + (r * 4 + i) * RIBBON_OUT_FLOATS;
				ASSERT_EQ(float(i + 1), point[0]); // emit_index, oldest first
				ASSERT_EQ(float(r), point[1]); // ribbon_index in emit
				ASSERT_EQ(float(r), point[2]); // ribbon_index in output
			}
		}

		// only one more fits, its first 3 points
		system.emitRibbons(0, 5);
		ASSERT_EQ(3, emitter.ribbons.size());
		ASSERT_EQ(3u, emitter.ribbons[2].length);
		ASSERT_EQ(11u, emitter.particles_count);

		// the ribbons after the killed one move down with their points
		system.killRibbon(0, 0);
		ASSERT_EQ(2, emitter.ribbons.size());
		ASSERT_EQ(7u, emitter.particles_count);
		emitter.fillInstanceData(out, engine.getPageAllocator());
		for (u32 i = 0; i < 4; ++i) {
			ASSERT_EQ(float(i + 1), out[i * RIBBON_OUT_FLOATS + 0]);
			ASSERT_EQ(1.f, out[i * RIBBON_OUT_FLOATS + 1]);
		}
		for (u32 i = 0; i < 3; ++i) {
			ASSERT_EQ(float(i), out[(4 + i) * RIBBON_OUT_FLOATS + 0]);
			ASSERT_EQ(2.f, out[(4 + i) * RIBBON_OUT_FLOATS + 1]);
		}
		return true;
	});
}

// A ribbon shortens from its tail: a point expires only together with all older ones.
bool testEvoxRibbonTailExpiry() {
	return withParticleSystem(R"(
import "core:particles"
import "core:vec3"
import "core:vec4"

struct P { i : f32; age : f32; }

var rb = emitter(P, NoInput, BuiltinRibbonOut, {
	.draw = ribbons("", 1, 8, 1),
	.spawn = burst(4),
	.emit = fn(p : *P, input : NoInput, ctx : *Context) : void {
		p.i = ctx.emit_index as f32;
		p.age = 0.0;
	},
	.update = fn(p : *P, ctx : *Context) : bool {
		p.age += ctx.time_delta;
		// point 2 dies first, but point 1 is older and alive
		if p.i == 0.0 { return p.age < 0.25; }
		if p.i == 2.0 { return p.age < 0.15; }
		return p.age < 0.6;
	},
	.output = fn(p : *const P, o : *BuiltinRibbonOut, ctx : *Context) : void {
		o.position = { p.i, 0.0, 0.0 };
		o.scale = 0.0;
		o.color = { 0.0, 0.0, 0.0, 0.0 };
		o.emission = 0.0;
	},
});
)", [](ParticleSystemResource&, ParticleSystem& system, Engine& engine) {
		const ParticleSystem::Emitter& emitter = system.getEmitter(0);
		system.update(0.3f, engine.getPageAllocator());
		ASSERT_EQ(3u, emitter.ribbons[0].length);
		ASSERT_EQ(1u, emitter.ribbons[0].offset);
		ASSERT_EQ(3u, emitter.particles_count);

		float out[3 * RIBBON_OUT_FLOATS] = {};
		emitter.fillInstanceData(out, engine.getPageAllocator());
		ASSERT_EQ(1.f, out[0]);
		ASSERT_EQ(2.f, out[RIBBON_OUT_FLOATS]); // expired, but in the middle
		ASSERT_EQ(3.f, out[2 * RIBBON_OUT_FLOATS]);

		system.update(0.4f, engine.getPageAllocator());
		ASSERT_EQ(0u, emitter.ribbons[0].length);
		ASSERT_EQ(0u, emitter.particles_count);
		ASSERT_EQ(1, emitter.ribbons.size()); // an empty ribbon stays
		return true;
	});
}

// emit() from a ribbon adds a point to the same ribbon of the target; from sprites it is an error. An emitter with an
// input does not spawn on its own.
bool testEvoxRibbonEmit() {
	return withParticleSystem(R"(
import "core:particles"
import "core:vec3"
import "core:vec4"

struct Trail { x : f32; r : f32; }
struct TrailInput { x : f32; }

var trail = emitter(Trail, TrailInput, BuiltinRibbonOut, {
	.draw = ribbons("", 2, 8, 0),
	.spawn = rate(10.0),
	.emit = fn(p : *Trail, input : TrailInput, ctx : *Context) : void {
		p.x = input.x;
		p.r = ctx.ribbon_index as f32;
	},
	.update = fn(p : *Trail, ctx : *Context) : bool { return true; },
	.output = fn(p : *const Trail, o : *BuiltinRibbonOut, ctx : *Context) : void {
		o.position = { p.x, p.r, 0.0 };
		o.scale = 0.0;
		o.color = { 0.0, 0.0, 0.0, 0.0 };
		o.emission = 0.0;
	},
});

struct Head { t : f32; }

var heads = emitter(Head, NoInput, BuiltinRibbonOut, {
	.draw = ribbons("", 2, 2, 2),
	.spawn = burst(1),
	.emit = fn(p : *Head, input : NoInput, ctx : *Context) : void { p.t = 0.0; },
	.update = fn(p : *Head, ctx : *Context) : bool {
		ctx.emit(trail, TrailInput { (ctx.ribbon_index as f32) * 10.0 + 1.0 });
		return true;
	},
	.output = fn(p : *const Head, o : *BuiltinRibbonOut, ctx : *Context) : void {
		o.position = { 0.0, 0.0, 0.0 };
		o.scale = 0.0;
		o.color = { 0.0, 0.0, 0.0, 0.0 };
		o.emission = 0.0;
	},
});

struct Sprite { t : f32; }

var sprites = emitter(Sprite, NoInput, BuiltinOut, {
	.draw = material(""),
	.spawn = burst(1),
	.emit = fn(p : *Sprite, input : NoInput, ctx : *Context) : void { p.t = 0.0; },
	.update = fn(p : *Sprite, ctx : *Context) : bool {
		ctx.emit(trail, TrailInput { 100.0 });
		return true;
	},
	.output = fn(p : *const Sprite, o : *BuiltinOut, ctx : *Context) : void { o.* = zero; },
});
)", [](ParticleSystemResource&, ParticleSystem& system, Engine& engine) {
		const ParticleSystem::Emitter& trail = system.getEmitter(0);
		system.emitRibbons(0, 2);
		ASSERT_EQ(2, trail.ribbons.size());
		ASSERT_EQ(0u, trail.particles_count);

		// heads emit one point into their ribbon of the trail; rate() of the trail has no input to emit with, and
		// the sprite's emit() into the trail is refused
		system.update(0.25f, engine.getPageAllocator());
		ASSERT_EQ(1u, trail.ribbons[0].length);
		ASSERT_EQ(1u, trail.ribbons[1].length);
		ASSERT_EQ(2u, trail.particles_count);

		float out[2 * RIBBON_OUT_FLOATS] = {};
		trail.fillInstanceData(out, engine.getPageAllocator());
		ASSERT_EQ(1.f, out[0]);
		ASSERT_EQ(0.f, out[1]);
		ASSERT_EQ(11.f, out[RIBBON_OUT_FLOATS]);
		ASSERT_EQ(1.f, out[RIBBON_OUT_FLOATS + 1]);
		return true;
	});
}

// What the particle scripts and graphs had besides the basics: particles emitted in one frame are emit_time_step apart
// in total_time, curve() and gradient(), the entity's spline and mesh, tube ribbons.
bool testEvoxParticleFeatures() {
	return withParticleSystem(R"(
import "core:particles"
import "core:vec3"
import "core:vec4"

struct P { t : f32; }

fn zeroOut(o : *BuiltinOut) : void { o.* = zero; }

var timing = emitter(P, NoInput, BuiltinOut, {
	.draw = material(""),
	.spawn = rate(10.0),
	.emit = fn(p : *P, input : NoInput, ctx : *Context) : void { p.t = ctx.total_time; },
	.update = fn(p : *P, ctx : *Context) : bool { return true; },
	.output = fn(p : *const P, o : *BuiltinOut, ctx : *Context) : void {
		zeroOut(o);
		o.position = { p.t, 0.0, 0.0 };
	},
});

comptime keys : [3]f32 = [0.0, 1.0, 2.0];
comptime values : [3]f32 = [0.0, 10.0, 0.0];
comptime colors : [3]Vec4 = [{ 0.0, 0.0, 0.0, 0.0 }, { 1.0, 2.0, 3.0, 4.0 }, { 0.0, 0.0, 0.0, 0.0 }];

var curves = emitter(P, NoInput, BuiltinOut, {
	.draw = material(""),
	.spawn = burst(1),
	.emit = fn(p : *P, input : NoInput, ctx : *Context) : void {},
	.update = fn(p : *P, ctx : *Context) : bool { return true; },
	.output = fn(p : *const P, o : *BuiltinOut, ctx : *Context) : void {
		zeroOut(o);
		o.position = { curve(keys[:], values[:], 0.5), curve(keys[:], values[:], -1.0), curve(keys[:], values[:], 1.5) };
		o.color = gradient(keys[:], colors[:], 0.5);
		o.emission = curve(keys[:], values[:], 5.0);
	},
});

var world = emitter(P, NoInput, BuiltinOut, {
	.draw = material(""),
	.spawn = burst(1),
	.emit = fn(p : *P, input : NoInput, ctx : *Context) : void {},
	.update = fn(p : *P, ctx : *Context) : bool { return true; },
	.output = fn(p : *const P, o : *BuiltinOut, ctx : *Context) : void {
		zeroOut(o);
		o.position = ctx.spline(0.5);
		o.scale = ctx.meshVertexCount() as f32;
		o.color = { ctx.meshVertex(0).x, 0.0, 0.0, 0.0 };
	},
});

var tube = emitter(P, NoInput, BuiltinRibbonOut, {
	.draw = tubes("", 6, 1, 4, 0),
	.spawn = noSpawn(),
	.emit = fn(p : *P, input : NoInput, ctx : *Context) : void {},
	.update = fn(p : *P, ctx : *Context) : bool { return true; },
	.output = fn(p : *const P, o : *BuiltinRibbonOut, ctx : *Context) : void { o.* = zero; },
});
)", [](ParticleSystemResource& resource, ParticleSystem& system, Engine& engine) {
		ASSERT_EQ(6u, resource.getEmitters()[3].tube_segments);
		ASSERT_EQ(0u, resource.getEmitters()[0].tube_segments);

		// a spline component on the entity, the particles' entity has no model
		World& world = system.m_world;
		const EntityRef entity = *system.m_entity;
		world.createComponent(types::spline, entity);
		CoreModule* core_module = (CoreModule*)world.getModule(types::spline);
		Spline& spline = core_module->getSpline(entity);
		spline.points.clear();
		spline.points.push(Vec3(0, 0, 0));
		spline.points.push(Vec3(2, 0, 0));
		spline.points.push(Vec3(4, 0, 0));

		// 2 particles emitted in the first update, 0.1 apart
		system.update(0.25f, engine.getPageAllocator());
		float out[2 * OUT_FLOATS] = {};
		system.getEmitter(0).fillInstanceData(out, engine.getPageAllocator());
		ASSERT_EQ(2u, system.getEmitter(0).particles_count);
		auto near = [](float a, float b) { return a - b < 0.0001f && b - a < 0.0001f; };
		ASSERT_TRUE(near(out[0], 0.25f));
		ASSERT_TRUE(near(out[OUT_FLOATS], 0.35f));

		system.getEmitter(1).fillInstanceData(out, engine.getPageAllocator());
		ASSERT_EQ(5.f, out[0]);
		ASSERT_EQ(0.f, out[1]); // clamped to the first value
		ASSERT_EQ(5.f, out[2]);
		ASSERT_EQ(0.f, out[10]); // clamped to the last value
		ASSERT_EQ(0.5f, out[4]);
		ASSERT_EQ(2.f, out[7]);

		system.getEmitter(2).fillInstanceData(out, engine.getPageAllocator());
		ASSERT_EQ(2.f, out[0]); // the middle of the spline
		ASSERT_EQ(0.f, out[3]); // no mesh
		ASSERT_EQ(0.f, out[4]);
		return true;
	});
}

bool testEvoxParticleCompileError() {
	IAllocator& allocator = getGlobalAllocator();
	UniquePtr<FileSystem> disk = FileSystem::create(".", allocator);
	disk->mount(".", "");
	OutputMemoryStream compiled(allocator);
	String error(allocator);
	ASSERT_TRUE(!compileParticleEvox(*disk, Path("bad.ptx"), "import \"core:particles\"\nvar x = undefined_symbol;\n", compiled, error, allocator));
	ASSERT_TRUE(error.length() > 0);
	return true;
}

} // anonymous namespace

void runParticleEvoxTests() {
	RUN_TEST(testEvoxParticleEmitUpdateKill);
	RUN_TEST(testEvoxParticleGlobals);
	RUN_TEST(testEvoxParticleCustomOutput);
	RUN_TEST(testEvoxParticleOutputNotFloats);
	RUN_TEST(testEvoxRibbons);
	RUN_TEST(testEvoxRibbonTailExpiry);
	RUN_TEST(testEvoxRibbonEmit);
	RUN_TEST(testEvoxParticleFeatures);
	RUN_TEST(testEvoxParticleCompileError);
}
