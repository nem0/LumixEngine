#pragma once

#include "editor/studio_app.h"

namespace Lumix {

template <typename T> struct UniquePtr;
struct FileSystem;
struct OutputMemoryStream;
struct Path;
struct String;
struct StringView;

// Compiles .ptx `source` to what ParticleSystemResource loads: EvoxHeader and the bytecode.
LUMIX_RENDERER_API bool compileParticleEvox(FileSystem& fs, const Path& path, StringView source, OutputMemoryStream& output, String& error, IAllocator& allocator);

struct LUMIX_RENDERER_API ParticleEditor {
	virtual ~ParticleEditor() {}

	static UniquePtr<ParticleEditor> create(StudioApp& app);
};

}