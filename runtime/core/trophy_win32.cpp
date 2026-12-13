// Non-Vita (PC) stub for Radical's trophy runtime.
// See runtime/core/trophy.h for the contract.
#ifndef __vita__

#include "core/trophy.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "core/log.h"
#include "core/mutex.h"

namespace radical::trophy {

namespace {

constexpr int32_t kMaxTrophies = 128;

platform::Mutex g_mu;
uint32_t g_unlocked_mask[4] = {};

bool test_enabled() {
    const char* env = std::getenv("RADICAL_TROPHIES_TEST");
    return env && std::strcmp(env, "1") == 0;
}

}  // namespace

void init(const char* /*np_comm_id*/) {
    std::lock_guard<platform::Mutex> lk(g_mu);
    std::memset(g_unlocked_mask, 0, sizeof g_unlocked_mask);
}

void shutdown() {
    std::lock_guard<platform::Mutex> lk(g_mu);
    std::memset(g_unlocked_mask, 0, sizeof g_unlocked_mask);
}

bool is_setup_running() { return false; }

void poll_setup() {}

void set_suspended(bool /*suspended*/) {}

bool available() { return test_enabled(); }

bool unlock(int32_t trophy_id) {
    if (trophy_id < 0 || trophy_id >= kMaxTrophies) return false;
    bool first = false;
    {
        std::lock_guard<platform::Mutex> lk(g_mu);
        const uint32_t bit = uint32_t(1) << (trophy_id & 31);
        if ((g_unlocked_mask[trophy_id >> 5] & bit) == 0) {
            g_unlocked_mask[trophy_id >> 5] |= bit;
            first = true;
        }
    }
    if (first) RLOG("trophy", "unlock id=%d (pc stub)", int(trophy_id));
    return test_enabled();
}

}  // namespace radical::trophy

#endif  // !__vita__
