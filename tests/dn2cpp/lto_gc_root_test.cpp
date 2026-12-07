// Forced-GC root survival test for engine-only LTO:
// This driver is compiled and linked with -flto=auto (like Radical's Vita engine), while
// lto_gc_root_static.cpp (holding write-only collector-scanned static roots, like dn2cpp's
// generated game code and runtime) and dn2cpp_gc_pc.c compile with -fno-lto.
//
// Proves that:
// 1. Objects stored ONLY into write-only static roots (never read by any C++ code) survive
//    repeated forced full GC_gcollect() cycles under an LTO link.
// 2. Once those write-only roots are cleared, the objects are actually reclaimed (proving no
//    stray stack/register/data-segment reference was masking a lost root).
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <gc.h>

constexpr int kLtoRootSlots = 64;

void dn2cpp_write_only_root_store(int idx, void* ptr);
void dn2cpp_write_only_root_clear(int idx);

#if !defined(_WIN32)
extern "C" {
extern char __start_dn2cpp_roots;
extern char __stop_dn2cpp_roots;
}
#endif

namespace {

// Hidden pointers (bitwise inverted by bdwgc) do not retain their targets; bdwgc zeroes the
// slot when the referent is collected.
GC_hidden_pointer g_weak[kLtoRootSlots];

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

__attribute__((noinline)) void populate_write_only_roots() {
    for (int i = 0; i < kLtoRootSlots; ++i) {
        void* obj = GC_MALLOC(64);
        std::memset(obj, 0x5A, 64);
        g_weak[i] = GC_HIDE_POINTER(obj);
        GC_general_register_disappearing_link(reinterpret_cast<void**>(&g_weak[i]), obj);
        dn2cpp_write_only_root_store(i, obj);
    }
}

__attribute__((noinline)) void clear_write_only_roots() {
    for (int i = 0; i < kLtoRootSlots; ++i) {
        dn2cpp_write_only_root_clear(i);
    }
}

__attribute__((noinline)) void scrub_stack() {
    volatile char junk[64 * 1024];
    std::memset(const_cast<char*>(junk), 0, sizeof(junk));
}

__attribute__((noinline)) void force_gc_cycles() {
    for (int cycle = 0; cycle < 4; ++cycle) {
        // Allocate and drop transient churn so Boehm performs full reclaim passes.
        for (int j = 0; j < 256; ++j) {
            volatile void* tmp = GC_MALLOC(128);
            (void)tmp;
        }
        scrub_stack();
        GC_gcollect();
    }
}

int count_collected() {
    int n = 0;
    for (int i = 0; i < kLtoRootSlots; ++i) {
        if (g_weak[i] == 0) n++;
    }
    return n;
}

}  // namespace

int main() {
    GC_INIT();
#if !defined(_WIN32)
    // Mirror PS Vita: GC_DONT_REGISTER_MAIN_STATIC_DATA is defined, so ONLY the dn2cpp_roots
    // section keeps static managed references alive.
    const uintptr_t lo = reinterpret_cast<uintptr_t>(&__start_dn2cpp_roots);
    const uintptr_t hi = reinterpret_cast<uintptr_t>(&__stop_dn2cpp_roots);
    expect(hi > lo && (hi - lo) >= sizeof(void*) * kLtoRootSlots,
           "dn2cpp_roots section is non-empty and covers all write-only root slots");
    GC_add_roots(&__start_dn2cpp_roots, &__stop_dn2cpp_roots);
#endif

    populate_write_only_roots();
    scrub_stack();
    force_gc_cycles();

    const int collected_while_rooted = count_collected();
    std::printf("collected while write-only rooted: %d / %d\n", collected_while_rooted, kLtoRootSlots);
    expect(collected_while_rooted == 0,
           "all collector-only write-only static roots survived forced GC under LTO link");

    clear_write_only_roots();
    scrub_stack();
    force_gc_cycles();

    const int collected_after_clear = count_collected();
    std::printf("collected after clearing roots: %d / %d\n", collected_after_clear, kLtoRootSlots);
    expect(collected_after_clear >= kLtoRootSlots - 4,
           "objects are reclaimed once write-only static roots are cleared");

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
