#pragma once

#include "engine/lumix.h"

#include "core/array.h"

namespace Lumix {

// Ranges of [0, size): the first free range that is large enough, adjacent free ranges are merged, `size` grows when nothing fits.
struct RangeAllocator {
	struct Range {
		u32 first;
		u32 count;
	};

	explicit RangeAllocator(IAllocator& allocator) : free_ranges(allocator) {}

	Array<Range> free_ranges;	// sorted by `first`, never touching each other or the end
	u32 size = 0;				// the end of the last used range
};

u32 rangeAlloc(RangeAllocator& ranges, u32 count);
void rangeFree(RangeAllocator& ranges, u32 first, u32 count);

} // namespace Lumix
