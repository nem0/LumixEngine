#include "core/command_line_parser.h"
#include "core/debug.h"
#include "core/log.h"
#include "core/os.h"
#include "core/profiler.h"
#include "core/string.h"
#include "engine/engine.h"
#include "engine/input_system.h"
#include "engine/reflection.h"
#include "engine/world.h"
#include "imgui/imgui.h"
#include "evox/capi.h"
#include "evox/bytecode.h"
#include "evox/evox_module.h"
#include "renderer/evox_render.h"
#include "evox/evox_capi.gen.h"
#include "evox/evox_wrapper.h"
#include "renderer/render_module.h"
#include <float.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>

namespace Lumix::Evox {

template <> inline ExEntity readArg<ExEntity>(ex_call_frame& frame) {
	EX_ARG(frame, i32, entity_index);
	EX_ARG(frame, u32, entity_padding);
	EX_ARG(frame, World*, world);
	return ExEntity{entity_index, world};
}

void writeResult(ex_runtime*, ex_call_frame& frame, const ExEntity& value) {
	EX_RESULT(frame, value);
}

namespace {

using NativeFunctionMap = HashMap<NativeFunctionKey, ex_native_fn, NativeFunctionKeyHash>;
using NativeSignatureMap = HashMap<NativeFunctionKey, NativeFunctionSignature, NativeFunctionKeyHash>;

template <auto fn>
static void registerWrapped(NativeFunctionMap& functions, NativeSignatureMap& signatures, StringView unit, StringView name) {
	const NativeFunctionKey key{unit, name};
	functions.insert(key, &wrap<fn>);
	signatures.insert(key, NativeFunctionSignature{wrappedParamSize(fn), wrappedReturnSize(fn)});
}

static void panic(ex_call_frame& frame, const char* message) {
	*frame.panic = {message, (i64)strlen(message)};
}

// Validates an argument coming from a script. A failed check raises a script panic (visible in the log with the script's stack) and returns from the native
// function, so a stale entity or a NaN can never reach the engine. Never use it for engine invariants: that is what CHECK() from core/log.h is for.
#define SCRIPT_CHECK(frame, cond, message) do { if (!(cond)) { panic(frame, message); return; } } while (false)

static bool isFiniteF(float v) { return v == v && v - v == 0.0f; }
static bool isFiniteD(double v) { return v == v && v - v == 0.0; }
static bool isFiniteVec(double x, double y, double z) { return isFiniteD(x) && isFiniteD(y) && isFiniteD(z); }
// a rotation needs finite components and a length that can be normalized
static bool isValidQuat(float x, float y, float z, float w) {
	return isFiniteF(x) && isFiniteF(y) && isFiniteF(z) && isFiniteF(w) && x * x + y * y + z * z + w * w > 1e-12f;
}

enum class LoadRequestStatus : i32 { PENDING, SUCCESS, FAIL };

struct EvoxLoadRequest {
	World* world;
	LoadRequestStatus status = LoadRequestStatus::PENDING;
	char error[256] = {};

	void complete(Span<const u8> mem, bool success) {
		if (!success) {
			copyString(error, "Failed to read world");
			status = LoadRequestStatus::FAIL;
			return;
		}

		InputMemoryStream blob(mem);
		EntityMap entity_map(world->getAllocator());
		WorldVersion editor_version;
		if (!world->deserialize(blob, entity_map, editor_version)) {
			copyString(error, "Failed to deserialize world");
			status = LoadRequestStatus::FAIL;
			return;
		}
		status = LoadRequestStatus::SUCCESS;
	}
};

static void evox_world_load(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	EX_STRING_ARG(frame, path);
	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	if (path.length <= 0 || !path.begin) {
		panic(frame, "Invalid load path");
		return;
	}
	EvoxLoadRequest* request = LUMIX_NEW(world->getAllocator(), EvoxLoadRequest);
	request->world = world;
	Path file_path(StringView(path.begin, (u64)path.length));
	world->getEngine().getFileSystem().getContent(file_path, makeDelegate<&EvoxLoadRequest::complete>(request));
	EX_RESULT(frame, request);
}

static void evox_load_getStatus(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, EvoxLoadRequest*, request);
	if (!request) {
		panic(frame, "Invalid load request");
		return;
	}
	EX_RESULT(frame, (i32)request->status);
}

static void evox_load_getError(ex_runtime* runtime, ex_call_frame frame) {
	EX_ARG(frame, EvoxLoadRequest*, request);
	if (!request) {
		panic(frame, "Invalid load request");
		return;
	}
	const char* error = request->error;
	ex_result_string(runtime, &frame, ex_string_view{error, (i64)strlen(error)});
}

static void evox_load_destroy(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, EvoxLoadRequest*, request);
	if (!request) {
		panic(frame, "Invalid load request");
		return;
	}
	LUMIX_DELETE(request->world->getAllocator(), request);
}

// Matches core:procedural_geom.Vertex and shaders/procedural_geom.hlsl.
struct MeshVertex {
	Vec3 position;
	Vec2 uv;
	Vec3 normal;
	Vec3 tangent;
};
static_assert(sizeof(MeshVertex) == 44);
static_assert(offsetof(MeshVertex, uv) == 12);
static_assert(offsetof(MeshVertex, normal) == 20);
static_assert(offsetof(MeshVertex, tangent) == 32);

static void setMesh(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, i32, entity_index);
	EX_ARG(frame, u32, entity_padding);
	EX_ARG(frame, World*, world);
	EX_ARG(frame, ex_slice, vertices);
	EX_ARG(frame, ex_slice, indices);

	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	if (entity_index < 0 || !world->hasEntity(EntityRef{entity_index})
		|| !world->hasComponent(EntityRef{entity_index}, reflection::getComponentType("procedural_geom"))) {
		panic(frame, "Invalid procedural geometry entity");
		return;
	}
	if (!vertices.data || vertices.length <= 0 || vertices.length > 1'000'000
		|| !indices.data || indices.length <= 0 || indices.length > 3'000'000 || indices.length % 3 != 0) {
		panic(frame, "Invalid procedural mesh data");
		return;
	}
	const u32 vertex_count = u32(vertices.length);
	const u32* index_data = (const u32*)indices.data;
	for (i64 i = 0; i < indices.length; ++i) {
		if (index_data[i] >= vertex_count) {
			panic(frame, "Procedural mesh index out of bounds");
			return;
		}
	}
	RenderModule* renderer = (RenderModule*)world->getModule("renderer");
	if (!renderer) {
		panic(frame, "Renderer module not found");
		return;
	}
	VertexDecl decl;
	decl.addAttribute(0, 3, AttributeType::FLOAT, 0);
	decl.addAttribute(12, 2, AttributeType::FLOAT, 0);
	decl.addAttribute(20, 3, AttributeType::FLOAT, 0);
	decl.addAttribute(32, 3, AttributeType::FLOAT, 0);
	renderer->setProceduralGeometry(EntityRef{entity_index}
		, Span<const u8>(vertices.data, vertex_count * sizeof(MeshVertex))
		, decl
		, gpu::PrimitiveType::TRIANGLES
		, Span<const u8>(indices.data, u32(indices.length) * sizeof(u32))
		, gpu::DataType::U32);
	EX_RESULT(frame, u8(1));
}

static void logErrorString(ex_string_view v) {
	logError(StringView(v.begin, (u64)v.length));
}

static void logInfoString(ex_string_view v) {
	logInfo(StringView(v.begin, (u64)v.length));
}

// logFilePath(buffer : []u8) : i32
// copies the full path on disk of the engine log file into buffer, without a terminator, and returns its length; -1 if there is no log file or it does not fit
static void evox_log_filePath(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, ex_slice, buffer);
	if (buffer.length < 0 || (buffer.length > 0 && !buffer.data)) {
		panic(frame, "Invalid buffer");
		return;
	}
	const char* path = getCrashReportLogPath();
	const i64 length = (i64)stringLength(path);
	if (length == 0 || length > buffer.length) {
		EX_RESULT(frame, i32(-1));
		return;
	}
	memcpy(buffer.data, path, (size_t)length);
	EX_RESULT(frame, (i32)length);
}

// profiler blocks and counters opened by scripts. Names are evox string literals (cstr): static and NUL-terminated, so the profiler can keep the pointer.
static u32 s_script_open_blocks = 0;

static void profilerBegin(const char* name) {
	profiler::beginBlock(name);
	++s_script_open_blocks;
}

static void profilerEnd() {
	if (s_script_open_blocks == 0) {
		logError("profiler.endBlock without profiler.beginBlock");
		return;
	}
	--s_script_open_blocks;
	profiler::endBlock();
}

static void profilerCounter(const char* name, float value) {
	u32 counter = profiler::getCounterHandle(name);
	if (counter == profiler::INVALID_COUNTER) counter = profiler::createCounter(name, 0);
	profiler::pushCounter(counter, value);
}

static void inputGetInput(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, Engine*, engine);
	if (!engine) {
		panic(frame, "Invalid engine");
		return;
	}
	EX_RESULT(frame, &engine->getInputSystem());
}

static void inputGetEventCount(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, InputSystem*, input);
	if (!input) {
		panic(frame, "Invalid input system");
		return;
	}
	EX_RESULT(frame, (i32)input->getEvents().length());
}

static void inputGetEvent(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, InputSystem*, input);
	EX_ARG(frame, i32, idx);
	if (!input) {
		panic(frame, "Invalid input system");
		return;
	}
	if (idx < 0 || (u32)idx >= input->getEvents().length()) {
		panic(frame, "Invalid input event index");
		return;
	}
	const InputSystem::Event& event = input->getEvents()[idx];
	EX_RESULT(frame, (i32)event.type);
	EX_RESULT(frame, (i32)event.device->type);
	EX_RESULT(frame, (i32)event.device->index);

	switch (event.type) {
		case InputEventType::BUTTON:
			EX_RESULT(frame, (i32)event.data.button.key_id);
			EX_RESULT(frame, event.data.button.down);
			EX_RESULT(frame, event.data.button.is_repeat);
			EX_RESULT(frame, event.data.button.x);
			EX_RESULT(frame, event.data.button.y);
			break;
		case InputEventType::KEYBOARD:
			EX_RESULT(frame, (u8)event.data.keyboard.keycode);
			EX_RESULT(frame, event.data.keyboard.down);
			EX_RESULT(frame, event.data.keyboard.is_repeat);
			break;
		case InputEventType::MOUSE_BUTTON:
			EX_RESULT(frame, (i32)event.data.mouse_button.button);
			EX_RESULT(frame, event.data.mouse_button.down);
			EX_RESULT(frame, event.data.mouse_button.x);
			EX_RESULT(frame, event.data.mouse_button.y);
			break;
		case InputEventType::AXIS:
			EX_RESULT(frame, event.data.axis.x);
			EX_RESULT(frame, event.data.axis.y);
			EX_RESULT(frame, event.data.axis.x_abs);
			EX_RESULT(frame, event.data.axis.y_abs);
			EX_RESULT(frame, (i32)event.data.axis.axis);
			break;
		case InputEventType::MOUSE_WHEEL:
			EX_RESULT(frame, event.data.mouse_wheel.x);
			EX_RESULT(frame, event.data.mouse_wheel.y);
			break;
		case InputEventType::TEXT_INPUT: EX_RESULT(frame, (i32)event.data.text.utf8); break;
		case InputEventType::DEVICE_ADDED:
		case InputEventType::DEVICE_REMOVED: break;
	}
}

static bool imguiBegin(ex_string_view sv) {
	StaticString<256> title(StringView{sv.begin, (u64)sv.length});
	return ImGui::Begin(title);
}

static void imguiEnd() {
	ImGui::End();
}

static void imguiTextUnformatted(ex_string_view sv) {
	ImGui::TextUnformatted(sv.begin, sv.begin + sv.length);
}

static bool imguiButton(ex_string_view sv) {
	StaticString<256> label(StringView{sv.begin, (u64)sv.length});
	return ImGui::Button(label);
}

static bool imguiCheckbox(ex_string_view sv, bool value) {
	StaticString<256> label(StringView{sv.begin, (u64)sv.length});
	ImGui::Checkbox(label, &value);
	return value;
}

static bool imguiRadioButton(ex_string_view sv, bool active) {
	StaticString<256> label(StringView{sv.begin, (u64)sv.length});
	return ImGui::RadioButton(label, active);
}

static float imguiDragFloat(ex_string_view sv, float value, float speed, float min, float max) {
	StaticString<256> label(StringView{sv.begin, (u64)sv.length});
	ImGui::DragFloat(label, &value, speed, min, max);
	return value;
}

static i32 imguiDragInt(ex_string_view sv, i32 value, i32 min, i32 max) {
	StaticString<256> label(StringView{sv.begin, (u64)sv.length});
	ImGui::DragInt(label, &value, 1, min, max);
	return value;
}

static bool imguiBeginMenu(ex_string_view sv) {
	StaticString<256> label(StringView{sv.begin, (u64)sv.length});
	return ImGui::BeginMenu(label);
}

static void imguiEndMenu() {
	ImGui::EndMenu();
}

static void imguiSameLine() {
	ImGui::SameLine();
}

static void imguiSeparator() {
	ImGui::Separator();
}

static void evox_world_createEntity(ex_runtime* runtime, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	SCRIPT_CHECK(frame, world, "Invalid world");
	writeResult(runtime, frame, ExEntity(world->createEntity({0, 0, 0}, Quat::IDENTITY).index, world));
}

static bool evox_world_hasEntity(World* world, ExEntity entity) {
	return world && entity.world == world && entity.index >= 0 && world->hasEntity(EntityRef{entity.index});
}

static void evox_world_destroyEntity(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	const ExEntity entity = readArg<ExEntity>(frame);
	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	if (!evox_world_hasEntity(world, entity)) {
		panic(frame, "Invalid entity for world");
		return;
	}
	world->destroyEntity(EntityRef{entity.index});
}

static void evox_world_findByName(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	char name[128];
	EX_STRING_ARG(frame, name_sv);
	const i64 name_len = name_sv.length;
	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	if (name_len < 0 || name_len >= sizeof(name) || (name_len > 0 && !name_sv.begin)) {
		panic(frame, "Invalid entity name");
		return;
	}
	if (name_len > 0) memcpy(name, name_sv.begin, name_len);
	name[name_len] = '\0';
	const EntityPtr entity = world->findByName(INVALID_ENTITY, name);
	if (!entity.isValid()) {
		EX_RESULT(frame, u8(0));
		EX_RESULT(frame, ExEntity(i32(0), nullptr));
		return;
	}
	EX_RESULT(frame, u8(1));
	EX_RESULT(frame, ExEntity(entity.index, world));
}

static void evox_world_getFirstEntity(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	const EntityPtr entity = world->getFirstEntity();
	if (!entity.isValid()) {
		EX_RESULT(frame, u8(0));
		EX_RESULT(frame, ExEntity(i32(0), nullptr));
		return;
	}
	EX_RESULT(frame, u8(1));
	EX_RESULT(frame, ExEntity(entity.index, world));
}

static void evox_world_getNextEntity(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	const ExEntity entity = readArg<ExEntity>(frame);
	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	if (!evox_world_hasEntity(world, entity)) {
		panic(frame, "Invalid entity for world");
		return;
	}
	const EntityPtr next = world->getNextEntity(EntityRef{entity.index});
	if (!next.isValid()) {
		EX_RESULT(frame, u8(0));
		EX_RESULT(frame, ExEntity(i32(0), nullptr));
		return;
	}
	EX_RESULT(frame, u8(1));
	EX_RESULT(frame, ExEntity(next.index, world));
}

static void evox_world_getPartitionCount(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	EX_RESULT(frame, (i32)world->getPartitions().size());
}

static void evox_world_getPartitionHandle(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	EX_ARG(frame, i32, index);
	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	if (index < 0 || index >= world->getPartitions().size()) {
		panic(frame, "Invalid partition index");
		return;
	}
	EX_RESULT(frame, u32(world->getPartitions()[index].handle));
}

static void evox_world_getActivePartition(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	EX_RESULT(frame, u32(world->getActivePartition()));
}

static void evox_world_createPartition(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	EX_STRING_ARG(frame, name_sv);
	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	if (name_sv.length < 0 || name_sv.length >= 64 || (name_sv.length > 0 && !name_sv.begin)) {
		panic(frame, "Invalid partition name");
		return;
	}
	char name[64];
	if (name_sv.length > 0) memcpy(name, name_sv.begin, name_sv.length);
	name[name_sv.length] = '\0';
	EX_RESULT(frame, u32(world->createPartition(name)));
}

static void evox_world_setActivePartition(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	EX_ARG(frame, u32, handle);
	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	for (const World::Partition& partition : world->getPartitions()) {
		if (partition.handle == handle) {
			world->setActivePartition(World::PartitionHandle(handle));
			return;
		}
	}
	panic(frame, "Partition not found");
}

static void evox_world_destroyPartition(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	EX_ARG(frame, u32, handle);
	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	for (const World::Partition& partition : world->getPartitions()) {
		if (partition.handle == handle) {
			world->destroyPartition(World::PartitionHandle(handle));
			return;
		}
	}
	panic(frame, "Partition not found");
}

static void evox_world_getPartitionName(ex_runtime* runtime, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	EX_ARG(frame, u32, handle);
	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	for (const World::Partition& partition : world->getPartitions()) {
		if (partition.handle == handle) {
			ex_result_string(runtime, &frame, ex_string_view{partition.name, (i64)strlen(partition.name)});
			return;
		}
	}
	panic(frame, "Partition not found");
}

static void evox_world_getEvoxDataRaw(ex_runtime*, ex_call_frame frame) {
	EX_ARG(frame, World*, world);
	EX_ARG(frame, u32, type_index);

	if (!world) {
		panic(frame, "Invalid world");
		return;
	}
	EvoxModule* module = static_cast<EvoxModule*>(world->getModule(reflection::getComponentType("evox")));
	if (!module) {
		panic(frame, "Evox module not found");
		return;
	}
	const Span<const ex_type*> types = module->getEvoxDataTypes();
	if (types.size() == 0) {
		panic(frame, "Evox module has no data types");
		return;
	}
	const ex_type* type = ex_bytecode_type(types[0]->bytecode, type_index);
	if (!type) {
		panic(frame, "Invalid Evox data type");
		return;
	}

	const ex_string_view name = ex_type_get_name(type);
	StaticString<256> type_name(StringView{name.begin, (u64)name.length});
	const Span<const u8> data = module->getEvoxData(type_name);
	const ex_slice result = {const_cast<u8*>(data.begin()), data.length()};
	EX_RESULT(frame, result);
}

static bool evox_entity_isValid(ExEntity entity) {
	return entity.world && entity.index >= 0 && entity.world->hasEntity(EntityRef{entity.index});
}

static void evox_entity_findChildByName(ex_runtime*, ex_call_frame frame) {
	const ExEntity parent = readArg<ExEntity>(frame);
	char name[128];
	EX_STRING_ARG(frame, name_sv);
	const i64 name_len = name_sv.length;
	if (!evox_entity_isValid(parent)) {
		panic(frame, "Invalid parent entity");
		return;
	}
	if (name_len < 0 || name_len >= sizeof(name) || (name_len > 0 && !name_sv.begin)) {
		panic(frame, "Invalid child name");
		return;
	}
	if (name_len > 0) memcpy(name, name_sv.begin, name_len);
	name[name_len] = '\0';
	const EntityPtr entity = parent.world->findByName(EntityPtr{parent.index}, name);
	if (!entity.isValid()) {
		EX_RESULT(frame, u8(0));
		EX_RESULT(frame, ExEntity(i32(0), nullptr));
		return;
	}
	EX_RESULT(frame, u8(1));
	EX_RESULT(frame, ExEntity(entity.index, parent.world));
}

static void evox_entity_getFirstChild(ex_runtime*, ex_call_frame frame) {
	const ExEntity parent = readArg<ExEntity>(frame);
	if (!evox_entity_isValid(parent)) {
		panic(frame, "Invalid parent entity");
		return;
	}
	const EntityPtr entity = parent.world->getFirstChild(EntityRef{parent.index});
	if (!entity.isValid()) {
		EX_RESULT(frame, u8(0));
		EX_RESULT(frame, ExEntity(i32(0), nullptr));
		return;
	}
	EX_RESULT(frame, u8(1));
	EX_RESULT(frame, ExEntity(entity.index, parent.world));
}

static void evox_entity_getNextSibling(ex_runtime*, ex_call_frame frame) {
	const ExEntity entity = readArg<ExEntity>(frame);
	if (!evox_entity_isValid(entity)) {
		panic(frame, "Invalid entity");
		return;
	}
	const EntityPtr sibling = entity.world->getNextSibling(EntityRef{entity.index});
	if (!sibling.isValid()) {
		EX_RESULT(frame, u8(0));
		EX_RESULT(frame, ExEntity(i32(0), nullptr));
		return;
	}
	EX_RESULT(frame, u8(1));
	EX_RESULT(frame, ExEntity(sibling.index, entity.world));
}

static void evox_entity_getParent(ex_runtime*, ex_call_frame frame) {
	const ExEntity entity = readArg<ExEntity>(frame);
	if (!evox_entity_isValid(entity)) {
		panic(frame, "Invalid entity");
		return;
	}
	const EntityPtr parent = entity.world->getParent(EntityRef{entity.index});
	if (!parent.isValid()) {
		EX_RESULT(frame, u8(0));
		EX_RESULT(frame, ExEntity(i32(0), nullptr));
		return;
	}
	EX_RESULT(frame, u8(1));
	EX_RESULT(frame, ExEntity(parent.index, entity.world));
}

static void evox_entity_setParent(ex_runtime*, ex_call_frame frame) {
	const ExEntity child = readArg<ExEntity>(frame);
	EX_ARG(frame, u8, has_parent);
	const ExEntity parent = readArg<ExEntity>(frame);
	if (!evox_entity_isValid(child) || (has_parent && (!evox_entity_isValid(parent) || parent.world != child.world))) {
		panic(frame, "Invalid hierarchy entity");
		return;
	}
	if (has_parent && (parent.index == child.index || child.world->isDescendant(EntityRef{child.index}, EntityRef{parent.index}))) {
		panic(frame, "Hierarchy can not contain a cycle");
		return;
	}
	child.world->setParent(has_parent ? EntityPtr{parent.index} : INVALID_ENTITY, EntityRef{child.index});
}

static void evox_entity_setTransform(ex_runtime*, ex_call_frame frame) {
	const ExEntity entity = readArg<ExEntity>(frame);
	const double x = readArg<double>(frame), y = readArg<double>(frame), z = readArg<double>(frame);
	const float qx = readArg<float>(frame), qy = readArg<float>(frame), qz = readArg<float>(frame), qw = readArg<float>(frame);
	SCRIPT_CHECK(frame, evox_entity_isValid(entity), "Invalid entity");
	SCRIPT_CHECK(frame, isFiniteVec(x, y, z), "Invalid entity position");
	SCRIPT_CHECK(frame, isValidQuat(qx, qy, qz, qw), "Invalid entity rotation");
	entity.world->setTransform(EntityRef{entity.index}, RigidTransform(DVec3(x, y, z), Quat(qx, qy, qz, qw)));
}

static void evox_entity_setLocalTransform(ex_runtime*, ex_call_frame frame) {
	const ExEntity entity = readArg<ExEntity>(frame);
	const double x = readArg<double>(frame), y = readArg<double>(frame), z = readArg<double>(frame);
	const float qx = readArg<float>(frame), qy = readArg<float>(frame), qz = readArg<float>(frame), qw = readArg<float>(frame);
	SCRIPT_CHECK(frame, evox_entity_isValid(entity), "Invalid entity");
	SCRIPT_CHECK(frame, isFiniteVec(x, y, z), "Invalid entity position");
	SCRIPT_CHECK(frame, isValidQuat(qx, qy, qz, qw), "Invalid entity rotation");
	const EntityRef ref{entity.index};
	entity.world->setLocalTransform(ref, Transform(DVec3(x, y, z), Quat(qx, qy, qz, qw), entity.world->getLocalScale(ref)));
}

static void evox_entity_destroy(ex_runtime*, ex_call_frame frame) {
	const ExEntity entity = readArg<ExEntity>(frame);
	SCRIPT_CHECK(frame, evox_entity_isValid(entity), "Invalid entity");
	entity.world->destroyEntity(EntityRef{entity.index});
}

static void evox_entity_getName(ex_runtime*, ex_call_frame frame) {
	const ExEntity entity = readArg<ExEntity>(frame);
	if (!evox_entity_isValid(entity)) {
		panic(frame, "Invalid entity");
		return;
	}
	const char* name = entity.world->getEntityName(EntityRef{entity.index});
	const ex_slice result = {(u8*)name, (i64)strlen(name)};
	EX_RESULT(frame, result);
}

static void evox_entity_setName(ex_runtime*, ex_call_frame frame) {
	const ExEntity entity = readArg<ExEntity>(frame);
	EX_STRING_ARG(frame, name);
	if (!evox_entity_isValid(entity)) {
		panic(frame, "Invalid entity");
		return;
	}
	if (name.length < 0 || (name.length > 0 && !name.begin)) {
		panic(frame, "Invalid entity name");
		return;
	}
	entity.world->setEntityName(EntityRef{entity.index}, StringView{name.begin, (u64)name.length});
}

static void evox_entity_setPosition(ex_runtime*, ex_call_frame frame) {
	const ExEntity entity = readArg<ExEntity>(frame);
	const double x = readArg<double>(frame), y = readArg<double>(frame), z = readArg<double>(frame);
	SCRIPT_CHECK(frame, evox_entity_isValid(entity), "Invalid entity");
	SCRIPT_CHECK(frame, isFiniteVec(x, y, z), "Invalid entity position");
	entity.world->setPosition(EntityRef{entity.index}, DVec3(x, y, z));
}

static void evox_entity_getPosition(ex_runtime* runtime, ex_call_frame frame) {
	const ExEntity entity = readArg<ExEntity>(frame);
	SCRIPT_CHECK(frame, evox_entity_isValid(entity), "Invalid entity");
	writeResult(runtime, frame, entity.world->getPosition(EntityRef{entity.index}));
}

static void evox_entity_setRotation(ex_runtime*, ex_call_frame frame) {
	const ExEntity entity = readArg<ExEntity>(frame);
	const float x = readArg<float>(frame), y = readArg<float>(frame), z = readArg<float>(frame), w = readArg<float>(frame);
	SCRIPT_CHECK(frame, evox_entity_isValid(entity), "Invalid entity");
	SCRIPT_CHECK(frame, isValidQuat(x, y, z, w), "Invalid entity rotation");
	entity.world->setRotation(EntityRef{entity.index}, Quat(x, y, z, w));
}

static void evox_entity_getRotation(ex_runtime* runtime, ex_call_frame frame) {
	const ExEntity entity = readArg<ExEntity>(frame);
	SCRIPT_CHECK(frame, evox_entity_isValid(entity), "Invalid entity");
	writeResult(runtime, frame, entity.world->getRotation(EntityRef{entity.index}));
}

static void evox_entity_setScale(ex_runtime*, ex_call_frame frame) {
	const ExEntity entity = readArg<ExEntity>(frame);
	const float x = readArg<float>(frame), y = readArg<float>(frame), z = readArg<float>(frame);
	SCRIPT_CHECK(frame, evox_entity_isValid(entity), "Invalid entity");
	SCRIPT_CHECK(frame, isFiniteF(x) && isFiniteF(y) && isFiniteF(z), "Invalid entity scale");
	entity.world->setScale(EntityRef{entity.index}, Vec3(x, y, z));
}

static void evox_entity_getScale(ex_runtime* runtime, ex_call_frame frame) {
	const ExEntity entity = readArg<ExEntity>(frame);
	SCRIPT_CHECK(frame, evox_entity_isValid(entity), "Invalid entity");
	writeResult(runtime, frame, entity.world->getScale(EntityRef{entity.index}));
}

// core:savedgames
// Scripts pass a path relative to the saved games directory ("my_game/save.dat"). Absolute paths, ".." and
// backslashes are rejected, so a script can't leave that directory.
static bool getStoragePath(ex_string_view relative, Span<char> out) {
	if (!relative.begin || relative.length <= 0 || relative.length > 200) return false;
	if (relative.begin[0] == '/') return false;
	for (i64 i = 0; i < relative.length; ++i) {
		const char c = relative.begin[i];
		if (c < 32 || c == '\\' || c == ':') return false;
		if (c == '.' && i + 1 < relative.length && relative.begin[i + 1] == '.') return false;
	}

	char base[MAX_PATH];
	if (!os::getSavedGamesDir(Span(base))) return false;
	StaticString<MAX_PATH + 256> path(base, "/", StringView(relative.begin, (u64)relative.length));
	if ((i64)stringLength(path) >= (i64)out.length()) return false;
	copyString(out, path);
	return true;
}

// writeBlob(path : []const u8, data : []const u8) : bool
// writes to a temporary file first, so a failed write keeps the previous file
static bool evox_storage_writeBlob(ex_string_view relative, ex_slice data) {
	if (data.length < 0 || (data.length > 0 && !data.data)) return false;

	char path[MAX_PATH + 256];
	if (!getStoragePath(relative, Span(path))) return false;

	// create the directory the file goes into
	char dir[MAX_PATH + 256];
	copyString(dir, path);
	char* slash = nullptr;
	for (char* c = dir; *c; ++c) {
		if (*c == '/' || *c == '\\') slash = c;
	}
	if (slash) {
		*slash = 0;
		if (!os::makePath(dir)) logError("Failed to create ", dir);
	}

	StaticString<MAX_PATH + 262> tmp_path(path, ".tmp");
	os::OutputFile file;
	bool success = file.open(tmp_path);
	success = success && file.write(data.data, (u64)data.length);
	file.close();
	success = success && !file.isError();
	if (success) {
		if (os::fileExists(path)) os::deleteFile(path);
		success = os::moveFile(tmp_path, path);
	}
	else {
		os::deleteFile(tmp_path);
	}
	return success;
}

// readBlob(path : []const u8, buffer : []u8) : i32
// returns the size of the file or -1, copies at most buffer.length bytes
static void evox_storage_readBlob(ex_runtime*, ex_call_frame frame) {
	EX_STRING_ARG(frame, relative);
	EX_ARG(frame, ex_slice, buffer);
	if (buffer.length < 0 || (buffer.length > 0 && !buffer.data)) {
		panic(frame, "Invalid buffer");
		return;
	}

	char path[MAX_PATH + 256];
	os::InputFile file;
	if (!getStoragePath(relative, Span(path)) || !file.open(path)) {
		EX_RESULT(frame, i32(-1));
		return;
	}
	const u64 size = file.size();
	if (size > 0x7fffFFFF) {
		file.close();
		EX_RESULT(frame, i32(-1));
		return;
	}
	const u64 to_read = minimum(size, (u64)buffer.length);
	const bool success = to_read == 0 || file.read(buffer.data, to_read);
	file.close();
	EX_RESULT(frame, success ? (i32)size : i32(-1));
}

// fullpath(relative : []const u8, buffer : []u8) : i32
// copies the full path on disk of a storage file (the saved games directory and the relative path) into buffer, without a terminator, and returns its length, -1 if the path is invalid or does not fit
static void evox_storage_fullpath(ex_runtime*, ex_call_frame frame) {
	EX_STRING_ARG(frame, relative);
	EX_ARG(frame, ex_slice, buffer);
	if (buffer.length < 0 || (buffer.length > 0 && !buffer.data)) {
		panic(frame, "Invalid buffer");
		return;
	}

	char path[MAX_PATH + 256];
	if (!getStoragePath(relative, Span(path))) {
		EX_RESULT(frame, i32(-1));
		return;
	}
	const i64 length = (i64)stringLength(path);
	if (length > buffer.length) {
		EX_RESULT(frame, i32(-1));
		return;
	}
	memcpy(buffer.data, path, (size_t)length);
	EX_RESULT(frame, (i32)length);
}

static i32 evox_storage_size(ex_string_view relative) {
	char path[MAX_PATH + 256];
	os::InputFile file;
	if (!getStoragePath(relative, Span(path)) || !file.open(path)) return -1;
	const u64 size = file.size();
	file.close();
	return size > 0x7fffFFFF ? -1 : (i32)size;
}

static bool evox_storage_exists(ex_string_view relative) {
	char path[MAX_PATH + 256];
	return getStoragePath(relative, Span(path)) && os::fileExists(path);
}

static bool evox_storage_remove(ex_string_view relative) {
	char path[MAX_PATH + 256];
	return getStoragePath(relative, Span(path)) && os::deleteFile(path);
}

static bool evox_sentry_sendFeedback(ex_string_view message, ex_string_view email, ex_slice attachment_paths) {
	const u32 MAX_ATTACHMENTS = 8;
	if (attachment_paths.length < 0 || attachment_paths.length > MAX_ATTACHMENTS || (!attachment_paths.data && attachment_paths.length > 0)) {
		logError("Feedback: invalid attachment list");
		return false;
	}
	// []const []const u8 is an array of {begin, length}, same layout as ex_string_view
	const ex_string_view* paths = (const ex_string_view*)attachment_paths.data;
	StringView views[MAX_ATTACHMENTS];
	for (i64 i = 0; i < attachment_paths.length; ++i) {
		views[i] = StringView(paths[i].begin, (u64)paths[i].length);
	}
	return sendFeedback(getGlobalAllocator()
		, StringView(message.begin, (u64)message.length)
		, StringView(email.begin, (u64)email.length)
		, Span<const StringView>(views, (u32)attachment_paths.length));
}

// core:commandline and core:profiler, used by benchmark scripts (demo/scripts/bench.evox)

// copies the `index`-th token after `flag` on the command line (index 0 is the flag itself), false if there is none
static bool getCommandLineToken(ex_string_view flag, u32 index, Span<char> out) {
	char flag_str[128];
	if (flag.length < 0 || (u64)flag.length >= sizeof(flag_str)) return false;
	memcpy(flag_str, flag.begin, (size_t)flag.length);
	flag_str[flag.length] = 0;

	char cmd_line[4096];
	if (!os::getCommandLine(Span(cmd_line))) return false;
	CommandLineParser parser(cmd_line);
	while (parser.next()) {
		if (!parser.currentEquals(flag_str)) continue;
		for (u32 i = 0; i < index; ++i) {
			if (!parser.next()) return false;
		}
		parser.getCurrent(out.begin(), out.length());
		return true;
	}
	return false;
}

static bool evox_commandline_isFlagOn(ex_string_view flag) {
	char tmp[2];
	return getCommandLineToken(flag, 0, Span(tmp));
}

// the number after the flag, `default_value` if there is none
static double evox_commandline_flagNumber(ex_string_view flag, u32 index, double default_value) {
	char tmp[64];
	if (index == 0 || !getCommandLineToken(flag, index, Span(tmp))) return default_value;
	return atof(tmp);
}

// copies the token after the flag to the buffer, returns its length or -1 if there is none or it does not fit
static i32 evox_commandline_flagString(ex_string_view flag, ex_slice buffer) {
	char tmp[1024];
	if (!getCommandLineToken(flag, 1, Span(tmp))) return -1;
	const u64 len = strlen(tmp);
	if (buffer.length < 0 || len > (u64)buffer.length || (len > 0 && !buffer.data)) return -1;
	memcpy(buffer.data, tmp, (size_t)len);
	return (i32)len;
}

static u32 evox_profiler_gpuScopeCount() {
	return profiler::getGPUScopeStats(Span<profiler::GPUScopeStats>());
}

static bool getGPUScope(u32 index, profiler::GPUScopeStats& out) {
	profiler::GPUScopeStats stats[256];
	const u32 n = profiler::getGPUScopeStats(Span(stats));
	if (index >= n) return false;
	out = stats[index];
	return true;
}

static i32 copyToSlice(const char* value, ex_slice buffer) {
	const u64 len = strlen(value);
	if (buffer.length < 0 || len > (u64)buffer.length || (len > 0 && !buffer.data)) return -1;
	memcpy(buffer.data, value, (size_t)len);
	return (i32)len;
}

static i32 evox_profiler_gpuScopeName(u32 index, ex_slice buffer) {
	profiler::GPUScopeStats stats;
	return getGPUScope(index, stats) ? copyToSlice(stats.name, buffer) : -1;
}

// seconds, which: 0 average, 1 min, 2 max over the last (up to 100) samples of the scope, 0 if it has no samples
static float evox_profiler_gpuScopeTime(u32 index, u32 which) {
	profiler::GPUScopeStats stats;
	if (!getGPUScope(index, stats)) return 0;
	const float value = which == 0 ? stats.avg : which == 1 ? stats.min : stats.max;
	return value == value && value < FLT_MAX ? value : 0; // NaN and FLT_MAX mean no samples
}

static u32 evox_profiler_counterCount() {
	return profiler::getCounters(Span<profiler::Counter>());
}

static i32 evox_profiler_counterName(u32 index, ex_slice buffer) {
	profiler::Counter counters[256];
	const u32 n = minimum(profiler::getCounters(Span(counters)), (u32)lengthOf(counters));
	return index < n ? copyToSlice(counters[index].name, buffer) : -1;
}

static float evox_profiler_counterValue(u32 index) {
	profiler::Counter counters[256];
	const u32 n = minimum(profiler::getCounters(Span(counters)), (u32)lengthOf(counters));
	return index < n ? counters[index].last_value : 0;
}

void registerImguiModule(NativeFunctionMap& functions, NativeSignatureMap& signatures) {
	registerWrapped<imguiBegin>(functions, signatures, "core:imgui", "begin");
	registerWrapped<imguiTextUnformatted>(functions, signatures, "core:imgui", "textUnformatted");
	registerWrapped<imguiButton>(functions, signatures, "core:imgui", "button");
	registerWrapped<imguiEnd>(functions, signatures, "core:imgui", "end");
	registerWrapped<imguiCheckbox>(functions, signatures, "core:imgui", "checkbox");
	registerWrapped<imguiRadioButton>(functions, signatures, "core:imgui", "radioButton");
	registerWrapped<imguiDragFloat>(functions, signatures, "core:imgui", "dragFloat");
	registerWrapped<imguiDragInt>(functions, signatures, "core:imgui", "dragInt");
	registerWrapped<imguiBeginMenu>(functions, signatures, "core:imgui", "beginMenu");
	registerWrapped<imguiEndMenu>(functions, signatures, "core:imgui", "endMenu");
	registerWrapped<imguiSameLine>(functions, signatures, "core:imgui", "sameLine");
	registerWrapped<imguiSeparator>(functions, signatures, "core:imgui", "separator");
}

} // namespace

// ends the profiler blocks a failed script left open, so that the blocks of the C++ code stay balanced
void closeScriptProfilerBlocks() {
	for (; s_script_open_blocks > 0; --s_script_open_blocks) profiler::endBlock();
}

void gatherCoreFunctions(NativeFunctionMap& functions, NativeSignatureMap& signatures) {
	generated::registerGeneratedEngineImport(functions);
	registerImguiModule(functions, signatures);
	registerRenderFunctions(functions);
	functions.insert({"core:procedural_geom", "setMeshRaw"}, &setMesh);
	// input
	functions.insert({"core:input", "input"}, &inputGetInput);
	functions.insert({"core:input", "getEventCount"}, &inputGetEventCount);
	functions.insert({"core:input", "getEvent"}, &inputGetEvent);
	// storage
	registerWrapped<evox_storage_writeBlob>(functions, signatures, "core:savedgames", "writeBlob");
	functions.insert({"core:savedgames", "readBlob"}, &evox_storage_readBlob);
	functions.insert({"core:savedgames", "fullpath"}, &evox_storage_fullpath);
	registerWrapped<evox_storage_size>(functions, signatures, "core:savedgames", "size");
	registerWrapped<evox_storage_exists>(functions, signatures, "core:savedgames", "exists");
	registerWrapped<evox_storage_remove>(functions, signatures, "core:savedgames", "remove");
	registerWrapped<evox_sentry_sendFeedback>(functions, signatures, "core:sentry", "sendFeedback");
	// commandline
	registerWrapped<evox_commandline_isFlagOn>(functions, signatures, "core:commandline", "isFlagOn");
	registerWrapped<evox_commandline_flagNumber>(functions, signatures, "core:commandline", "flagNumber");
	registerWrapped<evox_commandline_flagString>(functions, signatures, "core:commandline", "flagString");
	// profiler
	registerWrapped<evox_profiler_gpuScopeCount>(functions, signatures, "core:profiler", "gpuScopeCount");
	registerWrapped<evox_profiler_gpuScopeName>(functions, signatures, "core:profiler", "gpuScopeName");
	registerWrapped<evox_profiler_gpuScopeTime>(functions, signatures, "core:profiler", "gpuScopeTime");
	registerWrapped<evox_profiler_counterCount>(functions, signatures, "core:profiler", "counterCount");
	registerWrapped<evox_profiler_counterName>(functions, signatures, "core:profiler", "counterName");
	registerWrapped<evox_profiler_counterValue>(functions, signatures, "core:profiler", "counterValue");
	// log
	registerWrapped<logErrorString>(functions, signatures, "core:log", "logErrorString");
	registerWrapped<logInfoString>(functions, signatures, "core:log", "logInfoString");
	functions.insert({"core:log", "logFilePath"}, &evox_log_filePath);
	// profiler
	registerWrapped<profilerBegin>(functions, signatures, "core:profiler", "beginBlock");
	registerWrapped<profilerEnd>(functions, signatures, "core:profiler", "endBlock");
	registerWrapped<profilerCounter>(functions, signatures, "core:profiler", "counter");
	// entity
	functions.insert({"core:entity", "destroy"}, &evox_entity_destroy);
	registerWrapped<evox_entity_isValid>(functions, signatures, "core:entity", "isValid");
	functions.insert({"core:entity", "getName"}, &evox_entity_getName);
	functions.insert({"core:entity", "setName"}, &evox_entity_setName);
	functions.insert({"core:entity", "getPosition"}, &evox_entity_getPosition);
	functions.insert({"core:entity", "getRotation"}, &evox_entity_getRotation);
	functions.insert({"core:entity", "getScale"}, &evox_entity_getScale);
	functions.insert({"core:entity", "setPosition"}, &evox_entity_setPosition);
	functions.insert({"core:entity", "setScale"}, &evox_entity_setScale);
	functions.insert({"core:entity", "setRotation"}, &evox_entity_setRotation);
	functions.insert({"core:entity", "findChildByName"}, &evox_entity_findChildByName);
	functions.insert({"core:entity", "getFirstChild"}, &evox_entity_getFirstChild);
	functions.insert({"core:entity", "getNextSibling"}, &evox_entity_getNextSibling);
	functions.insert({"core:entity", "getParent"}, &evox_entity_getParent);
	functions.insert({"core:entity", "setParent"}, &evox_entity_setParent);
	functions.insert({"core:entity", "setTransform"}, &evox_entity_setTransform);
	functions.insert({"core:entity", "setLocalTransform"}, &evox_entity_setLocalTransform);
	// world
	functions.insert({"core:world", "createEntity"}, &evox_world_createEntity);
	functions.insert({"core:world", "destroyEntity"}, &evox_world_destroyEntity);
	functions.insert({"core:world", "findByName"}, &evox_world_findByName);
	functions.insert({"core:world", "getFirstEntity"}, &evox_world_getFirstEntity);
	functions.insert({"core:world", "getNextEntity"}, &evox_world_getNextEntity);
	functions.insert({"core:world", "getPartitionCount"}, &evox_world_getPartitionCount);
	functions.insert({"core:world", "getPartitionHandle"}, &evox_world_getPartitionHandle);
	functions.insert({"core:world", "getPartitionName"}, &evox_world_getPartitionName);
	functions.insert({"core:world", "getActivePartition"}, &evox_world_getActivePartition);
	functions.insert({"core:world", "createPartition"}, &evox_world_createPartition);
	functions.insert({"core:world", "setActivePartition"}, &evox_world_setActivePartition);
	functions.insert({"core:world", "destroyPartition"}, &evox_world_destroyPartition);
	functions.insert({"core:world", "load"}, &evox_world_load);
	functions.insert({"core:world", "getStatus"}, &evox_load_getStatus);
	functions.insert({"core:world", "getError"}, &evox_load_getError);
	functions.insert({"core:world", "destroy"}, &evox_load_destroy);
	registerWrapped<evox_world_hasEntity>(functions, signatures, "core:world", "hasEntity");
	functions.insert({"core:world", "getEvoxDataRaw"}, &evox_world_getEvoxDataRaw);
}

} // namespace Lumix::Evox
