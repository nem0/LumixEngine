#pragma once


#include "allocator.h"
#include "atomic.h"
#include "debug.h"
#include "ring_buffer.h"
#include "sync.h"
#include "tag_allocator.h"


namespace Lumix
{


struct LUMIX_CORE_API PageAllocator final {
	enum { PAGE_SIZE = 4096 };

	PageAllocator(IAllocator& fallback);
	~PageAllocator();
		
	void* allocate();
	void deallocate(void* mem);

private:
	AtomicI32 allocated_count = 0;
	AtomicI32 reserved_count = 0;
	RingBuffer<void*, 512> free_pages;
	debug::AllocationInfo allocation_info;
	#ifdef LUMIX_DEBUG
		TagAllocator tag_allocator;
	#endif
};


} // namespace Lumix