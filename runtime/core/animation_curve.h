// UnityEngine.AnimationCurve's native side: keyframes, the curve and its lock (core/object.cpp).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace radical {

// Native backing for UnityEngine.AnimationCurve (referenced via managed m_Ptr).
struct NativeKeyframe {
    float time = 0.0f;
    float value = 0.0f;
    float in_tangent = 0.0f;
    float out_tangent = 0.0f;
    int32_t weighted_mode = 0;
    float in_weight = 0.0f;
    float out_weight = 0.0f;
};
static_assert(sizeof(NativeKeyframe) == 28, "UnityEngine.Keyframe layout");

// Lightweight reader-writer lock satisfying Lockable + SharedLockable.
// Used by NativeAnimationCurve so uncontended Evaluate() calls take a single atomic fetch_add/fetch_sub
// instead of a pthread/Vita lwmutex lock, while rare writers stay strictly exclusive.
// Under contention, spins a bounded number of iterations and then blocks on a striped wait table
// (untimed condition variable wait — safe under PS Vita's strict priority scheduler and avoids
// Vita's pthread_cond_timedwait clock mismatch).
struct SpinRwMutex {
    static constexpr uint32_t kWriter = 1u;
    static constexpr uint32_t kWaiters = 2u;
    static constexpr uint32_t kReaderUnit = 4u;

    std::atomic<uint32_t> state{0};  // bit 0: writer active; bit 1: waiters parked; bits 2..31: active reader count

    void lock() {
        uint32_t expected = 0;
        if (state.compare_exchange_strong(expected, kWriter, std::memory_order_acquire, std::memory_order_relaxed))
            return;
        lock_slow();
    }
    bool try_lock() {
        uint32_t expected = state.load(std::memory_order_relaxed);
        while ((expected & ~kWaiters) == 0u) {
            if (state.compare_exchange_weak(expected, expected | kWriter, std::memory_order_acquire,
                                            std::memory_order_relaxed))
                return true;
        }
        return false;
    }
    void unlock() {
        const uint32_t prev = state.fetch_sub(kWriter, std::memory_order_release);
        if ((prev & kWaiters) != 0u) wake_waiters();
    }

    void lock_shared() {
        const uint32_t prev = state.fetch_add(kReaderUnit, std::memory_order_acquire);
        if ((prev & kWriter) == 0u) return;
        lock_shared_slow();
    }
    void unlock_shared() {
        const uint32_t prev = state.fetch_sub(kReaderUnit, std::memory_order_release);
        if ((prev & ~kWriter) == (kReaderUnit | kWaiters)) wake_waiters();
    }

private:
    void lock_slow() noexcept;
    void lock_shared_slow() noexcept;
    void wake_waiters() noexcept;
};

struct NativeAnimationCurve {
    using Mutex = SpinRwMutex;
    // Unity marks AnimationCurve bindings thread-safe; guard writes with `mutex` (exclusive) and
    // reads with `mutex.lock_shared()` or exclusive `mutex`.
    mutable Mutex mutex;
    std::vector<NativeKeyframe> keys;
    int32_t pre_wrap_mode = 8;   // UnityEngine.WrapMode.ClampForever
    int32_t post_wrap_mode = 8;  // UnityEngine.WrapMode.ClampForever
    int32_t rotation_order = 4;
    std::atomic<bool> alive{true};

    NativeAnimationCurve() = default;
    NativeAnimationCurve(const NativeAnimationCurve&) = delete;
    NativeAnimationCurve& operator=(const NativeAnimationCurve&) = delete;

    float evaluate(float time) const;
    float evaluate_unlocked(float time) const;
    int32_t add_key(const NativeKeyframe& key);
    int32_t add_key_locked(const NativeKeyframe& key);
};
intptr_t create_animation_curve(const NativeKeyframe* keys = nullptr, size_t count = 0,
                                int32_t pre_wrap = 8, int32_t post_wrap = 8, int32_t rot_order = 4);
std::shared_ptr<NativeAnimationCurve> acquire_animation_curve(intptr_t handle);
float evaluate_animation_curve(intptr_t handle, float time);
NativeAnimationCurve* animation_curve_from_ptr(intptr_t handle);
void destroy_animation_curve(intptr_t handle);
size_t animation_curve_live_count_for_test();
size_t animation_curve_graveyard_size_for_test();
intptr_t exhaust_animation_curve_slot_gen_for_test(intptr_t handle);

}  // namespace radical
