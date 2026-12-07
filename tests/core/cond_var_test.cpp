// Unit tests of platform::CondVar (core/cond_var.h): Vita-safe condition variable with relative
// timed waits (sceKernelWaitSema on Vita, std::condition_variable elsewhere), plus host-side tests
// of the exact Vita semaphore waiter-accounting state machine (detail::SemaCondVar) against an
// in-memory fake semaphore.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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

// Host-side fake counting semaphore matching VitaSema's contract, with optional test hooks to
// deterministically interleave timeout vs notify_all, verify lazy creation, test multi-slice
// timeouts, and inspect exact token counts.
class FakeSema {
public:
    bool valid() const { return created_.load(std::memory_order_acquire); }

    bool ensure_created() {
        if (!created_.load(std::memory_order_acquire)) {
            created_.store(true, std::memory_order_release);
            creates_.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }

    void signal(int n) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            count_ += n;
            signals_ += n;
        }
        cv_.notify_all();
    }

    bool wait() {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&] { return count_ > 0; });
        count_--;
        return true;
    }

    bool wait_for_us(uint32_t timeout_us) {
        if (on_enter_wait_) on_enter_wait_();
        {
            std::lock_guard<std::mutex> lk(mu_);
            recorded_slices_us_.push_back(timeout_us);
        }
        bool ok = false;
        if (use_fake_clock_.load(std::memory_order_acquire)) {
            fake_now_us_.fetch_add(timeout_us, std::memory_order_relaxed);
            ok = false;
        } else if (force_timeout_.load(std::memory_order_acquire)) {
            ok = false;
        } else {
            std::unique_lock<std::mutex> lk(mu_);
            ok = cv_.wait_for(lk, std::chrono::microseconds(timeout_us), [&] { return count_ > 0; });
            if (ok) count_--;
        }
        if (!ok && on_timeout_before_cleanup_) on_timeout_before_cleanup_();
        return ok;
    }

    bool poll() {
        std::lock_guard<std::mutex> lk(mu_);
        polls_++;
        if (count_ > 0) {
            count_--;
            poll_hits_++;
            return true;
        }
        return false;
    }

    uint64_t now_us() const {
        if (use_fake_clock_.load(std::memory_order_acquire))
            return fake_now_us_.load(std::memory_order_acquire);
        return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
    }

    void delay_us(uint32_t us) {
        if (use_fake_clock_.load(std::memory_order_acquire)) {
            fake_now_us_.fetch_add(us, std::memory_order_relaxed);
            return;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(us));
    }

    int count() {
        std::lock_guard<std::mutex> lk(mu_);
        return count_;
    }
    int poll_hits() {
        std::lock_guard<std::mutex> lk(mu_);
        return poll_hits_;
    }
    int creates() const { return creates_.load(std::memory_order_relaxed); }
    std::vector<uint32_t> recorded_slices_us() {
        std::lock_guard<std::mutex> lk(mu_);
        return recorded_slices_us_;
    }

    std::atomic<bool> force_timeout_{false};
    std::atomic<bool> use_fake_clock_{false};
    std::atomic<uint64_t> fake_now_us_{1000000u};
    std::function<void()> on_enter_wait_;
    std::function<void()> on_timeout_before_cleanup_;

private:
    std::atomic<bool> created_{false};
    std::atomic<int> creates_{0};
    std::mutex mu_;
    std::condition_variable cv_;
    int count_ = 0;
    int signals_ = 0;
    int polls_ = 0;
    int poll_hits_ = 0;
    std::vector<uint32_t> recorded_slices_us_;
};

void test_fake_sema_accounting() {
    using FakeCondVar = radical::platform::detail::SemaCondVar<FakeSema>;

    // A. Timeout with no notify: waiter decrements waiters_ cleanly, zero tokens leaked.
    {
        std::mutex mu;
        FakeCondVar cv;
        std::unique_lock<std::mutex> lk(mu);
        const bool woke = cv.wait_for_ms(lk, 15);
        expect(!woke && cv.waiters_for_test() == 0 && cv.sema_for_test().count() == 0,
               "SemaCondVar: plain timeout leaves waiters=0 and tokens=0");
    }

    // B. Critical race: waiter times out, THEN notify_all runs BEFORE waiter runs post-wait cleanup.
    // Waiter sees waiters_ == 0 and reclaims the leftover token via poll() so tokens == 0.
    {
        std::mutex mu;
        FakeCondVar cv;
        cv.sema_for_test().force_timeout_.store(true);
        cv.sema_for_test().on_timeout_before_cleanup_ = [&] {
            // Simulate concurrent notifier running right after sceKernelWaitSema timed out.
            cv.notify_all();
        };
        std::unique_lock<std::mutex> lk(mu);
        const bool woke = cv.wait_for_ms(lk, 10);
        expect(!woke && cv.waiters_for_test() == 0 && cv.sema_for_test().count() == 0 &&
                   cv.sema_for_test().poll_hits() == 1,
               "SemaCondVar: timeout-vs-notify_all race reclaims leftover token via poll()");
    }

    // C. Stealer race: waiter A times out, notify_all posts 1 token, waiter C enters (waiters_ 0->1)
    // and steals A's token immediately; A then runs cleanup, sees waiters_ == 1, decrements waiters_
    // to 0 without polling -> waiters == 0 and tokens == 0.
    {
        std::mutex mu;
        FakeCondVar cv;
        std::atomic<bool> a_timed_out{false};
        std::atomic<bool> release_a{false};
        cv.sema_for_test().force_timeout_.store(true);
        cv.sema_for_test().on_timeout_before_cleanup_ = [&] {
            cv.sema_for_test().force_timeout_.store(false);
            cv.sema_for_test().on_timeout_before_cleanup_ = nullptr;
            a_timed_out.store(true);
            while (!release_a.load()) std::this_thread::yield();
        };

        bool a_woke = true;
        std::thread ta([&] {
            std::unique_lock<std::mutex> lk(mu);
            a_woke = cv.wait_for_ms(lk, 10);
        });
        while (!a_timed_out.load()) std::this_thread::yield();

        // Notifier posts 1 token for A (waiters_ goes 1 -> 0, tokens 0 -> 1).
        cv.notify_all();

        // Waiter C enters and immediately consumes that 1 token (waiters_ 0 -> 1, tokens 1 -> 0).
        bool c_woke = false;
        std::thread tc([&] {
            std::unique_lock<std::mutex> lk(mu);
            c_woke = cv.wait_for_ms(lk, 1000);
        });
        tc.join();

        // Now release A into cleanup: A sees waiters_ == 1 and decrements it to 0 without polling.
        release_a.store(true);
        ta.join();
        expect(!a_woke && c_woke && cv.waiters_for_test() == 0 && cv.sema_for_test().count() == 0 &&
                   cv.sema_for_test().poll_hits() == 0,
               "SemaCondVar: stealer race preserves exact waiters=0 and tokens=0");
    }

    // D. Multi-threaded stress: 6 waiters with short timed waits + 2 notifiers (locked & unlocked).
    // Verifies zero deadlock, all items consumed, and exact waiters=0, tokens=0 at quiescence.
    {
        std::mutex mu;
        FakeCondVar cv;
        int produced = 0;
        int consumed = 0;
        bool done = false;
        constexpr int kTarget = 400;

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

        expect(consumed == kTarget && cv.waiters_for_test() == 0 && cv.sema_for_test().count() == 0,
               "SemaCondVar: 8-thread stress preserves exact accounting (consumed=" + std::to_string(consumed) +
                   ", waiters=" + std::to_string(cv.waiters_for_test()) +
                   ", tokens=" + std::to_string(cv.sema_for_test().count()) + ")");
    }

    // E. Lazy semaphore creation: unwaited instances never allocate a kernel semaphore even if
    // notify_one() / notify_all() are called; first wait creates it exactly once.
    {
        std::mutex mu;
        FakeCondVar cv;
        cv.notify_one();
        cv.notify_all();
        const int before_wait = cv.sema_for_test().creates();
        const bool valid_before = cv.sema_for_test().valid();
        std::unique_lock<std::mutex> lk(mu);
        cv.wait_for_ms(lk, 1);
        cv.wait_for_ms(lk, 1);
        expect(before_wait == 0 && !valid_before && cv.sema_for_test().creates() == 1 &&
                   cv.sema_for_test().valid(),
               "SemaCondVar: semaphore created lazily on first wait only");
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
    // predicate between slices (so a state change at a slice boundary is never missed).
    {
        std::mutex mu;
        FakeCondVar cv;
        cv.sema_for_test().use_fake_clock_.store(true);
        std::unique_lock<std::mutex> lk(mu);
        const bool ok = cv.wait_for(lk, std::chrono::seconds(2500), [] { return false; });
        const auto slices = cv.sema_for_test().recorded_slices_us();
        const bool exact_slices = slices.size() == 3 &&
                                  slices[0] == FakeCondVar::kMaxSemaSliceUs &&
                                  slices[1] == FakeCondVar::kMaxSemaSliceUs &&
                                  slices[2] == 500000000u;
        expect(!ok && exact_slices && cv.waiters_for_test() == 0 && cv.sema_for_test().count() == 0,
               "SemaCondVar: 2500s wait slices into 1000s + 1000s + 500s without overflow");

        // Re-check predicate between slices: becomes ready on 2nd predicate check.
        FakeCondVar cv2;
        cv2.sema_for_test().use_fake_clock_.store(true);
        int checks = 0;
        const bool woke_early = cv2.wait_for(lk, std::chrono::seconds(2500), [&] { return ++checks >= 3; });
        expect(woke_early && cv2.sema_for_test().recorded_slices_us().size() == 1,
               "SemaCondVar: predicate re-checked after each 1000s slice");
    }

    // H. std::chrono wait_for / wait_until overloads on SemaCondVar (past deadline, min(), future notify).
    {
        std::mutex mu;
        FakeCondVar cv;
        std::unique_lock<std::mutex> lk(mu);
        using Clock = std::chrono::steady_clock;
        expect(!cv.wait_until(lk, Clock::time_point::min()),
               "SemaCondVar: wait_until(time_point::min()) returns false without underflow");
        expect(!cv.wait_until(lk, Clock::now() - std::chrono::milliseconds(10), [] { return false; }),
               "SemaCondVar: wait_until(past, pred) returns false immediately");
        expect(cv.wait_for(lk, std::chrono::microseconds(500), [] { return true; }),
               "SemaCondVar: wait_for(500us, true) returns true immediately");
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
        expect(got && cv.waiters_for_test() == 0 && cv.sema_for_test().count() == 0,
               "SemaCondVar: wait_until wakes cleanly on notify");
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

    // 7. Host-side verification of Vita SemaCondVar waiter/token accounting against a fake semaphore.
    test_fake_sema_accounting();

    std::printf("cond_var: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
