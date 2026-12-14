// Freelist pool for short-lived polymorphic objects returned via std::unique_ptr<Base>.
//
// Each slot places a small header immediately before the aligned object storage so the class's
// operator delete can return the slot without reading any member of the already-destroyed object.
// Calling reset() (or destroying the pool on device shutdown) frees all idle slots immediately and
// detaches the pool state so any object that somehow outlives the device still cleans up safely.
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
        SlotHeader* next = nullptr;
        State* state = nullptr;
    };
    static constexpr size_t kAlign = alignof(T) > alignof(SlotHeader) ? alignof(T) : alignof(SlotHeader);

    struct alignas(kAlign) Slot {
        SlotHeader header;
        alignas(kAlign) unsigned char storage[sizeof(T)];
    };

    struct State {
        Slot* free_head = nullptr;
        size_t idle_count = 0;
        size_t live_count = 0;
        uint64_t heap_allocs = 0;
        bool detached = false;
    };

public:
    TransientObjectPool() = default;
    ~TransientObjectPool() { reset(); }

    TransientObjectPool(const TransientObjectPool&) = delete;
    TransientObjectPool& operator=(const TransientObjectPool&) = delete;

    template <class... Args>
    std::unique_ptr<T> create(Args&&... args) {
        if (!state_) state_ = new State();
        Slot* slot = state_->free_head;
        if (slot) {
            state_->free_head = reinterpret_cast<Slot*>(slot->header.next);
            --state_->idle_count;
        } else {
            slot = new Slot();
            ++state_->heap_allocs;
        }
        slot->header.next = nullptr;
        slot->header.state = state_;
        ++state_->live_count;
        void* mem = static_cast<void*>(slot->storage);
        try {
            return std::unique_ptr<T>(::new (mem) T(std::forward<Args>(args)...));
        } catch (...) {
            deallocate(mem);
            throw;
        }
    }

    static void deallocate(void* p) noexcept {
        if (!p) return;
        auto* slot = reinterpret_cast<Slot*>(static_cast<unsigned char*>(p) - offsetof(Slot, storage));
        State* st = slot->header.state;
        if (!st) {
            delete slot;
            return;
        }
        --st->live_count;
        if (!st->detached && st->idle_count < MaxIdle) {
            slot->header.next = reinterpret_cast<SlotHeader*>(st->free_head);
            st->free_head = slot;
            ++st->idle_count;
            return;
        }
        delete slot;
        if (st->detached && st->live_count == 0) delete st;
    }

    void reset() noexcept {
        if (!state_) return;
        State* st = state_;
        state_ = nullptr;
        st->detached = true;
        Slot* cur = st->free_head;
        st->free_head = nullptr;
        st->idle_count = 0;
        while (cur) {
            Slot* next = reinterpret_cast<Slot*>(cur->header.next);
            delete cur;
            cur = next;
        }
        if (st->live_count == 0) delete st;
    }

    size_t idle_count() const noexcept { return state_ ? state_->idle_count : 0; }
    size_t live_count() const noexcept { return state_ ? state_->live_count : 0; }
    uint64_t heap_allocations() const noexcept { return state_ ? state_->heap_allocs : 0; }

private:
    State* state_ = nullptr;
};

}  // namespace radical::gfx
