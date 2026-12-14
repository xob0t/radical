// Freelist pool for short-lived polymorphic objects returned via std::unique_ptr<Base>.
//
// Each slot is a single over-aligned raw byte allocation containing a SlotHeader at offset 0 and the
// aligned T payload at kPayloadOffset, so operator delete recovers the header via pointer arithmetic
// strictly within the allocated byte array (well-defined in C++17) without reading the destroyed T.
// Calling reset() (or destroying the pool on device shutdown) frees all idle slots immediately and
// detaches the pool state so any object that outlives the device still cleans up safely.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <utility>

namespace radical::gfx {

template <class T, size_t MaxIdle = 8>
class TransientObjectPool {
    struct State;
    struct SlotHeader {
        unsigned char* next = nullptr;
        State* state = nullptr;
    };
    static constexpr size_t kAlign = alignof(T) > alignof(SlotHeader) ? alignof(T) : alignof(SlotHeader);
    static constexpr size_t kPayloadOffset = (sizeof(SlotHeader) + kAlign - 1u) & ~(kAlign - 1u);
    static constexpr size_t kSlotBytes = kPayloadOffset + sizeof(T);

    struct State {
        unsigned char* free_head = nullptr;
        size_t idle_count = 0;
        size_t live_count = 0;
        uint64_t heap_allocs = 0;
        bool detached = false;
    };

    static SlotHeader* header_of(unsigned char* base) noexcept {
        return std::launder(reinterpret_cast<SlotHeader*>(base));
    }

    static void free_slot(unsigned char* base) noexcept {
        header_of(base)->~SlotHeader();
        ::operator delete(base, std::align_val_t{kAlign});
    }

public:
    TransientObjectPool() = default;
    ~TransientObjectPool() { reset(); }

    TransientObjectPool(const TransientObjectPool&) = delete;
    TransientObjectPool& operator=(const TransientObjectPool&) = delete;

    template <class... Args>
    std::unique_ptr<T> create(Args&&... args) {
        if (!state_) state_ = new State();
        unsigned char* base = state_->free_head;
        SlotHeader* hdr = nullptr;
        if (base) {
            hdr = header_of(base);
            state_->free_head = hdr->next;
            --state_->idle_count;
        } else {
            base = static_cast<unsigned char*>(::operator new(kSlotBytes, std::align_val_t{kAlign}));
            hdr = ::new (base) SlotHeader{};
            ++state_->heap_allocs;
        }
        hdr->next = nullptr;
        hdr->state = state_;
        ++state_->live_count;
        void* mem = static_cast<void*>(base + kPayloadOffset);
        try {
            return std::unique_ptr<T>(::new (mem) T(std::forward<Args>(args)...));
        } catch (...) {
            deallocate(mem);
            throw;
        }
    }

    static void deallocate(void* p) noexcept {
        if (!p) return;
        unsigned char* base = static_cast<unsigned char*>(p) - kPayloadOffset;
        SlotHeader* hdr = header_of(base);
        State* st = hdr->state;
        if (!st) {
            free_slot(base);
            return;
        }
        --st->live_count;
        if (!st->detached && st->idle_count < MaxIdle) {
            hdr->next = st->free_head;
            st->free_head = base;
            ++st->idle_count;
            return;
        }
        free_slot(base);
        if (st->detached && st->live_count == 0) delete st;
    }

    void reset() noexcept {
        if (!state_) return;
        State* st = state_;
        state_ = nullptr;
        st->detached = true;
        unsigned char* cur = st->free_head;
        st->free_head = nullptr;
        st->idle_count = 0;
        while (cur) {
            unsigned char* next = header_of(cur)->next;
            free_slot(cur);
            cur = next;
        }
        if (st->live_count == 0) delete st;
    }

    size_t idle_count() const noexcept { return state_ ? state_->idle_count : 0; }
    size_t live_count() const noexcept { return state_ ? state_->live_count : 0; }
    uint64_t heap_allocs_count() const noexcept { return state_ ? state_->heap_allocs : 0; }
    uint64_t heap_allocations() const noexcept { return state_ ? state_->heap_allocs : 0; }

private:
    State* state_ = nullptr;
};

}  // namespace radical::gfx
