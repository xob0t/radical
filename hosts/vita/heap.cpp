// Replace the allocator at newlib's reentrant entry points. The SDK's public wrappers, libc
// internals and libstdc++ then all use the same heap, including before main and in destructors.
#include <cerrno>
#include <cstdint>
#include <malloc.h>
#include <reent.h>
#include <psp2/kernel/sysmem.h>

#include "heap.h"

namespace {
struct Kernel {
    static size_t available() {
        SceKernelFreeMemorySizeInfo info{};
        info.size = sizeof info;
        if (sceKernelGetFreeMemorySize(&info) < 0 || int32_t(info.size_user) <= 0) return 0;
        return info.size_user;
    }

    static void* acquire(size_t bytes, int& uid) {
        uid = sceKernelAllocMemBlock("radical_heap", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, bytes, nullptr);
        if (uid < 0) return nullptr;
        void* base = nullptr;
        if (sceKernelGetMemBlockBase(uid, &base) >= 0) return base;
        sceKernelFreeMemBlock(uid);
        return nullptr;
    }

    static void release(int uid, void*) { sceKernelFreeMemBlock(uid); }
};

radical::vita::Heap<Kernel> heap;

#if RADICAL_VITA_HEAP_MB < 0
#error "RADICAL_VITA_HEAP_MB must be >= 0 (0 = automatic)"
#endif
constexpr size_t kHeapBudget =
    RADICAL_VITA_HEAP_MB > 0 ? size_t(RADICAL_VITA_HEAP_MB) * radical::vita::MiB : SIZE_MAX;

struct Lock {
    _reent* r;
    explicit Lock(_reent* r) : r(r) { __malloc_lock(r); }
    ~Lock() { __malloc_unlock(r); }
};

void* checked(_reent* r, void* ptr) {
    if (!ptr && r) r->_errno = ENOMEM;
    return ptr;
}
}  // namespace

extern "C" {
// Supply the whole sbrk object so crt0 doesn't reserve a second, fixed heap. There is no
// contiguous program break across independent blocks.
void _init_vita_heap() {}
void _free_vita_heap() { heap.shutdown(); }
unsigned int _get_vita_heap_size() { return heap.committed(); }
void* _sbrk_r(_reent* r, ptrdiff_t) {
    if (r) r->_errno = ENOMEM;
    return reinterpret_cast<void*>(-1);
}

void* _malloc_r(_reent* r, size_t bytes) {
    Lock lock(r);
    return checked(r, heap.allocate(bytes));
}

void* _memalign_r(_reent* r, size_t alignment, size_t bytes) {
    if (!alignment || (alignment & (alignment - 1))) {
        if (r) r->_errno = EINVAL;
        return nullptr;
    }
    Lock lock(r);
    return checked(r, heap.allocate(bytes, alignment));
}

void _free_r(_reent* r, void* ptr) {
    if (!ptr) return;
    radical::vita::Heap<Kernel>::ReleasedBlock rel;
    {
        Lock lock(r);
        rel = heap.free_detached(ptr);
    }
    if (rel) Kernel::release(rel.uid, rel.base);
}

void* _calloc_r(_reent* r, size_t n, size_t bytes) {
    Lock lock(r);
    return checked(r, heap.calloc(n, bytes));
}

void* _realloc_r(_reent* r, void* ptr, size_t bytes) {
    radical::vita::Heap<Kernel>::ReleasedBlock rel;
    void* p;
    {
        Lock lock(r);
        p = heap.resize_detached(ptr, bytes, rel);
    }
    if (rel) Kernel::release(rel.uid, rel.base);
    return ptr && !bytes ? nullptr : checked(r, p);
}

size_t _malloc_usable_size_r(_reent* r, void* ptr) {
    Lock lock(r);
    return heap.usable(ptr);
}

struct mallinfo _mallinfo_r(_reent*) {
    struct mallinfo mi{};
    mi.arena = heap.committed();
    mi.uordblks = heap.live();
    mi.fordblks = mi.arena > mi.uordblks ? mi.arena - mi.uordblks : 0;
    mi.usmblks = heap.high_water();
    return mi;
}

// newlib's mstats object also references these dlmalloc-specific operations.
void _malloc_stats_r(_reent*) {}
int _mallopt_r(_reent*, int, int) { return 0; }
int _malloc_trim_r(_reent*, size_t) { return 0; }  // empty blocks are returned immediately

void* radical_vita_alloc_soft(size_t bytes) {
    Lock lock(_REENT);
    return heap.allocate_soft(bytes);
}

size_t radical_vita_heap_headroom() {
    return heap.headroom(kHeapBudget);
}

size_t radical_vita_heap_soft_headroom() {
    return heap.soft_headroom(kHeapBudget);
}

void radical_vita_heap_set_reserves(size_t soft_bytes, size_t hard_bytes) {
    heap.set_soft_reserve(soft_bytes);
    heap.set_hard_reserve(hard_bytes);
}

size_t radical_vita_heap_soft_reserve() { return heap.soft_reserve(); }
size_t radical_vita_heap_hard_reserve() { return heap.hard_reserve(); }
}  // extern "C"
