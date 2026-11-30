// Where the main thread's time goes, by named counter: an opt-in profile for start-up and other
// long stretches (RADICAL_PROFILE=1). Each counter has its calls, its total time and its self time
// (less the counters timed inside it). The icall binder times every implemented icall under its
// own name when the profile is on (scripting/icalls.h), and asset loads are timed by class. What no
// counter covers is the game's own code (IL2CPP's output), the collector and the engine's untimed
// work; profile::log reports it as the rest of the wall time.
//
// Off (the default), nothing is timed: icalls are bound to their implementations directly and a
// Scope is one load of a flag.
#pragma once

#include <atomic>
#include <cstdint>

namespace radical::profile {

struct Counter {
    explicit Counter(const char* name);
    const char* name;
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> total_ns{0}, self_ns{0};
    Counter* next = nullptr;
};

// Whether RADICAL_PROFILE was 1 at the first call (read once).
bool enabled();
// Times scopes on the calling thread from now on (the hosts' game thread, before the engine
// starts). Scopes on other threads aren't timed.
void set_main_thread();
// A counter of this name, made on first use and kept to the end (a name made at run time, such as an
// asset class's, is copied).
Counter* counter(const char* name);

// Times the scope under `c` (nothing if `c` is null or the profile is off).
class Scope {
public:
    explicit Scope(Counter* c);
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    Counter* c_;
    Scope* parent_;
    uint64_t start_ns_ = 0, child_ns_ = 0;
};

// Logs the counters by self time, the most first (at most `top` of them, and the rest summed), and
// the wall time since the profile started that no counter covered on the main thread. `when` names
// the moment ("frame 0 end").
void log(const char* when, int top = 40);
// Writes every counter as a TSV (name, calls, total ms, self ms); false if it can't.
bool write_tsv(const char* path);

}  // namespace radical::profile
