#include "core/profile.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/log.h"
#include "core/platform.h"

namespace radical::profile {

namespace {

std::atomic<Counter*> g_counters{nullptr};
std::mutex g_names;  // counter() by name
// The thread whose scopes are timed (set_main_thread): one thread, so the scope stack needs no
// thread-local storage. Scopes on other threads time nothing.
std::thread::id g_main;
std::atomic<bool> g_main_set{false};
Scope* g_top = nullptr;      // the innermost timed scope on that thread
uint64_t g_covered_ns = 0;   // the outermost scopes' time on it
double g_started_ms = -1;    // the process's age when the main thread was set

uint64_t now_ns() { return uint64_t(platform::now() * 1e9); }

bool on_main() { return g_main_set.load(std::memory_order_acquire) && std::this_thread::get_id() == g_main; }

}  // namespace

Counter::Counter(const char* n) : name(n) {
    Counter* head = g_counters.load();
    do next = head;
    while (!g_counters.compare_exchange_weak(head, this));
}

bool enabled() {
    static const bool on = [] {
        const char* v = std::getenv("RADICAL_PROFILE");
        return v && std::strcmp(v, "1") == 0;
    }();
    return on;
}

void set_main_thread() {
    if (!enabled()) return;
    g_main = std::this_thread::get_id();
    g_started_ms = platform::process_age_ms();
    g_main_set.store(true, std::memory_order_release);
    RLOG("profile", "on (RADICAL_PROFILE=1): this thread's icalls, asset loads and engine phases are timed from here, "
         "%.0f ms after the process started", g_started_ms);
}

Counter* counter(const char* name) {
    std::lock_guard<std::mutex> lock(g_names);
    for (Counter* c = g_counters.load(); c; c = c->next)
        if (std::strcmp(c->name, name) == 0) return c;
    return new Counter(strdup(name));  // kept to the end, as every counter is
}

Scope::Scope(Counter* c) : c_(c), parent_(nullptr) {
    if (!c_ || !enabled() || !on_main()) {
        c_ = nullptr;
        return;
    }
    parent_ = g_top;
    g_top = this;
    start_ns_ = now_ns();
}

Scope::~Scope() {
    if (!c_) return;
    const uint64_t dt = now_ns() - start_ns_;
    c_->calls.fetch_add(1, std::memory_order_relaxed);
    c_->total_ns.fetch_add(dt, std::memory_order_relaxed);
    c_->self_ns.fetch_add(dt > child_ns_ ? dt - child_ns_ : 0, std::memory_order_relaxed);
    g_top = parent_;
    if (parent_) parent_->child_ns_ += dt;
    else g_covered_ns += dt;
}

void log(const char* when, int top) {
    if (!enabled() || !g_main_set.load()) return;
    std::vector<Counter*> all;
    for (Counter* c = g_counters.load(); c; c = c->next)
        if (c->calls.load()) all.push_back(c);
    std::sort(all.begin(), all.end(), [](Counter* a, Counter* b) { return a->self_ns.load() > b->self_ns.load(); });
    const double wall = platform::process_age_ms() - g_started_ms, covered = double(g_covered_ns) * 1e-6;
    RLOG("profile", "%s: %.0f ms since the profile started; %.0f ms in timed scopes, %.0f ms outside them (the game's own "
         "code, the collector and untimed engine work); %zu counters, by self time:",
         when, wall, covered, wall - covered, all.size());
    double rest_self = 0, rest_total = 0;
    uint64_t rest_calls = 0;
    for (size_t i = 0; i < all.size(); i++) {
        const Counter* c = all[i];
        const double self = double(c->self_ns.load()) * 1e-6, total = double(c->total_ns.load()) * 1e-6;
        const uint64_t calls = c->calls.load();
        if (int(i) < top) {
            RLOG("profile", "  %9.1f ms self %9.1f ms total %9llu calls %8.1f us/call  %s", self, total, (unsigned long long)calls,
                 calls ? total * 1000 / double(calls) : 0.0, c->name);
        } else {
            rest_self += self;
            rest_total += total;
            rest_calls += calls;
        }
    }
    if (int(all.size()) > top)
        RLOG("profile", "  %9.1f ms self %9.1f ms total %9llu calls  (%zu more counters)", rest_self, rest_total,
             (unsigned long long)rest_calls, all.size() - size_t(top));
}

bool write_tsv(const char* path) {
    if (!enabled()) return false;
    std::FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    std::fprintf(f, "name\tcalls\ttotal_ms\tself_ms\n");
    for (Counter* c = g_counters.load(); c; c = c->next)
        if (c->calls.load())
            std::fprintf(f, "%s\t%llu\t%.3f\t%.3f\n", c->name, (unsigned long long)c->calls.load(), double(c->total_ns.load()) * 1e-6,
                         double(c->self_ns.load()) * 1e-6);
    return std::fclose(f) == 0;
}

}  // namespace radical::profile
