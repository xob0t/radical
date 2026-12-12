// Unit tests of the engine's fork-join worker pool (core/job_system.h): every item of a batch runs exactly once
// whatever the worker count, lanes stay in range, a batch inside a batch runs inline, the workers take part, and many
// small batches in a row (the per-frame pattern) all complete.
#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

#include "core/job_system.h"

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

// Runs a batch of `count` items in chunks of `grain`; true if each ran exactly once on a lane in range.
bool each_once(uint32_t count, uint32_t grain) {
    std::vector<std::atomic<int>> hits(count);
    std::atomic<bool> lane_ok{true};
    const uint32_t lanes = radical::jobs::lane_count();
    radical::jobs::parallel_for(count, grain, [&](uint32_t b, uint32_t e, uint32_t lane) {
        if (lane >= lanes || b >= e || e > count) lane_ok = false;
        for (uint32_t i = b; i < e; i++) hits[i].fetch_add(1);
    });
    for (auto& h : hits)
        if (h.load() != 1) return false;
    return lane_ok.load();
}

}  // namespace

int main() {
    namespace jobs = radical::jobs;
    for (int workers : {0, 1, 2, 4}) {
        jobs::set_worker_count_for_tests(workers);
        const std::string tag = std::to_string(workers) + " worker(s): ";
        expect(jobs::worker_count() == uint32_t(workers), tag + "the pool runs the workers asked for");
        expect(each_once(1, 1) && each_once(7, 1) && each_once(1000, 3) && each_once(1000, 1000) &&
                   each_once(5, 16),
               tag + "every item runs exactly once");

        bool nested_inline = true;
        jobs::parallel_for(8, 1, [&](uint32_t, uint32_t, uint32_t) {
            if (!jobs::in_job()) nested_inline = false;
            uint32_t seen_lane = 99;
            jobs::parallel_for(4, 1, [&](uint32_t b, uint32_t e, uint32_t lane) {
                if (b != 0 || e != 4) nested_inline = false;
                seen_lane = lane;
            });
            if (seen_lane != 0) nested_inline = false;
        });
        expect(nested_inline && !jobs::in_job(), tag + "a batch inside a batch runs inline, in one call");

        bool all = true;
        for (int frame = 0; frame < 3000 && all; frame++) all = each_once(uint32_t(4 + frame % 40), 1);
        expect(all, tag + "3000 small batches in a row all complete");
    }

    // Workers take part: items that wait until a worker has run one can't finish on the main thread alone.
    jobs::set_worker_count_for_tests(2);
    std::atomic<int> by_workers{0};
    jobs::parallel_for(64, 1, [&](uint32_t, uint32_t, uint32_t lane) {
        if (lane != 0) by_workers.fetch_add(1);
        for (volatile int spin = 0; spin < 200000; spin++) {
        }
    });
    expect(by_workers.load() > 0, "workers run some of a long batch's chunks");
    const jobs::Stats s = jobs::stats();
    expect(s.batches > 0 && s.worker_chunks > 0 && s.worker_chunks <= s.chunks, "the stats count batches and chunks");

    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
