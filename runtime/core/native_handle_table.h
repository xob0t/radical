// Generic registry for heap-allocated native handles backed by a managed IntPtr (RectOffset,
// MaterialPropertyBlock, TextGenerator, ...), whose Destroy icall can run on the GC finalizer
// thread while main-thread icalls hold or query raw pointers.
//
// Invariants:
// - Main-thread lookups hit a direct-mapped cache without locking, validated against a monotonic
//   32-bit destroy generation bumped on every destroy() (skipping 0, the empty-slot sentinel).
// - Worker and finalizer threads never touch main_cache_; they lock mutex_ directly.
// - destroy(ptr) removes ptr from live_ under mutex_, bumps destroy_gen_ (release), and pushes ptr
//   onto graveyard_. Memory is never deleted inline on destroy(); deletion happens only on the main
//   thread inside flush_graveyard() at safe points (dispatch_depth() == 0).
// - Production tables use global() (an immortal singleton registered with object.cpp's native
//   graveyard drain list) so process-exit destructors never touch a destroyed table.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/mutex.h"
#include "core/object.h"
#include "core/profile.h"

namespace radical {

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
    T* create(Args&&... args) {
        std::unique_ptr<T> holder(new T{std::forward<Args>(args)...});
        T* obj = holder.get();
        uint32_t gen = 0;
        {
            std::lock_guard<platform::Mutex> lock(mutex_);
            live_.insert(obj);
            gen = destroy_gen_.load(std::memory_order_relaxed);
        }
        holder.release();
        if (profile::on_main()) {
            const intptr_t ptr = reinterpret_cast<intptr_t>(obj);
            CacheEntry& e = main_cache_[cache_slot(ptr)];
            e.ptr = ptr;
            e.obj = obj;
            e.gen = gen;
        }
        return obj;
    }

    T* lookup(intptr_t ptr) {
        if (!ptr) return nullptr;
        auto* obj = reinterpret_cast<T*>(ptr);
        if (profile::on_main()) {
            const uint32_t gen = destroy_gen_.load(std::memory_order_acquire);
            CacheEntry& e = main_cache_[cache_slot(ptr)];
            if (e.ptr == ptr && e.gen == gen) return e.obj;
            bool alive = false;
            uint32_t post_gen = 0;
            {
                std::lock_guard<platform::Mutex> lock(mutex_);
                alive = live_.count(obj) != 0;
                post_gen = destroy_gen_.load(std::memory_order_relaxed);
            }
            if (!alive) return nullptr;
            e.ptr = ptr;
            e.obj = obj;
            e.gen = post_gen;
            return obj;
        }
        std::lock_guard<platform::Mutex> lock(mutex_);
        return live_.count(obj) ? obj : nullptr;
    }

    // Removes ptr from live_ and defers deletion until drain_graveyard() (called on the main thread
    // in flush_graveyard()). Safe to call from any thread (including the GC finalizer thread) while
    // the main thread holds or uses a raw T* returned by an earlier lookup().
    bool destroy(intptr_t ptr) {
        if (!ptr) return false;
        auto* obj = reinterpret_cast<T*>(ptr);
        std::lock_guard<platform::Mutex> lock(mutex_);
        auto it = live_.find(obj);
        if (it == live_.end()) return false;
        graveyard_.push_back(obj);  // only potentially throwing op, before mutating live_
        live_.erase(it);
        uint32_t next = destroy_gen_.load(std::memory_order_relaxed) + 1u;
        if (next == 0) next = 1u;
        destroy_gen_.store(next, std::memory_order_release);
        graveyard_count_.store(graveyard_.size(), std::memory_order_release);
        return true;
    }

    // Frees all deferred objects. Must only run on the main thread at a safe point
    // (flush_graveyard()), or in ~NativeHandleTable() when no callers remain.
    void drain_graveyard() {
        if (graveyard_count_.load(std::memory_order_acquire) == 0) return;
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
        for (T* obj : live_) fn(obj);
    }

    size_t live_count() const {
        std::lock_guard<platform::Mutex> lock(mutex_);
        return live_.size();
    }

    size_t graveyard_size() const { return graveyard_count_.load(std::memory_order_acquire); }

private:
    struct CacheEntry {
        intptr_t ptr = 0;
        T* obj = nullptr;
        uint32_t gen = 0;
    };

    static size_t cache_slot(intptr_t ptr) {
        const uintptr_t p = static_cast<uintptr_t>(ptr);
        return ((p >> 4) ^ (p >> 10)) & (kCacheSize - 1);
    }

    static void drain_thunk(void* ctx) { static_cast<NativeHandleTable*>(ctx)->drain_graveyard(); }

    mutable platform::Mutex mutex_;
    std::unordered_set<T*> live_;
    std::vector<T*> graveyard_;
    std::atomic<size_t> graveyard_count_{0};
    // Starts at 1 so zero-initialized CacheEntry::gen never matches.
    std::atomic<uint32_t> destroy_gen_{1};
    // Owned exclusively by the main thread (profile::on_main() == true).
    CacheEntry main_cache_[kCacheSize]{};
};

}  // namespace radical
