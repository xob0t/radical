// Write-only static GC root slots compiled with -fno-lto (mirroring radical_game_code and
// dn2cpp_vita_runtime in Radical's engine-only Vita LTO configuration).
//
// No C++ code in the program ever reads g_dn2cpp_write_only_roots; only Boehm GC scans it
// (via __start_dn2cpp_roots..__stop_dn2cpp_roots on ELF, or static data roots on PE/COFF).
#include <cstddef>

#if !defined(_WIN32)
#define TEST_GC_STATIC_ROOT __attribute__((section("dn2cpp_roots")))
#else
#define TEST_GC_STATIC_ROOT
#endif

constexpr int kLtoRootSlots = 64;

extern void* g_dn2cpp_write_only_roots[kLtoRootSlots];
TEST_GC_STATIC_ROOT void* g_dn2cpp_write_only_roots[kLtoRootSlots] = {};

void dn2cpp_write_only_root_store(int idx, void* ptr) {
    if (idx >= 0 && idx < kLtoRootSlots) {
        g_dn2cpp_write_only_roots[idx] = ptr;
    }
}

void dn2cpp_write_only_root_clear(int idx) {
    if (idx >= 0 && idx < kLtoRootSlots) {
        g_dn2cpp_write_only_roots[idx] = nullptr;
    }
}
