// scripting/worker_log_queue.h under load: worker threads log while the main thread takes the queue and subscribes and
// unsubscribes its handlers between takes (as Application.logMessageReceivedThreaded's handlers change on the main
// thread). Every message arrives once, each thread's in its order; a full queue drops and counts, and loses nothing
// else.
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "scripting/worker_log_queue.h"
#include "test_runner.h"

using radical::managed::WorkerLogQueue;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

// Workers push "<thread> <seq>" messages; the main thread drains until they're done, delivering to whichever handlers
// are subscribed at the time. Returns the messages delivered to the always-subscribed handler, per thread.
struct Run {
    std::vector<std::vector<int>> seen;
    uint64_t delivered = 0, dropped = 0, pushed_ok = 0, toggled_calls = 0;
};

Run run(size_t capacity, int threads, int per_thread) {
    WorkerLogQueue q(capacity);
    Run r;
    r.seen.resize(size_t(threads));
    std::atomic<int> done{0};
    std::atomic<uint64_t> ok{0};
    // Workers hold their second half until the main thread has taken a batch, so the messages arrive over two takes
    // at least, one with the toggled handler unsubscribed and one with it subscribed. Without this, a loaded machine
    // (parallel ctest, 2 vCPUs) could run the workers to the end before the first take: one batch, all on one side.
    std::atomic<bool> first_take{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < threads; t++)
        workers.emplace_back([&, t] {
            for (int i = 0; i < per_thread; i++) {
                if (i == per_thread / 2)
                    while (!first_take.load()) std::this_thread::yield();
                if (q.push({std::to_string(t) + " " + std::to_string(i), "", 3})) ok++;
            }
            done++;
        });
    std::vector<WorkerLogQueue::Message> batch;
    // A handler the main thread subscribes and unsubscribes between takes that delivered something: off for the first.
    bool second_subscribed = false;
    for (;;) {
        const bool finished = done.load() == threads;
        r.dropped += q.take(batch);
        for (const WorkerLogQueue::Message& m : batch) {
            const size_t sp = m.condition.find(' ');
            r.seen[size_t(std::stoi(m.condition.substr(0, sp)))].push_back(std::stoi(m.condition.substr(sp + 1)));
            r.delivered++;
            if (second_subscribed) r.toggled_calls++;
        }
        if (!batch.empty()) {
            second_subscribed = !second_subscribed;
            first_take.store(true);
        }
        if (finished && batch.empty()) break;
        std::this_thread::yield();
    }
    for (std::thread& w : workers) w.join();
    r.dropped += q.take(batch);
    r.pushed_ok = ok.load();
    return r;
}

}  // namespace

RADICAL_TEST_MAIN() {
    {
        const int threads = 4, per_thread = 20000;
        Run r = run(size_t(threads) * per_thread, threads, per_thread);
        bool ordered = true;
        for (const std::vector<int>& s : r.seen) {
            if (s.size() != size_t(per_thread)) ordered = false;
            for (size_t i = 0; ordered && i < s.size(); i++) ordered = s[i] == int(i);
        }
        expect(r.dropped == 0 && r.delivered == uint64_t(threads) * per_thread,
               "4 threads x 20000 messages, room for all: every one delivered");
        expect(ordered, "each thread's messages once, in its order");
        expect(r.toggled_calls > 0 && r.toggled_calls < r.delivered,
               "a handler subscribed and unsubscribed between takes got only the takes it was subscribed for");
    }
    {
        const int threads = 4, per_thread = 20000;
        Run r = run(64, threads, per_thread);
        bool ordered = true;
        for (const std::vector<int>& s : r.seen)
            for (size_t i = 1; ordered && i < s.size(); i++) ordered = s[i] > s[i - 1];
        expect(r.delivered == r.pushed_ok && r.delivered + r.dropped == uint64_t(threads) * per_thread,
               "a full queue (64): what it took is delivered, the rest dropped and counted");
        expect(ordered, "and each thread's delivered messages keep their order");
    }
    if (g_failures) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("worker_log_queue: all passed\n");
    return 0;
}
