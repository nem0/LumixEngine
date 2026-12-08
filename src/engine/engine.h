#pragma once

#include "engine/lumix.h"

#include "core/allocator.h"
#include "core/span.h"

namespace Lumix {

struct Path;

namespace os { using WindowHandle = void*; }

// the main window of the standalone app
//@ enum
enum class WindowMode : u32 {
	WINDOWED,	// 80 % of the monitor, centered
	BORDERLESS	// borderless fullscreen on the window's monitor
};

enum class DeserializeProjectResult {
	SUCCESS,
	CORRUPTED_FILE,
	VERSION_NOT_SUPPORTED,
	PLUGIN_NOT_FOUND,
	PLUGIN_DESERIALIZATION_FAILED,
	PLUGIN_VERSION_NOT_SUPPORTED
};

//@ object
struct LUMIX_ENGINE_API Engine {
	struct InitArgs {
		const char* log_path = "engine/lumix.log";
		Span<const char*> plugins;
		// Empty means all statically linked plugins.
		Span<const char*> static_plugins;
		UniquePtr<struct FileSystem> file_system;
		const char* engine_data_dir = nullptr;
	};

	virtual ~Engine() {}

	static UniquePtr<Engine> create(InitArgs&& init_data, struct IAllocator& allocator);

	virtual void init() = 0;
	//@ function
	virtual struct World& createWorld() = 0;
	//@ function
	virtual void destroyWorld(World& world) = 0;
	virtual void setMainWindow(os::WindowHandle win) = 0;
	virtual os::WindowHandle getMainWindow() = 0;

	virtual struct FileSystem& getFileSystem() = 0;
	virtual struct InputSystem& getInputSystem() = 0;
	virtual struct SystemManager& getSystemManager() = 0;
	virtual struct ResourceManagerHub& getResourceManager() = 0;
	virtual struct PageAllocator& getPageAllocator() = 0;
	virtual IAllocator& getAllocator() = 0;
	//@ function
	virtual EntityPtr instantiatePrefab(World& world,
		const struct PrefabResource& prefab,
		const struct DVec3& pos,
		const struct Quat& rot,
		const struct Vec3& scale) = 0;

	virtual void startGame(World& world) = 0;
	virtual void stopGame(World& world) = 0;

	virtual void update(World& world) = 0;
	[[nodiscard]] virtual DeserializeProjectResult deserializeProject(struct InputMemoryStream& serializer) = 0;
	virtual void serializeProject(struct OutputMemoryStream& serializer) const = 0;
	virtual float getLastTimeDelta() const = 0;
	//@ function
	virtual void setTimeMultiplier(float multiplier) = 0;
	// if > 0, every `update` advances the simulation by exactly `delta` seconds regardless of wall clock time (e.g. for video capture), 0 disables it
	virtual void setFixedTimeDelta(float delta) = 0;
	virtual void pause(bool pause) = 0;
	virtual bool isPaused() const = 0;
	virtual void nextFrame() = 0;
	// Requests quit with `exit_code`. Standalone app: exits. Editor: stops the game only, the editor stays open.
	//@ function
	virtual void quit(int exit_code) = 0;
	virtual bool isQuitRequested() const = 0;
	virtual int getQuitCode() const = 0;
	virtual void clearQuitRequest() = 0;
	// Requests a window mode. Standalone app: applies it to its window, only a change does anything. Editor: ignored.
	//@ function
	virtual void setWindowMode(WindowMode mode) = 0;
	// The last requested window mode; the app seeds it with the mode it starts in.
	virtual WindowMode getWindowMode() const = 0;
	virtual bool decompress(Span<const u8> src, Span<u8> dst) = 0;
	virtual bool compress(Span<const u8> src, OutputMemoryStream& dst) = 0;

protected:
	Engine() {}
	Engine(const Engine&) = delete;
};

} // namespace Lumix
