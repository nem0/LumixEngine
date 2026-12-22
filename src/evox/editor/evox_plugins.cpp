#include <imgui/imgui.h>
#include <imgui/imgui_user.h>
#include "evox/evox.h"
#include "evox/evox_resource.h"
#include "core/log.h"
#include "core/path.h"
#include "core/debug.h"
#include "core/profiler.h"
#include "editor/action.h"
#include "editor/studio_app.h"
#include "editor/asset_browser.h"
#include "editor/asset_compiler.h"
#include "editor/editor_asset.h"
#include "editor/property_grid.h"
#include "editor/utils.h"
#include "engine/engine.h"
#include "engine/component_uid.h"
#include "engine/file_system.h"
#include "engine/resource_manager.h"
#include "engine/world.h"
#include "editor/world_editor.h"
#include "evox/evox_module.h"
#include "evox/evox_import.h"
#include "evox/evox_capi.gen.h"
#include "core/array.h"
#include "core/atomic.h"
#include "core/job_system.h"
#include "core/stream.h"
#include "core/sync.h"
#include "../../external/evox/evox.h"
#include "evox/evox.h"

namespace Lumix {

static bool isDebuggerSuspended(ex_task& task) {
	if (ex_task_get_state(&task) != EX_TASK_SUSPENDED) return false;
	ex_debug_event event = {};
	return ex_debug_pause_event(&task, &event) == EX_RESULT_OK && event.reason != EX_DEBUG_PAUSE_YIELD;
}

static void evoxJobsParallelFor(void*, u32 count, ex_parallel_task_fn task, void* task_userdata) {
	if (count == 0) return;
	const u32 num_workers = (u32)jobs::getWorkersCount();
	if (count == 1 || num_workers <= 1) {
		for (u32 i = 0; i < count; ++i) task(task_userdata, i, 0);
		return;
	}

	const u32 max_workers = num_workers > 32 ? 32 : num_workers;
	const u32 step = count >= max_workers * 16 ? 8 : 1;
	const u32 steps = (count + step - 1) / step;
	const u32 num_jobs = steps < max_workers ? steps : max_workers;

	if (num_jobs <= 1) {
		for (u32 i = 0; i < count; ++i) task(task_userdata, i, 0);
		return;
	}

	struct Data {
		ex_parallel_task_fn task;
		void* task_userdata;
		AtomicI32 next_index = 0;
		AtomicI32 next_worker = 1;
		u32 step;
		u32 count;
	} data = {
		.task = task,
		.task_userdata = task_userdata,
		.step = step,
		.count = count
	};

	jobs::Counter counter;
	jobs::runN(&data, [](void* user_ptr) {
		Data* d = (Data*)user_ptr;
		const u32 worker_index = (u32)d->next_worker.inc();
		const u32 count = d->count;
		const u32 step = d->step;
		for (;;) {
			const u32 start = (u32)d->next_index.add((i32)step);
			if (start >= count) break;
			const u32 end = start + step < count ? start + step : count;
			for (u32 i = start; i < end; ++i) {
				d->task(d->task_userdata, i, worker_index);
			}
		}
	}, &counter, num_jobs - 1);

	for (;;) {
		const u32 start = (u32)data.next_index.add((i32)step);
		if (start >= count) break;
		const u32 end = start + step < count ? start + step : count;
		for (u32 i = start; i < end; ++i) {
			task(task_userdata, i, 0);
		}
	}

	jobs::wait(&counter);
}

static void enableEvoxParallelCompile(ex_host& host) {
	const u32 workers = (u32)jobs::getWorkersCount();
	if (workers > 1) {
		host.parallel_for = &evoxJobsParallelFor;
		host.parallel_for_userdata = nullptr;
		host.max_workers = workers > 32 ? 32 : workers;
	}
}



static Action g_toggle_evox_breakpoint{"Evox", "Toggle breakpoint", "Toggle breakpoint at cursor", "evox_toggle_breakpoint", ICON_FA_CIRCLE, Action::Type::NORMAL};
static Action g_evox_check{"Evox", "Check", "Check Evox source", "evox_check", ICON_FA_CHECK, Action::Type::NORMAL};
static Action g_evox_go_to_definition{"Evox", "Go to definition", "Go to definition", "evox_go_to_definition", ""};
static Action g_debugger_continue{"Evox", "Continue", "Continue execution", "evox_continue", ICON_FA_PLAY, Action::Type::NORMAL};
static Action g_debugger_step_over{"Evox", "Step over", "Step over next statement", "evox_step_over", ICON_FA_ARROW_RIGHT, Action::Type::NORMAL};
static Action g_debugger_step_into{"Evox", "Step into", "Step into function call", "evox_step_into", ICON_FA_ARROW_DOWN, Action::Type::NORMAL};
static Action g_debugger_step_out{"Evox", "Step out", "Step out of function", "evox_step_out", ICON_FA_ARROW_UP, Action::Type::NORMAL};
static u32 g_debug_frame_index = 0;

static bool isStringSlice(const ex_type* type) {
	if (!type || ex_type_get_kind(type) != EX_TYPE_SLICE || !ex_type_is_const(type)) return false;
	const ex_type* elem = ex_type_array_element_type(type);
	return elem && ex_type_get_kind(elem) == EX_TYPE_U8;
}

static const char* anyValueTypeName(ex_type_kind kind) {
	switch (kind) {
		case EX_TYPE_VOID: return "void";
		case EX_TYPE_BOOL: return "bool";
		case EX_TYPE_I8: return "i8";
		case EX_TYPE_U8: return "u8";
		case EX_TYPE_I16: return "i16";
		case EX_TYPE_U16: return "u16";
		case EX_TYPE_I32: return "i32";
		case EX_TYPE_U32: return "u32";
		case EX_TYPE_I64: return "i64";
		case EX_TYPE_U64: return "u64";
		case EX_TYPE_F32: return "f32";
		case EX_TYPE_F64: return "f64";
		case EX_TYPE_CPTR: return "pointer";
		case EX_TYPE_UNTYPED_INT: return "int";
		case EX_TYPE_UNTYPED_FLOAT: return "float";
		case EX_TYPE_STRUCT: return "struct";
		case EX_TYPE_TAGGED_UNION: return "union";
		case EX_TYPE_ENUM: return "enum";
		case EX_TYPE_FUNCTION: return "function";
		case EX_TYPE_ARRAY: return "array";
		case EX_TYPE_SLICE: return "slice";
		case EX_TYPE_NULLABLE: return "nullable";
		case EX_TYPE_ANY: return "any";
		default: return "invalid";
	}
}

static void drawPrimitiveValue(ex_type_kind kind, const void* value, const ex_type* type);

static const ex_runtime* g_debug_runtime = nullptr;

static void drawAnyValue(const void* value) {
	const void* payload = *(const void* const*)value;
	const ex_type* type = ex_type_from_any(g_debug_runtime, value);
	const ex_type_kind kind = ex_type_get_kind(type);
	ImGui::Text("%s: ", anyValueTypeName(kind));
	ImGui::SameLine(0, 0);
	if (!payload) {
		ImGui::TextDisabled("<unavailable>");
		return;
	}

	switch (kind) {
		case EX_TYPE_BOOL:
		case EX_TYPE_I8: case EX_TYPE_U8:
		case EX_TYPE_I16: case EX_TYPE_U16:
		case EX_TYPE_I32: case EX_TYPE_U32:
		case EX_TYPE_I64: case EX_TYPE_U64:
		case EX_TYPE_F32: case EX_TYPE_F64:
		case EX_TYPE_CPTR:
		case EX_TYPE_FUNCTION:
		case EX_TYPE_ENUM:
			drawPrimitiveValue(kind, payload, nullptr);
			break;
		case EX_TYPE_SLICE: {
			// `any` does not carry an ex_type descriptor, but interpolated
			// strings are represented as []const u8 slices.  Display the erased
			// slice directly instead of treating it as an unavailable value.
			const ex_slice& slice = *(const ex_slice*)payload;
			if (!slice.data) ImGui::TextUnformatted("null");
			else {
				const i64 length = slice.length < 0 ? 0 : slice.length;
				ImGui::Text("\"%.*s\"", int(length > 0x7fffffffu ? 0x7fffffffu : length), (const char*)slice.data);
			}
			break;
		}
		default:
			ImGui::TextUnformatted("<value unavailable>");
			break;
	}
}

static u64 enumValueBits(const ex_type* type, const void* value) {
	u64 result = 0;
	switch (ex_type_enum_backing_kind(type)) {
		case EX_TYPE_I8: case EX_TYPE_U8: memcpy(&result, value, 1); break;
		case EX_TYPE_I16: case EX_TYPE_U16: memcpy(&result, value, 2); break;
		case EX_TYPE_I32: case EX_TYPE_U32: memcpy(&result, value, 4); break;
		case EX_TYPE_I64: case EX_TYPE_U64: memcpy(&result, value, 8); break;
		default: break;
	}
	return result;
}

static void setEnumValueBits(const ex_type* type, void* value, u64 bits) {
	switch (ex_type_enum_backing_kind(type)) {
		case EX_TYPE_I8: case EX_TYPE_U8: memcpy(value, &bits, 1); break;
		case EX_TYPE_I16: case EX_TYPE_U16: memcpy(value, &bits, 2); break;
		case EX_TYPE_I32: case EX_TYPE_U32: memcpy(value, &bits, 4); break;
		case EX_TYPE_I64: case EX_TYPE_U64: memcpy(value, &bits, 8); break;
		default: break;
	}
}

static i64 enumValueSigned(const ex_type* type, u64 bits) {
	switch (ex_type_enum_backing_kind(type)) {
		case EX_TYPE_I8: return (i8)bits;
		case EX_TYPE_I16: return (i16)bits;
		case EX_TYPE_I32: return (i32)bits;
		case EX_TYPE_I64: return (i64)bits;
		default: return (i64)bits;
	}
}

static void drawPrimitiveValue(ex_type_kind kind, const void* value, const ex_type* type) {
	switch (kind) {
		case EX_TYPE_BOOL: ImGui::TextUnformatted(*(const bool*)value ? "true" : "false"); break;
		case EX_TYPE_I8:   ImGui::Text("%d", *(const i8*)value); break;
		case EX_TYPE_U8:   ImGui::Text("%u", *(const u8*)value); break;
		case EX_TYPE_I16:  ImGui::Text("%d", *(const i16*)value); break;
		case EX_TYPE_U16:  ImGui::Text("%u", *(const u16*)value); break;
		case EX_TYPE_I32:  ImGui::Text("%d", *(const i32*)value); break;
		case EX_TYPE_U32:  ImGui::Text("%u", *(const u32*)value); break;
		case EX_TYPE_I64:  ImGui::Text("%lld", (long long)*(const i64*)value); break;
		case EX_TYPE_U64:  ImGui::Text("%llu", (unsigned long long)*(const u64*)value); break;
		case EX_TYPE_F32:  ImGui::Text("%g", *(const f32*)value); break;
		case EX_TYPE_F64:  ImGui::Text("%g", *(const f64*)value); break;
		case EX_TYPE_CPTR: ImGui::Text("0x%p", *(const void* const*)value); break;
		case EX_TYPE_ENUM: {
			const u64 v = enumValueBits(type, value);
			if (type) {
				const u32 count = ex_type_enum_value_count(type);
				for (u32 i = 0; i < count; ++i) {
					if (ex_type_enum_value_bits(type, i) == v) {
						const ex_string_view ev_name = ex_type_enum_value_name(type, i);
						if (ex_type_enum_backing_kind(type) == EX_TYPE_U8 || ex_type_enum_backing_kind(type) == EX_TYPE_U16 || ex_type_enum_backing_kind(type) == EX_TYPE_U32 || ex_type_enum_backing_kind(type) == EX_TYPE_U64) ImGui::Text("%.*s (%llu)", int(ev_name.length), ev_name.begin, (unsigned long long)v);
						else ImGui::Text("%.*s (%lld)", int(ev_name.length), ev_name.begin, (long long)enumValueSigned(type, v));
						break;
					}
				}
			} else {
				ImGui::Text("%llu", (unsigned long long)v);
			}
			break;
		}
		case EX_TYPE_FUNCTION: ImGui::TextUnformatted("<function>"); break;
		default:               ImGui::TextUnformatted("invalid"); break;
	}
}

static void drawVariableName(ex_string_view name) {
	ImGui::Indent(ImGui::GetTreeNodeToLabelSpacing());
	ImGui::TextUnformatted(name.begin, name.begin + name.length);
	ImGui::Unindent(ImGui::GetTreeNodeToLabelSpacing());
}

static void drawEntityValue(ExEntity& entity, WorldEditor* editor) {
	ImGui::PushID(&entity);
	// Runtime values can retain pointers to the game world after game mode has
	// stopped and that world has been destroyed. Do not inspect those pointers
	// outside game mode; pointer equality alone cannot prove that a pointer is
	// still alive.
	World* current_world = editor && editor->isGameMode() ? editor->getWorld() : nullptr;
	const bool valid = current_world
		&& entity.world == current_world
		&& entity.index >= 0
		&& current_world->hasEntity(EntityRef(entity.index));
	StaticString<256> label;
	if (valid) {
		const char* entity_name = entity.world->getEntityName(EntityRef(entity.index));
		if (entity_name && entity_name[0]) label.append(entity_name, " (", entity.index, ")");
		else label.append("Entity (", entity.index, ")");
	}
	else {
		label.append("<invalid entity>");
	}

	if (editor) {
		ImGui::Selectable(label, false, ImGuiSelectableFlags_DontClosePopups);
		if (ImGui::IsItemClicked()) {
			if (valid && entity.world == editor->getWorld()) {
				const EntityRef ref(entity.index);
				editor->selectEntities(Span(&ref, 1), false);
			}
			ImGui::OpenPopup("entity_popup");
		}
		if (ImGui::BeginDragDropTarget()) {
			if (auto* payload = ImGui::AcceptDragDropPayload("entity")) {
				const EntityRef dropped = *(const EntityRef*)payload->Data;
				if (editor->getWorld() && editor->getWorld()->hasEntity(dropped)) {
					entity = ExEntity(dropped.index, editor->getWorld());
				}
			}
			ImGui::EndDragDropTarget();
		}
		if (ImGui::BeginPopup("entity_popup")) {
			World* world = editor->getWorld();
			if (ImGui::MenuItem("Clear")) entity = ExEntity(-1, nullptr);
			ImGui::Separator();
			if (world) {
				for (EntityPtr e = world->getFirstEntity(); e.isValid(); e = world->getNextEntity(*e)) {
					const char* name = world->getEntityName(EntityRef(e.index));
					StaticString<256> item(name && name[0] ? name : "Entity", " (", e.index, ")");
					if (ImGui::Selectable(item, entity.world == world && entity.index == e.index)) {
						entity = ExEntity(e.index, world);
						ImGui::CloseCurrentPopup();
					}
				}
			}
			ImGui::EndPopup();
		}
	}
	else {
		ImGui::TextUnformatted(label);
	}
	ImGui::PopID();
}

static void drawVariable(ex_string_view name, const ex_type* type, void* value, bool editable = false, WorldEditor* editor = nullptr, PropertyGrid* grid = nullptr) {
	if (!type || !value) {
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		drawVariableName(name);
		ImGui::TableNextColumn();
		ImGui::TextDisabled("<unavailable>");
		return;
	}

	const ex_type_kind kind = ex_type_get_kind(type);
	if (kind == EX_TYPE_CPTR) {
		const ex_type* inner = ex_type_pointer_inner_type(type);
		void* pointee = *(void**)value;
		if (inner && pointee) {
			drawVariable(name, inner, pointee, editable, editor);
			return;
		}
	}

	if (kind == EX_TYPE_ANY) {
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		drawVariableName(name);
		ImGui::TableNextColumn();
		drawAnyValue(value);
		return;
	}

	if (kind == EX_TYPE_NULLABLE && !ex_type_nullable_is_null(type, value)) {
		const ex_type* inner = ex_type_nullable_inner_type(type);
		if (inner) {
			drawVariable(name
				, inner
				, (void*)ex_type_nullable_value_ptr(type, value)
				, editable
				, editor
				, grid);
			return;
		}
	}

	ImGui::TableNextRow();
	ImGui::TableNextColumn();

	if (kind == EX_TYPE_STRUCT) {
		const ex_string_view type_name = ex_type_get_name(type);
		if (equalStrings(StringView(type_name.begin, type_name.length), "core:entity.Entity")
			&& ex_type_get_size(type) >= sizeof(ExEntity)) {
			drawVariableName(name);
			ImGui::TableNextColumn();
			if (grid && editor) {
				ImGui::PushID(value);
				EntityPtr selected(((ExEntity*)value)->index);
				if (grid->entityInput("##entity", &selected)) {
					*(ExEntity*)value = selected.isValid() ? ExEntity(selected.index, editor->getWorld()) : ExEntity(-1, nullptr);
				}
				ImGui::PopID();
			}
			else {
				drawEntityValue(*(ExEntity*)value, editor);
			}
			return;
		}

		const bool open = ImGui::TreeNodeEx(value, ImGuiTreeNodeFlags_SpanAvailWidth, "%.*s", int(name.length), name.begin);
		ImGui::TableNextColumn();
		if (open) {
			for (u32 i = 0, c = ex_type_struct_field_count(type); i < c; ++i) {
				const ex_string_view field_name = ex_type_struct_field_name(type, i);
				const ex_type* field_type = ex_type_struct_field_type(type, i);
				drawVariable(field_name
					, field_type
					, (u8*)value + ex_type_struct_field_offset(type, i)
					, editable
					, editor
					, grid);
			}
			ImGui::TreePop();
		}
		return;
	}

	if (kind == EX_TYPE_TAGGED_UNION) {
		const i32 tag = ex_type_union_tag(type, value);
		const u32 member_count = ex_type_union_member_count(type);
		const bool valid_tag = tag >= 0 && (u32)tag < member_count;
		const bool open = ImGui::TreeNodeEx(value, ImGuiTreeNodeFlags_SpanAvailWidth, "%.*s", int(name.length), name.begin);
		ImGui::TableNextColumn();
		if (valid_tag) ImGui::Text("tag %d", tag);
		else ImGui::TextDisabled("invalid tag %d", tag);
		if (open) {
			if (valid_tag) {
				const ex_type* member_type = ex_type_union_member_type(type, tag);
				void* payload = (u8*)value + 4;
				if (member_type && ex_type_get_kind(member_type) == EX_TYPE_STRUCT) {
					for (u32 i = 0, c = ex_type_struct_field_count(member_type); i < c; ++i) {
						const ex_string_view field_name = ex_type_struct_field_name(member_type, i);
						const ex_type* field_type = ex_type_struct_field_type(member_type, i);
						drawVariable(field_name
							, field_type
							, (u8*)payload + ex_type_struct_field_offset(member_type, i)
							, editable
							, editor
							, grid);
					}
				} else {
					static const char value_name[] = "value";
					drawVariable({value_name, sizeof(value_name) - 1}
						, member_type
						, payload
						, editable
						, editor
						, grid);
				}
			}
			ImGui::TreePop();
		}
		return;
	}

	if (kind == EX_TYPE_ARRAY || kind == EX_TYPE_SLICE) {
		const ex_type* element_type = ex_type_array_element_type(type);
		const u32 element_size = element_type ? ex_type_get_size(element_type) : 1;
		const bool slice = kind == EX_TYPE_SLICE;
		const void* data = slice ? *(const void* const*)value : value;
		const u64 count = slice ? *(const u64*)((const u8*)value + 8) : ex_type_array_length(type);
		if (slice && isStringSlice(type)) {
			drawVariableName(name);
			ImGui::TableNextColumn();
			if (data) ImGui::Text("\"%.*s\"", int(count > 0x7fffffffu ? 0x7fffffffu : count), (const char*)data);
			else ImGui::TextUnformatted("null");
			return;
		}

		const bool open = ImGui::TreeNodeEx(value, ImGuiTreeNodeFlags_SpanAvailWidth, "%.*s", int(name.length), name.begin);
		ImGui::TableNextColumn();
		ImGui::Text("[%llu]", (unsigned long long)count);
		if (open) {
			if (data) {
				for (u64 i = 0; i < count; ++i) {
					char index[32];
					index[0] = '[';
					char* end = toCString(i, Span<char>(index + 1, sizeof(index) - 2));
					if (!end) end = index + 1;
					*end = ']';
					*(end + 1) = '\0';
					drawVariable({index, u32(end - index + 1)}
						, element_type
						, (u8*)data + i * element_size
						, editable
						, editor
						, grid);
				}
			}
			ImGui::TreePop();
		}
		return;
	}

	drawVariableName(name);
	ImGui::TableNextColumn();
	ImGui::PushID(value);
	if (kind == EX_TYPE_NULLABLE) {
		ImGui::TextDisabled("null");
	}
	else if (kind == EX_TYPE_CPTR) {
		// Typed pointers were handled before the table row was created.
		// This path is only for opaque/null pointers.
		drawPrimitiveValue(kind, value, type);
		if (editor) {
			ImGui::SameLine();
			if (ImGuiEx::IconButton(ICON_FA_BUG, "Break into C++ debugger")) debug::debugBreak();
		}
	}
	else if (editable) {
		switch (kind) {
			case EX_TYPE_BOOL: ImGui::Checkbox("##value", (bool*)value); break;
			case EX_TYPE_I8: ImGui::InputScalar("##value", ImGuiDataType_S8, value); break;
			case EX_TYPE_U8: ImGui::InputScalar("##value", ImGuiDataType_U8, value); break;
			case EX_TYPE_I16: ImGui::InputScalar("##value", ImGuiDataType_S16, value); break;
			case EX_TYPE_U16: ImGui::InputScalar("##value", ImGuiDataType_U16, value); break;
			case EX_TYPE_I32: ImGui::InputInt("##value", (i32*)value); break;
			case EX_TYPE_U32: ImGui::InputScalar("##value", ImGuiDataType_U32, value); break;
			case EX_TYPE_I64: ImGui::InputScalar("##value", ImGuiDataType_S64, value); break;
			case EX_TYPE_U64: ImGui::InputScalar("##value", ImGuiDataType_U64, value); break;
			case EX_TYPE_F32: ImGui::InputFloat("##value", (f32*)value); break;
			case EX_TYPE_F64: ImGui::InputDouble("##value", (f64*)value); break;
			case EX_TYPE_ENUM: {
				const u64 current = enumValueBits(type, value);
				const u32 count = ex_type_enum_value_count(type);
				StaticString<64> preview;
				bool has_current = false;
				for (u32 i = 0; i < count; ++i) {
					if (ex_type_enum_value_bits(type, i) == current) {
						const ex_string_view enum_name = ex_type_enum_value_name(type, i);
						preview.append(StringView(enum_name.begin, enum_name.length));
						has_current = true;
						break;
					}
				}
				if (!has_current) preview.append("<invalid>");

				if (ImGui::BeginCombo("##value", preview.data)) {
					for (u32 i = 0; i < count; ++i) {
						const u64 enum_value = ex_type_enum_value_bits(type, i);
						const ex_string_view enum_name = ex_type_enum_value_name(type, i);
						StaticString<256> label(StringView(enum_name.begin, enum_name.length));
						if (ImGui::Selectable(label.data, enum_value == current)) {
							setEnumValueBits(type, value, enum_value);
						}
						if (enum_value == current) ImGui::SetItemDefaultFocus();
					}
					ImGui::EndCombo();
				}
				break;
			}
			default: drawPrimitiveValue(kind, value, type); break;
		}
	}
	else {
		drawPrimitiveValue(kind, value, type);
	}
	ImGui::PopID();
}

struct EvoxDebuggerWindow;
static EvoxDebuggerWindow* g_evox_debugger = nullptr;
static bool toggleEvoxBreakpoint(StudioApp& app, const Path& source, u32 line);
static void applyEvoxBreakpointMarkers(CodeEditor& editor, const Path& path);

static Path evoxSourcePath(StringView source) {
	return getEvoxImportPath(source);
}

// Compiles a script and its imports from disk so the editor can query symbols
// (autocomplete, symbol search). The runtime only loads bytecode, so it has no sources.
struct EvoxSymbolIndex {
	explicit EvoxSymbolIndex(StudioApp& app)
		: m_app(app)
		, m_main_source(app.getAllocator())
		, m_imports(app.getAllocator()) {}
	EvoxSymbolIndex(const EvoxSymbolIndex&) = delete;
	~EvoxSymbolIndex() { clear(); }

	ex_module* module() const { return m_module; }

	// Returns the compiled module or nullptr if the script does not compile.
	ex_module* build(const Path& path) {
		clear();
		if (!m_app.getEngine().getFileSystem().getContentSync(path, m_main_source)) return nullptr;

		ex_default_arena_create(&m_host.arena);
		enableEvoxParallelCompile(m_host);
		m_module = ex_module_create(&m_host);
		const ex_string_view source = {(const char*)m_main_source.data(), (i64)m_main_source.size()};
		const ex_string_view name = {path.c_str(), (i64)stringLength(path.c_str())};
		if (!m_module || !ex_module_compile(m_module, source, name, &resolveImport, this)) clear();
		return m_module;
	}

	void clear() {
		if (m_module) {
			ex_module_destroy(m_module);
			m_module = nullptr;
		}
		if (m_host.arena.allocate) ex_default_arena_destroy(&m_host.arena);
		m_host = {};
		m_main_source.clear();
		m_imports.clear(); // imported sources must outlive the module
	}

private:
	static int resolveImport(void* userdata, ex_string_view path, ex_string_view, ex_string_view* source) {
		EvoxSymbolIndex& index = *(EvoxSymbolIndex*)userdata;
		UniquePtr<OutputMemoryStream> blob = UniquePtr<OutputMemoryStream>::create(index.m_app.getAllocator(), index.m_app.getAllocator());
		if (!index.m_app.getEngine().getFileSystem().getContentSync(evoxSourcePath(StringView(path.begin, path.length)), *blob)) {
			return 0;
		}
		*source = {(const char*)blob->data(), (i64)blob->size()};
		MutexGuard lock(index.m_imports_mutex);
		index.m_imports.push(blob.move());
		return 1;
	}

	StudioApp& m_app;
	ex_host m_host = {};
	ex_module* m_module = nullptr;
	OutputMemoryStream m_main_source;
	Mutex m_imports_mutex;
	Array<UniquePtr<OutputMemoryStream>> m_imports;
};

struct EvoxEditorWindow final : AssetEditorWindow {
	EvoxEditorWindow(const Path& path, StudioApp& app)
		: AssetEditorWindow(app)
		, m_path(path)
		, m_message(app.getAllocator())
		, m_autocomplete_list(app.getAllocator())
	{
		m_editor = createEvoxCodeEditor(app);
		m_editor->focus();

		OutputMemoryStream blob(app.getAllocator());
		if (app.getEngine().getFileSystem().getContentSync(path, blob)) {
			m_editor->setText(StringView((const char*)blob.data(), (u32)blob.size()));
		}
	}

	const char* getName() const override { return "evox_editor"; }
	const Path& getPath() override { return m_path; }

	void fileChangedExternally() override { m_external_change.onFileChanged(); }

	void save() {
		check();

		OutputMemoryStream blob(m_app.getAllocator());
		m_editor->serializeText(blob);
		m_app.getAssetBrowser().saveResource(m_path, blob);
		m_dirty = false;
	}

	void check() {
		m_editor->clearUnderlines();
		OutputMemoryStream blob(m_app.getAllocator());
		m_editor->serializeText(blob);
		String diagnostics_message(m_app.getAllocator());
		struct ImportContext {
			FileSystem* filesystem;
			IAllocator* allocator;
			Mutex mutex;
			Array<UniquePtr<OutputMemoryStream>> sources;

			ImportContext(FileSystem& filesystem, IAllocator& allocator)
				: filesystem(&filesystem)
				, allocator(&allocator)
				, sources(allocator)
			{}
		};
		struct ImportResolverContext {
			ex_module* module = nullptr;
			ImportContext* import_ctx = nullptr;
		};
		auto import_resolver = [](void* userdata, ex_string_view path, ex_string_view alias, ex_string_view* source) -> int {
			ImportResolverContext* ctx = (ImportResolverContext*)userdata;
			if (!ctx || !ctx->module || !ctx->import_ctx) return 0;
			StringView path_view(path.begin, path.length);
			Path file_path;
			file_path = getEvoxImportPath(path_view);
			UniquePtr<OutputMemoryStream> import_blob = UniquePtr<OutputMemoryStream>::create(*ctx->import_ctx->allocator, *ctx->import_ctx->allocator);
			if (!ctx->import_ctx->filesystem->getContentSync(file_path, *import_blob)) {
				return 0;
			}
			*source = ex_string_view{(const char*)import_blob->data(), (i64)import_blob->size()};
			MutexGuard lock(ctx->import_ctx->mutex);
			ctx->import_ctx->sources.push(import_blob.move());
			return 1;
		};
		ImportContext import_ctx(m_app.getEngine().getFileSystem(), m_app.getAllocator());
		ImportResolverContext resolver_ctx = {};
		struct DiagnosticContext {
			Mutex mutex;
			String* message;
			ex_string_view source;
			u32 line = 0;
			u32 column = 0;
			u32 length = 0;
		};
		DiagnosticContext diagnostic_context;
		diagnostic_context.message = &diagnostics_message;
		ex_host host = {};
		ex_default_arena_create(&host.arena);
		enableEvoxParallelCompile(host);
		host.diagnostics_userdata = &diagnostic_context;
		host.print = [](void* userdata, ex_string_view msg) {
			DiagnosticContext* ctx = (DiagnosticContext*)userdata;
			MutexGuard lock(ctx->mutex);
			ctx->message->append(StringView(msg.begin, msg.length));
		};
		host.diagnostic = [](void* userdata, ex_string_view source, u32 line, u32 column, u32 length) {
			DiagnosticContext* ctx = (DiagnosticContext*)userdata;
			MutexGuard lock(ctx->mutex);
			ctx->source = source;
			ctx->line = line;
			ctx->column = column;
			ctx->length = length;
		};
		ex_module* module = ex_module_create(&host);
		if (module) {
			resolver_ctx.module = module;
			resolver_ctx.import_ctx = &import_ctx;
			if (ex_module_compile(module,
				ex_string_view{(const char*)blob.data(), (i64)blob.size()},
				ex_string_view{m_path.c_str(), stringLength(m_path.c_str())},
				import_resolver,
				&resolver_ctx))
			{
				m_message = "OK";
				logInfo("Evox check OK: ", m_path);
			}
			else {
				m_message = diagnostics_message;
				if (diagnostic_context.line > 0
					&& equalStrings(StringView(diagnostic_context.source.begin, diagnostic_context.source.length), m_path.c_str())) {
					const u32 line = diagnostic_context.line - 1;
					const u32 column = diagnostic_context.column > 0 ? diagnostic_context.column - 1 : 0;
					m_editor->underlineTokens(line, column, column + diagnostic_context.length, diagnostics_message.c_str());
				}
				logError("Evox check failed: ", diagnostics_message);
			}
			ex_module_destroy(module);
		}
		else {
			m_message = "Failed to allocate Evox module";
			logError("Evox check failed: ", m_path, ": Failed to allocate Evox module");
		}
		ex_default_arena_destroy(&host.arena);
	}

	void windowGUI() override {
		World* world = m_app.getWorldEditor().getWorld();
		EvoxModule* module = world ? static_cast<EvoxModule*>(world->getModule("evox")) : nullptr;
		ex_task* task = module ? module->getTask() : nullptr;

		u32 current_line = 0;
		bool has_current_line = false;
		if (task && isDebuggerSuspended(*task)) {
			ex_debug_event event = {};
			if (ex_debug_pause_event(task, &event) == EX_RESULT_OK && event.location.line > 0) {
				const StringView event_source(event.location.source_name.begin, event.location.source_name.length);
				has_current_line = !event_source.empty() && evoxSourcePath(event_source) == m_path;
				current_line = event.location.line - 1;
			}
		}

		if (has_current_line) {
			m_editor->setCurrentDebugLine(current_line);
			if (m_focus_request) {
				m_focus_request = false;
				m_editor->setSelection(current_line, 0, current_line, 0, true);
			}
		} else {
			m_editor->clearCurrentDebugLine();
		}

		CommonActions& actions = m_app.getCommonActions();
		if (ImGui::BeginMenuBar()) {
			if (actions.save.iconButton(m_dirty, &m_app)) save();
			if (actions.open_externally.iconButton(true, &m_app)) m_app.getAssetBrowser().openInExternalEditor(m_path);
			if (actions.view_in_browser.iconButton(true, &m_app)) m_app.getAssetBrowser().locate(m_path);
			if (g_evox_check.iconButton(true, &m_app)) check();
			if (m_message.length() > 0) {
				ImGui::TextUnformatted(m_message.c_str());
			}
			ImGui::EndMenuBar();
		}

		m_external_change.gui(m_app, m_path, *m_editor, m_dirty);

		applyEvoxBreakpointMarkers(*m_editor, m_path);
		if (m_editor->gui("evox_editor", ImGui::GetContentRegionAvail(), m_app.getMonospaceFont(), m_app.getDefaultFont())) {
			m_dirty = true;
		}
		if (m_editor->canHandleInput() && m_app.checkShortcut(g_evox_go_to_definition)) {
			goToDefinition();
		}
		if (m_editor->canHandleInput() && m_editor->getNumCursors() == 1 && m_app.checkShortcut(m_app.getCommonActions().autocomplete)) {
			showAutocomplete();
		}
		autocompletePopupGUI();
		Action* toggle_breakpoint = m_app.getAction("evox_toggle_breakpoint");
		if (toggle_breakpoint && ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) && m_app.checkShortcut(*toggle_breakpoint)) toggleBreakpointAtCursor();
	}

	void showAutocomplete() {
		m_autocomplete_list.clear();
		// Compile the last saved version: unsaved text with a half-typed identifier would not compile.
		EvoxSymbolIndex index(m_app);
		ex_module* module = index.build(m_path);
		if (!module) return;

		const StringView prefix = m_editor->getPrefix(CodeEditor::isIdentifierChar);
		for (u32 unit_idx = 0, unit_count = ex_module_get_unit_count(module); unit_idx < unit_count; ++unit_idx) {
			ex_unit* unit = ex_module_get_unit(module, unit_idx);
			const ex_string_view ex_source = ex_unit_get_path(unit);
			const StringView source(ex_source.begin, ex_source.length);
			for (int i = 0, count = ex_unit_get_symbols_count(unit); i < count; ++i) {
				const ex_symbol_desc symbol = ex_unit_get_symbol(unit, i);
				if (symbol.kind != EX_SYM_KIND_VARIABLE
					&& symbol.kind != EX_SYM_KIND_CONST
					&& symbol.kind != EX_SYM_KIND_COMPTIME) continue;
				const StringView name(symbol.name.begin, symbol.name.length);
				if (!startsWith(name, prefix)) continue;
				const char* kind = symbol.kind == EX_SYM_KIND_VARIABLE ? "variable"
					: symbol.kind == EX_SYM_KIND_CONST ? "const" : "comptime";
				bool duplicate = false;
				for (const AutocompleteItem& existing : m_autocomplete_list) {
					if (equalStrings(StringView(existing.symbol.c_str()), name)) {
						duplicate = true;
						break;
					}
				}
				if (!duplicate) m_autocomplete_list.emplace(name, kind, source, m_app.getAllocator());
			}
		}

		if (m_autocomplete_list.empty()) return;
		if (m_autocomplete_list.size() == 1) {
			m_editor->selectWord();
			m_editor->insertText(m_autocomplete_list[0].symbol.c_str());
			m_dirty = true;
			return;
		}
		m_autocomplete_selection_idx = 0;
		ImGui::OpenPopup("evox_autocomplete");
		ImGui::SetNextWindowPos(m_editor->getCursorScreenPosition());
	}

	void autocompletePopupGUI() {
		if (!ImGui::BeginPopup("evox_autocomplete", ImGuiWindowFlags_NoNav)) return;

		if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
			ImGui::CloseCurrentPopup();
			m_editor->focus();
		}
		if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
			m_autocomplete_selection_idx = (m_autocomplete_selection_idx + m_autocomplete_list.size() - 1) % m_autocomplete_list.size();
		}
		if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
			m_autocomplete_selection_idx = (m_autocomplete_selection_idx + 1) % m_autocomplete_list.size();
		}

		const bool enter = ImGui::IsKeyPressed(ImGuiKey_Enter);
		if (ImGui::BeginTable("##evox_autocomplete_table", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp)) {
			ImGui::TableSetupColumn("Symbol");
			ImGui::TableSetupColumn("Kind");
			ImGui::TableSetupColumn("File");
			ImGui::TableHeadersRow();
			for (i32 i = 0; i < m_autocomplete_list.size(); ++i) {
				const bool selected = i == m_autocomplete_selection_idx;
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				if (selected) ImGui::SetScrollHereY();
				const bool choose = ImGui::Selectable(m_autocomplete_list[i].symbol.c_str(), selected, ImGuiSelectableFlags_SpanAllColumns)
					|| (selected && enter);
				ImGui::TableSetColumnIndex(1);
				ImGui::TextUnformatted(m_autocomplete_list[i].kind.c_str());
				ImGui::TableSetColumnIndex(2);
				ImGui::TextUnformatted(m_autocomplete_list[i].file.c_str());
				if (choose) {
					m_editor->selectWord();
					m_editor->insertText(m_autocomplete_list[i].symbol.c_str());
					m_dirty = true;
					m_autocomplete_list.clear();
					ImGui::CloseCurrentPopup();
					m_editor->focus();
					break;
				}
			}
			ImGui::EndTable();
		}
		ImGui::EndPopup();
	}

	void goToDefinition() {
		// TODO do not parse on every go to?
		OutputMemoryStream blob(m_app.getAllocator());
		m_editor->serializeText(blob);
		ex_definition_location location = {};
		const ex_string_view source{(const char*)blob.data(), (i64)blob.size()};
		const ex_string_view source_name{m_path.c_str(), (i64)stringLength(m_path.c_str())};
		ex_host host = {};
		ex_default_arena_create(&host.arena);
		enableEvoxParallelCompile(host);
		struct ImportContext {
			FileSystem* filesystem;
			IAllocator* allocator;
			Mutex mutex;
			Array<UniquePtr<OutputMemoryStream>> sources;
			ImportContext(FileSystem& fs, IAllocator& allocator)
				: filesystem(&fs)
				, allocator(&allocator)
				, sources(allocator) {}
		};
		ImportContext import_ctx(m_app.getEngine().getFileSystem(), m_app.getAllocator());
		auto import_resolver = [](void* userdata, ex_string_view import_path, ex_string_view, ex_string_view* imported_source) -> int {
			ImportContext* ctx = (ImportContext*)userdata;
			StringView path(import_path.begin, import_path.length);
			Path file_path;
			file_path = getEvoxImportPath(path);
			UniquePtr<OutputMemoryStream> blob = UniquePtr<OutputMemoryStream>::create(*ctx->allocator, *ctx->allocator);
			if (!ctx->filesystem->getContentSync(file_path, *blob)) {
				return 0;
			}
			*imported_source = {(const char*)blob->data(), (i64)blob->size()};
			MutexGuard lock(ctx->mutex);
			ctx->sources.push(blob.move());
			return 1;
		};
		ex_module* module = ex_module_create(&host);
		if (module && ex_module_compile(module, source, source_name, import_resolver, &import_ctx) == EX_RESULT_OK &&
			ex_module_definition_at(module, source_name, m_editor->getCursorLine(), m_editor->getCursorColumn(), &location) == EX_RESULT_OK) {
			StringView definition_source(location.source_name.begin, location.source_name.length);
			Path definition_path;
			definition_path = getEvoxImportPath(definition_source);
			m_app.getAssetBrowser().openEditor(definition_path);
			AssetEditorWindow* window = m_app.getAssetBrowser().getWindow(definition_path);
			if (window) {
				EvoxEditorWindow* editor_window = (EvoxEditorWindow*)window;
				editor_window->m_editor->setSelection(location.line, location.column, location.line, location.column + location.length, true);
				editor_window->m_editor->focus();
			}
		}
		if (module) ex_module_destroy(module);
		ex_default_arena_destroy(&host.arena);
	}

	void toggleBreakpointAtCursor() {
		const u32 line = m_editor->getCursorLine() + 1;
		const bool enabled = toggleEvoxBreakpoint(m_app, m_path, line);
		m_editor->setBreakpoint(line - 1, enabled);
	}

	Path m_path;
	UniquePtr<CodeEditor> m_editor;
	struct AutocompleteItem {
		AutocompleteItem(StringView symbol, StringView kind, StringView file, IAllocator& allocator)
			: symbol(symbol, allocator)
			, kind(kind, allocator)
			, file(file, allocator)
		{}
		String symbol;
		String kind;
		String file;
	};

	String m_message;
	Array<AutocompleteItem> m_autocomplete_list;
	i32 m_autocomplete_selection_idx = 0;
	ExternalFileChangeDialog m_external_change;
};

struct EvoxAssetPlugin final : AssetBrowser::IPlugin, AssetCompiler::IPlugin {
	explicit EvoxAssetPlugin(StudioApp& app)
		: m_app(app)
	{
		app.getAssetCompiler().registerExtension("evox", EvoxResource::TYPE);
	}

	void findImports(const Path& path) {
		OutputMemoryStream content(m_app.getAllocator());
		if (!m_app.getEngine().getFileSystem().getContentSync(path, content)) return;

		ex_host host = {};
		ex_default_arena_create(&host.arena);
		ex_module* module = ex_module_create(&host);
		if (!module) {
			ex_default_arena_destroy(&host.arena);
			return;
		}

		ex_module_parse(module, ex_string_view{(const char*)content.data(), (i64)content.size()}, ex_string_view{path.c_str(), stringLength(path.c_str())});
		ex_unit* unit = ex_module_get_unit(module, 0);
		for (int i = 0, count = ex_unit_get_import_count(unit); i < count; ++i) {
			const ex_string_view value = ex_unit_get_import_path(unit, i);
			const StringView import_path(value.begin, value.length);
			if (startsWith(import_path, "std:")) continue;

			Path dependency;
			dependency = getEvoxImportPath(import_path);
			m_app.getAssetCompiler().registerDependency(path, dependency);
		}
		// render.evox is compiled as a second root of main.evox, see compile()
		if (path == Path(EVOX_MAIN_PATH)) m_app.getAssetCompiler().registerDependency(path, Path(EVOX_RENDER_PATH));

		ex_module_destroy(module);
		ex_default_arena_destroy(&host.arena);
	}

	void addSubresources(AssetCompiler& compiler, const Path& path, AtomicI32&) override {
		compiler.addResource(EvoxResource::TYPE, path);
		findImports(path);
	}

	void openEditor(const Path& path) override {
		auto win = UniquePtr<EvoxEditorWindow>::create(m_app.getAllocator(), path, m_app);
		m_app.getAssetBrowser().addWindow(win.move());
	}

	struct CompileContext {
		CompileContext(FileSystem& filesystem, IAllocator& allocator)
			: filesystem(filesystem)
			, allocator(allocator)
			, sources(allocator)
			, diagnostics(allocator)
			, unresolved_imports(allocator)
			, location_source(allocator)
		{}

		FileSystem& filesystem;
		IAllocator& allocator;
		Mutex mutex;
		Array<UniquePtr<OutputMemoryStream>> sources; // imported sources must outlive the module
		String diagnostics;
		String unresolved_imports;
		String location_source;
		u32 line = 0;
		u32 column = 0;
	};

	static int resolveImport(void* userdata, ex_string_view path, ex_string_view, ex_string_view* source) {
		CompileContext& ctx = *(CompileContext*)userdata;
		const StringView import_path(path.begin, path.length);
		Path file_path;
		file_path = getEvoxImportPath(import_path);
		UniquePtr<OutputMemoryStream> blob = UniquePtr<OutputMemoryStream>::create(ctx.allocator, ctx.allocator);
		if (!ctx.filesystem.getContentSync(file_path, *blob)) {
			MutexGuard lock(ctx.mutex);
			if (ctx.unresolved_imports.length() > 0) ctx.unresolved_imports.append(", ");
			ctx.unresolved_imports.append("\"");
			ctx.unresolved_imports.append(import_path);
			ctx.unresolved_imports.append("\" (");
			ctx.unresolved_imports.append(file_path.c_str());
			ctx.unresolved_imports.append(")");
			return 0;
		}
		*source = {(const char*)blob->data(), (i64)blob->size()};
		MutexGuard lock(ctx.mutex);
		ctx.sources.push(blob.move());
		return 1;
	}

	// The runtime loads bytecode only, sources and imports are resolved here.
	bool compile(const Path& src) override {
		PROFILE_FUNCTION();
		IAllocator& allocator = m_app.getAllocator();
		FileSystem& fs = m_app.getEngine().getFileSystem();
		OutputMemoryStream content(allocator);
		if (!fs.getContentSync(src, content)) {
			logError("Failed to read ", src);
			return false;
		}

		CompileContext ctx(fs, allocator);
		ex_host host = {};
		ex_default_arena_create(&host.arena);
		enableEvoxParallelCompile(host);
		host.diagnostics_userdata = &ctx;
		host.print = [](void* userdata, ex_string_view msg) {
			CompileContext* c = (CompileContext*)userdata;
			MutexGuard lock(c->mutex);
			c->diagnostics.append(StringView(msg.begin, msg.length));
		};

		host.diagnostic = [](void* userdata, ex_string_view source, u32 line, u32 column, u32) {
			CompileContext* c = (CompileContext*)userdata;
			MutexGuard lock(c->mutex);
			c->location_source = StringView(source.begin, source.length);
			c->line = line;
			c->column = column;
		};

		bool success = false;
		const char* stage = "";
		ex_module* module = ex_module_create(&host);
		if (!module) {
			stage = "failed to allocate Evox module";
		}
		else {
			// main.evox and render.evox are two roots of one bytecode, so they share a runtime (and its globals).
			// The source name of a root is what the runtime uses to find its `main`.
			const bool is_main = src == Path(EVOX_MAIN_PATH);
			const char* root_name = is_main ? EVOX_MAIN_PATH : src.c_str();
			const ex_string_view source = {(const char*)content.data(), (i64)content.size()};
			const ex_string_view name = {root_name, (i64)stringLength(root_name)};
			OutputMemoryStream render_content(allocator);
			bool has_render = is_main && fs.getContentSync(Path(EVOX_RENDER_PATH), render_content);
			// the roots are typechecked together, compiling them one by one would typecheck the first one again
			if (![&]{ PROFILE_BLOCK("evox parse root"); return ex_module_add_root(module, source, name, &resolveImport, &ctx); }()) {
				stage = "script has errors";
			}
			else if (has_render && ![&]{
				PROFILE_BLOCK("evox parse render root");
				return ex_module_add_root(module,
					ex_string_view{(const char*)render_content.data(), (i64)render_content.size()},
					ex_string_view{EVOX_RENDER_PATH, (i64)stringLength(EVOX_RENDER_PATH)},
					&resolveImport, &ctx);
			}())
			{
				stage = "render.evox has errors";
			}
			else if (![&]{ PROFILE_BLOCK("evox typecheck"); return ex_module_typecheck(module); }()) {
				stage = "script has errors";
			}
			else if (ex_bytecode* bytecode = [&]{ PROFILE_BLOCK("evox bytecode compile"); return ex_bytecode_compile(module, &host, nullptr); }()) {
				OutputMemoryStream image(allocator);
				const ex_result saved = [&]{
					PROFILE_BLOCK("evox bytecode save");
					return ex_bytecode_save(bytecode, [](void* userdata, const void* data, u64 size) {
						((OutputMemoryStream*)userdata)->write(data, size);
					}, &image);
				}();
				if (saved != EX_RESULT_OK) stage = "failed to serialize bytecode";
				else if (!m_app.getAssetCompiler().writeCompiledResource(src, Span(image.data(), (u32)image.size()))) stage = "failed to write compiled resource";
				else success = true;
				ex_bytecode_destroy(bytecode);
			}
			else {
				stage = "failed to generate bytecode";
			}
			ex_module_destroy(module);
		}
		ex_default_arena_destroy(&host.arena);
		if (!success) {
			logError(src, ": Evox compilation failed: ", stage);
			if (ctx.line > 0) logError("  at ", ctx.location_source, "(", ctx.line, ":", ctx.column, ")");
			if (ctx.unresolved_imports.length() > 0) logError("  unresolved imports: ", ctx.unresolved_imports);
			if (ctx.diagnostics.length() > 0) logError("  ", ctx.diagnostics);
		}
		return success;
	}

	bool canCreateResource() const override { return true; }
	const char* getDefaultExtension() const override { return "evox"; }
	
	void createResource(OutputMemoryStream& content) override {
		const char* template_str = R"(import "core:world"
import "core:engine/engine"

fn main(engine : Engine, world : World) : void {
	while true {
		var time_delta : f32 = yield;
		// Update logic here
	}
}
)";
		content.write(template_str, stringLength(template_str));
	}
	
	const char* getIcon() const override { return ICON_FA_FILE_CODE; }
	const char* getLabel() const override { return "Evox"; }
	ResourceType getResourceType() const override { return EvoxResource::TYPE; }

	StudioApp& m_app;
};

struct EvoxDebuggerWindow final : StudioApp::GUIPlugin {
	struct Breakpoint {
		Path source;
		u32 line;
	};

	explicit EvoxDebuggerWindow(StudioApp& app)
		: m_app(app)
		, m_breakpoints(app.getAllocator())
	{
		g_evox_debugger = this;
	}

	~EvoxDebuggerWindow() {
		if (g_evox_debugger == this) g_evox_debugger = nullptr;
	}

	const char* getName() const override { return "evox_debugger_control"; }
	bool isOpen() const { return m_is_open; }
	void setOpen(bool open) { m_is_open = open; }

	Array<Breakpoint>& getBreakpoints() { return m_breakpoints; }
	const Array<Breakpoint>& getBreakpoints() const { return m_breakpoints; }

	bool toggleBreakpoint(const Path& source, u32 line) {
		World* world = m_app.getWorldEditor().getWorld();
		EvoxModule* module = world ? static_cast<EvoxModule*>(world->getModule("evox")) : nullptr;
		for (i32 i = 0; i < m_breakpoints.size(); ++i) {
			if (m_breakpoints[i].line != line || m_breakpoints[i].source != source) continue;
			removeBreakpoint(module, source, line);
			m_breakpoints.erase(i);
			return false;
		}
		addBreakpoint(module, source, line);
		return true;
	}

	void addBreakpoint(EvoxModule* module, const Path& source, u32 line) {
		if (hasBreakpoint(source, line)) return;
		m_breakpoints.emplace(Breakpoint{source, line});
		if (module) module->setDebugBreakpoint(source, line);
	}

	void removeBreakpoint(EvoxModule* module, const Path& source, u32 line) {
		if (module) module->removeDebugBreakpoint(source, line);
	}

	void applyBreakpoints(EvoxModule* module) {
		for (const Breakpoint& breakpoint : m_breakpoints) module->setDebugBreakpoint(breakpoint.source, breakpoint.line);
	}

	void update(float) override {
		World* world = m_app.getWorldEditor().getWorld();
		EvoxModule* module = world ? static_cast<EvoxModule*>(world->getModule("evox")) : nullptr;
		if (module) applyBreakpoints(module);
	}

	void onGUI() override {
		if (!m_is_open) return;

		World* world = m_app.getWorldEditor().getWorld();
		EvoxModule* module = world ? static_cast<EvoxModule*>(world->getModule("evox")) : nullptr;
		ex_task* task = module ? module->getTask() : nullptr;
		const bool suspended = task && isDebuggerSuspended(*task);
		const bool just_suspended = suspended && !m_was_suspended;
		m_was_suspended = suspended;

		if (just_suspended) {
			ImGui::SetNextWindowFocus();
		}

		ImGui::SetNextWindowDockID(m_app.getDockspaceID(), ImGuiCond_FirstUseEver);
		if (!ImGui::Begin(ICON_FA_BUG " Evox Debugger", &m_is_open)) {
			ImGui::End();
			return;
		}

		if (module) applyBreakpoints(module);

		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4, 4));

		// Execution controls
		if (g_debugger_continue.iconButton(suspended, &m_app)) { ex_debug_resume(task, EX_DEBUG_CONTINUE); m_step_requested = true; }
		ImGui::SameLine();
		if (g_debugger_step_over.iconButton(suspended, &m_app)) { ex_debug_resume(task, EX_DEBUG_STEP_OVER); m_step_requested = true; }
		ImGui::SameLine();
		if (g_debugger_step_into.iconButton(suspended, &m_app)) { ex_debug_resume(task, EX_DEBUG_STEP_INTO); m_step_requested = true; }
		ImGui::SameLine();
		if (g_debugger_step_out.iconButton(suspended, &m_app)) { ex_debug_resume(task, EX_DEBUG_STEP_OUT); m_step_requested = true; }

		ImGui::PopStyleVar();

		if (suspended) {
			ex_debug_event event = {};
			if (ex_debug_pause_event(task, &event) == EX_RESULT_OK) {
				ImGui::Text("Suspended: %s", pauseReason(event.reason));
				if (event.reason == EX_DEBUG_PAUSE_ERROR && event.message.length > 0) {
					ImGui::TextWrapped("%.*s", int(event.message.length), event.message.begin);
				}
			}
		}

		const bool should_focus = just_suspended || m_step_requested;
		m_step_requested = false;
		if (should_focus && task && isDebuggerSuspended(*task)) {
			ex_debug_event event = {};
			if (ex_debug_pause_event(task, &event) == EX_RESULT_OK) {
				const StringView src_name(event.location.source_name.begin, event.location.source_name.length);
				const Path path = evoxSourcePath(src_name);
				m_app.getAssetBrowser().openEditor(path);
				AssetEditorWindow* win = m_app.getAssetBrowser().getWindow(path);
				if (win) {
					win->m_focus_request = true;
					auto* exwin = (EvoxEditorWindow*)win;
					const u32 line_zero = event.location.line > 0 ? event.location.line - 1 : 0;
					exwin->m_editor->setSelection(line_zero, 0, line_zero, 0, true);
					exwin->m_editor->focus();
				}
			}
		}

		ImGui::Separator();

		// Breakpoints list
		if (ImGui::CollapsingHeader(ICON_FA_CIRCLE " Breakpoints", ImGuiTreeNodeFlags_DefaultOpen)) {
			if (m_breakpoints.empty()) {
				ImGui::TextDisabled("No breakpoints set");
			} else {
				for (i32 i = 0; i < m_breakpoints.size(); ++i) {
					auto& bp = m_breakpoints[i];
					ImGui::PushID((int)i);
					ImGui::BulletText("%s", bp.source.c_str());
					ImGui::SameLine();
					ImGui::TextDisabled(":%u", bp.line);
					ImGui::SameLine(ImGui::GetWindowWidth() - 70);
					if (ImGuiEx::IconButton(ICON_FA_TRASH, "Remove")) {
						removeBreakpoint(module, bp.source, bp.line);
						m_breakpoints.erase(i);
						ImGui::PopID();
						break;
					}
					ImGui::PopID();
				}
			}
		}

		// Call stack
		ImGui::Separator();
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(ICON_FA_LIST " Call Stack");

		if (!suspended) {
			ImGui::TextDisabled(task ? "Running" : "Waiting for runtime...");
		} else {
			ex_debug_event event = {};
			ex_debug_pause_event(task, &event);
			ImGui::Separator();

			if (ImGui::BeginTable("debugger_callstack", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY)) {
				ImGui::TableSetupColumn("#");
				ImGui::TableSetupColumn("Function");
				ImGui::TableSetupColumn("Source");
				ImGui::TableHeadersRow();
				const u32 frame_count = ex_debug_stack_depth(task);
				if (g_debug_frame_index >= frame_count) g_debug_frame_index = 0;
				for (u32 i = 0; i < frame_count; ++i) {
					ex_debug_location location;
					ex_debug_frame_location(task, i, &location);
					const ex_string_view name = ex_debug_frame_function_name(task, i);
					ImGui::TableNextRow();
					ImGui::TableNextColumn();
					ImGui::Text("%u", i);
					ImGui::TableNextColumn();
					ImGui::PushID((int)i);
					if (ImGui::Selectable("##frame", g_debug_frame_index == i, ImGuiSelectableFlags_SpanAllColumns)) {
						g_debug_frame_index = i;
					}
					ImGui::PopID();
					ImGui::SameLine();
					ImGui::TextWrapped("%.*s", int(name.length), name.begin);
					ImGui::TableNextColumn();
					ImGui::TextWrapped("%.*s:%u",
						int(location.source_name.length), location.source_name.begin, location.line);
					if (ImGui::IsItemHovered()) {
						ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
						if (ImGui::IsMouseDoubleClicked(0)) {
							const StringView src_name(location.source_name.begin, location.source_name.length);
							const Path path = evoxSourcePath(src_name);
							m_app.getAssetBrowser().openEditor(path);
							AssetEditorWindow* win = m_app.getAssetBrowser().getWindow(path);
							if (win) {
								auto* exwin = (EvoxEditorWindow*)win;
								const u32 line_zero = location.line > 0 ? location.line - 1 : 0;
								exwin->m_editor->setSelection(line_zero, 0, line_zero, 0, true);
							}
						}
					}
				}
				ImGui::EndTable();
			}
		}

		if (!module) {
			ImGui::Spacing();
			ImGui::TextDisabled(ICON_FA_EXCLAMATION " No active world module");
		}

		ImGui::End();
	}

	static const char* pauseReason(ex_debug_pause_reason reason) {
		switch (reason) {
			case EX_DEBUG_PAUSE_BREAKPOINT: return "breakpoint";
			case EX_DEBUG_PAUSE_STEP: return "step";
			case EX_DEBUG_PAUSE_ERROR: return "error";
			case EX_DEBUG_PAUSE_YIELD: return "yield";
		}
		return "unknown";
	}

	bool hasBreakpoint(const Path& source, u32 line) const {
		for (const Breakpoint& breakpoint : m_breakpoints) {
			if (breakpoint.line == line && breakpoint.source == source) return true;
		}
		return false;
	}

	StudioApp& m_app;
	Array<Breakpoint> m_breakpoints;
	bool m_is_open = true;
	bool m_was_suspended = false;
	bool m_step_requested = false;
};

static void applyEvoxBreakpointMarkers(CodeEditor& editor, const Path& path) {
	if (!g_evox_debugger) return;
	for (const auto& bp : g_evox_debugger->getBreakpoints()) {
		if (bp.source == path) editor.setBreakpoint(bp.line - 1, true);
	}
}

struct EvoxVariablesWindow final : StudioApp::GUIPlugin {
	explicit EvoxVariablesWindow(StudioApp& app)
		: m_app(app)
		, m_is_open(true) {
		m_filter[0] = '\0';
	}
	const char* getName() const override { return "evox_variables"; }
	bool isOpen() const { return m_is_open; }
	void setOpen(bool open) { m_is_open = open; }
	static bool nameMatchesFilter(ex_string_view name, const char* filter) {
		if (!filter || !filter[0]) return true;
		for (const char* c = name.begin; c < name.begin + name.length; ++c) {
			const char* f = filter;
			const char* n = c;
			while (*f && n < name.begin + name.length && toLower(*n) == toLower(*f)) {
				++n;
				++f;
			}
			if (!*f) return true;
		}
		return false;
	}

	void onGUI() override {
		if (!m_is_open) return;
		ImGui::SetNextWindowDockID(m_app.getDockspaceID(), ImGuiCond_FirstUseEver);
		if (!ImGui::Begin(ICON_FA_CUBE " Variables", &m_is_open)) {
			ImGui::End();
			return;
		}
		World* world = m_app.getWorldEditor().getWorld();
		EvoxModule* module = world ? static_cast<EvoxModule*>(world->getModule("evox")) : nullptr;
		ex_runtime* runtime = module ? module->getDebugRuntime() : nullptr;
		ex_task* task = module ? module->getTask() : nullptr;
		g_debug_runtime = runtime;

		const bool suspended = task && isDebuggerSuspended(*task);
		if (!task) {
			ImGui::TextDisabled("Waiting for runtime...");
		} else if (!suspended) {
			ImGui::TextDisabled("Pause the script to inspect variables.");
		} else {
			ImGui::InputTextWithHint("##filter", "Filter variables...", m_filter, sizeof(m_filter), ImGuiInputTextFlags_AutoSelectAll);
			const bool has_filter = m_filter[0] != '\0';

			const ImGuiTableFlags table_flags = ImGuiTableFlags_BordersInnerV
				| ImGuiTableFlags_Resizable
				| ImGuiTableFlags_RowBg
				| ImGuiTableFlags_ScrollY;
			if (ImGui::BeginTable("evox_variables", 2, table_flags)) {
				ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.5f);
				ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.5f);
				ImGui::TableSetupScrollFreeze(0, 1);
				ImGui::TableHeadersRow();

				const u32 frame_count = ex_debug_stack_depth(task);
				if (g_debug_frame_index >= frame_count) g_debug_frame_index = 0;
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				if (has_filter) ImGui::SetNextItemOpen(true, ImGuiCond_Always);
				const bool locals_open = ImGui::TreeNodeEx("Locals", ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DefaultOpen);
				ImGui::TableNextColumn();
				if (locals_open) {
					for (u32 i = 0, n = ex_debug_frame_local_count(task, g_debug_frame_index); i < n; ++i) {
						const ex_string_view name = ex_debug_local_name(task, g_debug_frame_index, i);
						if (has_filter && !nameMatchesFilter(name, m_filter)) continue;
						const ex_type* type = ex_debug_local_type(task, g_debug_frame_index, i);
						if (!type) continue;
						void* value = ex_debug_local_value(task, g_debug_frame_index, i, nullptr);
						ImGui::PushID((int)i);
						drawVariable(name, type, value, false, &m_app.getWorldEditor());
						ImGui::PopID();
					}
					ImGui::TreePop();
				}

				ex_debug_location location = {};
				if (ex_debug_frame_location(task, g_debug_frame_index, &location) == EX_RESULT_OK
					&& location.source_name.length > 0) {
					ImGui::PushID("globals");
					auto drawFileGlobals = [&](u32 unit_index, bool current_file) {
						const ex_string_view source = ex_debug_unit_source_name(runtime, unit_index);
						if (source.length == 0 || isEvoxPrefixedImport(StringView(source.begin, source.length))) return;
						const bool source_matches = has_filter && nameMatchesFilter(source, m_filter);
						auto isVisible = [&](u32 index) {
							return ex_debug_global_unit(runtime, index) == unit_index
								&& ex_debug_global_type(runtime, index)
								&& (!has_filter || source_matches || nameMatchesFilter(ex_debug_global_name(runtime, index), m_filter));
						};
						const u32 count = ex_debug_global_count(runtime);
						bool visible = false;
						for (u32 i = 0; i < count && !visible; ++i) visible = isVisible(i);
						if (!visible) return;

						ImGui::TableNextRow();
						ImGui::TableNextColumn();
						ImGui::PushID(source.begin, source.begin + source.length);
						if (has_filter) ImGui::SetNextItemOpen(true, ImGuiCond_Always);
						const ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_SpanAvailWidth
							| (current_file ? ImGuiTreeNodeFlags_DefaultOpen : 0);
						const bool open = ImGui::TreeNodeEx("##file", flags, "%.*s", int(source.length), source.begin);
						ImGui::TableNextColumn();
						if (open) {
							for (u32 i = 0; i < count; ++i) {
								if (!isVisible(i)) continue;
								const ex_string_view name = ex_debug_global_name(runtime, i);
								const ex_type* type = ex_debug_global_type(runtime, i);
								void* value = ex_debug_global_value(runtime, i, nullptr);
								ImGui::PushID((int)i);
								drawVariable(name, type, value, false, &m_app.getWorldEditor());
								ImGui::PopID();
							}
							ImGui::TreePop();
						}
						ImGui::PopID();
					};
					const u32 unit = ex_debug_find_unit(runtime, location.source_name);
					drawFileGlobals(unit, true);
					for (u32 i = 0, count = ex_debug_unit_import_count(runtime, unit); i < count; ++i) {
						drawFileGlobals(ex_debug_unit_import(runtime, unit, i), false);
					}
					ImGui::PopID();
				}
				ImGui::EndTable();
			}
		}

		ImGui::End();
	}

	StudioApp& m_app;
	bool m_is_open;
	char m_filter[64];
};

struct EvoxSymbolsPopup final : StudioApp::GUIPlugin {
	explicit EvoxSymbolsPopup(StudioApp& app) : m_app(app), m_index(app) { m_filter.clear(); }
	const char* getName() const override { return "evox_symbols_popup"; }
	void open() {
		m_open = true;
		m_focus_filter = true;
		m_index.build(Path("main.evox"));
	}
	static bool nameMatchesFilter(ex_string_view name, const char* filter) {
		if (!filter || !filter[0]) return true;
		for (const char* c = name.begin; c < name.begin + name.length; ++c) {
			const char* f = filter;
			const char* n = c;
			while (*f && n < name.begin + name.length && toLower(*n) == toLower(*f)) { ++n; ++f; }
			if (!*f) return true;
		}
		return false;
	}

	void onGUI() override {
		if (m_open) ImGui::OpenPopup("evox_symbols_palette");
		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		ImVec2 size = viewport->Size;
		size.x *= 0.4f;
		size.y *= 0.8f;
		const ImVec2 pos = ImVec2(viewport->Pos.x + (viewport->Size.x - size.x) * 0.5f,
			viewport->Pos.y + (viewport->Size.y - size.y) * 0.5f);
		ImGui::SetNextWindowPos(pos);
		ImGui::SetNextWindowSize(size, ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(500, 300), ImGuiCond_Always);
		if (!ImGui::BeginPopup("evox_symbols_palette", ImGuiWindowFlags_NoNavInputs)) {
			m_open = false;
			return;
		}
		ImGui::TextUnformatted("Evox Symbols");
		if (m_open || m_focus_filter) {
			ImGui::SetKeyboardFocusHere();
			m_focus_filter = false;
		}
		ImGui::SetNextItemWidth(-1);
		const bool filter_changed = m_filter.gui("Filter symbols...", -1, m_open || m_focus_filter, nullptr, true);
		m_focus_filter = false;
		if (filter_changed) m_selected = 0;
		if (!m_filter.isActive()) {
			m_selected = -1;
			ImGui::TextDisabled("Type to search symbols...");
			ImGui::EndPopup();
			m_open = false;
			return;
		}
		ex_module* debug_module = m_index.module();
		if (!debug_module) {
			ImGui::TextDisabled("main.evox does not compile");
			ImGui::EndPopup();
			m_open = false;
			return;
		}
		const u32 unit_count = ex_module_get_unit_count(debug_module);
		const bool filter_focused = ImGui::IsItemFocused();
		const int move = filter_focused && ImGui::IsKeyPressed(ImGuiKey_DownArrow) ? 1
			: filter_focused && ImGui::IsKeyPressed(ImGuiKey_UpArrow) ? -1 : 0;
		const bool activate = filter_focused && ImGui::IsKeyPressed(ImGuiKey_Enter);
		int visible_index = 0;
		for (u32 unit_index = 0; unit_index < unit_count; ++unit_index) {
			ex_unit* unit = ex_module_get_unit(debug_module, unit_index);
			const ex_string_view source = ex_unit_get_path(unit);
			const int symbol_count = ex_unit_get_symbols_count(unit);
			for (int symbol_index = 0; symbol_index < symbol_count; ++symbol_index) {
				const ex_symbol_desc symbol = ex_unit_get_symbol(unit, symbol_index);
				const StaticString<512> searchable(
					StringView(symbol.name.begin, symbol.name.length), " ", StringView(source.begin, source.length));
				if (!m_filter.pass(searchable)) continue;
				const char* kind = "symbol";
				switch (symbol.kind) {
					case EX_SYM_KIND_VARIABLE: kind = "variable"; break;
					case EX_SYM_KIND_CONST: kind = "const"; break;
					case EX_SYM_KIND_COMPTIME: kind = "comptime"; break;
					case EX_SYM_KIND_IMPORT: kind = "import"; break;
					default: break;
				}
				const bool selected = visible_index == m_selected;
				const bool choose = selected && activate;
				ImGui::PushID((int)unit_index);
				ImGui::PushID(symbol_index);
				if (ImGui::Selectable("##symbol", selected) || choose) {
					const Path path = evoxSourcePath(StringView(source.begin, source.length));
					m_app.getAssetBrowser().openEditor(path);
					if (AssetEditorWindow* window = m_app.getAssetBrowser().getWindow(path)) {
						auto* editor_window = (EvoxEditorWindow*)window;
						const u32 line = symbol.line > 0 ? symbol.line - 1 : 0;
						const u32 column = symbol.column > 0 ? symbol.column - 1 : 0;
						editor_window->m_editor->setSelection(line, column, line, column, true);
						editor_window->m_editor->focus();
					}
					ImGui::CloseCurrentPopup();
				}
				if (selected && m_scroll_to_selected) {
					ImGui::SetScrollHereY();
					m_scroll_to_selected = false;
				}
				ImGui::PopID();
				ImGui::PopID();
				++visible_index;
				ImGui::SameLine();
				ImGui::Text("%.*s", int(symbol.name.length), symbol.name.begin);
				ImGui::SameLine(280);
				ImGui::TextDisabled("%s  %.*s", kind, int(source.length), source.begin);
			}
		}
		if (visible_index == 0) {
			ImGui::TextDisabled("No matching symbols");
			m_selected = -1;
		} else {
			if (m_selected < 0 || m_selected >= visible_index) m_selected = 0;
			if (move > 0) {
				m_selected = (m_selected + 1) % visible_index;
				m_scroll_to_selected = true;
			}
			if (move < 0) {
				m_selected = (m_selected + visible_index - 1) % visible_index;
				m_scroll_to_selected = true;
			}
		}
		ImGui::EndPopup();
		m_open = false;
	}

	StudioApp& m_app;
	EvoxSymbolIndex m_index;
	bool m_open = false;
	bool m_focus_filter = false;
	int m_selected = -1;
	bool m_scroll_to_selected = false;
	TextFilter m_filter;
};

static bool toggleEvoxBreakpoint(StudioApp& app, const Path& source, u32 line) {
	if (!g_evox_debugger) return false;
	return g_evox_debugger->toggleBreakpoint(source, line);
}

static Action g_toggle_variables_window{"Evox", "Variables window", "Show/hide variables window", "evox_toggle_variables", ICON_FA_CUBE, Action::Type::TOOL};
static Action g_show_evox_symbols{"Evox", "Symbols", "Show Evox symbols", "evox_symbols", ICON_FA_LIST, Action::Type::NORMAL};

struct EvoxDataCommand final : IEditorCommand {
	EvoxDataCommand(WorldEditor& editor, EntityRef entity, const ex_type* type, bool add)
		: m_editor(editor)
		, m_entity(entity)
		, m_type(type)
		, m_add(add)
	{}

	bool execute() override { return apply(m_add); }
	void undo() override { apply(!m_add); }
	const char* getType() override { return m_add ? "add_evox_data" : "remove_evox_data"; }
	bool merge(IEditorCommand&) override { return false; }

	bool apply(bool add) {
		World* world = m_editor.getWorld();
		if (!world || !world->hasEntity(m_entity)) return false;
		EvoxModule* module = static_cast<EvoxModule*>(world->getModule("evox"));
		if (!module) return false;
		return add ? module->addEvoxData(m_entity, m_type) : module->removeEvoxData(m_entity, m_type);
	}

	WorldEditor& m_editor;
	EntityRef m_entity;
	const ex_type* m_type;
	bool m_add;
};

struct EvoxPropertyGridPlugin final : PropertyGrid::IPlugin {
	void onGUI(PropertyGrid& grid, Span<const EntityRef> entities, ComponentType cmp_type, const TextFilter& filter, WorldEditor& editor) override {
		if (entities.length() != 1) return;
		World* world = editor.getWorld();
		IModule* base_module = world ? world->getModule(cmp_type) : nullptr;
		if (!base_module || !equalStrings(base_module->getName(), "evox")) return;

		EvoxModule& module = static_cast<EvoxModule&>(*base_module);
		const EntityRef entity = entities[0];
		for (u32 i = 0, count = module.getEvoxDataCount(entity); i < count; ++i) {
			const ex_type* type = module.getEvoxDataType(entity, i);
			if (!type) continue;
			const ex_string_view ex_name = ex_type_get_name(type);
			const StringView name(ex_name.begin, ex_name.length);
			if (filter.isActive() && !filter.pass(name)) continue;

			ImGui::PushID(type);
			if (ImGuiEx::IconButton(ICON_FA_TIMES, "Remove data")) {
				UniquePtr<IEditorCommand> command = UniquePtr<EvoxDataCommand>::create(
					editor.getAllocator(), editor, entity, type, false);
				editor.executeCommand(command.move());
				ImGui::PopID();
				break;
			}
			ImGui::SameLine();
			const bool open = ImGui::TreeNodeEx("##data", ImGuiTreeNodeFlags_SpanFullWidth, "%.*s", int(name.length), name.data);
			if (open) {
				if (ImGui::BeginTable("##data_table", 2, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable)) {
					ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.5f);
					ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.5f);
					const void* value = module.getEvoxData(entity, type);
					const ex_type_kind kind = ex_type_get_kind(type);
					if (kind == EX_TYPE_STRUCT) {
						for (u32 j = 0, n = ex_type_struct_field_count(type); j < n; ++j) {
							const ex_string_view field_name = ex_type_struct_field_name(type, j);
							const ex_type* field_type = ex_type_struct_field_type(type, j);
							const u32 offset = ex_type_struct_field_offset(type, j);
							drawVariable(field_name
								, field_type
								, value ? (void*)((const u8*)value + offset) : nullptr
								, true
								, &editor
								, &grid);
						}
					}
					else {
						static const char value_name[] = "value";
						drawVariable({value_name, lengthOf(value_name) - 1}, type, (void*)value, true, &editor, &grid);
					}
					ImGui::EndTable();
				}
				ImGui::TreePop();
			}
			ImGui::PopID();
		}

		if (ImGui::Button(ICON_FA_PLUS " Add data")) ImGui::OpenPopup("evox_add_data");
		if (ImGui::BeginPopup("evox_add_data")) {
			for (const ex_type* type : module.getEvoxDataTypes()) {
				if (module.hasEvoxData(entity, type)) continue;
				const ex_string_view ex_name = ex_type_get_name(type);
				const StringView name(ex_name.begin, ex_name.length);
				if (ImGui::MenuItem(StaticString<128>(name))) {
					UniquePtr<IEditorCommand> command = UniquePtr<EvoxDataCommand>::create(
						editor.getAllocator(), editor, entity, type, true);
					editor.executeCommand(command.move());
				}
			}
			ImGui::EndPopup();
		}
	}

};

struct EvoxDataAddComponentPlugin final : StudioApp::IAddComponentPlugin {
	explicit EvoxDataAddComponentPlugin(StudioApp& app) : m_app(app) {}

	const char* getLabel() const override { return "Evox/Data"; }

	void onGUI(bool create_entity, bool from_filter, EntityPtr parent, WorldEditor& editor) override {
		World* world = editor.getWorld();
		EvoxModule* module = world ? static_cast<EvoxModule*>(world->getModule("evox")) : nullptr;
		if (!module) return;

		const char* label = from_filter ? getLabel() : "Data";
		if (!ImGui::BeginMenu(label)) return;
		for (const ex_type* type : module->getEvoxDataTypes()) {
			const ex_string_view ex_name = ex_type_get_name(type);
			const StringView name(ex_name.begin, ex_name.length);
			if (!ImGui::MenuItem(StaticString<128>(name))) continue;

			editor.beginCommandGroup("createEntityWithEvoxData");
			if (create_entity) {
				EntityRef entity = editor.addEntity();
				editor.selectEntities(Span(&entity, 1), false);
			}
			const Span<const EntityRef> selected = editor.getSelectedEntities();
			editor.addComponent(selected, reflection::getComponentType("evox"));
			UniquePtr<IEditorCommand> command = UniquePtr<EvoxDataCommand>::create(
				editor.getAllocator(), editor, selected[0], type, true);
			editor.executeCommand(command.move());
			if (parent.isValid()) editor.makeParent(parent, selected[0]);
			editor.endCommandGroup();
			editor.lockGroupCommand();
		}
		ImGui::EndMenu();
	}

	StudioApp& m_app;
};

// `render.evox` is mandatory, create it in projects that don't have one so that they get the default frame.
struct EvoxRenderTemplatePlugin final : StudioApp::GUIPlugin {
	explicit EvoxRenderTemplatePlugin(StudioApp& app) : m_app(app) {}

	const char* getName() const override { return "evox_render_template"; }
	void onGUI() override {}

	void setProjectDir(const char*) override {
		FileSystem& fs = m_app.getEngine().getFileSystem();
		if (fs.fileExists("render.evox")) return;

		// render.evox runs in the runtime of main.evox, so there has to be one
		if (!fs.fileExists("main.evox")) {
			static const char main_content[] =
				"import \"core:world\"\n"
				"import \"core:engine/engine\"\n"
				"\n"
				"fn main(engine : Engine, world : World) : void {}\n";
			if (!fs.saveContentSync(Path("main.evox"), Span((const u8*)main_content, sizeof(main_content) - 1))) {
				logError("Failed to create main.evox");
				return;
			}
			logInfo("Created main.evox");
		}

		static const char content[] =
			"import \"core:render\"\n"
			"import \"core:render/frame\" as frame\n"
			"\n"
			"// The 3D frame of this project, see core:render/frame. `frame.renderFrame` renders the engine's default frame with its\n"
			"// postprocesses (atmosphere, SSAO, depth of field, bloom, antialiasing, film grain). To change the frame or add your own\n"
			"// effects, copy frame.evox into the project and call your copy, or add your code around the call.\n"
			"fn main(ctx : Context) : RenderBuffer {\n"
			"	return frame.renderFrame(ctx);\n"
			"}\n"
			"\n"
			"// Called by Studio in the Debug popup of a view, draw ImGui widgets of the settings of your effects.\n"
			"fn debugUI(ctx : Context) : void {\n"
			"	frame.debugUI(ctx);\n"
			"}\n";
		if (!fs.saveContentSync(Path("render.evox"), Span((const u8*)content, sizeof(content) - 1))) {
			logError("Failed to create render.evox");
			return;
		}
		// render.evox is a dependency of main.evox, the asset compiler recompiles it and the Evox system reloads it
		logInfo("Created render.evox with the default frame");
	}

	StudioApp& m_app;
};

struct EvoxPlugin : StudioApp::IPlugin {
	explicit EvoxPlugin(StudioApp& app)
		: m_app(app)
		, m_asset_plugin(app)
		, m_debugger(app)
		, m_variables_window(app)
		, m_symbols_popup(app)
		, m_render_template(app)
		, m_add_data_plugin(nullptr)
	{
		m_add_data_plugin = LUMIX_NEW(app.getAllocator(), EvoxDataAddComponentPlugin)(app);
	}

	const char* getName() const override { return "evox"; }

	void init() override {
		const char* evox_exts[] = {"evox"};
		g_toggle_evox_breakpoint.shortcut = os::Keycode::F8;
		g_debugger_continue.shortcut = os::Keycode::F1;
		g_debugger_step_over.shortcut = os::Keycode::F2;
		g_debugger_step_into.shortcut = os::Keycode::F3;
		g_debugger_step_out.shortcut = os::Keycode::SHIFT | os::Keycode::F11;
		g_show_evox_symbols.shortcut = os::Keycode::CTRL | os::Keycode::Q;
		m_app.getAssetBrowser().addPlugin(m_asset_plugin, Span(evox_exts));
		m_app.getAssetCompiler().addPlugin(m_asset_plugin, Span(evox_exts));
		// main.evox compiles render.evox as a second root. Its import scan only runs when main.evox changes, so the edge is registered
		// here, otherwise a change to render.evox (or to a file it imports) would not recompile main.evox after a restart.
		m_app.getAssetCompiler().registerDependency(Path(EVOX_MAIN_PATH), Path(EVOX_RENDER_PATH));
		m_app.registerComponent("", "evox", *m_add_data_plugin);
		m_app.getPropertyGrid().addPlugin(m_property_grid_plugin);
		m_app.addPlugin(m_debugger);
		m_app.addPlugin(m_variables_window);
		m_app.addPlugin(m_symbols_popup);
		m_app.addPlugin(m_render_template);
	}

	void update(float) override {
		if (m_debugger_action.request) {
			m_debugger.setOpen(!m_debugger.isOpen());
			m_debugger_action.request = false;
		}
		if (g_toggle_variables_window.request) {
			m_variables_window.setOpen(!m_variables_window.isOpen());
			g_toggle_variables_window.request = false;
		}
		if (g_show_evox_symbols.request || m_app.checkShortcut(g_show_evox_symbols, true)) {
			m_symbols_popup.open();
			g_show_evox_symbols.request = false;
		}

		// Handle debugger shortcuts globally
		World* world = m_app.getWorldEditor().getWorld();
		EvoxModule* module = world ? static_cast<EvoxModule*>(world->getModule("evox")) : nullptr;
		ex_task* task = module ? module->getTask() : nullptr;

		if (task && isDebuggerSuspended(*task)) {
			if (m_app.checkShortcut(g_debugger_continue, true)) { ex_debug_resume(task, EX_DEBUG_CONTINUE); m_debugger.m_step_requested = true; }
			if (m_app.checkShortcut(g_debugger_step_over, true)) { ex_debug_resume(task, EX_DEBUG_STEP_OVER); m_debugger.m_step_requested = true; }
			if (m_app.checkShortcut(g_debugger_step_into, true)) { ex_debug_resume(task, EX_DEBUG_STEP_INTO); m_debugger.m_step_requested = true; }
			if (m_app.checkShortcut(g_debugger_step_out, true)) { ex_debug_resume(task, EX_DEBUG_STEP_OUT); m_debugger.m_step_requested = true; }
		}
	}

	bool showGizmo(struct WorldView& view, struct ComponentUID cmp) override {
		return false;
	}

	~EvoxPlugin() {
		m_app.getPropertyGrid().removePlugin(m_property_grid_plugin);
		m_app.removePlugin(m_variables_window);
		m_app.removePlugin(m_render_template);
		m_app.removePlugin(m_symbols_popup);
		m_app.removePlugin(m_debugger);
		m_app.getAssetBrowser().removePlugin(m_asset_plugin);
		m_app.getAssetCompiler().removePlugin(m_asset_plugin);
	}

private:
	StudioApp& m_app;
	EvoxAssetPlugin m_asset_plugin;
	EvoxDebuggerWindow m_debugger;
	EvoxVariablesWindow m_variables_window;
	EvoxSymbolsPopup m_symbols_popup;
	EvoxRenderTemplatePlugin m_render_template;
	EvoxDataAddComponentPlugin* m_add_data_plugin;
	EvoxPropertyGridPlugin m_property_grid_plugin;
	Action m_debugger_action{"Evox", "Debugger", "Evox Debugger", "evox_debugger", ICON_FA_BUG, Action::Type::TOOL};
};

LUMIX_STUDIO_ENTRY(evox) {
	auto& allocator = app.getAllocator();
	return LUMIX_NEW(allocator, EvoxPlugin)(app);
}

} // namespace Lumix
