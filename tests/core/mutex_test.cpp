// Unit tests of core/mutex.h: detail::WaitQueueMutex and WaitQueueRecursiveMutex (the PS Vita's platform::Mutex and
// RecursiveMutex) against a host per-thread semaphore with VitaThreadSema's contract, and platform::Mutex itself
// (std::mutex here). Covers mutual exclusion under contention, waiters parked and woken, many mutexes sharing the
// parking lot's buckets, destroying a mutex right after unlocking it, recursion, a CondVar over the mutex, the poll
// fallback when a thread has no semaphore, and that every wake-up is taken (no token is left on a semaphore).
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "core/cond_var.h"
#include "core/mutex.h"

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
        std::printf("  ok   %s\n", what.c_str());
    } else {
        g_failed++;
        std::printf("  FAIL %s\n", what.c_str());
    }
}

std::atomic<int> g_signals{0}, g_waits{0}, g_creates{0};
std::atomic<bool> g_no_sema{false};  // threads get no semaphore (the kernel refused one)

// VitaThreadSema's contract on the host: one counting semaphore per thread, made at its first use.
class HostThreadSema {
public:
    static HostThreadSema& current() {
        HostThreadSema& s = slot();
        if (!s.made_ && !g_no_sema.load()) {
            s.made_ = true;
            g_creates++;
        }
        return s;
    }
    bool valid() const { return made_; }
    void signal() {
        std::lock_guard<std::mutex> lk(mu_);
        count_++;
        g_signals++;
        cv_.notify_one();
    }
    bool wait() {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&] { return count_ > 0; });
        count_--;
        g_waits++;
        return true;
    }
    bool wait_for_us(uint32_t us) {
        std::unique_lock<std::mutex> lk(mu_);
        if (!cv_.wait_for(lk, std::chrono::microseconds(us), [&] { return count_ > 0; })) return false;
        count_--;
        g_waits++;
        return true;
    }
    static uintptr_t self_token() { return reinterpret_cast<uintptr_t>(&slot()); }
    static uint64_t now_us() {
        return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
    }
    static void delay_us(uint32_t us) { std::this_thread::sleep_for(std::chrono::microseconds(us)); }

private:
    static HostThreadSema& slot() {
        static thread_local HostThreadSema s;
        return s;
    }
    std::mutex mu_;
    std::condition_variable cv_;
    int count_ = 0;
    bool made_ = false;
};

using M = radical::platform::detail::WaitQueueMutex<HostThreadSema>;
using RM = radical::platform::detail::WaitQueueRecursiveMutex<HostThreadSema>;
using CV = radical::platform::detail::WaitQueueCondVar<HostThreadSema>;

bool tokens_balanced() { return g_signals.load() == g_waits.load(); }

// Waits up to 5 s for pred.
template <class P>
bool eventually(P pred) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pred()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    return true;
}

void test_basic() {
    M m;
    expect(m.state_for_test() == 0, "a new mutex is free");
    m.lock();
    expect(m.state_for_test() == 1, "lock holds it");
    expect(!m.try_lock(), "try_lock fails while it is held");
    m.unlock();
    expect(m.try_lock(), "try_lock takes a free mutex");
    m.unlock();
    expect(m.state_for_test() == 0 && g_creates.load() == 0, "no contention: no semaphore made");
    static_assert(sizeof(M) == 4, "one word");
    static_assert(std::is_trivially_destructible_v<M>, "nothing to free");
}

void test_counter_stress() {
    M m;
    long counter = 0;  // plain: only the mutex keeps it right
    constexpr int kThreads = 8, kIters = 100000;
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; t++)
        ts.emplace_back([&] {
            for (int i = 0; i < kIters; i++) {
                std::lock_guard<M> lk(m);
                counter++;
            }
        });
    for (auto& t : ts) t.join();
    expect(counter == long(kThreads) * kIters, "8 threads x 100000 increments under the mutex");
    expect(m.state_for_test() == 0, "free after the stress");
    expect(tokens_balanced(), "every wake-up taken (stress)");
}

void test_waiters_park_and_wake() {
    M m;
    m.lock();
    std::atomic<int> done{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; t++)
        ts.emplace_back([&] {
            m.lock();
            done++;
            m.unlock();
        });
    expect(eventually([&] { return m.state_for_test() == 2; }), "waiters mark the mutex contended");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    expect(done.load() == 0, "nobody enters while it is held");
    m.unlock();
    for (auto& t : ts) t.join();
    expect(done.load() == 4, "every waiter got in after the unlock");
    expect(m.state_for_test() == 0, "free at the end");
    expect(tokens_balanced(), "every wake-up taken (parked waiters)");
}

void test_many_mutexes_share_buckets() {
    // 256 mutexes, so several share each of the 64 buckets; threads lock random pairs in address order.
    constexpr int kMutexes = 256, kThreads = 8, kIters = 20000;
    std::vector<M> ms(kMutexes);
    std::vector<long> counts(kMutexes, 0);
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; t++)
        ts.emplace_back([&, t] {
            uint32_t r = 0x9E3779B9u * uint32_t(t + 1);
            for (int i = 0; i < kIters; i++) {
                r = r * 1664525u + 1013904223u;
                int a = int((r >> 8) % kMutexes), b = int((r >> 20) % kMutexes);
                if (a > b) std::swap(a, b);
                std::lock_guard<M> la(ms[size_t(a)]);
                counts[size_t(a)]++;
                if (b != a) {
                    std::lock_guard<M> lb(ms[size_t(b)]);
                    counts[size_t(b)]++;
                }
            }
        });
    for (auto& t : ts) t.join();
    long total = 0;
    for (long c : counts) total += c;
    long expected = 0;
    for (int t = 0; t < kThreads; t++) {
        uint32_t r = 0x9E3779B9u * uint32_t(t + 1);
        for (int i = 0; i < kIters; i++) {
            r = r * 1664525u + 1013904223u;
            const int a = int((r >> 8) % kMutexes), b = int((r >> 20) % kMutexes);
            expected += a == b ? 1 : 2;
        }
    }
    bool all_free = true;
    for (const M& m : ms) all_free = all_free && m.state_for_test() == 0;
    expect(total == expected && all_free, "256 mutexes over 64 buckets: every increment counted, all free");
    expect(tokens_balanced(), "every wake-up taken (shared buckets)");
}

void test_destroy_right_after_unlock() {
    // A refcounted object: whoever drops the last reference deletes it (and its mutex) as soon as it has unlocked.
    // The other thread may still be inside its own unlock's wake-up then; the mutex's memory must not be touched.
    struct Obj {
        M m;
        int refs = 2;
        long work = 0;
    };
    bool ok = true;
    for (int round = 0; round < 2000 && ok; round++) {
        Obj* o = new Obj;
        auto drop = [o] {
            for (int i = 0; i < 50; i++) {
                std::lock_guard<M> lk(o->m);
                o->work++;
            }
            o->m.lock();
            const bool last = --o->refs == 0;
            o->m.unlock();
            if (last) delete o;
        };
        std::thread a(drop), b(drop);
        a.join();
        b.join();
    }
    expect(ok, "2000 objects deleted right after their last unlock");
    expect(tokens_balanced(), "every wake-up taken (destroy after unlock)");
}

void test_recursive() {
    RM rm;
    rm.lock();
    rm.lock();
    expect(rm.try_lock(), "the owner takes it again with try_lock");
    std::atomic<bool> other_in{false};
    std::thread t([&] {
        rm.lock();
        other_in = true;
        rm.unlock();
    });
    rm.unlock();
    rm.unlock();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    expect(!other_in.load(), "another thread waits until the last unlock");
    rm.unlock();
    t.join();
    expect(other_in.load(), "and gets it after");
    bool tried = true;
    std::thread t2([&] { tried = rm.try_lock(); if (tried) rm.unlock(); });
    t2.join();
    expect(tried, "free again for another thread");
}

void test_cond_var_over_mutex() {
    M m;
    CV cv;
    std::vector<int> queue;
    bool closed = false;
    long sum = 0;
    std::thread consumer([&] {
        std::unique_lock<M> lk(m);
        for (;;) {
            cv.wait(lk, [&] { return !queue.empty() || closed; });
            if (queue.empty()) break;
            sum += queue.back();
            queue.pop_back();
        }
    });
    for (int i = 1; i <= 10000; i++) {
        std::lock_guard<M> lk(m);
        queue.push_back(i);
        cv.notify_one();
    }
    {
        std::lock_guard<M> lk(m);
        closed = true;
        cv.notify_all();
    }
    consumer.join();
    expect(sum == 10000L * 10001 / 2, "CondVar over the mutex: 10000 items handed over");
    std::unique_lock<M> lk(m);
    expect(!cv.wait_for_ms(lk, 5), "CondVar timed wait over the mutex times out");
    lk.unlock();
    expect(tokens_balanced(), "every wake-up taken (CondVar)");
}

void test_no_semaphore_fallback() {
    // Threads that never made a semaphore and can't: they poll instead of failing.
    M m;
    long counter = 0;
    m.lock();
    std::vector<std::thread> ts;
    for (int t = 0; t < 3; t++)
        ts.emplace_back([&] {
            g_no_sema = true;  // before this thread's first current()
            for (int i = 0; i < 200; i++) {
                std::lock_guard<M> lk(m);
                counter++;
            }
        });
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    m.unlock();
    for (auto& t : ts) t.join();
    g_no_sema = false;
    expect(counter == 600, "threads without a semaphore poll and still exclude each other");
}

void test_std_mutex_word() {
    // core/kernel_objects_vita.cpp's encoding for a statically initialized pthread mutex (PTHREAD_MUTEX_INITIALIZER).
    using W = radical::platform::detail::StdMutexWord<HostThreadSema>;
    uint32_t word = 0xFFFFFFFFu;
    long counter = 0;
    std::vector<std::thread> ts;
    for (int t = 0; t < 6; t++)
        ts.emplace_back([&] {
            for (int i = 0; i < 50000; i++) {
                W::lock(&word);
                counter++;
                W::unlock(&word);
            }
        });
    for (auto& t : ts) t.join();
    expect(counter == 300000 && word == 0xFFFFFFFFu, "pthread static-initializer word: 6 x 50000 under it, free again");
    expect(W::try_lock(&word) && word == 0xFFFFFFF0u, "held is 0xFFFFFFF0");
    W::unlock(&word);
    expect(tokens_balanced(), "every wake-up taken (std::mutex word)");
}

void test_platform_alias() {
#ifndef __vita__
    static_assert(std::is_same_v<radical::platform::Mutex, std::mutex>, "PC: std::mutex");
    static_assert(std::is_same_v<radical::platform::RecursiveMutex, std::recursive_mutex>, "PC: std::recursive_mutex");
#endif
    radical::platform::Mutex m;
    radical::platform::CondVar cv;
    std::unique_lock<radical::platform::Mutex> lk(m);
    expect(!cv.wait_for_ms(lk, 1), "platform::CondVar waits on a platform::Mutex lock");
}

// Informational: the uncontended lock/unlock pair, next to std::mutex.
void bench_uncontended() {
    constexpr int kIters = 2000000;
    auto time = [](auto& mu) {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kIters; i++) {
            mu.lock();
            mu.unlock();
        }
        return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / kIters;
    };
    M m;
    std::mutex sm;
    const double a = time(m), b = time(sm);
    std::printf("  info uncontended lock+unlock: WaitQueueMutex %.1f ns, std::mutex %.1f ns\n", a, b);
}

}  // namespace

int main() {
    std::printf("mutex tests\n");
    test_basic();
    test_counter_stress();
    test_waiters_park_and_wake();
    test_many_mutexes_share_buckets();
    test_destroy_right_after_unlock();
    test_recursive();
    test_cond_var_over_mutex();
    test_no_semaphore_fallback();
    test_std_mutex_word();
    test_platform_alias();
    bench_uncontended();
    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
