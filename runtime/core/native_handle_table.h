// Generic registry for heap-allocated native handles backed by a managed IntPtr (RectOffset,
// MaterialPropertyBlock, TextGenerator, ...), whose Destroy icall can run on the GC finalizer
// thread while main-thread icalls hold or query raw pointers.
//
// Invariants:
// - Handles are non-zero positive generational IDs packing (generation, 1-based slot index) into
//   intptr_t, never raw heap addresses. Reusing a slot increments its generation so stale handles
//   never alias newly created objects even after reclamation and allocator address reuse.
// - lookup(handle) is main-thread-only (returns nullptr off-main when main_thread_set() is true)
//   and hits a direct-mapped cache validated against a 32-bit destroy generation plus wrap epoch.
//   Workers needing thread-safe access use with_handle(handle, fn), which holds mutex_ across fn.
// - destroy(handle) may run on any thread (including the GC finalizer thread): it removes the
//   slot's object, bumps the slot generation and destroy_gen_ (release), and pushes the pointer
//   onto graveyard_. Memory is never deleted inline on destroy(); deletion happens only on the
//   main thread inside flush_graveyard() at safe points (dispatch_depth() == 0), after clearing
//   main_cache_.
// - Production tables use global() (an immortal singleton registered with object.cpp's native
//   graveyard drain list) so process-exit destructors never touch a destroyed table.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "core/log.h"
#include "core/mutex.h"
#include "core/object.h"
#include "core/profile.h"

namespace radical {

namespace detail {

// Generational handle bit layout inside signed intptr_t (always > 0 for valid handles):
// - 32-bit (PS Vita): 16-bit 1-based slot [1..65535], 15-bit non-zero generation [1..32767].
// - 64-bit (PC):      24-bit 1-based slot [1..16777215], 39-bit non-zero generation [1..549755813887].
inline constexpr unsigned kHandleSlotBits = (sizeof(uintptr_t) >= 8) ? 24u : 16u;
inline constexpr uintptr_t kHandleSlotMask = (uintptr_t(1) << kHandleSlotBits) - 1u;
inline constexpr size_t kMaxHandleSlots = size_t(kHandleSlotMask);
inline constexpr unsigned kHandleGenBits = unsigned(sizeof(uintptr_t) * 8u) - kHandleSlotBits - 1u;
inline constexpr uintptr_t kHandleGenMask = (uintptr_t(1) << kHandleGenBits) - 1u;

inline intptr_t pack_handle(size_t idx, uintptr_t gen) noexcept {
    return static_cast<intptr_t>(((gen & kHandleGenMask) << kHandleSlotBits) | (uintptr_t(idx + 1) & kHandleSlotMask));
}

inline bool unpack_handle(intptr_t handle, size_t& out_idx, uintptr_t& out_gen) noexcept {
    if (handle <= 0) return false;
    const uintptr_t u = static_cast<uintptr_t>(handle);
    const uintptr_t slot1 = u & kHandleSlotMask;
    const uintptr_t gen = u >> kHandleSlotBits;
    if (slot1 == 0 || gen == 0 || gen > kHandleGenMask) return false;
    out_idx = size_t(slot1 - 1);
    out_gen = gen;
    return true;
}

// Returns the next generation in [1..kHandleGenMask], or 0 when the slot's generation space is
// exhausted (caller must permanently retire the slot and never push it back onto free_slots_).
inline uintptr_t next_handle_gen(uintptr_t gen) noexcept {
    return gen < kHandleGenMask ? (gen + 1u) : uintptr_t(0);
}

template <class Vec>
inline void reserve_geometric_one(Vec& v) {
    if (v.size() == v.capacity()) {
        const size_t cap = v.capacity();
        const size_t next = cap ? (cap <= v.max_size() / 2 ? cap * 2 : cap + 1) : 16;
        v.reserve(next);
    }
}

}  // namespace detail

template <class T, size_t kCacheSize = 64>
class NativeHandleTable {
    static_assert((kCacheSize & (kCacheSize - 1)) == 0 && kCacheSize > 0, "kCacheSize must be a power of two");

public:
    NativeHandleTable() = default;
    ~NativeHandleTable() { drain_graveyard(); }
    NativeHandleTable(const NativeHandleTable&) = delete;
    NativeHandleTable& operator=(const NativeHandleTable&) = delete;

    // Immortal process-wide table for T, automatically drained by flush_graveyard() on the main thread.
    static NativeHandleTable& global() {
        static NativeHandleTable* t = [] {
            auto* tbl = new NativeHandleTable();
            add_native_graveyard_drain(&NativeHandleTable::drain_thunk, tbl);
            return tbl;
        }();
        return *t;
    }

    template <class... Args>
    intptr_t create(Args&&... args) {
        std::unique_ptr<T> holder(new T{std::forward<Args>(args)...});
        T* obj = holder.get();
        size_t idx = 0;
        intptr_t handle = 0;
        uint32_t gen = 0;
        {
            std::lock_guard<platform::Mutex> lock(mutex_);
            if (!free_slots_.empty()) {
                idx = free_slots_.back();
                free_slots_.pop_back();
                slots_[idx].obj = obj;
            } else {
                if (slots_.size() >= detail::kMaxHandleSlots) return 0;
                detail::reserve_geometric_one(slots_);
                idx = slots_.size();
                slots_.push_back(Slot{obj, 1});
            }
            live_count_++;
            handle = detail::pack_handle(idx, slots_[idx].gen);
            gen = destroy_gen_.load(std::memory_order_relaxed);
        }
        holder.release();
        if (profile::on_main()) {
            sync_main_wrap();
            CacheEntry& e = main_cache_[idx & (kCacheSize - 1)];
            e.handle = handle;
            e.obj = obj;
            e.gen = gen;
        }
        return handle;
    }

    // Main-thread-only raw pointer lookup. Returns nullptr off the main thread once set_main_thread()
    // has run (off-main callers must use with_handle() so mutex_ protects object lifetime).
    T* lookup(intptr_t handle) {
        size_t idx = 0;
        uintptr_t slot_gen = 0;
        if (!detail::unpack_handle(handle, idx, slot_gen)) return nullptr;
        if (profile::on_main()) {
            const uint32_t gen = destroy_gen_.load(std::memory_order_acquire);
            sync_main_wrap();
            CacheEntry& e = main_cache_[idx & (kCacheSize - 1)];
            if (e.handle == handle && e.gen == gen) return e.obj;
            T* obj = nullptr;
            uint32_t post_gen = 0;
            {
                std::lock_guard<platform::Mutex> lock(mutex_);
                if (idx < slots_.size() && slots_[idx].gen == slot_gen) obj = slots_[idx].obj;
                post_gen = destroy_gen_.load(std::memory_order_relaxed);
            }
            if (!obj) return nullptr;
            sync_main_wrap();
            e.handle = handle;
            e.obj = obj;
            e.gen = post_gen;
            return obj;
        }
        if (__builtin_expect(profile::main_thread_set(), 1)) {
            static std::atomic<bool> warned_off_main{false};
            if (!warned_off_main.exchange(true, std::memory_order_relaxed))
                RWARN("object", "NativeHandleTable::lookup() called off the main thread; refusing raw pointer");
            return nullptr;
        }
        std::lock_guard<platform::Mutex> lock(mutex_);
        return (idx < slots_.size() && slots_[idx].gen == slot_gen) ? slots_[idx].obj : nullptr;
    }

    // Thread-safe scoped accessor usable from any thread: holds mutex_ across fn(T&).
    template <class Fn>
    bool with_handle(intptr_t handle, Fn&& fn) {
        size_t idx = 0;
        uintptr_t slot_gen = 0;
        if (!detail::unpack_handle(handle, idx, slot_gen)) return false;
        std::lock_guard<platform::Mutex> lock(mutex_);
        if (idx >= slots_.size() || slots_[idx].gen != slot_gen || !slots_[idx].obj) return false;
        fn(*slots_[idx].obj);
        return true;
    }

    // Removes handle from live slots and defers deletion until drain_graveyard() (called on the main
    // thread in flush_graveyard()). Safe to call from any thread (including the GC finalizer thread)
    // while the main thread holds or uses a raw T* returned by an earlier lookup().
    bool destroy(intptr_t handle) {
        size_t idx = 0;
        uintptr_t slot_gen = 0;
        if (!detail::unpack_handle(handle, idx, slot_gen)) return false;
        std::lock_guard<platform::Mutex> lock(mutex_);
        if (idx >= slots_.size() || slots_[idx].gen != slot_gen || !slots_[idx].obj) return false;
        return retire_slot_locked(idx);
    }

    // TEST-ONLY helper: retires the live slot holding `obj`.
    bool destroy_by_ptr(const T* obj) {
        if (!obj) return false;
        std::lock_guard<platform::Mutex> lock(mutex_);
        for (size_t i = 0; i < slots_.size(); i++) {
            if (slots_[i].obj == obj) return retire_slot_locked(i);
        }
        return false;
    }

    // Frees all deferred objects. Must only run on the main thread at a safe point
    // (flush_graveyard()), or in ~NativeHandleTable() when no callers remain.
    void drain_graveyard() {
        if (graveyard_count_.load(std::memory_order_acquire) == 0) return;
        if (profile::on_main()) {
            clear_main_cache();
            main_wrap_epoch_ = wrap_epoch_.load(std::memory_order_acquire);
        }
        std::vector<T*> doomed;
        {
            std::lock_guard<platform::Mutex> lock(mutex_);
            if (graveyard_.empty()) {
                graveyard_count_.store(0, std::memory_order_release);
                return;
            }
            doomed.swap(graveyard_);
            graveyard_count_.store(0, std::memory_order_release);
        }
        for (T* obj : doomed) delete obj;
    }

    template <class Fn>
    void for_each_live(Fn&& fn) {
        std::lock_guard<platform::Mutex> lock(mutex_);
        for (const Slot& s : slots_)
            if (s.obj) fn(s.obj);
    }

    size_t live_count() const {
        std::lock_guard<platform::Mutex> lock(mutex_);
        return live_count_;
    }

    size_t graveyard_size() const { return graveyard_count_.load(std::memory_order_acquire); }

    // TEST-ONLY: positions destroy_gen_ near UINT32_MAX to deterministically exercise wrap handling.
    void set_destroy_gen_for_test(uint32_t gen) {
        std::lock_guard<platform::Mutex> lock(mutex_);
        destroy_gen_.store(gen == 0 ? 1u : gen, std::memory_order_release);
    }

    // TEST-ONLY: advances a live slot's generation to kHandleGenMask and returns its updated handle
    // so tests can deterministically verify permanent slot retirement on generation exhaustion.
    intptr_t exhaust_slot_gen_for_test(intptr_t handle) {
        size_t idx = 0;
        uintptr_t slot_gen = 0;
        if (!detail::unpack_handle(handle, idx, slot_gen)) return 0;
        std::lock_guard<platform::Mutex> lock(mutex_);
        if (idx >= slots_.size() || slots_[idx].gen != slot_gen || !slots_[idx].obj) return 0;
        slots_[idx].gen = detail::kHandleGenMask;
        uint32_t next = destroy_gen_.load(std::memory_order_relaxed) + 1u;
        if (next == 0) {
            next = 1u;
            wrap_epoch_.fetch_add(1u, std::memory_order_release);
        }
        destroy_gen_.store(next, std::memory_order_release);
        return detail::pack_handle(idx, detail::kHandleGenMask);
    }

private:
    struct Slot {
        T* obj = nullptr;
        uintptr_t gen = 1;
    };

    struct CacheEntry {
        intptr_t handle = 0;
        T* obj = nullptr;
        uint32_t gen = 0;
    };

    bool retire_slot_locked(size_t idx) {
        const uintptr_t next_gen = detail::next_handle_gen(slots_[idx].gen);
        // Grow vectors before mutating slot state so bad_alloc leaves the table consistent.
        detail::reserve_geometric_one(graveyard_);
        if (next_gen != 0) detail::reserve_geometric_one(free_slots_);
        T* obj = slots_[idx].obj;
        slots_[idx].obj = nullptr;
        // 0 marks a permanently retired slot (unpack_handle rejects gen == 0; never recycled).
        slots_[idx].gen = next_gen;
        if (next_gen != 0) free_slots_.push_back(idx);
        live_count_--;
        graveyard_.push_back(obj);
        uint32_t next = destroy_gen_.load(std::memory_order_relaxed) + 1u;
        if (next == 0) {
            next = 1u;
            wrap_epoch_.fetch_add(1u, std::memory_order_release);
        }
        destroy_gen_.store(next, std::memory_order_release);
        graveyard_count_.store(graveyard_.size(), std::memory_order_release);
        return true;
    }

    void clear_main_cache() { std::fill(std::begin(main_cache_), std::end(main_cache_), CacheEntry{}); }

    void sync_main_wrap() {
        const uint32_t wrap = wrap_epoch_.load(std::memory_order_acquire);
        if (__builtin_expect(wrap != main_wrap_epoch_, 0)) {
            clear_main_cache();
            main_wrap_epoch_ = wrap;
        }
    }

    static void drain_thunk(void* ctx) { static_cast<NativeHandleTable*>(ctx)->drain_graveyard(); }

    mutable platform::Mutex mutex_;
    std::vector<Slot> slots_;
    std::vector<size_t> free_slots_;
    size_t live_count_ = 0;
    std::vector<T*> graveyard_;
    std::atomic<size_t> graveyard_count_{0};
    // Starts at 1 so zero-initialized CacheEntry::gen never matches.
    std::atomic<uint32_t> destroy_gen_{1};
    // Incremented whenever destroy_gen_ wraps UINT32_MAX -> 1 so stale main_cache_ entries cannot revive.
    std::atomic<uint32_t> wrap_epoch_{0};
    // Owned exclusively by the main thread (profile::on_main() == true).
    uint32_t main_wrap_epoch_ = 0;
    CacheEntry main_cache_[kCacheSize]{};
};

}  // namespace radical
