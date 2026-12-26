// Exercise real AArch64 calls in a freestanding homebrew NRO with no game files.
#include "core/log.h"
#include "core/platform.h"
#include "scripting/icalls.h"

#include <cstdio>

namespace {
using namespace radical;
struct Triple { double a, b, c; };
struct Large { uint64_t a, b, c; };

Large combine(int a, int b, int c, int d, int e, int f, int g, int h, int i, Triple t) {
    return {uint64_t(a + b + c + d + e + f + g + h), uint64_t(i), uint64_t(t.a + t.b + t.c)};
}

// Substitute the metadata lookups only. Calls still traverse the production thunk tables.
extern "C" void* __wrap_radical_a64_count(size_t index, uint64_t) {
    return index == 16383 ? reinterpret_cast<void*>(&combine) : nullptr;
}

extern "C" uint64_t __wrap_radical_a64_stub(size_t index, uint64_t self, uint64_t, uint64_t indirect) {
    if (index == 1 && self == 42)
        *reinterpret_cast<Large*>(indirect) = {7, 8, 9};
    return 0;
}

bool check() {
    const auto start = platform::now();
    platform::sleep_until(start + 0.001);
    if (platform::now() <= start) return false;
    if (icalls::make_stub_thunk(icalls::thunk_capacity())) return false;
    const auto stub = reinterpret_cast<Large (*)(uint64_t)>(icalls::make_stub_thunk(1));
    const auto large = stub(42);
    if (large.a != 7 || large.b != 8 || large.c != 9) return false;
    const auto hfa = reinterpret_cast<Triple (*)()>(icalls::make_stub_thunk(0))();
    if (hfa.a || hfa.b || hfa.c) return false;
    const auto fn = reinterpret_cast<decltype(&combine)>(icalls::make_counting_thunk(16383, nullptr));
    const auto result = fn(1, 2, 3, 4, 5, 6, 7, 8, 9, {10, 11, 12});
    return result.a == 36 && result.b == 9 && result.c == 33;
}
}

int main() {
    using namespace radical;
    log_open("sdmc:/radical-platform.log");
    const bool ok = check();
    RLOG("switch", "RESULT platform %s pointer=%u language=%d", ok ? "pass" : "fail",
         unsigned(sizeof(void*)), platform::system_language());
    return log_close() && ok ? 0 : 1;
}
