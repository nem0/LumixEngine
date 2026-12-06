#include "range_allocator.h"

namespace Lumix {

u32 rangeAlloc(RangeAllocator& ranges, u32 count) {
	ASSERT(count > 0);
	for (u32 i = 0, c = ranges.free_ranges.size(); i < c; ++i) {
		RangeAllocator::Range& range = ranges.free_ranges[i];
		if (range.count < count) continue;
		const u32 first = range.first;
		range.first += count;
		range.count -= count;
		if (range.count == 0) ranges.free_ranges.erase(i);
		return first;
	}
	const u32 first = ranges.size;
	ranges.size += count;
	return first;
}

void rangeFree(RangeAllocator& ranges, u32 first, u32 count) {
	if (count == 0) return;
	ASSERT(first + count <= ranges.size);
	Array<RangeAllocator::Range>& list = ranges.free_ranges;
	u32 i = 0;
	while (i < (u32)list.size() && list[i].first < first) ++i;
	list.insert(i, { first, count });
	if (i + 1 < (u32)list.size() && list[i].first + list[i].count == list[i + 1].first) {
		list[i].count += list[i + 1].count;
		list.erase(i + 1);
	}
	if (i > 0 && list[i - 1].first + list[i - 1].count == list[i].first) {
		list[i - 1].count += list[i].count;
		list.erase(i);
		--i;
	}
	// a free range at the end is not a range, the end moves back
	if (list[i].first + list[i].count == ranges.size) {
		ranges.size = list[i].first;
		list.erase(i);
	}
}

} // namespace Lumix
