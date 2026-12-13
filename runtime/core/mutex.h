// platform::Mutex and platform::RecursiveMutex: the engine's mutexes. Use them, never std::mutex or
// std::recursive_mutex, in runtime/ and the Vita host (ctest vita_sync_primitives checks it).
//
// PC and Linux: std::mutex and std::recursive_mutex.
//
// PS Vita: vitasdk's std::mutex leaks a kernel semaphore. Its gthreads layer gives std::mutex a constant initializer
// (PTHREAD_MUTEX_INITIALIZER) and so, in libstdc++, no destructor: pthread_mutex_destroy is never called.
// pthread-embedded makes the mutex's kernel semaphore at the first lock (pthread_mutex_init through
// pte_mutex_check_need_init) and doesn't check that it was made: when the kernel refuses one, the mutex works until two
// threads meet in it, and then pthread_mutex_lock returns EINVAL and std::mutex::lock throws std::system_error. Each
// std::mutex that is locked once and destroyed keeps its semaphore for the rest of the run, so per-object mutexes
// (clips, decoders, files, shaders) use up the kernel's objects across scene loads. std::recursive_mutex is the same,
// and std::shared_mutex keeps two mutexes and a condition variable.
//
// The Vita's Mutex holds no kernel object. It is one 32-bit word (0 free, 1 held, 2 held with threads waiting), as
// big as vitasdk's std::mutex, and constant-initialized, so a static one works before static constructors run and a
// Mutex whose destructor never runs (one in GC memory) leaks nothing. A thread that has to wait parks in a global
// table of wait queues keyed by the mutex's address (a "parking lot") and sleeps on its own semaphore, the one
// platform::CondVar waits on (detail::VitaThreadSema, one per thread). An unlock touches the mutex's word only: it
// finds the waiters by address in the table, so a thread may destroy a mutex as soon as it has unlocked it, even while
// the thread that unlocked it before is still waking a waiter.
//
// The same word lock backs the std::mutex of code we don't build with this header (the dn2cpp runtime, the game's
// generated code, libstdc++): core/kernel_objects_vita.cpp wraps pthread_mutex_lock and friends at link time and runs
// a statically initialized mutex's word through detail::StdMutexWord.
//
// Costs: an uncontended lock or unlock is one atomic read-modify-write (pthread-embedded's is one too, after its
// static-initializer check and a call). A contended lock is a semaphore wait, like pthread-embedded's.
#pragma once

#include <cstdint>
#include <mutex>

#include "thread_sema.h"

namespace radical::platform {

namespace detail {

// The wait queues of every word lock on ThreadSema, by the lock word's address. A bucket's lock guards its list; a
// waiter is on its stack, linked into its bucket until the thread that unlinks it signals its semaphore.
template <class ThreadSema>
struct ParkingLot {
    static constexpr uint32_t kBuckets = 64;

    struct Waiter {
        const void* key;
        ThreadSema* sema;
        Waiter* next;
        bool queued;
    };

    struct Bucket {
        QueueLock lock;
        Waiter* head = nullptr;
        Waiter* tail = nullptr;
    };

    static Bucket& bucket(const void* key) noexcept {
        const uintptr_t k = reinterpret_cast<uintptr_t>(key);
        return buckets[((k >> 4) ^ (k >> 10)) & (kBuckets - 1)];
    }

    static void push_locked(Bucket& b, Waiter* w) noexcept {
        w->next = nullptr;
        w->queued = true;
        if (b.tail) b.tail->next = w;
        else b.head = w;
        b.tail = w;
    }

    // Unlinks w if it is still queued; false if a waker already took it.
    static bool remove_locked(Bucket& b, Waiter* w) noexcept {
        if (!w->queued) return false;
        Waiter* prev = nullptr;
        for (Waiter* it = b.head; it; prev = it, it = it->next) {
            if (it != w) continue;
            unlink_locked(b, prev, it);
            return true;
        }
        return false;
    }

    // Wakes the first thread waiting on key, if any. Reads nothing at key.
    static void unpark_one(const void* key) noexcept {
        Bucket& b = bucket(key);
        ThreadSema* target = nullptr;
        b.lock.lock();
        Waiter* prev = nullptr;
        for (Waiter* it = b.head; it; prev = it, it = it->next) {
            if (it->key != key) continue;
            unlink_locked(b, prev, it);
            target = it->sema;  // `it` may be gone once the lock is released; its thread's semaphore isn't
            break;
        }
        b.lock.unlock();
        if (target) target->signal();
    }

    static inline Bucket buckets[kBuckets];

private:
    static void unlink_locked(Bucket& b, Waiter* prev, Waiter* it) noexcept {
        if (prev) prev->next = it->next;
        else b.head = it->next;
        if (b.tail == it) b.tail = prev;
        it->next = nullptr;
        it->queued = false;
    }
};

// A lock in one 32-bit word that takes three values, free, held and held-with-waiters (Ulrich Drepper's "mutex 2" in
// "Futexes Are Tricky", with the parking lot in place of a futex). Waiters park in ParkingLot<ThreadSema>.
template <class ThreadSema, uint32_t Free, uint32_t Held, uint32_t Contended>
struct WordLock {
    static bool try_lock(uint32_t* w) noexcept {
        uint32_t expected = Free;
        return __atomic_compare_exchange_n(w, &expected, Held, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    }

    static void lock(uint32_t* w) noexcept {
        if (!try_lock(w)) lock_slow(w);
    }

    static void unlock(uint32_t* w) noexcept {
        // After this exchange the lock's memory may be freed by whoever takes it next: only its address is used below.
        if (__atomic_exchange_n(w, Free, __ATOMIC_RELEASE) == Contended) ParkingLot<ThreadSema>::unpark_one(w);
    }

    static void lock_slow(uint32_t* w) noexcept {
        using Lot = ParkingLot<ThreadSema>;
        // A short spin first: the holder may be about to release it on another core.
        for (int i = 0; i < 32; i++) {
            if (__atomic_load_n(w, __ATOMIC_RELAXED) == Free && try_lock(w)) return;
        }
        ThreadSema& sema = ThreadSema::current();
        if (!sema.valid()) {
            // No semaphore for this thread (the kernel refused one): poll with sleeps instead of failing.
            while (__atomic_exchange_n(w, Contended, __ATOMIC_ACQUIRE) != Free) ThreadSema::delay_us(100);
            return;
        }
        typename Lot::Bucket& b = Lot::bucket(w);
        for (;;) {
            typename Lot::Waiter waiter{w, &sema, nullptr, false};
            b.lock.lock();
            // Marks the lock contended under the bucket's lock: an unlock that saw the mark wakes a waiter only after
            // we are queued, and one before the mark left the lock free for this exchange.
            if (__atomic_exchange_n(w, Contended, __ATOMIC_ACQUIRE) == Free) {
                b.lock.unlock();
                return;
            }
            Lot::push_locked(b, &waiter);
            b.lock.unlock();
            if (sema.wait()) continue;  // woken: try again (a thread that came meanwhile may have taken it)
            // The wait failed (it shouldn't): leave the queue, or take the wake-up already on its way.
            b.lock.lock();
            const bool removed = Lot::remove_locked(b, &waiter);
            b.lock.unlock();
            if (!removed) sema.wait();
            ThreadSema::delay_us(100);
        }
    }
};

// A statically initialized pthread mutex's word (PTHREAD_MUTEX_INITIALIZER, (pthread_mutex_t)-1, is "free"), run as a
// WordLock by core/kernel_objects_vita.cpp. Held and held-with-waiters are values no pointer pthread-embedded makes
// takes, and none of its other initializers (-2, -3).
inline constexpr uint32_t kStdMutexFree = 0xFFFFFFFFu, kStdMutexHeld = 0xFFFFFFF0u, kStdMutexContended = 0xFFFFFFF1u;
template <class ThreadSema>
using StdMutexWord = WordLock<ThreadSema, kStdMutexFree, kStdMutexHeld, kStdMutexContended>;

// platform::Mutex on the Vita: a WordLock (0 free, 1 held, 2 held with waiters).
template <class ThreadSema>
class WaitQueueMutex {
public:
    constexpr WaitQueueMutex() noexcept = default;
    WaitQueueMutex(const WaitQueueMutex&) = delete;
    WaitQueueMutex& operator=(const WaitQueueMutex&) = delete;

    void lock() noexcept { Word::lock(&state_); }
    bool try_lock() noexcept { return Word::try_lock(&state_); }
    void unlock() noexcept { Word::unlock(&state_); }

    // For tests: 0 free, 1 held, 2 held with waiters (or after one, until the next unlock).
    uint32_t state_for_test() const noexcept { return __atomic_load_n(&state_, __ATOMIC_ACQUIRE); }

private:
    using Word = WordLock<ThreadSema, 0, 1, 2>;
    uint32_t state_ = 0;
};

// A recursive mutex over WaitQueueMutex: the owner's thread token and a depth.
template <class ThreadSema>
class WaitQueueRecursiveMutex {
public:
    constexpr WaitQueueRecursiveMutex() noexcept = default;
    WaitQueueRecursiveMutex(const WaitQueueRecursiveMutex&) = delete;
    WaitQueueRecursiveMutex& operator=(const WaitQueueRecursiveMutex&) = delete;

    void lock() noexcept {
        const uintptr_t self = ThreadSema::self_token();
        if (__atomic_load_n(&owner_, __ATOMIC_RELAXED) == self) {
            depth_++;
            return;
        }
        mutex_.lock();
        __atomic_store_n(&owner_, self, __ATOMIC_RELAXED);
        depth_ = 1;
    }

    bool try_lock() noexcept {
        const uintptr_t self = ThreadSema::self_token();
        if (__atomic_load_n(&owner_, __ATOMIC_RELAXED) == self) {
            depth_++;
            return true;
        }
        if (!mutex_.try_lock()) return false;
        __atomic_store_n(&owner_, self, __ATOMIC_RELAXED);
        depth_ = 1;
        return true;
    }

    void unlock() noexcept {
        if (--depth_ != 0) return;
        __atomic_store_n(&owner_, uintptr_t(0), __ATOMIC_RELAXED);
        mutex_.unlock();
    }

private:
    WaitQueueMutex<ThreadSema> mutex_;
    uintptr_t owner_ = 0;  // only the owner writes it; another thread reads it only to see it isn't its own token
    uint32_t depth_ = 0;
};

}  // namespace detail

#ifdef __vita__
using Mutex = detail::WaitQueueMutex<detail::VitaThreadSema>;
using RecursiveMutex = detail::WaitQueueRecursiveMutex<detail::VitaThreadSema>;
static_assert(sizeof(Mutex) == 4, "platform::Mutex is one word on the Vita");
#else
using Mutex = std::mutex;
using RecursiveMutex = std::recursive_mutex;
#endif

}  // namespace radical::platform
