// .ptx: particle systems scripted in Evox, see engine/scripts/core/particles.evox.

#include "particle_editor.h"
#include "core/log.h"
#include "core/profiler.h"
#include "core/string.h"
#include "core/tag_allocator.h"
#include "editor/action.h"
#include "editor/asset_browser.h"
#include "editor/asset_compiler.h"
#include "editor/editor_asset.h"
#include "editor/settings.h"
#include "editor/studio_app.h"
#include "editor/utils.h"
#include "engine/engine.h"
#include "engine/file_system.h"
#include "evox/capi.h"
#include "evox/arena.h"
#include "evox/evox_import.h"
#include "engine/component_types.h"
#include "engine/world.h"
#include "renderer/editor/world_viewer.h"
#include "renderer/particle_system.h"
#include "renderer/render_module.h"
#include <imgui/imgui.h>

namespace Lumix {

// Compiles .ptx `source` with its imports and calls `f(module, host)` with the compiled module.
template <typename F>
bool withParticleEvoxModule(FileSystem& fs, const Path& path, StringView source, String& error, IAllocator& allocator, F&& f) {
	struct Context {
		Context(FileSystem& fs, String& error, IAllocator& allocator)
			: fs(fs)
			, error(error)
			, allocator(allocator)
			, sources(allocator)
		{}

		FileSystem& fs;
		String& error;
		IAllocator& allocator;
		Array<OutputMemoryStream> sources; // imported sources must outlive the module
	} ctx(fs, error, allocator);

	auto resolve_import = [](void* userdata, ex_string_view import, ex_string_view, ex_string_view* source) -> int {
		Context& ctx = *(Context*)userdata;
		const Path file = getEvoxImportPath(StringView(import.begin, import.length));
		OutputMemoryStream& blob = ctx.sources.emplace(ctx.allocator);
		if (!ctx.fs.getContentSync(file, blob)) {
			ctx.sources.pop();
			ctx.error.append("could not resolve import \"", StringView(import.begin, import.length), "\" (", file, ")\n");
			return 0;
		}
		*source = {(const char*)blob.data(), (i64)blob.size()};
		return 1;
	};

	ex_host host = {};
	ex_default_arena_create(&host.arena);
	host.diagnostics_userdata = &ctx;
	host.print = [](void* userdata, ex_string_view msg) { ((Context*)userdata)->error.append(StringView(msg.begin, msg.length)); };
	host.diagnostic = [](void* userdata, ex_string_view source, u32 line, u32 column, u32) {
		const StaticString<64> position("(", line, ":", column, "): ");
		((Context*)userdata)->error.append(StringView(source.begin, source.length), position);
	};

	bool success = false;
	if (ex_module* module = ex_module_create(&host)) {
		// the root's name is its path, the engine finds the script's `Globals` struct by it
		const ex_string_view name = {path.c_str(), (i64)stringLength(path.c_str())};
		if (ex_module_compile(module, {source.data, (i64)source.size()}, name, resolve_import, &ctx) == EX_RESULT_OK) {
			success = f(module, host);
		}
		ex_module_destroy(module);
	}
	ex_default_arena_destroy(&host.arena);
	return success;
}

bool compileParticleEvox(FileSystem& fs, const Path& path, StringView source, OutputMemoryStream& output, String& error, IAllocator& allocator) {
	return withParticleEvoxModule(fs, path, source, error, allocator, [&](ex_module* module, ex_host& host) {
		ex_bytecode* bytecode = ex_bytecode_compile(module, &host, nullptr);
		if (!bytecode) {
			error.append("failed to generate bytecode");
			return false;
		}
		output.write(ParticleSystemResource::EvoxHeader());
		auto write = [](void* userdata, const void* data, u64 size) { ((OutputMemoryStream*)userdata)->write(data, size); };
		const bool saved = ex_bytecode_save(bytecode, write, &output) == EX_RESULT_OK;
		if (!saved) error.append("failed to serialize bytecode");
		ex_bytecode_destroy(bytecode);
		return saved;
	});
}

struct ParticleEvoxEditorWindow : AssetEditorWindow {
	ParticleEvoxEditorWindow(const Path& path, StudioApp& app, bool& show_preview)
		: AssetEditorWindow(app)
		, m_app(app)
		, m_path(path)
		, m_viewer(app)
		, m_show_preview(show_preview)
		, m_autocomplete_list(app.getAllocator())
	{
		m_editor = createEvoxCodeEditor(m_app);
		m_editor->focus();

		OutputMemoryStream blob(app.getAllocator());
		if (app.getEngine().getFileSystem().getContentSync(path, blob)) {
			m_editor->setText(StringView((const char*)blob.data(), (u32)blob.size()));
		}

		// the preview reloads with the resource when the script is saved
		World* world = m_viewer.m_world;
		m_preview_entity = world->createEntity({0, 0, 0}, Quat::IDENTITY);
		world->createComponent(types::particle_emitter, m_preview_entity);
		RenderModule* module = (RenderModule*)world->getModule(types::particle_emitter);
		module->setParticleEmitterPath(m_preview_entity, m_path);

		m_viewer.m_viewport.pos = {0, 2, 5};
		m_viewer.m_viewport.rot = {0, 0, 1, 0};
	}

	void save() {
		OutputMemoryStream blob(m_app.getAllocator());
		m_editor->serializeText(blob);
		m_app.getAssetBrowser().saveResource(m_path, blob);
		m_dirty = false;
	}

	void fileChangedExternally() override { m_external_change.onFileChanged(); }

	void windowGUI() override {
		CommonActions& actions = m_app.getCommonActions();
		m_external_change.gui(m_app, m_path, *m_editor, m_dirty);

		if (ImGui::BeginMenuBar()) {
			if (actions.save.iconButton(m_dirty, &m_app)) save();
			if (actions.open_externally.iconButton(true, &m_app)) m_app.getAssetBrowser().openInExternalEditor(m_path);
			if (actions.view_in_browser.iconButton(true, &m_app)) m_app.getAssetBrowser().locate(m_path);
			if (ImGuiEx::IconButton(ICON_FA_ANGLE_DOUBLE_RIGHT, "Toggle preview")) m_show_preview = !m_show_preview;
			ImGui::EndMenuBar();
		}

		if (m_show_preview) {
			const float w = ImGui::GetContentRegionAvail().x / 2;
			if (ImGui::BeginChild("code_pane", ImVec2(w, 0), ImGuiChildFlags_ResizeX)) codeGUI();
			ImGui::EndChild();
			ImGui::SameLine();
			if (ImGui::BeginChild("preview_pane")) previewGUI();
			ImGui::EndChild();
		}
		else {
			codeGUI();
		}
	}

	void codeGUI() {
		if (m_editor->gui("codeeditor", ImVec2(0, 0), m_app.getMonospaceFont(), m_app.getDefaultFont())) m_dirty = true;
		if (m_editor->canHandleInput() && m_editor->getNumCursors() == 1 && m_app.checkShortcut(m_app.getCommonActions().autocomplete)) {
			showAutocomplete();
		}
		autocompletePopupGUI();
	}

	void previewGUI() {
		RenderModule* module = (RenderModule*)m_viewer.m_world->getModule(types::particle_emitter);
		ParticleSystem& system = module->getParticleEmitter(m_preview_entity);

		if (ImGuiEx::IconButton(ICON_FA_INFO_CIRCLE, "Info")) m_show_info = !m_show_info;
		ImGui::SameLine();
		const float td = m_app.getEngine().getLastTimeDelta();
		if (m_play) {
			if (ImGuiEx::IconButton(ICON_FA_PAUSE, "Pause")) m_play = false;
			module->updateParticleEmitter(m_preview_entity, td);
		}
		else {
			if (ImGuiEx::IconButton(ICON_FA_PLAY, "Play")) m_play = true;
		}
		ImGui::SameLine();
		if (ImGuiEx::IconButton(ICON_FA_STEP_FORWARD, "Next frame", !m_play)) module->updateParticleEmitter(m_preview_entity, td);
		ImGui::SameLine();
		if (ImGui::Button(ICON_FA_UNDO_ALT " Reset")) system.reset();

		if (!system.m_globals.empty() && system.getResource()) {
			ImGui::SameLine();
			if (ImGui::Button("Globals")) ImGui::OpenPopup("Globals");
			if (ImGui::BeginPopup("Globals")) {
				for (const ParticleSystemResource::Global& g : system.getResource()->getGlobals()) {
					if (g.offset + g.num_floats > (u32)system.m_globals.size()) continue;
					ImGui::PushID(&g);
					ImGuiEx::Label(g.name.c_str());
					ImGui::SetNextItemWidth(150);
					float* f = system.m_globals.begin() + g.offset;
					switch (g.num_floats) {
						case 1: ImGui::InputFloat("##v", f); break;
						case 3: ImGui::InputFloat3("##v", f); break;
						case 4: ImGui::InputFloat4("##v", f); break;
					}
					ImGui::PopID();
				}
				ImGui::EndPopup();
			}
		}

		u32 num_particles = 0;
		for (const ParticleSystem::Emitter& emitter : system.getEmitters()) num_particles += emitter.particles_count;
		ImGui::SameLine();
		ImGui::Text("Particles: %d", num_particles);

		const ImVec2 viewer_pos = ImGui::GetCursorScreenPos();
		m_viewer.gui();

		if (m_show_info && system.getResource()) {
			const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove
				| ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing;
			ImGui::SetNextWindowPos(ImVec2(viewer_pos.x + 10, viewer_pos.y + 10), ImGuiCond_Always);
			if (ImGui::Begin("Emitter Info##overlay", &m_show_info, flags)) {
				const Array<ParticleSystem::Emitter>& emitters = system.getEmitters();
				for (i32 i = 0, c = emitters.size(); i < c; ++i) {
					const ParticleSystem::Emitter& emitter = emitters[i];
					const ParticleSystemResource::Emitter& res = emitter.resource_emitter;
					ImGui::Text("Emitter %d", i + 1);
					ImGui::Indent();
					ImGui::LabelText("Particles", "%d", emitter.particles_count);
					ImGui::LabelText("Particle size", "%d B", res.particle_size);
					ImGui::LabelText("Output size", "%d B", res.vertex_stride);
					if (res.max_ribbons > 0) ImGui::LabelText("Ribbons", "%d / %d", emitter.ribbons.size(), res.max_ribbons);
					ImGui::Unindent();
				}
			}
			ImGui::End();
		}
	}

	// The names the script can use: its own and those of its imports, from its last saved version (unsaved text with a
	// half-typed name would not compile).
	void showAutocomplete() {
		m_autocomplete_list.clear();
		FileSystem& fs = m_app.getEngine().getFileSystem();
		OutputMemoryStream content(m_app.getAllocator());
		if (!fs.getContentSync(m_path, content)) return;

		const StringView prefix = m_editor->getPrefix(CodeEditor::isIdentifierChar);
		String error(m_app.getAllocator());
		const StringView source((const char*)content.data(), (u32)content.size());
		withParticleEvoxModule(fs, m_path, source, error, m_app.getAllocator(), [&](ex_module* module, ex_host&) {
			for (u32 unit_idx = 0, unit_count = ex_module_get_unit_count(module); unit_idx < unit_count; ++unit_idx) {
				ex_unit* unit = ex_module_get_unit(module, unit_idx);
				for (int i = 0, count = ex_unit_get_symbols_count(unit); i < count; ++i) {
					const ex_symbol_desc symbol = ex_unit_get_symbol(unit, i);
					if (symbol.kind == EX_SYM_KIND_INVALID || symbol.kind == EX_SYM_KIND_IMPORT) continue;
					const StringView name(symbol.name.begin, symbol.name.length);
					if (!startsWith(name, prefix)) continue;
					bool duplicate = false;
					for (const String& existing : m_autocomplete_list) duplicate = duplicate || equalStrings(existing, name);
					if (!duplicate) m_autocomplete_list.emplace(name, m_app.getAllocator());
				}
			}
			return true;
		});

		if (m_autocomplete_list.empty()) return;
		if (m_autocomplete_list.size() == 1) {
			m_editor->selectWord();
			m_editor->insertText(m_autocomplete_list[0].c_str());
			m_dirty = true;
			return;
		}
		m_autocomplete_selection_idx = 0;
		ImGui::OpenPopup("ptx_autocomplete");
		ImGui::SetNextWindowPos(m_editor->getCursorScreenPosition());
	}

	void autocompletePopupGUI() {
		if (!ImGui::BeginPopup("ptx_autocomplete", ImGuiWindowFlags_NoNav)) return;

		if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
			ImGui::CloseCurrentPopup();
			m_editor->focus();
		}
		const i32 count = m_autocomplete_list.size();
		if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) m_autocomplete_selection_idx = (m_autocomplete_selection_idx + count - 1) % count;
		if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) m_autocomplete_selection_idx = (m_autocomplete_selection_idx + 1) % count;

		const bool enter = ImGui::IsKeyPressed(ImGuiKey_Enter);
		for (i32 i = 0; i < count; ++i) {
			const bool selected = i == m_autocomplete_selection_idx;
			if (selected) ImGui::SetScrollHereY();
			if (ImGui::Selectable(m_autocomplete_list[i].c_str(), selected) || (selected && enter)) {
				m_editor->selectWord();
				m_editor->insertText(m_autocomplete_list[i].c_str());
				m_dirty = true;
				m_autocomplete_list.clear();
				ImGui::CloseCurrentPopup();
				m_editor->focus();
				break;
			}
		}
		ImGui::EndPopup();
	}

	const Path& getPath() override { return m_path; }
	const char* getName() const override { return "particle script editor"; }

	StudioApp& m_app;
	UniquePtr<CodeEditor> m_editor;
	ExternalFileChangeDialog m_external_change;
	Path m_path;
	WorldViewer m_viewer;
	EntityRef m_preview_entity;
	bool& m_show_preview;
	bool m_play = true;
	bool m_show_info = false;
	Array<String> m_autocomplete_list;
	i32 m_autocomplete_selection_idx = 0;
};

struct ParticleEvoxPlugin final : AssetBrowser::IPlugin, AssetCompiler::IPlugin {
	ParticleEvoxPlugin(StudioApp& app, IAllocator& allocator)
		: m_app(app)
		, m_allocator(allocator)
	{
		AssetCompiler& compiler = app.getAssetCompiler();
		compiler.registerExtension("ptx", ParticleSystemResource::TYPE);
		const char* exts[] = { "ptx" };
		compiler.addPlugin(*this, Span(exts));
		m_app.getAssetBrowser().addPlugin(*this, Span(exts));
		m_app.getSettings().registerOption("particle_script_preview", &m_show_preview, "Particle script", "Show preview");
	}

	~ParticleEvoxPlugin() {
		m_app.getAssetCompiler().removePlugin(*this);
		m_app.getAssetBrowser().removePlugin(*this);
	}

	// The engine loads bytecode only, sources and imports are resolved here.
	bool compile(const Path& src) override {
		PROFILE_FUNCTION();
		FileSystem& fs = m_app.getEngine().getFileSystem();
		OutputMemoryStream content(m_allocator);
		if (!fs.getContentSync(src, content)) {
			logError("Failed to read ", src);
			return false;
		}

		OutputMemoryStream output(m_allocator);
		String error(m_allocator);
		const StringView source((const char*)content.data(), (u32)content.size());
		if (!compileParticleEvox(fs, src, source, output, error, m_allocator)) {
			logError(src, ": particle script compilation failed: ", error);
			return false;
		}
		return m_app.getAssetCompiler().writeCompiledResource(src, Span(output.data(), (u32)output.size()));
	}

	// Recompile when an imported script changes.
	void registerImports(const Path& path) {
		OutputMemoryStream content(m_allocator);
		if (!m_app.getEngine().getFileSystem().getContentSync(path, content)) return;

		ex_host host = {};
		ex_default_arena_create(&host.arena);
		if (ex_module* module = ex_module_create(&host)) {
			ex_module_parse(module, {(const char*)content.data(), (i64)content.size()}, {path.c_str(), (i64)stringLength(path.c_str())});
			if (ex_unit* unit = ex_module_get_unit(module, 0)) {
				for (int i = 0, count = ex_unit_get_import_count(unit); i < count; ++i) {
					const ex_string_view import = ex_unit_get_import_path(unit, i);
					const StringView import_path(import.begin, import.length);
					if (startsWith(import_path, "std:")) continue;
					m_app.getAssetCompiler().registerDependency(path, getEvoxImportPath(import_path));
				}
			}
			ex_module_destroy(module);
		}
		ex_default_arena_destroy(&host.arena);
	}

	void addSubresources(AssetCompiler& compiler, const Path& path, AtomicI32&) override {
		compiler.addResource(ParticleSystemResource::TYPE, path);
		registerImports(path);
	}

	void openEditor(const Path& path) override {
		UniquePtr<ParticleEvoxEditorWindow> win = UniquePtr<ParticleEvoxEditorWindow>::create(m_allocator, path, m_app, m_show_preview);
		m_app.getAssetBrowser().addWindow(win.move());
	}

	bool canCreateResource() const override { return true; }
	const char* getDefaultExtension() const override { return "ptx"; }

	void createResource(OutputMemoryStream& blob) override {
		const char* content = R"(import "core:particles"
import "core:vec3"
import "core:vec4"

struct Particle {
	pos : Vec3;
	vel : Vec3;
	t : f32;
}

var particles = emitter(Particle, NoInput, BuiltinOut, {
	.draw = material("/engine/materials/particle.mat"),
	.spawn = rate(10.0),
	.emit = fn(p : *Particle, input : NoInput, ctx : *Context) : void {
		p.pos = ctx.entity_position;
		p.vel = ctx.sphere(1.0);
		p.t = 0.0;
	},
	.update = fn(p : *Particle, ctx : *Context) : bool {
		p.t += ctx.time_delta;
		p.pos = p.pos + p.vel * ctx.time_delta;
		return p.t < 1.0;
	},
	.output = fn(p : *const Particle, o : *BuiltinOut, ctx : *Context) : void {
		o.position = p.pos;
		o.scale = 0.1;
		o.color = { 1.0, 1.0, 1.0, 1.0 - p.t };
		o.rot = 0.0;
		o.frame = 0.0;
		o.emission = 0.0;
	},
});
)";
		blob.write(content, stringLength(content));
	}

	const char* getIcon() const override { return ICON_FA_FIRE; }
	const char* getLabel() const override { return "Particle script (Evox)"; }
	ResourceType getResourceType() const override { return ParticleSystemResource::TYPE; }

	StudioApp& m_app;
	IAllocator& m_allocator;
	bool m_show_preview = true;
};

namespace {

// Registers the asset plugin of particle systems, Evox particle scripts (.ptx).
struct ParticleEditorImpl : ParticleEditor {
	ParticleEditorImpl(StudioApp& app)
		: m_allocator(app.getAllocator(), "particle editor")
		, m_particle_evox_plugin(app, m_allocator)
	{}

	TagAllocator m_allocator;
	ParticleEvoxPlugin m_particle_evox_plugin;
};

} // anonymous namespace

UniquePtr<ParticleEditor> ParticleEditor::create(StudioApp& app) {
	IAllocator& allocator = app.getAllocator();
	return UniquePtr<ParticleEditorImpl>::create(allocator, app);
}

} // namespace Lumix
