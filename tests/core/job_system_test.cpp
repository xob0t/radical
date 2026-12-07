#include "core/job_system.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "test_assert.h"

using namespace radical;

#define CHECK(expr) radical::test::record(bool(expr), #expr, false)

int main() {
    // 1. Single-threaded mode (0 workers) executes deterministically on lane 0.
    {
        jobs::configure_for_tests(0);
        CHECK(jobs::worker_count() == 0);
        CHECK(jobs::lane_count() == 1);
        std::vector<uint32_t> out(256, 0);
        uint32_t max_lane = 0;
        jobs::parallel_for(uint32_t(out.size()), 16, [&](uint32_t b, uint32_t e, uint32_t lane) {
            if (lane > max_lane) max_lane = lane;
            for (uint32_t i = b; i < e; i++) out[i] = i * 3 + 7;
        });
        CHECK(max_lane == 0);
        for (uint32_t i = 0; i < out.size(); i++) CHECK(out[i] == i * 3 + 7);
    }

    // 2. Multi-worker modes (1, 2, 4 workers) cover every element exactly once with valid lane ids.
    for (int nw : {1, 2, 4}) {
        jobs::configure_for_tests(nw);
        CHECK(jobs::worker_count() == uint32_t(nw));
        CHECK(jobs::lane_count() == uint32_t(nw + 1));

        constexpr uint32_t kN = 4096;
        std::vector<uint32_t> hits(kN, 0);
        std::vector<uint32_t> vals(kN, 0);
        std::atomic<uint32_t> lane_mask{0};
        std::atomic<bool> bad_lane{false};
        std::atomic<bool> not_in_job{false};

        for (int iter = 0; iter < 50; iter++) {
            std::fill(hits.begin(), hits.end(), 0);
            jobs::parallel_for(kN, 32, [&](uint32_t b, uint32_t e, uint32_t lane) {
                if (!jobs::in_worker_job()) not_in_job.store(true, std::memory_order_relaxed);
                if (lane >= jobs::lane_count()) bad_lane.store(true, std::memory_order_relaxed);
                lane_mask.fetch_or(1u << lane, std::memory_order_relaxed);
                if (lane == 0 && lane_mask.load(std::memory_order_relaxed) <= 1u) {
                    // Let freshly spawned worker threads get scheduled on busy hosts before lane 0 finishes all chunks.
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                }
                for (uint32_t i = b; i < e; i++) {
                    hits[i]++;
                    vals[i] = (i ^ uint32_t(iter)) * 2654435761u;
                }
            });
            for (uint32_t i = 0; i < kN; i++) {
                CHECK(hits[i] == 1);
                CHECK(vals[i] == ((i ^ uint32_t(iter)) * 2654435761u));
            }
        }
        CHECK(!bad_lane.load());
        CHECK(!not_in_job.load());
        CHECK((lane_mask.load() & 1u) != 0);
        CHECK(lane_mask.load() > 1u);  // at least one worker actually ran work
    }

    // 3. Re-entrant parallel_for inside a worker runs inline without deadlocking.
    {
        jobs::configure_for_tests(2);
        std::vector<uint32_t> out(128, 0);
        jobs::parallel_for(128, 8, [&](uint32_t b, uint32_t e, uint32_t) {
            for (uint32_t i = b; i < e; i++) {
                uint32_t sum = 0;
                jobs::parallel_for(16, 2, [&](uint32_t ib, uint32_t ie, uint32_t) {
                    for (uint32_t j = ib; j < ie; j++) sum += j;
                });
                out[i] = sum + i;
            }
        });
        for (uint32_t i = 0; i < 128; i++) CHECK(out[i] == 120u + i);
    }

    // 4. Edge cases: count=0, count < grain, non-divisible count.
    {
        jobs::configure_for_tests(2);
        int ran = 0;
        jobs::parallel_for(0, 8, [&](uint32_t, uint32_t, uint32_t) { ran++; });
        CHECK(ran == 0);

        std::vector<int> small(5, 0);
        jobs::parallel_for(5, 16, [&](uint32_t b, uint32_t e, uint32_t lane) {
            CHECK(lane == 0);
            for (uint32_t i = b; i < e; i++) small[i] = int(i + 1);
        });
        for (int i = 0; i < 5; i++) CHECK(small[size_t(i)] == i + 1);

        std::vector<int> odd(37, 0);
        jobs::parallel_for(37, 6, [&](uint32_t b, uint32_t e, uint32_t) {
            for (uint32_t i = b; i < e; i++) odd[i]++;
        });
        for (int v : odd) CHECK(v == 1);
    }

    // 5. Clean shutdown and restart.
    jobs::shutdown();
    jobs::configure_for_tests(-1);
    std::printf("job_system_test: %d passed, %d failed\n", radical::test::g_passed, radical::test::g_failures);
    return radical::test::g_failures ? 1 : 0;
}
