#include "asset_compiler.h"
#include "core/array.h"
#include "core/atomic.h"
#include "core/hash.h"
#include "core/job_system.h"
#include "core/log.h"
#include "core/math.h"
#include "core/os.h"
#include "core/path.h"
#include "core/profiler.h"
#include "core/sync.h"
#include "core/tag_allocator.h"
#include "core/thread.h"
#include "core/tokenizer.h"
#include "editor/studio_app.h"
#include "engine/engine.h"
#include "engine/resource_manager.h"
#include "engine/resource.h"

#include <imgui/imgui.h>

namespace Lumix {

struct AssetCompilerImpl;


template<>
struct HashFunc<Path>
{
	static u32 get(const Path& key)
	{
		const u64 hash = key.getHash().getHashValue();
		return u32(hash ^ (hash >> 32));
	}
};

void AssetCompiler::IPlugin::addSubresources(AssetCompiler& compiler, const Path& path, AtomicI32&)
{
	const ResourceType type = compiler.getResourceType(path);
	if (!type.isValid()) return;
	
	compiler.addResource(type, path);
}


struct AssetCompilerImpl : AssetCompiler {
	struct CompileJob {
		u32 generation;
		Path path;
		bool compiled = false;
		// false for jobs queued as a dependent of another file: all dependents are queued up front, so they must not queue their own
		bool propagate = true;
	};

	struct LoadHook : ResourceManagerHub::LoadHook {
		LoadHook(AssetCompilerImpl& compiler) : compiler(compiler) {}
		Action onBeforeLoad(Resource& res) override { return compiler.onBeforeLoad(res); }
		void loadRaw(const Path& requester, const Path& path) override { compiler.registerDependency(requester, path); }
		AssetCompilerImpl& compiler;
	};

	AssetCompilerImpl(StudioApp& app) 
		: m_app(app)
		, m_load_hook(*this)
		, m_allocator(app.getAllocator(), "asset compiler")
		, m_plugins(m_allocator)
		, m_to_compile(m_allocator)
		, m_compiled(m_allocator)
		, m_failed(m_allocator)
		, m_registered_extensions(m_allocator)
		, m_resources(m_allocator)
		, m_generations(m_allocator)
		, m_dependencies(m_allocator)
		, m_changed_files(m_allocator)
		, m_changed_dirs(m_allocator)
		, m_on_list_changed(m_allocator)
		, m_resource_compiled(m_allocator)
		, m_on_init_load(m_allocator)
	{
		Engine& engine = app.getEngine();
		FileSystem& fs = engine.getFileSystem();

		ResourceManagerHub& rm = engine.getResourceManager();
		rm.setLoadHook(&m_load_hook);

		app.fileChanged().bind<&AssetCompilerImpl::onFileChanged>(this);
	}

	void saveResourceList() {
		if (m_scan_counter > 0) return;
		const char* project_dir = m_app.getProjectDir();
		if (!project_dir || project_dir[0] == '\0') return;

		PROFILE_FUNCTION();
		os::OutputFile file;
		FileSystem& fs = m_app.getEngine().getFileSystem();
		if (fs.open(".lumix/resources/_resources.txt_tmp", file)) {
			file << "resources = [\n";
			for (const ResourceItem& ri : m_resources) {
				file << "\"" << ri.path << "\",\n";
			}
			file << "]\n\n";
			MutexGuard lock(m_dependencies_mutex);
			file << "dependencies = {\n";
			for (auto iter : m_dependencies.iterated()) {
				file << "\t\"" << iter.key() << "\" = [\n";
				for (const Path& p : iter.value()) {
					file << "\t\t\"" << p << "\",\n";
				}
				file << "\t],\n";
			}
			file << "}\n";

			file.close();
			fs.deleteFile(".lumix/resources/_resources.txt");
			fs.moveFile(".lumix/resources/_resources.txt_tmp", ".lumix/resources/_resources.txt");
		}
		else {
			logError("Could not save .lumix/resources/_resources.txt");
		}
	}

	~AssetCompilerImpl() {
		m_app.fileChanged().unbind<&AssetCompilerImpl::onFileChanged>(this);
		saveResourceList();

		ASSERT(m_plugins.empty());
		ResourceManagerHub& rm = m_app.getEngine().getResourceManager();
		rm.setLoadHook(nullptr);
	}
	
	void setProjectDir(StringView base_path) override {
		PROFILE_FUNCTION();
		Engine& engine = m_app.getEngine();

		m_dependencies.clear();
		m_resources.clear();

		Path path(base_path, ".lumix");
		bool success = os::makePath(path.c_str());
		if (!success) logError("Could not create ", path);

		path.append("/resources");
		if (!os::dirExists(path)) {
			if (!os::makePath(path.c_str())) logError("Could not create ", path);
			else {
				os::OutputFile file;
				path.append("/_version.bin");
				if (!file.open(path.c_str())) {
					logError("Could not open ", path);
				}
				else {
					file.write(0);
					file.close();
				}
			}
		}

		os::InputFile file;
		Path version_bin_path(path, "/_version.bin");
		if (!file.open(version_bin_path.c_str())) {
			logInfo("Could not open .lumix/resources/_version.bin");
		}
		else {
			u32 version;
			file.read(version);
			file.close();
			if (version != 0) {
				logWarning("Unsupported version of .lumix/resources. Rebuilding all assets.");
				os::FileIterator* iter = os::createFileIterator(".lumix/resources", m_allocator);
				os::FileInfo info;
				bool all_deleted = true;
				while (os::getNextFile(iter, &info)) {
					if (!info.is_directory) {
						const Path filepath(".lumix/resources/", info.filename);
						if (!os::deleteFile(filepath)) {
							all_deleted = false;
						}
					}
				}
				os::destroyFileIterator(iter);

				if (!all_deleted) {
					logError("Could not delete all files in .lumix/resources, please delete the directory and restart the editor.");
				}

				os::OutputFile out_file;
				if (!out_file.open(version_bin_path.c_str())) {
					logError("Could not open .lumix/resources/_version.bin");
				}
				else {
					out_file.write(0);
					out_file.close();
				}
			}
		}

		m_init_finished = true;
		for (Resource* res : m_on_init_load) {
			LoadHook::Action action = onBeforeLoad(*res);
			if (action == LoadHook::Action::IMMEDIATE) {
				m_load_hook.continueLoad(*res, true);
				res->decRefCount();
			}
			else {
				pushToCompileQueue(Path(res->getPath()));
			}
		}
		m_on_init_load.clear();
		fillDB();
	}

	DelegateList<void(const Path&)>& listChanged() override {
		return m_on_list_changed;
	}

	DelegateList<void(Resource&, bool)>& resourceCompiled() override {
		return m_resource_compiled;
	}

	bool copyCompile(const Path& src) override {
		FileSystem& fs = m_app.getEngine().getFileSystem();
		OutputMemoryStream tmp(m_allocator);
		if (!fs.getContentSync(src, tmp)) {
			logError("Failed to read ", src);
			return false;
		}

		ASSERT(tmp.size() < 0xffFFffFF);
		return writeCompiledResource(src, Span(tmp.data(), (u32)tmp.size()), true);
	}

	bool writeCompiledResource(const Path& path, Span<const u8> data, bool try_compress) override {
		PROFILE_FUNCTION();
		constexpr u32 COMPRESSION_SIZE_LIMIT = 4096;
		OutputMemoryStream compressed(m_allocator);
		if (try_compress && data.length() > COMPRESSION_SIZE_LIMIT) {
			if (!m_app.getEngine().compress(data, compressed)) {
				logWarning("Could not compress ", path, ", using uncompressed file.");
				compressed.clear();
			}
		}

		FileSystem& fs = m_app.getEngine().getFileSystem();
		static AtomicI32 tmp_seq = 0;
		const i32 seq = tmp_seq.inc();
		const Path out_path(".lumix/resources/", path.getHash().getHashValue(), ".res");
		const Path tmp_path(".lumix/resources/", path.getHash().getHashValue(), ".", seq, ".tmp");
		os::OutputFile file;
		if (!fs.open(tmp_path, file)) {
			logError("Could not create ", tmp_path);
			return false;
		}
		CompiledResourceHeader header;
		header.decompressed_size = data.length();
		const u32 compressed_size = (u32)compressed.size();
		if (try_compress && data.length() > COMPRESSION_SIZE_LIMIT && compressed_size > 0 && compressed_size < i32(data.length() / 4 * 3)) {
			header.flags |= CompiledResourceHeader::COMPRESSED;
			(void)file.write(&header, sizeof(header));
			(void)file.write(compressed.data(), compressed_size);
		}
		else {
			(void)file.write(&header, sizeof(header));
			(void)file.write(data.begin(), data.length());
		}
		file.close();
		if (file.isError()) {
			logError("Could not write ", tmp_path);
			fs.deleteFile(tmp_path);
			return false;
		}
		if (!fs.moveFile(tmp_path, out_path)) {
			logError("Could not replace ", out_path);
			fs.deleteFile(tmp_path);
			return false;
		}
		jobs::MutexGuard guard(m_resources_mutex);
		auto iter = m_resources.find(path.getHash());
		if (!iter.isValid()) {
			// Resource scan is async, so it's not guaranteed that the resource is in the m_resources list at this point
			// If it's not, we don't need to add it to the list
			m_resources.insert(path.getHash(), {path, getResourceType(path), dirHash(path)});
		}
		return true;
	}

	static RuntimeHash dirHash(const Path& path) {
		StringView dir = Path::getDir(ResourcePath::getResource(path));
		if (!dir.empty() && (dir.back() == '\\' || dir.back() == '/')) dir.removeSuffix(1);
		return RuntimeHash(dir.data, dir.size());
	}

	void addResource(ResourceType type, const Path& path) override {
		const FilePathHash hash = path.getHash();
		jobs::MutexGuard lock(m_resources_mutex);
		if (m_resources.find(hash).isValid()) {
			m_resources[hash] = {path, type, dirHash(path)};
		}
		else {
			m_resources.insert(hash, {path, type, dirHash(path)});
			m_on_list_changed.invoke(path);
		}
	}

	ResourceType getResourceType(StringView path) const override
	{
		StringView subres = ResourcePath::getSubresource(path);
		StringView ext = Path::getExtension(subres);

		alignas(u32) char tmp[6] = {};
		makeLowercase(Span(tmp), ext);
		if (strlen(tmp) >= 5) return INVALID_RESOURCE_TYPE;
		auto iter = m_registered_extensions.find(*(u32*)tmp);
		if (iter.isValid()) return iter.value();

		return INVALID_RESOURCE_TYPE;
	}

	bool acceptExtension(StringView ext, ResourceType type) const override
	{
		alignas(u32) char tmp[6] = {};
		makeLowercase(Span(tmp), ext);
		ASSERT(strlen(tmp) < 5);
		auto iter = m_registered_extensions.find(*(u32*)tmp);
		if (!iter.isValid()) return false;
		return iter.value() == type;
	}

	void registerExtension(const char* extension, ResourceType type) override
	{
		alignas(u64) char tmp[9] = {};
		makeLowercase(Span(tmp), extension);
		ASSERT(strlen(tmp) < 9);
		u64 q = *(u64*)tmp;
		ASSERT(!m_registered_extensions.find(q).isValid());

		m_registered_extensions.insert(q, type);
	}

	void addResource(const Path& fullpath) {
		char ext[10];
		copyString(Span(ext), Path::getExtension(fullpath));
		makeLowercase(Span(ext), ext);
		
		auto iter = m_plugins.find(RuntimeHash(ext));
		if (!iter.isValid()) return;

		iter.value()->addSubresources(*this, fullpath, m_scan_counter);
	}

	
	// `propagate_visited`: if set, assets that import a file changed since the list was saved are recompiled too (the file watcher does that only while
	// we are running, files changed while the editor was closed would leave stale compiled dependents)
	void processDir(StringView dir, u64 list_last_modified, Array<Path>* propagate_visited = nullptr) {
		FileSystem& fs = m_app.getEngine().getFileSystem();
		auto* iter = fs.createFileIterator(dir);
		if (!iter) return; // the directory can be removed while we are processing stuff
		os::FileInfo info;
		while (getNextFile(iter, &info)) {
			if (info.filename[0] == '.') continue;

			if (info.is_directory) {
				char child_path[MAX_PATH];
				copyString(child_path, dir);
				if(!dir.empty()) catString(child_path, "/");
				catString(child_path, info.filename);
				const Path child(child_path[0] == '/' ? child_path + 1 : child_path);
				if (fs.fileExists(Path(child, "/", IGNORE_MARKER))) {
					// resources from the cached list (see fillDB) can be in a folder which was ignored since
					removeResourcesInDir(child);
					continue;
				}
				processDir(child_path, list_last_modified, propagate_visited);
			}
			else {
				char fullpath[MAX_PATH];
				copyString(fullpath, dir);
				if(!dir.empty()) catString(fullpath, "/");
				catString(fullpath, info.filename);

				if (fs.getLastModified(fullpath[0] == '/' ? fullpath + 1 : fullpath) > list_last_modified) {
					addResource(Path(fullpath));
					if (propagate_visited) pushDependentsToCompileQueue(Path(fullpath[0] == '/' ? fullpath + 1 : fullpath), propagate_visited);
				}
				else {
					Path path(fullpath[0] == '/' ? fullpath + 1 : fullpath);
					if (!m_resources.find(path.getHash()).isValid()) {
						addResource(Path(fullpath));
					}
				}
			}
		}

		destroyFileIterator(iter);
	}

	// true if `path` (file or folder) is in a folder containing IGNORE_MARKER, or is such folder
	bool isIgnored(StringView path) {
		FileSystem& fs = m_app.getEngine().getFileSystem();
		for (const char* c = path.begin(); c != path.end(); ++c) {
			if (*c != '/' || c == path.begin()) continue;
			if (fs.fileExists(Path(StringView(path.begin(), c), "/", IGNORE_MARKER))) return true;
		}
		return fs.dirExists(path) && fs.fileExists(Path(path, "/", IGNORE_MARKER));
	}

	// forget all resources in `dir` (folder got ignored) and delete their compiled files, so nothing loads stale data
	void removeResourcesInDir(const Path& dir) {
		FileSystem& fs = m_app.getEngine().getFileSystem();
		bool removed_any = false;
		{
			jobs::MutexGuard lock(m_resources_mutex);
			m_resources.eraseIf([&](const ResourceItem& ri){
				if (!Path::isInDir(ResourcePath::getResource(ri.path), dir)) return false;
				fs.deleteFile(Path(".lumix/resources/", ri.path.getHash(), ".res"));
				removed_any = true;
				return true;
			});
		}
		if (removed_any) m_on_list_changed.invoke(dir);
	}

	// IGNORE_MARKER was created or deleted at runtime
	void onIgnoreMarkerChanged(const Path& marker_path) {
		StringView dir_view = Path::getDir(marker_path);
		if (dir_view.empty()) return; // marker in project root is not supported, it would ignore everything
		dir_view.removeSuffix(1);
		const Path dir(dir_view);
		if (isIgnored(dir_view)) {
			removeResourcesInDir(dir);
			return;
		}

		// unignored, scan the folder as if it was just created
		FileSystem& fs = m_app.getEngine().getFileSystem();
		if (!fs.dirExists(dir)) return;
		const u64 list_last_modified = fs.getLastModified(".lumix/resources/_resources.txt");
		processDir(dir, list_last_modified);
		m_on_list_changed.invoke(dir);
	}

	void registerDependency(const Path& included_from, const Path& dependency) override {
		MutexGuard lock(m_dependencies_mutex);
		auto iter = m_dependencies.find(dependency);
		if (!iter.isValid()) {
			m_dependencies.insert(dependency, Array<Path>(m_allocator));
			iter = m_dependencies.find(dependency);
		}
		if (iter.value().indexOf(included_from) < 0) {
			iter.value().push(included_from);
			m_dependencies_dirty = true;
		}
	}

	// resources whose last compile failed, recompiled on every start so the errors are reported again
	void loadFailedList() {
		FileSystem& fs = m_app.getEngine().getFileSystem();
		OutputMemoryStream content(m_allocator);
		if (!fs.getContentSync(Path(".lumix/resources/_failed.txt"), content)) return;

		StringView text(content);
		const char* line = text.begin();
		for (const char* c = text.begin(); c <= text.end(); ++c) {
			if (c != text.end() && *c != '\n') continue;
			if (c > line) {
				const Path path(StringView(line, c));
				if (m_failed.indexOf(path) < 0) m_failed.push(path);
			}
			line = c + 1;
		}
	}

	void saveFailedList() {
		os::OutputFile file;
		FileSystem& fs = m_app.getEngine().getFileSystem();
		if (fs.open(".lumix/resources/_failed.txt_tmp", file)) {
			for (const Path& p : m_failed) {
				file << p << "\n";
			}
			file.close();
			fs.deleteFile(".lumix/resources/_failed.txt");
			fs.moveFile(".lumix/resources/_failed.txt_tmp", ".lumix/resources/_failed.txt");
		}
		else {
			logError("Could not save .lumix/resources/_failed.txt");
		}
	}

	void queueFailedResources() {
		FileSystem& fs = m_app.getEngine().getFileSystem();
		for (const Path& p : m_failed) {
			if (fs.fileExists(ResourcePath::getResource(p))) pushToCompileQueue(p);
		}
		// deleted since the last start, nothing to compile
		m_failed.eraseItems([&](const Path& p) { return !fs.fileExists(ResourcePath::getResource(p)); });
		saveFailedList();
	}

	void fillDB() {
		if (m_plugins.empty()) return;
		loadFailedList();

		FileSystem& fs = m_app.getEngine().getFileSystem();
		OutputMemoryStream content(m_allocator);
		if (fs.getContentSync(Path(".lumix/resources/_resources.txt"), content)) {
			Tokenizer tokenizer(StringView(content), ".lumix/resources/_resources.txt");
			for (;;) {
				Tokenizer::Token t = tokenizer.tryNextToken(Tokenizer::Token::IDENTIFIER);
				if (!t) break;
				if (t == "resources") {
					if (!tokenizer.consume("=", "[")) goto end_tokenizing;
					for (;;) {
						t = tokenizer.nextToken();
						if (!t) goto end_tokenizing;
						if (t == "]") break;
						if (t.type != Tokenizer::Token::STRING) {
							logError(tokenizer.filename, "(", tokenizer.getLine(), "): string expected, got ", t.value);
							tokenizer.logErrorPosition(t.value.data);
							goto end_tokenizing;
						}
						const Path path(t.value);
						const ResourceType type = getResourceType(path);
						if (type.isValid()) {
							if (fs.fileExists(ResourcePath::getResource(path))) {
								m_resources.insert(path.getHash(), {path, type, dirHash(path)});
							}
							else {
								const Path res_path(".lumix/resources/", path.getHash(), ".res");
								fs.deleteFile(res_path);
							}
						}
						t = tokenizer.nextToken();
						if (!t) goto end_tokenizing;
						if (t == "]") break;
						if (t != ",") {
							logError(tokenizer.filename, "(", tokenizer.getLine(), "): expected ',' or ']', got ", t.value);
							tokenizer.logErrorPosition(t.value.data);
							goto end_tokenizing;
						}
					}
				}
				else if (t == "dependencies") {
					if (!tokenizer.consume("=", "{")) goto end_tokenizing;
					for (;;) {
						t = tokenizer.nextToken();
						if (!t) goto end_tokenizing;
						if (t == "}") break;

						if (t.type != Tokenizer::Token::STRING) {
							logError(tokenizer.filename, "(", tokenizer.getLine(), "): string expected, got ", t.value);
							tokenizer.logErrorPosition(t.value.data);
							goto end_tokenizing;
						}
						if (!tokenizer.consume("=", "[")) goto end_tokenizing;

						const Path key(t.value);
						auto iter = m_dependencies.find(key);
						if (!iter.isValid()) {
							m_dependencies.insert(key, Array<Path>(m_allocator));
							iter = m_dependencies.find(key);
						}

						for (;;) {
							t = tokenizer.nextToken();
							if (!t) goto end_tokenizing;
							if (t == "]") break;
							if (t.type != Tokenizer::Token::STRING) {
								logError(tokenizer.filename, "(", tokenizer.getLine(), "): string expected, got ", t.value);
								tokenizer.logErrorPosition(t.value.data);
								goto end_tokenizing;
							}
							iter.value().push(Path(t.value));
							t = tokenizer.nextToken();
							if (!t) goto end_tokenizing;
							if (t == "]") break;
							if (t != ",") {
								logError(tokenizer.filename, "(", tokenizer.getLine(), "): expected ',' or ']', got ", t.value);
								tokenizer.logErrorPosition(t.value.data);
								goto end_tokenizing;
							}
						}

						t = tokenizer.nextToken();
						if (!t) goto end_tokenizing;
						if (t == "}") break;
						if (t != ",") {
							logError(tokenizer.filename, "(", tokenizer.getLine(), "): expected ',' or '}', got ", t.value);
							tokenizer.logErrorPosition(t.value.data);
							goto end_tokenizing;
						}
					}
				}
				else {
					logError(tokenizer.filename, "(", tokenizer.getLine(), "): unknown token ", t.value);
					tokenizer.logErrorPosition(t.value.data);
					goto end_tokenizing;
				}
			}
		}

		end_tokenizing:
		{
			m_scan_timer.tick();
			PROFILE_BLOCK("asset scan")
			const u64 list_last_modified = fs.getLastModified(".lumix/resources/_resources.txt");
			Array<Path> visited(m_allocator);
			processDir("", list_last_modified, &visited);
			processDir("engine/", list_last_modified, &visited);
		}
		m_save_list_after_scan = true;
	}

	void onFileChanged(const char* path)
	{
		if (startsWith(path, ".")) return;
		if (equalIStrings(path, "engine/lumix.log")) return;

		FileSystem& fs = m_app.getEngine().getFileSystem();

		if (fs.dirExists(path)) {
			MutexGuard lock(m_changed_mutex);
			m_changed_dirs.push(Path(path));
		}
		else {
			MutexGuard lock(m_changed_mutex);
			m_changed_files.push(Path(path));
		}
	}

	bool getMeta(const Path& res, OutputMemoryStream& blob) override {
		const Path meta_path(res, ".meta");
		FileSystem& fs = m_app.getEngine().getFileSystem();
		
		return fs.getContentSync(meta_path, blob);
	}

	void updateMeta(const Path& res, Span<const u8> data) const override {
		const Path meta_path(res, ".meta");
				
		FileSystem& fs = m_app.getEngine().getFileSystem();
		if (!fs.saveContentSync(meta_path, data)) {
			logError("Could not save ", meta_path);
		}
	}

	IPlugin* getPlugin(StringView path) {
		StringView ext = Path::getExtension(path);
		char tmp[64];
		copyString(Span(tmp), ext);
		makeLowercase(Span(tmp), tmp);
		const RuntimeHash hash(tmp);
		MutexGuard lock(m_plugin_mutex);
		auto iter = m_plugins.find(hash);
		return iter.isValid() ? iter.value() : nullptr;
	}

	// queues all resources which are not compiled yet or are out of date, does not block
	u32 compileAll() override {
		PROFILE_FUNCTION();
		FileSystem& fs = m_app.getEngine().getFileSystem();
		// views point into m_resources, so they are only valid while m_resources_mutex is locked
		HashMap<StringView, bool> to_compile(m_allocator);
		jobs::MutexGuard lock(m_resources_mutex);
		for (const ResourceItem& ri : m_resources) {
			const StringView filepath = ResourcePath::getResource(ri.path);
			if (filepath.empty() || to_compile.find(filepath) != to_compile.end()) continue;
			if (startsWith(filepath, ".lumix/")) continue;
			if (!fs.fileExists(filepath)) continue;
			if (!getPlugin(filepath)) continue;

			const Path dst_path(".lumix/resources/", ri.path.getHash(), ".res");
			if (fs.fileExists(dst_path)) {
				const Path meta_path(filepath, ".meta");
				const u64 compiled_time = fs.getLastModified(dst_path);
				if (compiled_time >= fs.getLastModified(filepath) && compiled_time >= fs.getLastModified(meta_path)) continue;
			}
			to_compile.insert(filepath, true);
			// everything is stale, so there's no need to propagate to dependents
			pushToCompileQueue(Path(filepath), false);
		}

		if (to_compile.empty()) return 0;
		logInfo("Compiling ", to_compile.size(), " resources.");
		return to_compile.size();
	}

	bool isCompiling() const override { return m_batch_remaining_count > 0; }
	bool isScanning() const override { return m_scan_counter > 0 || m_save_list_after_scan; }
	u32 getFailedCount() const override { return m_failed.size(); }

	bool compile(const Path& src) override
	{
		IPlugin* plugin = getPlugin(src);
		if (!plugin) {
			logError("Unknown resource type ", src);
			return false;
		}
		return plugin->compile(src);
	}
	
	ResourceManagerHub::LoadHook::Action onBeforeLoad(Resource& res) {
		if (!m_init_finished) {
			// resource load can be requested before project dir is set,
			// so we defer the load until we know where to actually look for the file
			res.incRefCount();
			m_on_init_load.push(&res);
			return ResourceManagerHub::LoadHook::Action::DEFERRED;
		}
		
		StringView filepath = ResourcePath::getResource(res.getPath());

		FileSystem& fs = m_app.getEngine().getFileSystem();
		if (!fs.fileExists(filepath)) return ResourceManagerHub::LoadHook::Action::IMMEDIATE;
		if (startsWith(filepath, ".lumix/resources/")) return ResourceManagerHub::LoadHook::Action::IMMEDIATE;
		if (startsWith(filepath, ".lumix/asset_tiles/")) return ResourceManagerHub::LoadHook::Action::IMMEDIATE;

		const FilePathHash hash = res.getPath().getHash();
		const Path dst_path(".lumix/resources/", hash, ".res");
		const Path meta_path(filepath, ".meta");

		bool do_compile = true;
		// TODO merge fileExists + getLastModified so only one winapi function is called
		if (fs.fileExists(dst_path)) {
			u64 compiled_time = fs.getLastModified(dst_path);
			do_compile = compiled_time < fs.getLastModified(filepath) || compiled_time < fs.getLastModified(meta_path);
		}

		if (do_compile) {
			if (!getPlugin(res.getPath())) return ResourceManagerHub::LoadHook::Action::IMMEDIATE;

			pushToCompileQueue(Path(filepath));
			return ResourceManagerHub::LoadHook::Action::DEFERRED;
		}
		return ResourceManagerHub::LoadHook::Action::IMMEDIATE;
	}

	// queues everything that depends on `path`, directly or through other files, exactly once;
	// the dependency graph can have cycles (e.g. two scripts importing each other) and diamonds
	// `shared_visited`: paths already handled by previous calls (e.g. the startup scan), so that a dependent of many changed files is queued once
	void pushDependentsToCompileQueue(const Path& path, Array<Path>* shared_visited = nullptr) {
		MutexGuard lock(m_dependencies_mutex);
		Array<Path> local_visited(m_allocator);
		Array<Path>& visited = shared_visited ? *shared_visited : local_visited;
		if (visited.indexOf(path) < 0) visited.push(path);
		pushDependentsRec(path, visited);
	}

	// post-order: a node is queued after everything that depends on it.
	// m_to_compile is popped from the back, so dependencies are started before their dependents
	// (jobs run in parallel, so this is dispatch order only, not a completion guarantee)
	void pushDependentsRec(const Path& path, Array<Path>& visited) {
		auto dep_iter = m_dependencies.find(path);
		if (!dep_iter.isValid()) return;
		for (const Path& dependent : dep_iter.value()) {
			if (visited.indexOf(dependent) >= 0) continue; // cycle or diamond, already handled
			visited.push(dependent);
			// the dependency list is persisted, so it can name files that were deleted or renamed since
			FileSystem& fs = m_app.getEngine().getFileSystem();
			if (!fs.fileExists(ResourcePath::getResource(dependent))) continue;
			pushDependentsRec(dependent, visited);
			pushToCompileQueue(dependent, false);
		}
	}

	void pushToCompileQueue(const Path& path, bool propagate = true) {
		auto iter = m_generations.find(path);
		if (!iter.isValid()) {
			iter = m_generations.insert(path, 0);
		}
		else {
			++iter.value();
		}

		CompileJob job;
		job.path = path;
		job.generation = iter.value();
		job.propagate = propagate;

		m_to_compile.push(job);
		++m_compile_batch_count;
		++m_batch_remaining_count;
	}

	CompileJob popCompiledResource()
	{
		MutexGuard lock(m_compiled_mutex);
		if (m_compiled.empty()) return {};
		const CompileJob p = m_compiled.back();
		m_compiled.pop();
		--m_batch_remaining_count;
		if (m_batch_remaining_count == 0) m_compile_batch_count = 0;
		return p;
	}

	void onGUI() override {
		if (m_batch_remaining_count == 0) return;
		const float ui_width = maximum(300.f, ImGui::GetIO().DisplaySize.x * 0.33f);

		const ImVec2 pos = ImGui::GetMainViewport()->Pos;
		ImGui::SetNextWindowPos(ImVec2((ImGui::GetIO().DisplaySize.x - ui_width) * 0.5f + pos.x, maximum(30.f, ImGui::GetMainViewport()->WorkPos.y - pos.y + 4) + pos.y));
		ImGui::SetNextWindowSize(ImVec2(ui_width, -1));
		ImGui::SetNextWindowSizeConstraints(ImVec2(-FLT_MAX, 0), ImVec2(FLT_MAX, 200));
		ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar
			| ImGuiWindowFlags_NoFocusOnAppearing
			| ImGuiWindowFlags_NoInputs
			| ImGuiWindowFlags_NoNav
			| ImGuiWindowFlags_AlwaysAutoResize
			| ImGuiWindowFlags_NoMove
			| ImGuiWindowFlags_NoSavedSettings;
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
		if (ImGui::Begin("Resource compilation", nullptr, flags)) {
			ImGui::TextUnformatted("Compiling resources...");
			ImGui::ProgressBar(((float)m_compile_batch_count - m_batch_remaining_count) / m_compile_batch_count);
			ImGui::TextWrapped("%s", m_res_in_progress.c_str());
		}
		ImGui::End();
		ImGui::PopStyleVar();
	}

	Resource* getResource(const Path& path) const {
		ResourceManagerHub& rman = m_app.getEngine().getResourceManager();
		for (ResourceManager* rm : rman.getAll()) {
			auto iter = rm->getResourceTable().find(path.getHash());
			if (iter.isValid()) return iter.value();
		}
		return nullptr;
	}

	void runOneJob() {
		if (m_to_compile.empty()) return;

		AssetCompilerImpl::CompileJob p = m_to_compile.back();
		m_to_compile.pop();
		auto iter = m_generations.find(p.path);
		const bool is_most_recent = p.generation == iter.value();
		if (!is_most_recent) {
			--m_batch_remaining_count;
			return;
		}

		m_res_in_progress = p.path.c_str();

		jobs::runLambda([p, this]() mutable {
			PROFILE_BLOCK("compile asset");
			profiler::pushString(p.path.c_str());
			// compiled files of ignored resources are deleted (see removeResourcesInDir), so loading them ends up here and fails
			if (isIgnored(p.path)) {
				logError(p.path, " is in a folder with ", IGNORE_MARKER, ", it can not be loaded.");
				p.compiled = false;
			}
			else {
				p.compiled = compile(p.path);
				if (!p.compiled) logError("Failed to compile resource ", p.path);
			}
			MutexGuard lock(m_compiled_mutex);
			m_compiled.push(p);
		}, nullptr);
	}

	void update() override {
		// dependencies are registered when resources are compiled, which can happen at any time. Save them once the
		// compilation is done, otherwise they would be lost if the editor does not exit cleanly and changes of included files
		// would not recompile their dependents the next time.
		if (m_scan_counter == 0 && m_batch_remaining_count == 0) {
			bool save;
			{
				MutexGuard lock(m_dependencies_mutex);
				save = m_dependencies_dirty;
				m_dependencies_dirty = false;
			}
			if (save) saveResourceList();
		}

		if (m_save_list_after_scan && m_scan_counter == 0) {
			m_save_list_after_scan = false;
			saveResourceList();
			logInfo("Asset scan took ", m_scan_timer.getTimeSinceTick(), " seconds.");
			queueFailedResources();
		}

		for(;;) {
			runOneJob();
			CompileJob job = popCompiledResource();
			if (job.path.isEmpty()) break;

			const u32 generation = m_generations[job.path];
			if (job.generation != generation) continue;

			if (!isIgnored(job.path)) {
				const int failed_idx = m_failed.indexOf(job.path);
				if (job.compiled) {
					if (failed_idx >= 0) {
						m_failed.erase((u32)failed_idx);
						saveFailedList();
					}
				}
				else {
					// do not load an older build of a resource that does not compile
					FileSystem& fs = m_app.getEngine().getFileSystem();
					fs.deleteFile(Path(".lumix/resources/", job.path.getHash(), ".res"));
					if (failed_idx < 0) {
						m_failed.push(job.path);
						saveFailedList();
					}
				}
			}

			// this can take some time, mutex is probably not the best option
			jobs::MutexGuard lock(m_resources_mutex);
			// reload/continue loading resource and its subresources
			bool found_any = false;
			for (const ResourceItem& ri : m_resources) {
				if (!endsWith(ri.path, job.path)) continue;

				found_any = true;
				Resource* r = getResource(ri.path);
				if (!r) continue;

				if (r->isReady() || r->isFailure()) r->getResourceManager().reload(*r);
				else if (r->isHooked()) m_load_hook.continueLoad(*r, job.compiled);

				m_resource_compiled.invoke(*r, job.compiled);
			}
			if (!found_any) {
				logError("Resource ", job.path, " not found");
				for (const ResourceItem& ri : m_resources) {
					if (endsWithInsensitive(ri.path, job.path)) {
						logError("Do you mean ", ri.path, "?");
					}
				}
			}

			// compile all dependents (unless this job is itself a dependent, then they are already queued)
			if (job.propagate) pushDependentsToCompileQueue(job.path);
		}

		for (;;) {
			Path path_obj;
			{
				MutexGuard lock(m_changed_mutex);
				if (m_changed_dirs.empty()) break;

				m_changed_dirs.removeDuplicates();
				path_obj = m_changed_dirs.back();
				m_changed_dirs.pop();
			}

			if (!path_obj.isEmpty()) {
				FileSystem& fs = m_app.getEngine().getFileSystem();
				const u64 list_last_modified = fs.getLastModified(".lumix/resources/_resources.txt");
				if (fs.dirExists(path_obj)) {
					if (isIgnored(path_obj)) continue;
					processDir(path_obj, list_last_modified);
					m_on_list_changed.invoke(path_obj);
				}
				else {
					jobs::MutexGuard lock(m_resources_mutex);
					m_resources.eraseIf([&](const ResourceItem& ri){
						if (!startsWith(ri.path, path_obj)) return false;
						return true;
					});
					m_on_list_changed.invoke(path_obj);
				}
			}
		}

		for (;;) {
			Path path_obj;
			{
				MutexGuard lock(m_changed_mutex);
				if (m_changed_files.empty()) break;

				path_obj = m_changed_files.back();
				m_changed_files.pop();
				m_changed_files.eraseItems([&](const Path& path) { return path == path_obj; });
			}

			StringView filename = path_obj;
			filename.removePrefix(Path::getDir(path_obj).size());
			if (equalStrings(filename, IGNORE_MARKER)) {
				onIgnoreMarkerChanged(path_obj);
				continue;
			}

			if (Path::hasExtension(path_obj, "meta")) {
				StringView tmp = path_obj;
				tmp.removeSuffix(5);
				path_obj = tmp;
			}

			if (isIgnored(path_obj)) continue;

			if (getResourceType(path_obj) != INVALID_RESOURCE_TYPE) {
				FileSystem& fs = m_app.getEngine().getFileSystem();
				if (!fs.fileExists(path_obj)) {
					jobs::MutexGuard lock(m_resources_mutex);
					m_resources.eraseIf([&](const ResourceItem& ri){
						if (!endsWithInsensitive(ri.path, path_obj)) return false;
						return true;
					});
					m_on_list_changed.invoke(path_obj);
				}
				else {
					addResource(path_obj);
					pushToCompileQueue(path_obj);
				}
			}
			else {
				pushDependentsToCompileQueue(path_obj);
			}
		}
	}

	void removePlugin(IPlugin& plugin) override
	{
		MutexGuard lock(m_plugin_mutex);
		bool removed;
		do {
			removed = false;
			for(auto iter : m_plugins.iterated()) {
				if (iter.value() == &plugin) {
					m_plugins.erase(iter);
					removed = true;
					break;
				}
			}
		} while(removed);
	}

	void addPlugin(IPlugin& plugin, Span<const char*> extensions) override {
		for (const char* ext : extensions) {
			const RuntimeHash hash(ext);
			MutexGuard lock(m_plugin_mutex);
			m_plugins.insert(hash, &plugin);
		}
	}

	void unlockResources() override {
		jobs::exit(&m_resources_mutex);
	}

	const HashMap<FilePathHash, ResourceItem>& lockResources() override {
		jobs::enter(&m_resources_mutex);
		return m_resources;
	}

	TagAllocator m_allocator;
	Mutex m_compiled_mutex;
	Mutex m_dependencies_mutex;
	Mutex m_changed_mutex;
	Mutex m_plugin_mutex;
	jobs::Mutex m_resources_mutex;
	HashMap<Path, u32> m_generations; 
	HashMap<Path, Array<Path>> m_dependencies; 
	Array<Path> m_changed_files;
	Array<Path> m_changed_dirs;
	Array<CompileJob> m_to_compile;
	Array<CompileJob> m_compiled;
	Array<Path> m_failed;
	StudioApp& m_app;
	LoadHook m_load_hook;
	HashMap<RuntimeHash, IPlugin*> m_plugins;
	HashMap<FilePathHash, ResourceItem> m_resources;
	HashMap<u64, ResourceType> m_registered_extensions;
	DelegateList<void(const Path&)> m_on_list_changed;
	DelegateList<void(Resource&, bool)> m_resource_compiled;
	bool m_init_finished = false;
	Array<Resource*> m_on_init_load; // defer loading resources until we have a project dir
	AtomicI32 m_scan_counter = 0;
	bool m_save_list_after_scan = false;
	bool m_dependencies_dirty = false; // guarded by m_dependencies_mutex
	os::Timer m_scan_timer;

	u32 m_compile_batch_count = 0;
	u32 m_batch_remaining_count = 0;
	Path m_res_in_progress;
};

UniquePtr<AssetCompiler> AssetCompiler::create(StudioApp& app) {
	return UniquePtr<AssetCompilerImpl>::create(app.getAllocator(), app);
}


} // namespace Lumix

