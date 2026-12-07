// Unit tests of platform::CondVar (core/cond_var.h): Vita-safe condition variable with relative
// timed waits (per-thread sceKernelWaitSema + intrusive FIFO waiter queue on Vita,
// std::condition_variable elsewhere), plus host-side tests of detail::WaitQueueCondVar against a
// fake per-thread semaphore (including the steal-after-notify_all repro, timeout-vs-notify races,
// shared-CV multi-predicate wakeups, multi-slice waits, and 8-thread stress).
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

static thread_local bool g_fail_alloc = false;
static thread_local int g_alloc_count = 0;

#if defined(__GNUC__) || defined(__clang__)
#define COND_VAR_TEST_NOINLINE __attribute__((noinline))
#else
#define COND_VAR_TEST_NOINLINE
#endif

COND_VAR_TEST_NOINLINE void* operator new(std::size_t n) {
    ++g_alloc_count;
    if (g_fail_alloc) throw std::bad_alloc();
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
COND_VAR_TEST_NOINLINE void operator delete(void* p) noexcept { std::free(p); }
COND_VAR_TEST_NOINLINE void operator delete(void* p, std::size_t) noexcept { std::free(p); }

#ifdef _WIN32
#include <windows.h>
#else
#include <ctime>
#endif

#include "core/cond_var.h"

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

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

double thread_cpu_seconds() {
#ifdef _WIN32
    FILETIME ct{}, et{}, kt{}, ut{};
    if (!GetThreadTimes(GetCurrentThread(), &ct, &et, &kt, &ut)) return -1.0;
    const auto to_u64 = [](const FILETIME& ft) -> uint64_t {
        return (uint64_t(ft.dwHighDateTime) << 32) | uint64_t(ft.dwLowDateTime);
    };
    return double(to_u64(kt) + to_u64(ut)) * 1e-7;
#elif defined(CLOCK_THREAD_CPUTIME_ID)
    struct timespec ts {};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return -1.0;
    return double(ts.tv_sec) + double(ts.tv_nsec) * 1e-9;
#else
    return -1.0;
#endif
}

// Atomic-only test controls for FakeThreadSema (no shared mutable std::function, safe at -O2).
struct FakeSemaHooks {
    std::atomic<int> creates{0};
    std::atomic<int> releases{0};

    // Steal repro gate: delays one specific thread inside wait() before consuming its token.
    std::atomic<bool> gate_active{false};
    std::atomic<bool> gate_open{true};
    std::mutex gated_id_mu;
    std::thread::id gated_thread{};

    // One-shot timeout-before-cleanup pause: first thread calling wait_for_us() simulates timeout,
    // sets timed_out_hit, and waits for release_after_timeout before returning false.
    std::atomic<bool> pause_on_timeout_once{false};
    std::atomic<bool> timed_out_hit{false};
    std::atomic<bool> release_after_timeout{true};

    // Fake monotonic clock for deterministic multi-slice (> 1000 s) tests.
    std::atomic<bool> use_fake_clock{false};
    std::atomic<uint64_t> fake_now_us{1000000u};
    std::mutex slices_mu;
    std::vector<uint32_t> recorded_slices_us;

    void reset() {
        gate_active.store(false, std::memory_order_release);
        gate_open.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(gated_id_mu);
            gated_thread = std::thread::id{};
        }
        pause_on_timeout_once.store(false, std::memory_order_release);
        timed_out_hit.store(false, std::memory_order_release);
        release_after_timeout.store(true, std::memory_order_release);
        use_fake_clock.store(false, std::memory_order_release);
        fake_now_us.store(1000000u, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(slices_mu);
            recorded_slices_us.clear();
        }
    }

    bool is_gated_thread() {
        if (!gate_active.load(std::memory_order_acquire)) return false;
        std::lock_guard<std::mutex> lk(gated_id_mu);
        return std::this_thread::get_id() == gated_thread;
    }
};

FakeSemaHooks& fake_hooks() {
    static FakeSemaHooks h;
    return h;
}

// Host-side fake per-thread counting semaphore matching VitaThreadSema's contract.
class FakeThreadSema {
public:
    FakeThreadSema() = default;
    ~FakeThreadSema() { release(); }

    static FakeThreadSema& current() {
        FakeThreadSema& s = slot();
        if (!s.created_) {
            s.created_ = true;
            fake_hooks().creates.fetch_add(1, std::memory_order_relaxed);
        }
        return s;
    }

    static void release_current() noexcept { slot().release(); }

    void release() noexcept {
        if (created_) {
            created_ = false;
            fake_hooks().releases.fetch_add(1, std::memory_order_relaxed);
        }
    }

    bool valid() const { return created_; }

    void signal() {
        // Hold mu_ across notify_one() so this FakeThreadSema cannot be destroyed by an exiting
        // thread until notify_one() returns.
        std::lock_guard<std::mutex> lk(mu_);
        count_++;
        cv_.notify_one();
    }

    bool wait() {
        auto& h = fake_hooks();
        if (h.is_gated_thread()) {
            while (!h.gate_open.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&] { return count_ > 0; });
        count_--;
        return true;
    }

    bool wait_for_us(uint32_t timeout_us) {
        auto& h = fake_hooks();
        if (h.use_fake_clock.load(std::memory_order_acquire)) {
            {
                std::lock_guard<std::mutex> lk(h.slices_mu);
                h.recorded_slices_us.push_back(timeout_us);
            }
            h.fake_now_us.fetch_add(timeout_us, std::memory_order_relaxed);
            return false;
        }
        bool expected = true;
        if (h.pause_on_timeout_once.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
            h.timed_out_hit.store(true, std::memory_order_release);
            while (!h.release_after_timeout.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            return false;
        }
        std::unique_lock<std::mutex> lk(mu_);
        const bool ok = cv_.wait_for(lk, std::chrono::microseconds(timeout_us), [&] { return count_ > 0; });
        if (ok) count_--;
        return ok;
    }

    static uint64_t now_us() {
        auto& h = fake_hooks();
        if (h.use_fake_clock.load(std::memory_order_acquire))
            return h.fake_now_us.load(std::memory_order_acquire);
        return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
    }

    static void delay_us(uint32_t us) {
        auto& h = fake_hooks();
        if (h.use_fake_clock.load(std::memory_order_acquire)) {
            h.fake_now_us.fetch_add(us, std::memory_order_relaxed);
            return;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(us));
    }

    int count() {
        std::lock_guard<std::mutex> lk(mu_);
        return count_;
    }

private:
    static FakeThreadSema& slot() noexcept {
        static thread_local FakeThreadSema tls;
        return tls;
    }

    std::mutex mu_;
    std::condition_variable cv_;
    int count_ = 0;
    bool created_ = false;
};

void test_wait_queue_cond_var() {
    using FakeCondVar = radical::platform::detail::WaitQueueCondVar<FakeThreadSema>;

    // A. Unwaited CondVar: notify_one() / notify_all() creates ZERO semaphores.
    {
        fake_hooks().reset();
        const int before = fake_hooks().creates.load(std::memory_order_relaxed);
        FakeCondVar cv;
        cv.notify_one();
        cv.notify_all();
        const int after = fake_hooks().creates.load(std::memory_order_relaxed);
        expect(before == after && cv.waiters_for_test() == 0,
               "WaitQueueCondVar: unwaited notify creates zero semaphores");
    }

    // B. Plain timeout: waiter unlinks cleanly, zero tokens leaked on its thread semaphore.
    {
        fake_hooks().reset();
        std::mutex mu;
        FakeCondVar cv;
        std::unique_lock<std::mutex> lk(mu);
        const bool woke = cv.wait_for_ms(lk, 15);
        expect(!woke && cv.waiters_for_test() == 0 && FakeThreadSema::current().count() == 0,
               "WaitQueueCondVar: plain timeout leaves waiters=0 and thread sema count=0");
    }

    // C. Steal-after-notify_all repro: B waits on P_B, notify_all() fires while B is delayed
    // before blocking on its semaphore, C arrives and waits on P_C (false). C must NOT steal B's
    // wakeup; B must wake promptly once scheduled.
    {
        fake_hooks().reset();
        FakeCondVar cv;
        std::mutex m;
        bool b_ready = false, c_ready = false;
        std::atomic<bool> b_done{false};
        std::atomic<int> b_end_tokens{-1}, c_end_tokens{-1};

        fake_hooks().gate_open.store(false, std::memory_order_release);
        std::atomic<bool> b_id_published{false};
        std::thread b([&] {
            while (!b_id_published.load(std::memory_order_acquire)) std::this_thread::yield();
            std::unique_lock<std::mutex> l(m);
            cv.wait(l, [&] { return b_ready; });
            b_done.store(true, std::memory_order_release);
            b_end_tokens.store(FakeThreadSema::current().count(), std::memory_order_release);
        });
        {
            std::lock_guard<std::mutex> lk(fake_hooks().gated_id_mu);
            fake_hooks().gated_thread = b.get_id();
        }
        fake_hooks().gate_active.store(true, std::memory_order_release);
        b_id_published.store(true, std::memory_order_release);

        while (cv.waiters_for_test() != 1) std::this_thread::sleep_for(std::chrono::milliseconds(1));

        {
            std::lock_guard<std::mutex> l(m);
            b_ready = true;
            cv.notify_all();
        }
        // B was unlinked by notify_all(); queue is now empty even though B is still gated.
        const int after_notify_waiters = cv.waiters_for_test();

        std::thread c([&] {
            std::unique_lock<std::mutex> l(m);
            cv.wait(l, [&] { return c_ready; });
            c_end_tokens.store(FakeThreadSema::current().count(), std::memory_order_release);
        });
        while (cv.waiters_for_test() != 1) std::this_thread::sleep_for(std::chrono::milliseconds(1));

        // Now let B run: B must consume its own private semaphore token and finish immediately.
        fake_hooks().gate_open.store(true, std::memory_order_release);
        const auto t0 = std::chrono::steady_clock::now();
        while (!b_done.load(std::memory_order_acquire) && seconds_since(t0) < 1.0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const bool b_woke = b_done.load(std::memory_order_acquire);

        {
            std::lock_guard<std::mutex> l(m);
            c_ready = true;
            cv.notify_all();
        }
        b.join();
        c.join();
        fake_hooks().reset();
        expect(b_woke && after_notify_waiters == 0 && cv.waiters_for_test() == 0 &&
                   b_end_tokens.load() == 0 && c_end_tokens.load() == 0,
               "WaitQueueCondVar: notify_all wakeup cannot be stolen by newly arriving waiter");
    }

    // D. Timeout-vs-notify_all race with concurrent newly arriving waiter C (atomic-only hooks,
    // safe under -O2): A times out right as notify_all() claims A; C arrives and parks on its own
    // semaphore without stealing A's token; A drains its own token and reports woken=true.
    {
        fake_hooks().reset();
        std::mutex mu;
        FakeCondVar cv;
        fake_hooks().release_after_timeout.store(false, std::memory_order_release);
        fake_hooks().pause_on_timeout_once.store(true, std::memory_order_release);

        std::atomic<bool> a_woke{false};
        std::atomic<int> a_end_tokens{-1}, c_end_tokens{-1};
        std::thread ta([&] {
            std::unique_lock<std::mutex> lk(mu);
            a_woke.store(cv.wait_for_ms(lk, 10), std::memory_order_release);
            a_end_tokens.store(FakeThreadSema::current().count(), std::memory_order_release);
        });
        while (!fake_hooks().timed_out_hit.load(std::memory_order_acquire)) std::this_thread::yield();

        // Notifier claims A while A is paused between wait_for_us() returning false and cleanup.
        cv.notify_all();

        // Waiter C arrives on its own semaphore; it must NOT steal A's token.
        bool c_ready = false;
        std::thread tc([&] {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait(lk, [&] { return c_ready; });
            c_end_tokens.store(FakeThreadSema::current().count(), std::memory_order_release);
        });
        while (cv.waiters_for_test() != 1) std::this_thread::yield();

        // Release A into cleanup: A sees w.signaled==true, drains its own token, returns woken=true.
        fake_hooks().release_after_timeout.store(true, std::memory_order_release);
        ta.join();

        {
            std::lock_guard<std::mutex> lk(mu);
            c_ready = true;
            cv.notify_all();
        }
        tc.join();
        fake_hooks().reset();
        expect(a_woke.load() && cv.waiters_for_test() == 0 && a_end_tokens.load() == 0 && c_end_tokens.load() == 0,
               "WaitQueueCondVar: timeout-vs-notify race drains own token without losing wakeup");
    }

    // E. Shared-CV multi-predicate test (models SpinRwWaitBucket / g_snapshot_cv): 4 threads wait
    // on 4 different predicates sharing one CV; waking one at a time never drops a wakeup.
    {
        fake_hooks().reset();
        std::mutex mu;
        FakeCondVar cv;
        bool ready[4] = {false, false, false, false};
        std::atomic<int> done_count{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < 4; ++i) {
            threads.emplace_back([&, i] {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return ready[i]; });
                done_count.fetch_add(1, std::memory_order_release);
            });
        }
        while (cv.waiters_for_test() != 4) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const int order[4] = {3, 1, 2, 0};
        for (int step = 0; step < 4; ++step) {
            {
                std::lock_guard<std::mutex> lk(mu);
                ready[order[step]] = true;
                cv.notify_all();
            }
            const auto t0 = std::chrono::steady_clock::now();
            while (done_count.load(std::memory_order_acquire) < step + 1 && seconds_since(t0) < 1.0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        for (auto& t : threads) t.join();
        expect(done_count.load() == 4 && cv.waiters_for_test() == 0,
               "WaitQueueCondVar: 4 independent predicates sharing 1 CV all wake cleanly");
    }

    // F. duration_to_ceil_us rounding and overflow clamping.
    {
        using radical::platform::detail::duration_to_ceil_us;
        const bool ok = duration_to_ceil_us(std::chrono::nanoseconds(-5)) == 0 &&
                        duration_to_ceil_us(std::chrono::nanoseconds(0)) == 0 &&
                        duration_to_ceil_us(std::chrono::nanoseconds(1)) == 1 &&
                        duration_to_ceil_us(std::chrono::nanoseconds(1000)) == 1 &&
                        duration_to_ceil_us(std::chrono::nanoseconds(1001)) == 2 &&
                        duration_to_ceil_us(std::chrono::milliseconds(50)) == 50000 &&
                        duration_to_ceil_us(std::chrono::seconds::max()) > 0;
        expect(ok, "duration_to_ceil_us rounds up sub-us and clamps extreme durations");
    }

    // G. Multi-slice wait_for (> kMaxSemaSliceUs) avoids 32-bit SceUInt overflow and re-checks
    // predicate between slices.
    {
        fake_hooks().reset();
        fake_hooks().use_fake_clock.store(true, std::memory_order_release);
        std::mutex mu;
        FakeCondVar cv;
        std::unique_lock<std::mutex> lk(mu);
        const bool ok = cv.wait_for(lk, std::chrono::seconds(2500), [] { return false; });
        std::vector<uint32_t> slices;
        {
            std::lock_guard<std::mutex> slk(fake_hooks().slices_mu);
            slices = fake_hooks().recorded_slices_us;
        }
        const bool exact_slices = slices.size() == 3 && slices[0] == FakeCondVar::kMaxSemaSliceUs &&
                                  slices[1] == FakeCondVar::kMaxSemaSliceUs && slices[2] == 500000000u;
        expect(!ok && exact_slices && cv.waiters_for_test() == 0,
               "WaitQueueCondVar: 2500s wait slices into 1000s + 1000s + 500s without overflow");

        {
            std::lock_guard<std::mutex> slk(fake_hooks().slices_mu);
            fake_hooks().recorded_slices_us.clear();
        }
        FakeCondVar cv2;
        int checks = 0;
        const bool woke_early = cv2.wait_for(lk, std::chrono::seconds(2500), [&] { return ++checks >= 3; });
        size_t early_slices = 0;
        {
            std::lock_guard<std::mutex> slk(fake_hooks().slices_mu);
            early_slices = fake_hooks().recorded_slices_us.size();
        }
        fake_hooks().reset();
        expect(woke_early && early_slices == 1,
               "WaitQueueCondVar: predicate re-checked after each 1000s slice");
    }

    // H. std::chrono wait_for / wait_until overloads (min(), past deadline, 500us, future notify).
    {
        fake_hooks().reset();
        std::mutex mu;
        FakeCondVar cv;
        std::unique_lock<std::mutex> lk(mu);
        using Clock = std::chrono::steady_clock;
        expect(!cv.wait_until(lk, Clock::time_point::min()),
               "WaitQueueCondVar: wait_until(time_point::min()) returns false without underflow");
        expect(!cv.wait_until(lk, Clock::now() - std::chrono::milliseconds(10), [] { return false; }),
               "WaitQueueCondVar: wait_until(past, pred) returns false immediately");
        expect(cv.wait_for(lk, std::chrono::microseconds(500), [] { return true; }),
               "WaitQueueCondVar: wait_for(500us, true) returns true immediately");
        bool ready = false;
        std::thread t([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            {
                std::lock_guard<std::mutex> g(mu);
                ready = true;
            }
            cv.notify_one();
        });
        const bool got = cv.wait_until(lk, Clock::now() + std::chrono::seconds(2), [&] { return ready; });
        t.join();
        expect(got && cv.waiters_for_test() == 0 && FakeThreadSema::current().count() == 0,
               "WaitQueueCondVar: wait_until wakes cleanly on notify");
    }

    // I. Multi-threaded stress: 6 waiters with short timed waits + 2 notifiers (locked & unlocked).
    // Verifies zero deadlock, all items consumed, waiters=0, and every thread's sema count=0.
    {
        fake_hooks().reset();
        std::mutex mu;
        FakeCondVar cv;
        int produced = 0;
        int consumed = 0;
        bool done = false;
        constexpr int kTarget = 400;
        std::atomic<int> leaked_tokens{0};

        std::vector<std::thread> waiters;
        for (int i = 0; i < 6; i++) {
            waiters.emplace_back([&] {
                std::unique_lock<std::mutex> lk(mu);
                for (;;) {
                    cv.wait_for_ms(lk, 2, [&] { return consumed < produced || done; });
                    if (consumed < produced) {
                        consumed++;
                    } else if (done) {
                        break;
                    }
                }
                leaked_tokens.fetch_add(FakeThreadSema::current().count(), std::memory_order_relaxed);
            });
        }

        std::vector<std::thread> producers;
        for (int p = 0; p < 2; p++) {
            producers.emplace_back([&, p] {
                for (int i = 0; i < kTarget / 2; i++) {
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        produced++;
                        if (p == 0 && (i % 3 == 0)) cv.notify_one();  // locked notify
                    }
                    if (p == 1 || (i % 3 != 0)) {
                        if (i % 5 == 0) cv.notify_all();  // unlocked broadcast
                        else cv.notify_one();             // unlocked signal
                    }
                    if (i % 20 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            });
        }
        for (auto& t : producers) t.join();
        {
            std::lock_guard<std::mutex> lk(mu);
            done = true;
        }
        cv.notify_all();
        for (auto& t : waiters) t.join();

        expect(consumed == kTarget && cv.waiters_for_test() == 0 && leaked_tokens.load() == 0,
               "WaitQueueCondVar: 8-thread stress preserves exact accounting (consumed=" +
                   std::to_string(consumed) + ", waiters=" + std::to_string(cv.waiters_for_test()) +
                   ", leaked_tokens=" + std::to_string(leaked_tokens.load()) + ")");
    }

    // J. OOM repro (>32 waiters): notify_all() splices the intrusive list with ZERO heap
    // allocations, never throws std::bad_alloc, and wakes every single waiter.
    {
        fake_hooks().reset();
        constexpr int kWaiters = 33;
        FakeCondVar cv;
        std::mutex mu;
        bool go = false;
        std::atomic<int> woken{0};
        std::atomic<int> leaked_tokens{0};
        std::array<std::thread, kWaiters> threads;
        for (int i = 0; i < kWaiters; ++i) {
            threads[i] = std::thread([&] {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return go; });
                woken.fetch_add(1, std::memory_order_relaxed);
                leaked_tokens.fetch_add(FakeThreadSema::current().count(), std::memory_order_relaxed);
            });
        }
        while (cv.waiters_for_test() != kWaiters) std::this_thread::yield();

        bool threw = false;
        int allocs = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            go = true;
            g_alloc_count = 0;
            g_fail_alloc = true;
            try {
                cv.notify_all();
            } catch (const std::bad_alloc&) {
                threw = true;
            }
            g_fail_alloc = false;
            allocs = g_alloc_count;
        }
        for (auto& t : threads) t.join();
        expect(!threw && allocs == 0 && woken.load() == kWaiters && cv.waiters_for_test() == 0 &&
                   leaked_tokens.load() == 0,
               "WaitQueueCondVar: notify_all with 33 waiters does 0 allocations under OOM (allocs=" +
                   std::to_string(allocs) + ", woken=" + std::to_string(woken.load()) + ")");
    }

    // K. Explicit release_current() (NativeThread exit path): no-op if never waited, releases once
    // if waited, idempotent with thread-exit destructor, and recreates cleanly on a later wait.
    {
        fake_hooks().reset();
        std::atomic<bool> ok{false};
        std::thread t([&] {
            const int c0 = fake_hooks().creates.load(std::memory_order_relaxed);
            const int r0 = fake_hooks().releases.load(std::memory_order_relaxed);
            FakeThreadSema::release_current();  // never waited: must not allocate or release
            const bool noop_ok = fake_hooks().creates.load(std::memory_order_relaxed) == c0 &&
                                 fake_hooks().releases.load(std::memory_order_relaxed) == r0;
            std::mutex mu;
            FakeCondVar cv;
            std::unique_lock<std::mutex> lk(mu);
            cv.wait_for_ms(lk, 1);  // lazily creates 1 sema
            const int c1 = fake_hooks().creates.load(std::memory_order_relaxed);
            FakeThreadSema::release_current();  // explicit NativeThread-style release
            FakeThreadSema::release_current();  // idempotent second call
            const int r1 = fake_hooks().releases.load(std::memory_order_relaxed);
            ok.store(noop_ok && (c1 - c0) == 1 && (r1 - r0) == 1, std::memory_order_release);
        });
        t.join();
        expect(ok.load(), "WaitQueueCondVar: release_current() is a no-op if unwaited and idempotent after wait");
    }
}

}  // namespace

int main() {
    using radical::platform::CondVar;

    // 1. Timed wait with no notify sleeps for the timeout and returns false.
    {
        std::mutex mu;
        CondVar cv;
        std::unique_lock<std::mutex> lk(mu);
        const auto t0 = std::chrono::steady_clock::now();
        const bool woke = cv.wait_for_ms(lk, 25);
        const double took = seconds_since(t0);
        expect(!woke && took >= 0.015,
               "wait_for_ms times out after sleeping (took " + std::to_string(took * 1000.0) + " ms)");
        expect(!cv.wait_for_ms(lk, 0), "wait_for_ms(0) returns false immediately");
    }

    // 2. notify_one while holding the mutex wakes a waiter promptly.
    {
        std::mutex mu;
        CondVar cv;
        bool ready = false;
        double took = -1.0;
        std::thread waiter([&] {
            std::unique_lock<std::mutex> lk(mu);
            const auto t0 = std::chrono::steady_clock::now();
            cv.wait(lk, [&] { return ready; });
            took = seconds_since(t0);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        {
            std::lock_guard<std::mutex> lk(mu);
            ready = true;
            cv.notify_one();
        }
        waiter.join();
        expect(took >= 0.0 && took < 2.0,
               "notify_one under lock wakes waiter promptly (" + std::to_string(took * 1000.0) + " ms)");
    }

    // 3. notify_one AFTER unlocking the mutex wakes a waiter with zero lost wakeup.
    {
        std::mutex mu;
        CondVar cv;
        int rounds_ok = 0;
        for (int r = 0; r < 50; r++) {
            bool ready = false;
            bool woke = false;
            std::thread waiter([&] {
                std::unique_lock<std::mutex> lk(mu);
                woke = cv.wait_for_ms(lk, 2000, [&] { return ready; });
            });
            {
                std::lock_guard<std::mutex> lk(mu);
                ready = true;
            }
            cv.notify_one();  // unlocked notify: must never lose wakeup
            waiter.join();
            if (woke) rounds_ok++;
        }
        expect(rounds_ok == 50, "unlocked notify_one wakes waiter in all 50 rounds (" + std::to_string(rounds_ok) + ")");
    }

    // 4. notify_all wakes multiple concurrent waiters (unlocked broadcast).
    {
        std::mutex mu;
        CondVar cv;
        bool go = false;
        std::atomic<int> waiting{0};
        std::atomic<int> woken{0};
        constexpr int kWaiters = 4;
        std::vector<std::thread> threads;
        for (int i = 0; i < kWaiters; i++) {
            threads.emplace_back([&] {
                std::unique_lock<std::mutex> lk(mu);
                waiting.fetch_add(1);
                if (cv.wait_for_ms(lk, 5000, [&] { return go; })) woken.fetch_add(1);
            });
        }
        while (waiting.load() < kWaiters) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        {
            std::lock_guard<std::mutex> lk(mu);
            go = true;
        }
        cv.notify_all();
        for (auto& t : threads) t.join();
        expect(woken.load() == kWaiters,
               "notify_all wakes all " + std::to_string(kWaiters) + " waiters (" + std::to_string(woken.load()) + ")");
    }

    // 5. Predicate wait_for_ms returns true immediately if already satisfied, and false on timeout.
    {
        std::mutex mu;
        CondVar cv;
        std::unique_lock<std::mutex> lk(mu);
        expect(cv.wait_for_ms(lk, 1000, [] { return true; }), "predicate wait_for_ms returns true immediately when satisfied");
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = cv.wait_for_ms(lk, 25, [] { return false; });
        const double took = seconds_since(t0);
        expect(!ok && took >= 0.015,
               "predicate wait_for_ms times out cleanly (" + std::to_string(took * 1000.0) + " ms)");
    }

    // 6. Repeated timed waits sleep rather than spinning (thread CPU time stays far below wall time).
    {
        std::mutex mu;
        CondVar cv;
        std::unique_lock<std::mutex> lk(mu);
        const auto t0 = std::chrono::steady_clock::now();
        const double c0 = thread_cpu_seconds();
        int timeouts = 0;
        for (int i = 0; i < 20; i++) {
            if (!cv.wait_for_ms(lk, 15)) timeouts++;
        }
        const double c1 = thread_cpu_seconds();
        const double wall_s = seconds_since(t0);
        const double cpu_s = (c0 >= 0.0 && c1 >= 0.0) ? (c1 - c0) : -1.0;
        const bool no_spin = cpu_s < 0.0 || cpu_s < wall_s * 0.5;
        expect(timeouts == 20 && wall_s >= 0.20 && no_spin,
               "20x15 ms timed waits sleep without spinning (" + std::to_string(wall_s * 1000.0) + " ms wall, " +
                   std::to_string(cpu_s * 1000.0) + " ms CPU)");
    }

    // 7. Host-side verification of Vita WaitQueueCondVar (steal repro, races, slicing, stress).
    test_wait_queue_cond_var();

    std::printf("cond_var: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
