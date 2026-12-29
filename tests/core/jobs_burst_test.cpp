// Unit tests for BurstCompilerService shared memory, synchronous single-threaded Unity Jobs
// (JobsUtility + JobHandle), version-adaptive Jobs struct layouts, deferred NativeArray patching,
// and UnsafeUtility MemCpyStride / MemCpyReplicate / Leak helpers.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_assert.h"

namespace {

using namespace radical;
using managed::ManagedSpanWrapper;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::test_icall;

struct Hash128 {
    uint64_t u64_0;
    uint64_t u64_1;
};

struct JobHandle {
    uint64_t job_group;
    int32_t version;
};

struct JobRanges {
    int32_t batch_size;
    int32_t num_jobs;
    int32_t total_iteration_count;
    intptr_t start_end_index;
};

struct JobScheduleParameters {
    JobHandle dependency;
    int32_t schedule_mode;
    intptr_t reflection_data;
    intptr_t job_data_ptr;
};

// Matches dn2cpp's delegate layout: [2-pointer header][target][method][prev] when
// managed::object_header_size() falls back to 2 * sizeof(void*) without a loaded System.Object.
struct FakeDn2CppDelegate {
    void* hdr_type = nullptr;
    void* hdr_monitor = nullptr;
    void* target = nullptr;
    void* method = nullptr;
    Il2CppObject* prev = nullptr;
};

// --- BurstCompilerService tests ----------------------------------------------------------

void test_burst_shared_memory() {
    using GetSharedFn = void* (*)(Hash128*, uint32_t, uint32_t);
    auto get_shared = test_icall<GetSharedFn>(
        "Unity.Burst.LowLevel.BurstCompilerService::GetOrCreateSharedMemory(UnityEngine.Hash128&,System.UInt32,System.UInt32)");
    if (!get_shared) return;

    // Null key returns nullptr safely.
    expect(get_shared(nullptr, 16, 16) == nullptr, "null Hash128 returns nullptr");

    // Same key returns the same non-null, aligned, zero-initialized buffer; writes persist.
    Hash128 key_a{0x1122334455667788ULL, 0x99aabbccddeeff00ULL};
    void* p1 = get_shared(&key_a, 64, 64);
    expect(p1 != nullptr, "shared memory key_a non-null");
    expect_eq(reinterpret_cast<uintptr_t>(p1) % 64u, uintptr_t(0), "shared memory key_a 64-byte aligned");
    auto* bytes_a = static_cast<uint8_t*>(p1);
    bool all_zero = true;
    for (size_t i = 0; i < 64; ++i) {
        if (bytes_a[i] != 0) all_zero = false;
    }
    expect(all_zero, "shared memory key_a zero-initialized");

    bytes_a[0] = 0x5A;
    bytes_a[63] = 0xA5;
    void* p1_again = get_shared(&key_a, 64, 64);
    expect(p1_again == p1, "same key returns identical pointer");
    expect_eq(static_cast<uint8_t*>(p1_again)[0], uint8_t(0x5A), "persisted byte[0]");
    expect_eq(static_cast<uint8_t*>(p1_again)[63], uint8_t(0xA5), "persisted byte[63]");

    // Compatible smaller size and looser alignment hit the existing cache entry.
    expect(get_shared(&key_a, 32, 16) == p1, "smaller size and looser alignment returns cached buffer");
    expect(get_shared(&key_a, 64, 0) == p1, "default alignment <= existing alignment returns cached buffer");

    // Incompatible cache hits (larger size or stricter alignment) must be rejected cleanly.
    expect(get_shared(&key_a, 65, 64) == nullptr, "larger size on existing key rejected");
    expect(get_shared(&key_a, 128, 16) == nullptr, "much larger size on existing key rejected");
    expect(get_shared(&key_a, 64, 128) == nullptr, "stricter alignment on existing key rejected");
    expect(get_shared(&key_a, 16, 256) == nullptr, "stricter alignment with smaller size rejected");
    expect_eq(bytes_a[0], uint8_t(0x5A), "rejected cache hit leaves existing data intact [0]");
    expect_eq(bytes_a[63], uint8_t(0xA5), "rejected cache hit leaves existing data intact [63]");

    // Distinct keys (even differing in only u64_1 or swapped) return distinct buffers.
    Hash128 key_b{0x1122334455667788ULL, 0x99aabbccddeeff01ULL};
    Hash128 key_c{0x99aabbccddeeff00ULL, 0x1122334455667788ULL};
    void* pb = get_shared(&key_b, 32, 32);
    void* pc = get_shared(&key_c, 16, 16);
    expect(pb != nullptr && pb != p1, "distinct key_b returns distinct buffer");
    expect(pc != nullptr && pc != p1 && pc != pb, "swapped key_c returns distinct buffer");
    expect_eq(reinterpret_cast<uintptr_t>(pb) % 32u, uintptr_t(0), "key_b 32-byte aligned");
    expect_eq(reinterpret_cast<uintptr_t>(pc) % 16u, uintptr_t(0), "key_c 16-byte aligned");

    // Alignment edge cases: 0 (default), 256, non-power-of-two (24 -> 32), 1 MiB max, and > 1 MiB rejected.
    Hash128 key_align0{1, 1};
    void* pa0 = get_shared(&key_align0, 16, 0);
    expect(pa0 != nullptr, "alignment=0 returns non-null");
    expect_eq(reinterpret_cast<uintptr_t>(pa0) % sizeof(void*), uintptr_t(0), "alignment=0 pointer-aligned");

    Hash128 key_align256{2, 2};
    void* pa256 = get_shared(&key_align256, 128, 256);
    expect(pa256 != nullptr, "alignment=256 returns non-null");
    expect_eq(reinterpret_cast<uintptr_t>(pa256) % 256u, uintptr_t(0), "alignment=256 honored");

    Hash128 key_align24{3, 3};
    void* pa24 = get_shared(&key_align24, 32, 24);
    expect(pa24 != nullptr, "non-pow2 alignment=24 returns non-null");
    expect_eq(reinterpret_cast<uintptr_t>(pa24) % 32u, uintptr_t(0), "alignment=24 rounded up to 32");

    Hash128 key_zero_size{4, 4};
    void* pz = get_shared(&key_zero_size, 0, 8);
    expect(pz != nullptr, "size_of=0 returns non-null");
    expect(get_shared(&key_zero_size, 16, 8) == nullptr, "size_of=0 entry rejects later size_of=16");

    Hash128 key_1mib{5, 5};
    void* p1mib = get_shared(&key_1mib, 32, 1u << 20);
    expect(p1mib != nullptr, "1 MiB alignment succeeds");
    expect_eq(reinterpret_cast<uintptr_t>(p1mib) % (uintptr_t(1) << 20), uintptr_t(0), "1 MiB alignment honored");

    Hash128 key_2mib{6, 6};
    expect(get_shared(&key_2mib, 32, 1u << 21) == nullptr, "2 MiB alignment rejected instead of silently clamped");
    Hash128 key_1mib_plus1{7, 7};
    expect(get_shared(&key_1mib_plus1, 32, (1u << 20) + 1u) == nullptr, "1 MiB + 1 alignment rejected");
    expect(get_shared(&key_a, 16, 1u << 21) == nullptr, "excessive alignment rejected even for existing key");

    // Concurrent creation on the same key and distinct keys.
    constexpr int kThreads = 8;
    Hash128 shared_race_key{0xCAFE000011112222ULL, 0xBEEF333344445555ULL};
    std::vector<void*> shared_ptrs(kThreads, nullptr);
    std::vector<void*> unique_ptrs(kThreads, nullptr);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            Hash128 k = shared_race_key;
            shared_ptrs[size_t(t)] = get_shared(&k, 64, 64);
            Hash128 uk{0xABCD000000000000ULL + uint64_t(t), 0x123456789ABCDEF0ULL};
            unique_ptrs[size_t(t)] = get_shared(&uk, 32, 32);
        });
    }
    while (ready.load(std::memory_order_acquire) < kThreads) std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (auto& th : threads) th.join();

    expect(shared_ptrs[0] != nullptr, "concurrent shared key returned non-null");
    expect_eq(reinterpret_cast<uintptr_t>(shared_ptrs[0]) % 64u, uintptr_t(0), "concurrent shared key 64-byte aligned");
    for (int t = 1; t < kThreads; ++t) {
        expect(shared_ptrs[size_t(t)] == shared_ptrs[0], "all concurrent threads got identical shared buffer");
    }
    for (int t = 0; t < kThreads; ++t) {
        expect(unique_ptrs[size_t(t)] != nullptr, "concurrent unique key non-null");
        for (int u = t + 1; u < kThreads; ++u) {
            expect(unique_ptrs[size_t(t)] != unique_ptrs[size_t(u)], "concurrent unique keys got distinct buffers");
        }
    }
}

void test_burst_fallbacks_and_logging() {
    auto compile_inj = test_icall<int32_t (*)(Il2CppObject*, ManagedSpanWrapper*)>(
        "Unity.Burst.LowLevel.BurstCompilerService::CompileAsyncDelegateMethod_Injected(System.Object,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto compile_legacy = test_icall<int32_t (*)(Il2CppObject*, Il2CppString*)>(
        "Unity.Burst.LowLevel.BurstCompilerService::CompileAsyncDelegateMethod(System.Object,System.String)");
    auto get_compiled = test_icall<void* (*)(int32_t)>(
        "Unity.Burst.LowLevel.BurstCompilerService::GetAsyncCompiledAsyncDelegateMethod(System.Int32)");
    auto load_lib = test_icall<bool (*)(ManagedSpanWrapper*)>(
        "Unity.Burst.LowLevel.BurstCompilerService::LoadBurstLibrary_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto init_internal = test_icall<void (*)(ManagedSpanWrapper*, Il2CppObject*, ManagedSpanWrapper*)>(
        "Unity.Burst.LowLevel.BurstCompilerService::InitializeInternal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,Unity.Burst.LowLevel.BurstCompilerService/ExtractCompilerFlags,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto get_disasm = test_icall<void (*)(Il2CppObject*, ManagedSpanWrapper*, ManagedSpanWrapper*)>(
        "Unity.Burst.LowLevel.BurstCompilerService::GetDisassembly_Injected(System.Reflection.MethodInfo,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto get_sig = test_icall<void (*)(Il2CppObject*, ManagedSpanWrapper*)>(
        "Unity.Burst.LowLevel.BurstCompilerService::GetMethodSignature_Injected(System.Reflection.MethodInfo,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto log_fn = test_icall<void (*)(void*, int32_t, const uint8_t*, const uint8_t*, int32_t)>(
        "Unity.Burst.LowLevel.BurstCompilerService::Log(System.Void*,Unity.Burst.LowLevel.BurstCompilerService/BurstLogType,System.Byte*,System.Byte*,System.Int32)");
    auto runtime_log_fn = test_icall<void (*)(void*, int32_t, const uint8_t*, const uint8_t*, int32_t)>(
        "Unity.Burst.LowLevel.BurstCompilerService::RuntimeLog(System.Void*,Unity.Burst.LowLevel.BurstCompilerService/BurstLogType,System.Byte*,System.Byte*,System.Int32)");

    if (compile_inj) {
        ManagedSpanWrapper opts{nullptr, 0};
        expect_eq(compile_inj(nullptr, &opts), 0, "CompileAsyncDelegateMethod_Injected returns 0");
    }
    if (compile_legacy) {
        expect_eq(compile_legacy(nullptr, nullptr), 0, "CompileAsyncDelegateMethod returns 0");
    }
    if (get_compiled) {
        expect(get_compiled(0) == nullptr, "GetAsyncCompiledAsyncDelegateMethod(0) returns null");
        expect(get_compiled(42) == nullptr, "GetAsyncCompiledAsyncDelegateMethod(42) returns null");
    }
    if (load_lib) {
        ManagedSpanWrapper path{nullptr, 0};
        expect(!load_lib(&path), "LoadBurstLibrary_Injected returns false");
    }
    if (init_internal) {
        ManagedSpanWrapper path{nullptr, 0};
        ManagedSpanWrapper ret{nullptr, 99};
        init_internal(&path, nullptr, &ret);
        expect(ret.begin != nullptr && ret.length == 0, "InitializeInternal_Injected sets empty out string");
    }
    if (get_disasm) {
        ManagedSpanWrapper opts{nullptr, 0};
        ManagedSpanWrapper ret{nullptr, 99};
        get_disasm(nullptr, &opts, &ret);
        expect(ret.begin != nullptr && ret.length == 0, "GetDisassembly_Injected sets empty out string");
    }
    if (get_sig) {
        ManagedSpanWrapper ret{nullptr, 99};
        get_sig(nullptr, &ret);
        expect(ret.begin != nullptr && ret.length == 0, "GetMethodSignature_Injected sets empty out string");
    }
    if (log_fn && runtime_log_fn) {
        const auto* msg = reinterpret_cast<const uint8_t*>("burst test log");
        const auto* file = reinterpret_cast<const uint8_t*>("test.cs");
        log_fn(nullptr, 0, msg, file, 12);
        log_fn(nullptr, 1, msg, nullptr, 0);
        runtime_log_fn(nullptr, 2, msg, file, 34);
        runtime_log_fn(nullptr, 0, nullptr, nullptr, 0);
        expect(true, "BurstCompilerService Log and RuntimeLog accept valid and null inputs");
    }
}

// --- UnsafeUtility missing helpers tests -------------------------------------------------

void test_unsafe_utility_helpers() {
    auto memcpy_stride = test_icall<void (*)(void*, int32_t, void*, int32_t, int32_t, int32_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCpyStride(System.Void*,System.Int32,System.Void*,System.Int32,System.Int32,System.Int32)");
    auto memcpy_replicate = test_icall<void (*)(void*, void*, int32_t, int32_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCpyReplicate(System.Void*,System.Void*,System.Int32,System.Int32)");
    auto leak_record = test_icall<int32_t (*)(intptr_t, int32_t, int32_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::LeakRecord(System.IntPtr,Unity.Collections.LeakCategory,System.Int32)");
    auto leak_erase = test_icall<int32_t (*)(intptr_t, int32_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::LeakErase(System.IntPtr,Unity.Collections.LeakCategory)");
    auto get_leak_mode = test_icall<int32_t (*)()>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::GetLeakDetectionMode()");
    auto set_leak_mode = test_icall<void (*)(int32_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::SetLeakDetectionMode(Unity.Collections.NativeLeakDetectionMode)");
    auto log_error = test_icall<void (*)(ManagedSpanWrapper*, ManagedSpanWrapper*, int32_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::LogError_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)");

    if (memcpy_stride) {
        // Non-contiguous stride: copy 4-byte int32_t from 12-byte source structs into 8-byte dst structs.
        struct SrcRow {
            int32_t value;
            uint8_t pad[8];
        };
        struct DstRow {
            int32_t value;
            uint32_t canary;
        };
        SrcRow src[4] = {{10, {}}, {20, {}}, {30, {}}, {40, {}}};
        DstRow dst[4] = {{0, 0xCAFEBABEu}, {0, 0xCAFEBABEu}, {0, 0xCAFEBABEu}, {0, 0xCAFEBABEu}};
        memcpy_stride(dst, int32_t(sizeof(DstRow)), src, int32_t(sizeof(SrcRow)), int32_t(sizeof(int32_t)), 4);
        for (int i = 0; i < 4; ++i) {
            expect_eq(dst[i].value, (i + 1) * 10, "MemCpyStride strided value");
            expect_eq(dst[i].canary, 0xCAFEBABEu, "MemCpyStride preserves padding canary");
        }

        // Contiguous fast path (stride == elementSize), including overlapping forward shift.
        uint32_t csrc[6] = {1, 2, 3, 4, 5, 6};
        uint32_t cdst[6] = {};
        memcpy_stride(cdst, 4, csrc, 4, 4, 5);
        for (int i = 0; i < 5; ++i) expect_eq(cdst[i], csrc[i], "MemCpyStride contiguous copy");

        memcpy_stride(csrc + 1, 4, csrc, 4, 4, 5);
        const uint32_t expected_shift[6] = {1, 1, 2, 3, 4, 5};
        for (int i = 0; i < 6; ++i) expect_eq(csrc[i], expected_shift[i], "MemCpyStride overlapping contiguous shift");

        // Overlapping strided forward shift (dst > src with same stride).
        DstRow overlap_rows[5] = {
            {100, 0x1111u}, {200, 0x2222u}, {300, 0x3333u}, {400, 0x4444u}, {500, 0x5555u},
        };
        memcpy_stride(&overlap_rows[1], int32_t(sizeof(DstRow)), &overlap_rows[0], int32_t(sizeof(DstRow)),
                      int32_t(sizeof(int32_t)), 4);
        const int32_t expected_vals[5] = {100, 100, 200, 300, 400};
        for (int i = 0; i < 5; ++i) {
            expect_eq(overlap_rows[i].value, expected_vals[i], "MemCpyStride overlapping strided shift");
            expect_eq(overlap_rows[i].canary, uint32_t((i + 1) * 0x1111u), "MemCpyStride overlapping preserves canary");
        }

        // Negative stride (reverse order, disjoint).
        int32_t rev_src[4] = {10, 20, 30, 40};
        int32_t rev_dst[4] = {};
        memcpy_stride(rev_dst, 4, &rev_src[3], -4, 4, 4);
        expect_eq(rev_dst[0], 40, "MemCpyStride negative stride [0]");
        expect_eq(rev_dst[1], 30, "MemCpyStride negative stride [1]");
        expect_eq(rev_dst[2], 20, "MemCpyStride negative stride [2]");
        expect_eq(rev_dst[3], 10, "MemCpyStride negative stride [3]");

        // In-place reversal with differing strides (+4 vs -4): must snapshot so second half isn't clobbered.
        int32_t inplace_rev[5] = {1, 2, 3, 4, 5};
        memcpy_stride(inplace_rev, 4, &inplace_rev[4], -4, 4, 5);
        expect_eq(inplace_rev[0], 5, "MemCpyStride in-place reversal [0]");
        expect_eq(inplace_rev[1], 4, "MemCpyStride in-place reversal [1]");
        expect_eq(inplace_rev[2], 3, "MemCpyStride in-place reversal [2]");
        expect_eq(inplace_rev[3], 2, "MemCpyStride in-place reversal [3]");
        expect_eq(inplace_rev[4], 1, "MemCpyStride in-place reversal [4]");

        // Large (>256B heap snapshot) overlapping differing-stride copy.
        std::vector<int32_t> big_rev(100);
        for (int i = 0; i < 100; ++i) big_rev[size_t(i)] = i * 3 + 1;
        memcpy_stride(big_rev.data(), 4, &big_rev[99], -4, 4, 100);
        expect_eq(big_rev[0], 99 * 3 + 1, "MemCpyStride large in-place reversal [0]");
        expect_eq(big_rev[49], 50 * 3 + 1, "MemCpyStride large in-place reversal [49]");
        expect_eq(big_rev[99], 1, "MemCpyStride large in-place reversal [99]");

        // Overlapping zero source stride (broadcast element from inside destination buffer).
        uint8_t zero_src_buf[16];
        for (size_t i = 0; i < sizeof(zero_src_buf); ++i) zero_src_buf[i] = uint8_t(0x10 + i);
        memcpy_stride(zero_src_buf, 4, zero_src_buf + 2, 0, 4, 4);
        const uint8_t expected_z[4] = {0x12, 0x13, 0x14, 0x15};
        for (int i = 0; i < 4; ++i) {
            expect(std::memcmp(zero_src_buf + i * 4, expected_z, 4) == 0,
                   "MemCpyStride overlapping zero source stride broadcasts original bytes");
        }

        // Overlapping sub-element stride (|stride| < elem).
        uint8_t sub_buf[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        // Snapshot elements: i=0 -> {1,2,3,4}, i=1 -> {3,4,5,6}, i=2 -> {5,6,7,8}; write at offset +1 stride 2.
        memcpy_stride(sub_buf + 1, 2, sub_buf, 2, 4, 3);
        const uint8_t expected_sub[9] = {1, 1, 2, 3, 4, 5, 6, 7, 8};
        expect(std::memcmp(sub_buf, expected_sub, 9) == 0,
               "MemCpyStride overlapping sub-element stride snapshots unread source");

        // Benign invalid/empty calls and address-space/overflow guards (must never dereference).
        uint32_t sentinel = 0x12345678u;
        memcpy_stride(&sentinel, 4, csrc, 4, 4, 0);
        memcpy_stride(&sentinel, 4, csrc, 4, 4, -3);
        memcpy_stride(&sentinel, 4, csrc, 4, 0, 1);
        memcpy_stride(&sentinel, 4, csrc, 4, -4, 1);
        memcpy_stride(nullptr, 4, csrc, 4, 4, 1);
        memcpy_stride(&sentinel, 4, nullptr, 4, 4, 1);

        void* near_top = reinterpret_cast<void*>(std::numeric_limits<uintptr_t>::max() - 8u);
        void* near_bottom = reinterpret_cast<void*>(uintptr_t(16));
        memcpy_stride(near_top, 16, &sentinel, 4, 4, 2);
        memcpy_stride(&sentinel, 4, near_top, 16, 4, 2);
        memcpy_stride(near_bottom, -32, &sentinel, 4, 4, 2);
        memcpy_stride(&sentinel, 4, near_bottom, -32, 4, 2);
        expect_eq(sentinel, 0x12345678u, "MemCpyStride rejects invalid/overflowing ranges without touching memory");
    }

    if (memcpy_replicate) {
        // Multi-byte odd-sized pattern with trailing canary.
        const uint8_t pattern[7] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
        uint8_t out[7 * 4 + 4];
        std::memset(out, 0xEE, sizeof(out));
        memcpy_replicate(out, const_cast<uint8_t*>(pattern), 7, 4);
        for (int i = 0; i < 4; ++i) {
            expect(std::memcmp(out + i * 7, pattern, 7) == 0, "MemCpyReplicate 7-byte element match");
        }
        expect_eq(out[28], uint8_t(0xEE), "MemCpyReplicate preserves trailing canary");

        // Overlapping source inside destination (small stack snapshot path).
        uint8_t ov_small[6 * 4];
        for (size_t i = 0; i < sizeof(ov_small); ++i) ov_small[i] = uint8_t(0xA0 + i);
        const uint8_t expected_ov[6] = {0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7};
        memcpy_replicate(ov_small, ov_small + 2, 6, 4);
        for (int i = 0; i < 4; ++i) {
            expect(std::memcmp(ov_small + i * 6, expected_ov, 6) == 0, "MemCpyReplicate overlapping small snapshot");
        }

        // Overlapping source inside destination (large >256-byte heap snapshot path).
        std::vector<uint8_t> ov_large(300 * 3, 0);
        for (size_t i = 0; i < 300; ++i) ov_large[10 + i] = uint8_t((i * 7 + 3) & 0xFF);
        std::vector<uint8_t> expected_large(ov_large.begin() + 10, ov_large.begin() + 310);
        memcpy_replicate(ov_large.data(), ov_large.data() + 10, 300, 3);
        for (int i = 0; i < 3; ++i) {
            expect(std::memcmp(ov_large.data() + i * 300, expected_large.data(), 300) == 0,
                   "MemCpyReplicate overlapping large snapshot");
        }

        // 1-byte fast path (including self-overlap).
        uint8_t bout[9] = {0x3C, 0, 0, 0, 0, 0, 0, 0, 0x99};
        memcpy_replicate(bout, bout, 1, 8);
        for (int i = 0; i < 8; ++i) expect_eq(bout[i], uint8_t(0x3C), "MemCpyReplicate 1-byte fast path");
        expect_eq(bout[8], uint8_t(0x99), "MemCpyReplicate 1-byte preserves trailing canary");

        // Benign invalid/empty calls and address-space overflow guards.
        uint8_t b = 0x55;
        memcpy_replicate(bout, &b, 1, 0);
        memcpy_replicate(bout, &b, 1, -4);
        memcpy_replicate(bout, &b, 0, 4);
        memcpy_replicate(bout, &b, -2, 4);
        memcpy_replicate(nullptr, &b, 1, 4);
        memcpy_replicate(bout, nullptr, 1, 4);
        void* near_top = reinterpret_cast<void*>(std::numeric_limits<uintptr_t>::max() - 8u);
        memcpy_replicate(near_top, &b, 8, 4);
        memcpy_replicate(bout, near_top, 16, 1);
        expect_eq(bout[8], uint8_t(0x99), "MemCpyReplicate ignores invalid/overflowing calls");
    }

    if (leak_record) expect_eq(leak_record(intptr_t(0x1000), 7, 0), 0, "LeakRecord returns 0");
    if (leak_erase) expect_eq(leak_erase(intptr_t(0x1000), 7), 0, "LeakErase returns 0");
    if (get_leak_mode && set_leak_mode) {
        expect_eq(get_leak_mode(), 1, "GetLeakDetectionMode defaults to Disabled (1)");
        set_leak_mode(2);
        expect_eq(get_leak_mode(), 2, "SetLeakDetectionMode updates mode");
        set_leak_mode(1);
    }
    if (log_error) {
        const char16_t msg_u16[] = u"unsafe error test";
        const char16_t file_u16[] = u"unsafe.cs";
        ManagedSpanWrapper msg{const_cast<char16_t*>(msg_u16), 17};
        ManagedSpanWrapper file{const_cast<char16_t*>(file_u16), 9};
        ManagedSpanWrapper empty{nullptr, 0};
        log_error(&msg, &file, 77);
        log_error(&empty, &file, 12);
        log_error(&msg, &empty, 0);
        log_error(&empty, &empty, 0);
        log_error(nullptr, nullptr, 0);
        expect(true, "UnsafeUtility::LogError_Injected handles valid, empty, and null spans");
    }
}

// --- JobsUtility & JobHandle tests -------------------------------------------------------

using ScheduleFn = void (*)(void*, void*);
using ScheduleParallelForFn = void (*)(void*, int32_t, int32_t, void*);
using ScheduleDeferFn = void (*)(void*, int32_t, void*, void*, void*);
using GetWorkStealingRangeFn = bool (*)(void*, int32_t, int32_t*, int32_t*);
using IsExecutingJobFn = bool (*)();

struct SimpleJobData {
    int32_t input = 0;
    int32_t output = 0;
    bool saw_executing = false;
    int32_t seen_job_index = -1;
};

struct ParallelJobData {
    int32_t* results = nullptr;
    int32_t calls = 0;
    bool saw_executing = false;
    int32_t total_iter_after_exhaust = -1;
};

GetWorkStealingRangeFn g_test_get_work_stealing_range = nullptr;
IsExecutingJobFn g_test_is_executing_job = nullptr;
ScheduleFn g_test_schedule = nullptr;
ScheduleParallelForFn g_test_schedule_pfor = nullptr;

void mock_single_job_execute(void* /*target*/, void* data_ptr, intptr_t /*additional*/, intptr_t /*patch*/,
                             void* /*ranges*/, int32_t job_index) {
    auto* job = static_cast<SimpleJobData*>(data_ptr);
    job->output = job->input * 3 + 1;
    job->saw_executing = g_test_is_executing_job ? g_test_is_executing_job() : false;
    job->seen_job_index = job_index;
}

void mock_parallel_job_execute(void* /*target*/, void* data_ptr, intptr_t /*additional*/, intptr_t /*patch*/,
                               void* ranges_raw, int32_t job_index) {
    auto* job = static_cast<ParallelJobData*>(data_ptr);
    if (g_test_is_executing_job && g_test_is_executing_job()) job->saw_executing = true;
    int32_t begin = 0, end = 0;
    while (g_test_get_work_stealing_range && g_test_get_work_stealing_range(ranges_raw, job_index, &begin, &end)) {
        for (int32_t i = begin; i < end; ++i) {
            job->results[i] = i * 10 + 5;
            ++job->calls;
        }
    }
    auto* ranges = static_cast<const JobRanges*>(ranges_raw);
    job->total_iter_after_exhaust = ranges->total_iteration_count;
}

struct NestedJobData {
    intptr_t inner_rd = 0;
    bool saw_executing_before = false;
    bool saw_executing_after = false;
    int32_t inner_calls = 0;
    int32_t inner_results[4] = {};
};

void mock_nested_outer_execute(void* /*target*/, void* data_ptr, intptr_t /*additional*/, intptr_t /*patch*/,
                               void* /*ranges*/, int32_t /*job_index*/) {
    auto* job = static_cast<NestedJobData*>(data_ptr);
    job->saw_executing_before = g_test_is_executing_job && g_test_is_executing_job();

    ParallelJobData inner_data{job->inner_results, 0, false, -1};
    JobScheduleParameters inner_params{};
    inner_params.reflection_data = job->inner_rd;
    inner_params.job_data_ptr = reinterpret_cast<intptr_t>(&inner_data);
    JobHandle inner_handle{0x55ULL, 1};
    g_test_schedule_pfor(&inner_params, 4, 2, &inner_handle);
    job->inner_calls = inner_data.calls;

    // Outer job must still observe IsExecutingJob == true after inner completes.
    job->saw_executing_after = g_test_is_executing_job && g_test_is_executing_job();
}

void mock_throwing_job_execute(void* /*target*/, void* data_ptr, intptr_t /*additional*/, intptr_t /*patch*/,
                               void* /*ranges*/, int32_t /*job_index*/) {
    auto* flag = static_cast<bool*>(data_ptr);
    if (flag) *flag = g_test_is_executing_job && g_test_is_executing_job();
    throw std::runtime_error("simulated dn2cpp job exception");
}

struct NestedThrowingOuterData {
    intptr_t throwing_rd = 0;
    bool inner_saw_executing = false;
    bool outer_still_executing_after_inner_throw = false;
};

void mock_nested_throwing_outer_execute(void* /*target*/, void* data_ptr, intptr_t /*additional*/, intptr_t /*patch*/,
                                        void* /*ranges*/, int32_t /*job_index*/) {
    auto* job = static_cast<NestedThrowingOuterData*>(data_ptr);
    JobScheduleParameters inner_params{};
    inner_params.reflection_data = job->throwing_rd;
    inner_params.job_data_ptr = reinterpret_cast<intptr_t>(&job->inner_saw_executing);
    JobHandle h{};
    g_test_schedule(&inner_params, &h);
    job->outer_still_executing_after_inner_throw = g_test_is_executing_job && g_test_is_executing_job();
}

int g_mock_il2cpp_invoke_calls = 0;
bool g_mock_il2cpp_throw = false;

Il2CppObject* mock_il2cpp_runtime_invoke(const MethodInfo* /*method*/, void* /*obj*/, void** params,
                                         Il2CppException** exc) {
    if (exc) *exc = nullptr;
    ++g_mock_il2cpp_invoke_calls;
    auto* job = static_cast<SimpleJobData*>(params[0]);
    auto* job_index = static_cast<int32_t*>(params[4]);
    job->saw_executing = g_test_is_executing_job ? g_test_is_executing_job() : false;
    job->seen_job_index = *job_index;
    if (g_mock_il2cpp_throw) {
        if (exc) *exc = reinterpret_cast<Il2CppException*>(uintptr_t(0x9000));
        return nullptr;
    }
    job->output = job->input + 100;
    return nullptr;
}

void test_jobs_get_work_stealing_range() {
    auto get_range = test_icall<GetWorkStealingRangeFn>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetWorkStealingRange(Unity.Jobs.LowLevel.Unsafe.JobRanges&,System.Int32,System.Int32&,System.Int32&)");
    if (!get_range) return;

    // Ensure no mock domain is active (default Unity 6 layout).
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return nullptr; };

    // 1. Standalone JobRanges with StartEndIndex == 0 must preserve TotalIterationCount!
    JobRanges ranges{16, 1, 42, 0};
    int32_t begin = -1, end = -1;
    expect(get_range(&ranges, 0, &begin, &end), "GetWorkStealingRange first call returns true");
    expect_eq(begin, 0, "GetWorkStealingRange begin == 0");
    expect_eq(end, 42, "GetWorkStealingRange end == totalIterationCount");
    expect_eq(ranges.total_iteration_count, 42, "GetWorkStealingRange preserves TotalIterationCount after acquire");

    expect(!get_range(&ranges, 0, &begin, &end), "GetWorkStealingRange second call returns false");
    expect_eq(begin, 0, "GetWorkStealingRange exhausted begin == 0");
    expect_eq(end, 0, "GetWorkStealingRange exhausted end == 0");
    expect_eq(ranges.total_iteration_count, 42, "GetWorkStealingRange preserves TotalIterationCount after exhaustion");

    expect(!get_range(&ranges, 0, &begin, &end), "GetWorkStealingRange third call returns false");
    expect_eq(ranges.total_iteration_count, 42, "GetWorkStealingRange preserves TotalIterationCount on repeat call");

    // 2. JobRanges backed by StartEndIndex int32_t[2] pair also preserves TotalIterationCount.
    int32_t pair[2] = {0, 17};
    JobRanges backed{4, 1, 17, reinterpret_cast<intptr_t>(pair)};
    expect(get_range(&backed, 0, &begin, &end), "backed GetWorkStealingRange first call returns true");
    expect_eq(begin, 0, "backed begin == 0");
    expect_eq(end, 17, "backed end == 17");
    expect_eq(backed.total_iteration_count, 17, "backed TotalIterationCount preserved after acquire");
    expect(!get_range(&backed, 0, &begin, &end), "backed GetWorkStealingRange second call returns false");
    expect_eq(backed.total_iteration_count, 17, "backed TotalIterationCount preserved after exhaustion");

    JobRanges empty{1, 1, 0, 0};
    expect(!get_range(&empty, 0, &begin, &end), "GetWorkStealingRange total=0 returns false");

    JobRanges neg{1, 1, -5, 0};
    expect(!get_range(&neg, 0, &begin, &end), "GetWorkStealingRange total<0 returns false");

    expect(!get_range(nullptr, 0, &begin, &end), "GetWorkStealingRange null ranges returns false");
}

void test_jobs_and_job_handle() {
    auto create_rd5 = test_icall<intptr_t (*)(Il2CppReflectionType*, Il2CppReflectionType*, Il2CppObject*,
                                              Il2CppObject*, Il2CppObject*)>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::CreateJobReflectionData(System.Type,System.Type,System.Object,System.Object,System.Object)");
    auto create_rd6 = test_icall<intptr_t (*)(Il2CppReflectionType*, Il2CppReflectionType*, int32_t, Il2CppObject*,
                                              Il2CppObject*, Il2CppObject*)>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::CreateJobReflectionData(System.Type,System.Type,Unity.Jobs.LowLevel.Unsafe.JobType,System.Object,System.Object,System.Object)");
    auto schedule = test_icall<ScheduleFn>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::Schedule_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,Unity.Jobs.JobHandle&)");
    auto schedule_pfor = test_icall<ScheduleParallelForFn>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::ScheduleParallelFor_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,System.Int32,System.Int32,Unity.Jobs.JobHandle&)");
    auto schedule_defer = test_icall<ScheduleDeferFn>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::ScheduleParallelForDeferArraySize_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,System.Int32,System.Void*,System.Void*,Unity.Jobs.JobHandle&)");
    auto get_range = test_icall<GetWorkStealingRangeFn>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetWorkStealingRange(Unity.Jobs.LowLevel.Unsafe.JobRanges&,System.Int32,System.Int32&,System.Int32&)");
    auto thread_index_count = test_icall<int32_t (*)()>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_ThreadIndexCount()");
    auto thread_index = test_icall<int32_t (*)()>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_ThreadIndex()");
    auto is_executing = test_icall<IsExecutingJobFn>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_IsExecutingJob()");
    auto set_compiler_enabled = test_icall<void (*)(bool)>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::set_JobCompilerEnabled(System.Boolean)");
    auto get_compiler_enabled = test_icall<bool (*)()>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_JobCompilerEnabled()");
    auto max_workers = test_icall<int32_t (*)()>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_JobWorkerMaximumCount()");
    auto queue_workers = test_icall<int32_t (*)()>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetJobQueueWorkerThreadCount()");
    auto set_max_threads = test_icall<void (*)(int32_t)>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::SetJobQueueMaximumActiveThreadCount(System.Int32)");
    auto batching_enabled = test_icall<bool (*)()>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetJobBatchingEnabled()");

    auto jh_complete = test_icall<void (*)(void*)>(
        "Unity.Jobs.JobHandle::ScheduleBatchedJobsAndComplete(Unity.Jobs.JobHandle&)");
    auto jh_schedule_batched = test_icall<void (*)()>(
        "Unity.Jobs.JobHandle::ScheduleBatchedJobs()");
    auto jh_is_completed = test_icall<bool (*)(void*)>(
        "Unity.Jobs.JobHandle::ScheduleBatchedJobsAndIsCompleted(Unity.Jobs.JobHandle&)");
    auto jh_complete_all = test_icall<void (*)(void*, int32_t)>(
        "Unity.Jobs.JobHandle::ScheduleBatchedJobsAndCompleteAll(System.Void*,System.Int32)");
    auto jh_combine2 = test_icall<void (*)(void*, void*, void*)>(
        "Unity.Jobs.JobHandle::CombineDependenciesInternal2_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)");
    auto jh_combine3 = test_icall<void (*)(void*, void*, void*, void*)>(
        "Unity.Jobs.JobHandle::CombineDependenciesInternal3_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)");
    auto jh_combine_ptr = test_icall<void (*)(void*, int32_t, void*)>(
        "Unity.Jobs.JobHandle::CombineDependenciesInternalPtr_Injected(System.Void*,System.Int32,Unity.Jobs.JobHandle&)");
    auto jh_check_fence = test_icall<bool (*)(void*, void*)>(
        "Unity.Jobs.JobHandle::CheckFenceIsDependencyOrDidSyncFence_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)");

    if (!create_rd5 || !create_rd6 || !schedule || !schedule_pfor || !schedule_defer || !get_range ||
        !thread_index_count || !thread_index || !is_executing || !set_compiler_enabled || !get_compiler_enabled ||
        !max_workers || !queue_workers || !set_max_threads || !batching_enabled || !jh_complete ||
        !jh_schedule_batched || !jh_is_completed || !jh_complete_all || !jh_combine2 || !jh_combine3 ||
        !jh_combine_ptr || !jh_check_fence) {
        return;
    }

    expect_eq(thread_index_count(), 1, "ThreadIndexCount == 1");
    expect_eq(thread_index(), 0, "ThreadIndex == 0");
    expect(!is_executing(), "IsExecutingJob == false outside job");
    expect_eq(max_workers(), 1, "JobWorkerMaximumCount == 1");
    expect_eq(queue_workers(), 0, "GetJobQueueWorkerThreadCount == 0");
    expect(!batching_enabled(), "GetJobBatchingEnabled == false");
    expect(!get_compiler_enabled(), "JobCompilerEnabled == false");
    set_compiler_enabled(true);
    set_max_threads(1);

    // Install minimal mock IL2CPP hooks for dn2cpp delegate dispatch.
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return nullptr; };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* n) -> const Il2CppAssembly** {
        if (n) *n = 0;
        return nullptr;
    };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return a; };
    il2cpp::il2cpp_gchandle_new = [](Il2CppObject* obj, bool) -> Il2CppGCHandle { return obj; };
    il2cpp::il2cpp_gchandle_get_target = [](Il2CppGCHandle h) -> Il2CppObject* {
        return static_cast<Il2CppObject*>(h);
    };
    il2cpp::il2cpp_gchandle_free = [](Il2CppGCHandle) {};

    g_test_get_work_stealing_range = get_range;
    g_test_is_executing_job = is_executing;
    g_test_schedule = schedule;
    g_test_schedule_pfor = schedule_pfor;

    // 1. Single IJob via Schedule_Injected (dn2cpp delegate path).
    FakeDn2CppDelegate single_del{};
    single_del.method = reinterpret_cast<void*>(&mock_single_job_execute);
    intptr_t rd_single = create_rd5(nullptr, nullptr, reinterpret_cast<Il2CppObject*>(&single_del), nullptr, nullptr);
    expect(rd_single != 0, "CreateJobReflectionData returns non-zero handle");

    SimpleJobData sdata{};
    sdata.input = 13;
    JobScheduleParameters sparams{};
    sparams.reflection_data = rd_single;
    sparams.job_data_ptr = reinterpret_cast<intptr_t>(&sdata);
    JobHandle shandle{0xDEADULL, 9};
    schedule(&sparams, &shandle);
    expect_eq(sdata.output, 40, "Schedule_Injected synchronously runs Execute");
    expect(sdata.saw_executing, "IsExecutingJob was true during Schedule_Injected");
    expect_eq(sdata.seen_job_index, 0, "Schedule_Injected passes jobIndex=0");
    expect(!is_executing(), "IsExecutingJob restored to false after Schedule_Injected");
    expect_eq(shandle.job_group, uint64_t(0), "Schedule_Injected outputs completed JobHandle.jobGroup=0");
    expect_eq(shandle.version, 0, "Schedule_Injected outputs completed JobHandle.version=0");

    // 2. IJobParallelFor via ScheduleParallelFor_Injected + TotalIterationCount preservation.
    FakeDn2CppDelegate pfor_del{};
    pfor_del.method = reinterpret_cast<void*>(&mock_parallel_job_execute);
    intptr_t rd_pfor = create_rd6(nullptr, nullptr, 1, reinterpret_cast<Il2CppObject*>(&pfor_del), nullptr, nullptr);
    expect(rd_pfor != 0, "CreateJobReflectionData (6-arg) returns non-zero handle");

    std::vector<int32_t> results(12, -1);
    ParallelJobData pdata{results.data(), 0, false, -1};
    JobScheduleParameters pparams{};
    pparams.reflection_data = rd_pfor;
    pparams.job_data_ptr = reinterpret_cast<intptr_t>(&pdata);
    JobHandle phandle{0xBEEFULL, 5};
    schedule_pfor(&pparams, 12, 4, &phandle);
    expect_eq(pdata.calls, 12, "ScheduleParallelFor_Injected executed all 12 iterations");
    expect_eq(pdata.total_iter_after_exhaust, 12, "ParallelFor JobRanges.TotalIterationCount preserved after exhaust");
    expect(pdata.saw_executing, "IsExecutingJob was true during ScheduleParallelFor_Injected");
    expect(!is_executing(), "IsExecutingJob restored to false after ScheduleParallelFor_Injected");
    expect_eq(phandle.job_group, uint64_t(0), "ScheduleParallelFor_Injected outputs completed handle");
    for (int i = 0; i < 12; ++i) expect_eq(results[size_t(i)], i * 10 + 5, "ParallelFor element result");

    // arrayLength == 0 should execute 0 iterations.
    pdata.calls = 0;
    schedule_pfor(&pparams, 0, 4, &phandle);
    expect_eq(pdata.calls, 0, "ScheduleParallelFor_Injected(0) executes 0 iterations");

    // 3. Nested jobs & throwing jobs restore IsExecutingJob accurately.
    FakeDn2CppDelegate nested_del{};
    nested_del.method = reinterpret_cast<void*>(&mock_nested_outer_execute);
    intptr_t rd_nested = create_rd5(nullptr, nullptr, reinterpret_cast<Il2CppObject*>(&nested_del), nullptr, nullptr);
    NestedJobData ndata{};
    ndata.inner_rd = rd_pfor;
    JobScheduleParameters nparams{};
    nparams.reflection_data = rd_nested;
    nparams.job_data_ptr = reinterpret_cast<intptr_t>(&ndata);
    JobHandle nhandle{0x123ULL, 2};
    schedule(&nparams, &nhandle);
    expect(ndata.saw_executing_before, "nested outer job saw IsExecutingJob==true before inner");
    expect_eq(ndata.inner_calls, 4, "nested inner ParallelFor executed all 4 iterations");
    expect(ndata.saw_executing_after, "nested outer job STILL saw IsExecutingJob==true after inner returned");
    expect(!is_executing(), "IsExecutingJob restored to false after nested outer job returned");

    // Throwing job (dn2cpp delegate throws C++ exception).
    FakeDn2CppDelegate throw_del{};
    throw_del.method = reinterpret_cast<void*>(&mock_throwing_job_execute);
    intptr_t rd_throw = create_rd5(nullptr, nullptr, reinterpret_cast<Il2CppObject*>(&throw_del), nullptr, nullptr);
    bool throw_saw_exec = false;
    JobScheduleParameters tparams{};
    tparams.reflection_data = rd_throw;
    tparams.job_data_ptr = reinterpret_cast<intptr_t>(&throw_saw_exec);
    JobHandle thandle{0x456ULL, 3};
    schedule(&tparams, &thandle);
    expect(throw_saw_exec, "throwing job saw IsExecutingJob==true before throwing");
    expect(!is_executing(), "IsExecutingJob restored to false after throwing job");

    // Nested throwing inner job must leave outer job's IsExecutingJob == true, then false after outer exits.
    FakeDn2CppDelegate nested_throw_del{};
    nested_throw_del.method = reinterpret_cast<void*>(&mock_nested_throwing_outer_execute);
    intptr_t rd_nested_throw =
        create_rd5(nullptr, nullptr, reinterpret_cast<Il2CppObject*>(&nested_throw_del), nullptr, nullptr);
    NestedThrowingOuterData ntdata{};
    ntdata.throwing_rd = rd_throw;
    JobScheduleParameters ntparams{};
    ntparams.reflection_data = rd_nested_throw;
    ntparams.job_data_ptr = reinterpret_cast<intptr_t>(&ntdata);
    schedule(&ntparams, &thandle);
    expect(ntdata.inner_saw_executing, "nested throwing inner saw IsExecutingJob==true");
    expect(ntdata.outer_still_executing_after_inner_throw,
           "outer job STILL saw IsExecutingJob==true after inner job threw");
    expect(!is_executing(), "IsExecutingJob restored to false after nested throwing outer job");

    // 4. ScheduleParallelForDeferArraySize_Injected reads length at offset sizeof(void*).
    struct MockUnsafeListHeader {
        void* ptr;
        int32_t length;
    };
    std::vector<int32_t> dresults(6, -1);
    ParallelJobData ddata{dresults.data(), 0, false, -1};
    JobScheduleParameters dparams{};
    dparams.reflection_data = rd_pfor;
    dparams.job_data_ptr = reinterpret_cast<intptr_t>(&ddata);
    MockUnsafeListHeader list_hdr{nullptr, 6};
    JobHandle dhandle{77, 3};
    schedule_defer(&dparams, 2, &list_hdr, nullptr, &dhandle);
    expect_eq(ddata.calls, 6, "ScheduleParallelForDeferArraySize_Injected executed all 6 iterations");
    expect_eq(dhandle.job_group, uint64_t(0), "ScheduleParallelForDeferArraySize_Injected outputs completed handle");
    for (int i = 0; i < 6; ++i) expect_eq(dresults[size_t(i)], i * 10 + 5, "ParallelForDefer element result");

    // 5. IL2CPP fallback path (il2cpp_array_data_ptr == nullptr -> il2cpp_runtime_invoke), normal + exception.
    il2cpp::il2cpp_array_data_ptr = nullptr;
    il2cpp::il2cpp_object_get_class = [](Il2CppObject*) -> Il2CppClass* {
        return reinterpret_cast<Il2CppClass*>(uintptr_t(0x4000));
    };
    il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass*, const char*, int argc) -> const MethodInfo* {
        return argc == 5 ? reinterpret_cast<const MethodInfo*>(uintptr_t(0x5000)) : nullptr;
    };
    il2cpp::il2cpp_format_exception = [](const Il2CppException*, char* buf, int n) {
        if (buf && n > 0) std::snprintf(buf, size_t(n), "System.Exception: simulated il2cpp job error");
    };
    il2cpp::il2cpp_format_stack_trace = [](const Il2CppException*, char* buf, int n) {
        if (buf && n > 0) buf[0] = '\0';
    };
    il2cpp::il2cpp_class_get_name = [](Il2CppClass*) -> const char* { return "ExecuteJobFunction"; };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass*) -> const char* { return ""; };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_method_get_name = [](const MethodInfo*) -> const char* { return "Invoke"; };
    il2cpp::il2cpp_method_get_class = [](const MethodInfo*) -> Il2CppClass* {
        return reinterpret_cast<Il2CppClass*>(uintptr_t(0x4000));
    };
    il2cpp::il2cpp_method_get_param_count = [](const MethodInfo*) -> uint32_t { return 0; };
    il2cpp::il2cpp_runtime_invoke = &mock_il2cpp_runtime_invoke;
    g_mock_il2cpp_invoke_calls = 0;
    g_mock_il2cpp_throw = false;

    intptr_t rd_il2cpp = create_rd5(nullptr, nullptr, reinterpret_cast<Il2CppObject*>(&single_del), nullptr, nullptr);
    SimpleJobData il2cpp_job{};
    il2cpp_job.input = 7;
    JobScheduleParameters il2cpp_params{};
    il2cpp_params.reflection_data = rd_il2cpp;
    il2cpp_params.job_data_ptr = reinterpret_cast<intptr_t>(&il2cpp_job);
    schedule(&il2cpp_params, &shandle);
    expect_eq(g_mock_il2cpp_invoke_calls, 1, "IL2CPP Schedule_Injected called il2cpp_runtime_invoke");
    expect_eq(il2cpp_job.output, 107, "IL2CPP Schedule_Injected updated job data");
    expect(il2cpp_job.saw_executing, "IL2CPP IsExecutingJob was true during execution");
    expect(!is_executing(), "IL2CPP IsExecutingJob restored to false");

    // IL2CPP managed exception path restores IsExecutingJob.
    g_mock_il2cpp_throw = true;
    SimpleJobData il2cpp_exc_job{};
    il2cpp_params.job_data_ptr = reinterpret_cast<intptr_t>(&il2cpp_exc_job);
    schedule(&il2cpp_params, &shandle);
    expect(il2cpp_exc_job.saw_executing, "IL2CPP throwing job saw IsExecutingJob==true");
    expect(!is_executing(), "IL2CPP throwing job restored IsExecutingJob==false");
    g_mock_il2cpp_throw = false;

    // 6. JobHandle helpers.
    JobHandle h1{123, 4}, h2{456, 5}, h3{789, 6}, out{999, 9};
    jh_schedule_batched();
    expect(jh_is_completed(&h1), "ScheduleBatchedJobsAndIsCompleted returns true");
    jh_complete(&h1);
    expect_eq(h1.job_group, uint64_t(0), "ScheduleBatchedJobsAndComplete clears handle");
    expect_eq(h1.version, 0, "ScheduleBatchedJobsAndComplete clears version");

    JobHandle arr[2] = {{11, 1}, {22, 2}};
    jh_complete_all(arr, 2);
    expect_eq(arr[0].job_group, uint64_t(0), "CompleteAll clears arr[0]");
    expect_eq(arr[1].job_group, uint64_t(0), "CompleteAll clears arr[1]");

    out = {999, 9};
    jh_combine2(&h1, &h2, &out);
    expect_eq(out.job_group, uint64_t(0), "CombineDependenciesInternal2 returns completed handle");

    out = {999, 9};
    jh_combine3(&h1, &h2, &h3, &out);
    expect_eq(out.job_group, uint64_t(0), "CombineDependenciesInternal3 returns completed handle");

    out = {999, 9};
    jh_combine_ptr(arr, 2, &out);
    expect_eq(out.job_group, uint64_t(0), "CombineDependenciesInternalPtr returns completed handle");

    expect(jh_check_fence(&h1, &h2), "CheckFenceIsDependencyOrDidSyncFence returns true");
}

// --- Mock Reflection Harness for Layout & Deferred Array Tests ---------------------------

struct MockField;
struct MockClass;

struct MockType {
    int type_enum = IL2CPP_TYPE_VALUETYPE;
    MockClass* klass = nullptr;
};

struct MockField {
    const char* name = "";
    size_t offset = 0;  // includes object header, matching IL2CPP/dn2cpp
    int flags = 0;
    MockType type{};
};

struct MockClass {
    const char* ns = "";
    const char* name = "";
    MockClass* declaring_type = nullptr;
    int32_t value_size = 0;
    int32_t instance_size = 0;
    bool is_valuetype = true;
    bool is_enum = false;
    std::vector<MockField> fields;
};

struct MockDomainState {
    Il2CppDomain* domain_id = nullptr;
    Il2CppAssembly* assembly = nullptr;
    Il2CppImage* image = nullptr;
    std::vector<MockClass*> classes;
};

MockDomainState* g_active_mock_domain = nullptr;

void install_mock_reflection_api(MockDomainState* state) {
    g_active_mock_domain = state;
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return a; };
    il2cpp::il2cpp_gchandle_new = [](Il2CppObject* obj, bool) -> Il2CppGCHandle { return obj; };
    il2cpp::il2cpp_gchandle_get_target = [](Il2CppGCHandle h) -> Il2CppObject* {
        return static_cast<Il2CppObject*>(h);
    };
    il2cpp::il2cpp_gchandle_free = [](Il2CppGCHandle) {};
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* {
        return g_active_mock_domain ? g_active_mock_domain->domain_id : nullptr;
    };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain* dom, size_t* n) -> const Il2CppAssembly** {
        if (!g_active_mock_domain || dom != g_active_mock_domain->domain_id) {
            if (n) *n = 0;
            return nullptr;
        }
        if (n) *n = 1;
        return const_cast<const Il2CppAssembly**>(&g_active_mock_domain->assembly);
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* {
        return g_active_mock_domain ? g_active_mock_domain->image : nullptr;
    };
    il2cpp::il2cpp_image_get_class_count = [](const Il2CppImage*) -> size_t {
        return g_active_mock_domain ? g_active_mock_domain->classes.size() : 0;
    };
    il2cpp::il2cpp_image_get_class = [](const Il2CppImage*, size_t idx) -> const Il2CppClass* {
        if (!g_active_mock_domain || idx >= g_active_mock_domain->classes.size()) return nullptr;
        return reinterpret_cast<const Il2CppClass*>(g_active_mock_domain->classes[idx]);
    };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) -> Il2CppClass* {
        if (!g_active_mock_domain || !name) return nullptr;
        const char* want_ns = ns ? ns : "";
        for (MockClass* c : g_active_mock_domain->classes) {
            if (c->declaring_type == nullptr && std::strcmp(c->ns, want_ns) == 0 && std::strcmp(c->name, name) == 0) {
                return reinterpret_cast<Il2CppClass*>(c);
            }
        }
        return nullptr;
    };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass* k) -> Il2CppClass* {
        auto* mc = reinterpret_cast<MockClass*>(k);
        return mc ? reinterpret_cast<Il2CppClass*>(mc->declaring_type) : nullptr;
    };
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* {
        auto* mc = reinterpret_cast<MockClass*>(k);
        return mc ? mc->name : "";
    };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* k) -> const char* {
        auto* mc = reinterpret_cast<MockClass*>(k);
        return mc ? mc->ns : "";
    };
    il2cpp::il2cpp_class_value_size = [](Il2CppClass* k, uint32_t* align) -> int32_t {
        if (align) *align = 8;
        auto* mc = reinterpret_cast<MockClass*>(k);
        return mc ? mc->value_size : 0;
    };
    il2cpp::il2cpp_class_instance_size = [](Il2CppClass* k) -> int32_t {
        auto* mc = reinterpret_cast<MockClass*>(k);
        return mc ? mc->instance_size : 0;
    };
    il2cpp::il2cpp_class_is_valuetype = [](const Il2CppClass* k) -> bool {
        auto* mc = reinterpret_cast<const MockClass*>(k);
        return mc && mc->is_valuetype;
    };
    il2cpp::il2cpp_class_is_enum = [](const Il2CppClass* k) -> bool {
        auto* mc = reinterpret_cast<const MockClass*>(k);
        return mc && mc->is_enum;
    };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) -> FieldInfo* {
        auto* mc = reinterpret_cast<MockClass*>(k);
        if (!mc || !name) return nullptr;
        for (MockField& f : mc->fields) {
            if (std::strcmp(f.name, name) == 0) return reinterpret_cast<FieldInfo*>(&f);
        }
        return nullptr;
    };
    il2cpp::il2cpp_class_get_fields = [](Il2CppClass* k, void** iter) -> FieldInfo* {
        auto* mc = reinterpret_cast<MockClass*>(k);
        if (!mc || !iter) return nullptr;
        uintptr_t idx = reinterpret_cast<uintptr_t>(*iter);
        if (idx >= mc->fields.size()) return nullptr;
        *iter = reinterpret_cast<void*>(idx + 1);
        return reinterpret_cast<FieldInfo*>(&mc->fields[idx]);
    };
    il2cpp::il2cpp_field_get_offset = [](FieldInfo* f) -> size_t {
        return f ? reinterpret_cast<MockField*>(f)->offset : 0;
    };
    il2cpp::il2cpp_field_get_flags = [](FieldInfo* f) -> int {
        return f ? reinterpret_cast<MockField*>(f)->flags : 0;
    };
    il2cpp::il2cpp_field_get_type = [](FieldInfo* f) -> const Il2CppType* {
        return f ? reinterpret_cast<const Il2CppType*>(&reinterpret_cast<MockField*>(f)->type) : nullptr;
    };
    il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) -> int {
        return t ? reinterpret_cast<const MockType*>(t)->type_enum : IL2CPP_TYPE_VOID;
    };
    il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) -> Il2CppClass* {
        return t ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<const MockType*>(t)->klass) : nullptr;
    };
    il2cpp::il2cpp_class_from_system_type = [](Il2CppReflectionType* rt) -> Il2CppClass* {
        return reinterpret_cast<Il2CppClass*>(rt);
    };
}

// --- Deferred NativeArray patching tests -------------------------------------------------

struct MockNativeArray {
    void* m_Buffer = nullptr;
    int32_t m_Length = 0;
    int32_t m_AllocatorLabel = 0;
};

struct MockNestedHolder {
    int32_t tag = 0;
    MockNativeArray nested_items;
};

struct MockDeferredJob {
    MockNativeArray items;
    MockNestedHolder holder;
    MockNativeArray normal_items;
    int32_t observed_items_len = -1;
    int32_t observed_nested_len = -1;
    int32_t observed_normal_len = -1;
    void* observed_normal_ptr = nullptr;
    int32_t executed_iters = 0;
};

struct MockUnsafeList {
    void* Ptr = nullptr;
    int32_t m_length = 0;
    int32_t m_capacity = 0;
};

void mock_deferred_pfor_execute(void* /*target*/, void* data_ptr, intptr_t /*additional*/, intptr_t /*patch*/,
                                void* ranges_raw, int32_t job_index) {
    auto* job = static_cast<MockDeferredJob*>(data_ptr);
    job->observed_items_len = job->items.m_Length;
    job->observed_nested_len = job->holder.nested_items.m_Length;
    job->observed_normal_len = job->normal_items.m_Length;
    job->observed_normal_ptr = job->normal_items.m_Buffer;
    int32_t begin = 0, end = 0;
    while (g_test_get_work_stealing_range && g_test_get_work_stealing_range(ranges_raw, job_index, &begin, &end)) {
        auto* arr = static_cast<int32_t*>(job->items.m_Buffer);
        auto* narr = static_cast<int32_t*>(job->holder.nested_items.m_Buffer);
        for (int32_t i = begin; i < end; ++i) {
            if (arr && i < job->items.m_Length) arr[i] = i * 100 + 7;
            if (narr && i < job->holder.nested_items.m_Length) narr[i] = i * 200 + 3;
            ++job->executed_iters;
        }
    }
}

void mock_deferred_ijob_execute(void* /*target*/, void* data_ptr, intptr_t /*additional*/, intptr_t /*patch*/,
                                void* /*ranges*/, int32_t /*job_index*/) {
    auto* job = static_cast<MockDeferredJob*>(data_ptr);
    job->observed_items_len = job->items.m_Length;
    auto* arr = static_cast<int32_t*>(job->items.m_Buffer);
    for (int32_t i = 0; i < job->items.m_Length; ++i) arr[i] += 1;
}

void test_jobs_deferred_array_patching() {
    auto create_rd5 = test_icall<intptr_t (*)(Il2CppReflectionType*, Il2CppReflectionType*, Il2CppObject*,
                                              Il2CppObject*, Il2CppObject*)>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::CreateJobReflectionData(System.Type,System.Type,System.Object,System.Object,System.Object)");
    auto schedule = test_icall<ScheduleFn>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::Schedule_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,Unity.Jobs.JobHandle&)");
    auto schedule_defer = test_icall<ScheduleDeferFn>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::ScheduleParallelForDeferArraySize_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,System.Int32,System.Void*,System.Void*,Unity.Jobs.JobHandle&)");
    auto get_range = test_icall<GetWorkStealingRangeFn>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetWorkStealingRange(Unity.Jobs.LowLevel.Unsafe.JobRanges&,System.Int32,System.Int32&,System.Int32&)");
    if (!create_rd5 || !schedule || !schedule_defer || !get_range) return;

    g_test_get_work_stealing_range = get_range;

    const size_t hdr = 2 * sizeof(void*);
    MockClass sys_obj{"System", "Object", nullptr, 0, int32_t(hdr), false, false, {}};
    MockClass native_array_cls{"Unity.Collections", "NativeArray`1", nullptr, int32_t(sizeof(MockNativeArray)),
                               int32_t(hdr + sizeof(MockNativeArray)), true, false, {}};
    native_array_cls.fields.push_back(
        {"m_Buffer", hdr + offsetof(MockNativeArray, m_Buffer), 0, {IL2CPP_TYPE_PTR, nullptr}});
    native_array_cls.fields.push_back(
        {"m_Length", hdr + offsetof(MockNativeArray, m_Length), 0, {IL2CPP_TYPE_I4, nullptr}});
    native_array_cls.fields.push_back(
        {"m_AllocatorLabel", hdr + offsetof(MockNativeArray, m_AllocatorLabel), 0, {IL2CPP_TYPE_I4, nullptr}});

    MockClass nested_holder_cls{"Test", "MockNestedHolder", nullptr, int32_t(sizeof(MockNestedHolder)),
                                int32_t(hdr + sizeof(MockNestedHolder)), true, false, {}};
    nested_holder_cls.fields.push_back({"nested_items",
                                        hdr + offsetof(MockNestedHolder, nested_items),
                                        0,
                                        {IL2CPP_TYPE_GENERICINST, &native_array_cls}});

    MockClass job_cls{"Test", "MockDeferredJob", nullptr, int32_t(sizeof(MockDeferredJob)),
                      int32_t(hdr + sizeof(MockDeferredJob)), true, false, {}};
    job_cls.fields.push_back(
        {"items", hdr + offsetof(MockDeferredJob, items), 0, {IL2CPP_TYPE_GENERICINST, &native_array_cls}});
    job_cls.fields.push_back(
        {"holder", hdr + offsetof(MockDeferredJob, holder), 0, {IL2CPP_TYPE_VALUETYPE, &nested_holder_cls}});
    job_cls.fields.push_back({"normal_items",
                              hdr + offsetof(MockDeferredJob, normal_items),
                              0,
                              {IL2CPP_TYPE_GENERICINST, &native_array_cls}});

    MockDomainState dom_state{};
    dom_state.domain_id = reinterpret_cast<Il2CppDomain*>(uintptr_t(0xD001));
    dom_state.assembly = reinterpret_cast<Il2CppAssembly*>(uintptr_t(0xA001));
    dom_state.image = reinterpret_cast<Il2CppImage*>(uintptr_t(0x1001));
    dom_state.classes = {&sys_obj, &native_array_cls, &nested_holder_cls, &job_cls};
    install_mock_reflection_api(&dom_state);

    FakeDn2CppDelegate defer_del{};
    defer_del.method = reinterpret_cast<void*>(&mock_deferred_pfor_execute);
    intptr_t rd_defer = create_rd5(nullptr, reinterpret_cast<Il2CppReflectionType*>(&job_cls),
                                   reinterpret_cast<Il2CppObject*>(&defer_del), nullptr, nullptr);
    expect(rd_defer != 0, "CreateJobReflectionData with userJobType succeeded");

    std::vector<int32_t> list_backing(5, -1);
    std::vector<int32_t> nested_backing(5, -1);
    int32_t normal_backing[3] = {11, 22, 33};
    MockUnsafeList list_hdr{list_backing.data(), 5, 8};
    MockUnsafeList nested_hdr{nested_backing.data(), 5, 8};

    // Simulate NativeList<T>.AsDeferredJobArray(): m_Buffer = (byte*)m_ListData + 1, m_Length = 0.
    void* tagged_list = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(&list_hdr) | uintptr_t(1));
    void* tagged_nested = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(&nested_hdr) | uintptr_t(1));

    MockDeferredJob job{};
    job.items = {tagged_list, 0, 0};
    job.holder.nested_items = {tagged_nested, 0, 0};
    job.normal_items = {normal_backing, 3, 2};

    JobScheduleParameters params{};
    params.reflection_data = rd_defer;
    params.job_data_ptr = reinterpret_cast<intptr_t>(&job);
    JobHandle handle{0x99ULL, 4};
    schedule_defer(&params, 2, &list_hdr, nullptr, &handle);

    expect_eq(job.executed_iters, 5, "deferred ParallelFor executed 5 iterations");
    expect_eq(job.observed_items_len, 5, "deferred NativeArray m_Length patched to UnsafeList.m_length");
    expect_eq(job.observed_nested_len, 5, "nested deferred NativeArray m_Length patched");
    expect_eq(job.observed_normal_len, 3, "non-deferred NativeArray m_Length untouched");
    expect(job.observed_normal_ptr == normal_backing, "non-deferred NativeArray m_Buffer untouched");
    for (int i = 0; i < 5; ++i) {
        expect_eq(list_backing[size_t(i)], i * 100 + 7, "deferred NativeArray wrote to UnsafeList.Ptr");
        expect_eq(nested_backing[size_t(i)], i * 200 + 3, "nested deferred NativeArray wrote to UnsafeList.Ptr");
    }
    // Tagged pointer restored on exit so ScheduleByRef reuse works even after list grows/reallocates.
    expect(job.items.m_Buffer == tagged_list, "deferred NativeArray tagged pointer restored after execute");
    expect_eq(job.items.m_Length, 0, "deferred NativeArray original length restored after execute");

    // Simulate list reallocation & growth to 8 elements, then re-schedule the same job struct by ref!
    std::vector<int32_t> grown_backing(8, -1);
    std::vector<int32_t> grown_nested(8, -1);
    list_hdr.Ptr = grown_backing.data();
    list_hdr.m_length = 8;
    nested_hdr.Ptr = grown_nested.data();
    nested_hdr.m_length = 8;
    job.executed_iters = 0;
    schedule_defer(&params, 4, &list_hdr, nullptr, &handle);
    expect_eq(job.executed_iters, 8, "re-scheduled deferred job sees grown list length=8");
    expect_eq(job.observed_items_len, 8, "re-scheduled deferred job patched to grown length=8");
    for (int i = 0; i < 8; ++i) {
        expect_eq(grown_backing[size_t(i)], i * 100 + 7, "re-scheduled deferred job wrote to reallocated Ptr");
    }

    // Also verify deferred array patching works in regular IJob (Schedule_Injected).
    FakeDn2CppDelegate ijob_del{};
    ijob_del.method = reinterpret_cast<void*>(&mock_deferred_ijob_execute);
    intptr_t rd_ijob = create_rd5(nullptr, reinterpret_cast<Il2CppReflectionType*>(&job_cls),
                                  reinterpret_cast<Il2CppObject*>(&ijob_del), nullptr, nullptr);
    params.reflection_data = rd_ijob;
    schedule(&params, &handle);
    expect_eq(job.observed_items_len, 8, "Schedule_Injected also patches deferred NativeArray");
    for (int i = 0; i < 8; ++i) {
        expect_eq(grown_backing[size_t(i)], i * 100 + 8, "Schedule_Injected modified deferred NativeArray elements");
    }

    // Regression: a valid NativeArray<byte> subarray at an odd address (m_Buffer & 1 == 1) with
    // m_Length > 0 must NOT be treated as a deferred UnsafeList pointer!
    alignas(8) uint8_t byte_backing[8] = {0xAA, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    void* odd_subarray_ptr = byte_backing + 1;
    expect((reinterpret_cast<uintptr_t>(odd_subarray_ptr) & uintptr_t(1)) == 1u,
           "odd_subarray_ptr has LSB set");
    job.normal_items = {odd_subarray_ptr, 4, 2};
    job.observed_normal_ptr = nullptr;
    job.observed_normal_len = -1;
    params.reflection_data = rd_defer;
    schedule_defer(&params, 4, &list_hdr, nullptr, &handle);
    expect(job.observed_normal_ptr == odd_subarray_ptr,
           "odd-aligned NativeArray<byte> with m_Length>0 was NOT mispatched as deferred list");
    expect_eq(job.observed_normal_len, 4, "odd-aligned NativeArray<byte> length preserved");

    // Regression: a valid NativeArray<byte>.GetSubArray(1, 0) has an odd m_Buffer AND m_Length == 0,
    // with m_AllocatorLabel == Allocator.None (1). Pass an unmapped odd address (0x1001) to prove
    // DeferredArrayPatchScope never dereferences it as an UnsafeList header!
    void* unmapped_odd_subarray = reinterpret_cast<void*>(uintptr_t(0x1001));
    job.normal_items = {unmapped_odd_subarray, 0, 1};  // Allocator.None == 1
    job.observed_normal_ptr = nullptr;
    job.observed_normal_len = -1;
    params.reflection_data = rd_defer;
    schedule_defer(&params, 4, &list_hdr, nullptr, &handle);
    expect(job.observed_normal_ptr == unmapped_odd_subarray,
           "empty odd-aligned NativeArray<byte>.GetSubArray(1,0) was NOT dereferenced or mispatched");
    expect_eq(job.observed_normal_len, 0, "empty odd-aligned NativeArray<byte> length preserved as 0");

    // Regression: ScheduleMode != Run (0) (Schedule / ScheduleByRef / ScheduleParallel) must execute
    // on a copy of the job struct so scalar field writes stay private to the scheduled copy while
    // native-container writes still target shared memory. ScheduleMode == Run (0) executes in-place.
    {
        struct IsolationJob {
            MockNativeArray out_buf;
            int32_t scalar = 0;
        };
        auto iso_exec = +[](void* /*target*/, void* data_ptr, intptr_t /*add*/, intptr_t /*patch*/, void* /*ranges*/,
                            int32_t /*idx*/) {
            auto* j = static_cast<IsolationJob*>(data_ptr);
            j->scalar += 100;
            if (j->out_buf.m_Buffer && j->out_buf.m_Length > 0) {
                static_cast<int32_t*>(j->out_buf.m_Buffer)[0] = j->scalar;
            }
        };
        MockClass iso_cls{"Test", "IsolationJob", nullptr, int32_t(sizeof(IsolationJob)),
                          int32_t(hdr + sizeof(IsolationJob)), true, false, {}};
        iso_cls.fields.push_back(
            {"out_buf", hdr + offsetof(IsolationJob, out_buf), 0, {IL2CPP_TYPE_GENERICINST, &native_array_cls}});
        dom_state.classes.push_back(&iso_cls);

        FakeDn2CppDelegate iso_del{};
        iso_del.method = reinterpret_cast<void*>(iso_exec);
        intptr_t rd_iso = create_rd5(nullptr, reinterpret_cast<Il2CppReflectionType*>(&iso_cls),
                                     reinterpret_cast<Il2CppObject*>(&iso_del), nullptr, nullptr);

        int32_t shared_mem[1] = {0};
        IsolationJob iso_job{{shared_mem, 1, 2}, 42};
        JobScheduleParameters iso_params{};
        iso_params.reflection_data = rd_iso;
        iso_params.job_data_ptr = reinterpret_cast<intptr_t>(&iso_job);

        // 1. ScheduleMode.Single (2) -> caller scalar must remain 42, shared_mem[0] becomes 142.
        iso_params.schedule_mode = 2;
        schedule(&iso_params, &handle);
        expect_eq(iso_job.scalar, 42, "ScheduleMode.Single (ScheduleByRef) does NOT mutate caller scalar");
        expect_eq(shared_mem[0], 142, "ScheduleMode.Single still writes to shared NativeArray memory");

        // 2. ScheduleMode.Parallel (1) -> caller scalar must remain 42, shared_mem[0] becomes 142.
        shared_mem[0] = 0;
        iso_params.schedule_mode = 1;
        schedule(&iso_params, &handle);
        expect_eq(iso_job.scalar, 42, "ScheduleMode.Parallel does NOT mutate caller scalar");
        expect_eq(shared_mem[0], 142, "ScheduleMode.Parallel still writes to shared NativeArray memory");

        // 3. ScheduleMode.Run (0, RunByRef) -> executes in-place, caller scalar becomes 142.
        shared_mem[0] = 0;
        iso_params.schedule_mode = 0;
        schedule(&iso_params, &handle);
        expect_eq(iso_job.scalar, 142, "ScheduleMode.Run (RunByRef) mutates caller scalar in-place");
        expect_eq(shared_mem[0], 142, "ScheduleMode.Run writes to shared NativeArray memory");
    }

    // Regression: distinct wrapperJobType vs userJobType (like IJobFilter / IJobChunk JobWrapper).
    // Scheduled copy must copy the full wrapper struct (not truncate to sizeof(userJobType)),
    // and deferred NativeArray fields inside both the wrapper and nested userJob must patch at
    // their wrapper-relative offsets.
    {
        struct NestedUserJob {
            MockNativeArray user_deferred;
            int32_t user_scalar = 0;
        };
        struct DistinctJobWrapper {
            uint64_t wrapper_header = 0;
            MockNativeArray wrapper_deferred;
            NestedUserJob job_data;
            int32_t wrapper_tail = 0;
        };
        struct WrapperObserve {
            uint64_t saw_header = 0;
            int32_t saw_tail = 0;
            int32_t saw_wrapper_len = -1;
            int32_t saw_user_len = -1;
        };
        static WrapperObserve g_wrap_obs{};
        g_wrap_obs = {};

        auto wrap_exec = +[](void* /*target*/, void* data_ptr, intptr_t /*add*/, intptr_t /*patch*/, void* /*ranges*/,
                             int32_t /*idx*/) {
            auto* w = static_cast<DistinctJobWrapper*>(data_ptr);
            g_wrap_obs.saw_header = w->wrapper_header;
            g_wrap_obs.saw_tail = w->wrapper_tail;
            g_wrap_obs.saw_wrapper_len = w->wrapper_deferred.m_Length;
            g_wrap_obs.saw_user_len = w->job_data.user_deferred.m_Length;
            if (w->wrapper_deferred.m_Buffer && w->wrapper_deferred.m_Length > 0) {
                static_cast<int32_t*>(w->wrapper_deferred.m_Buffer)[0] = 777;
            }
            if (w->job_data.user_deferred.m_Buffer && w->job_data.user_deferred.m_Length > 0) {
                static_cast<int32_t*>(w->job_data.user_deferred.m_Buffer)[0] = 888;
            }
            w->job_data.user_scalar = 999;
            w->wrapper_tail = -1;
        };

        MockClass user_cls{"Test", "NestedUserJob", nullptr, int32_t(sizeof(NestedUserJob)),
                           int32_t(hdr + sizeof(NestedUserJob)), true, false, {}};
        user_cls.fields.push_back({"user_deferred",
                                   hdr + offsetof(NestedUserJob, user_deferred),
                                   0,
                                   {IL2CPP_TYPE_GENERICINST, &native_array_cls}});

        MockClass wrapper_cls{"Test", "DistinctJobWrapper", nullptr, int32_t(sizeof(DistinctJobWrapper)),
                              int32_t(hdr + sizeof(DistinctJobWrapper)), true, false, {}};
        wrapper_cls.fields.push_back({"wrapper_deferred",
                                      hdr + offsetof(DistinctJobWrapper, wrapper_deferred),
                                      0,
                                      {IL2CPP_TYPE_GENERICINST, &native_array_cls}});
        wrapper_cls.fields.push_back({"job_data",
                                      hdr + offsetof(DistinctJobWrapper, job_data),
                                      0,
                                      {IL2CPP_TYPE_VALUETYPE, &user_cls}});

        dom_state.classes.push_back(&user_cls);
        dom_state.classes.push_back(&wrapper_cls);

        FakeDn2CppDelegate wrap_del{};
        wrap_del.method = reinterpret_cast<void*>(wrap_exec);
        intptr_t rd_wrap = create_rd5(reinterpret_cast<Il2CppReflectionType*>(&wrapper_cls),
                                      reinterpret_cast<Il2CppReflectionType*>(&user_cls),
                                      reinterpret_cast<Il2CppObject*>(&wrap_del), nullptr, nullptr);
        expect(rd_wrap != 0, "CreateJobReflectionData with distinct wrapperJobType and userJobType succeeded");

        int32_t wrap_backing[2] = {0, 0};
        int32_t user_backing[3] = {0, 0, 0};
        MockUnsafeList wrap_list{wrap_backing, 2, 4};
        MockUnsafeList user_list{user_backing, 3, 4};
        void* tagged_wrap = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(&wrap_list) | uintptr_t(1));
        void* tagged_user = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(&user_list) | uintptr_t(1));

        DistinctJobWrapper wjob{};
        wjob.wrapper_header = 0xCAFEBABE12345678ULL;
        wjob.wrapper_deferred = {tagged_wrap, 0, 0};
        wjob.job_data.user_deferred = {tagged_user, 0, 0};
        wjob.job_data.user_scalar = 55;
        wjob.wrapper_tail = 12345;

        JobScheduleParameters wparams{};
        wparams.schedule_mode = 2;  // ScheduleMode.Single -> copies full wrapper struct
        wparams.reflection_data = rd_wrap;
        wparams.job_data_ptr = reinterpret_cast<intptr_t>(&wjob);
        schedule(&wparams, &handle);

        expect_eq(g_wrap_obs.saw_header, 0xCAFEBABE12345678ULL, "wrapper scheduled copy preserved wrapper_header");
        expect_eq(g_wrap_obs.saw_tail, 12345, "wrapper scheduled copy did NOT truncate wrapper_tail");
        expect_eq(g_wrap_obs.saw_wrapper_len, 2, "wrapper-level deferred NativeArray patched");
        expect_eq(g_wrap_obs.saw_user_len, 3, "nested userJob deferred NativeArray patched at wrapper-relative offset");
        expect_eq(wrap_backing[0], 777, "wrapper deferred NativeArray wrote to shared memory");
        expect_eq(user_backing[0], 888, "nested userJob deferred NativeArray wrote to shared memory");
        expect_eq(wjob.job_data.user_scalar, 55, "wrapper scheduled copy isolated nested user_scalar");
        expect_eq(wjob.wrapper_tail, 12345, "wrapper scheduled copy isolated wrapper_tail");
        expect(wjob.wrapper_deferred.m_Buffer == tagged_wrap, "caller wrapper_deferred remained tagged");
        expect(wjob.job_data.user_deferred.m_Buffer == tagged_user, "caller user_deferred remained tagged");
    }

    // Regression: unavailable dn2cpp field offsets (SIZE_MAX) and out-of-bounds field offsets
    // must be rejected safely during CreateJobReflectionData without out-of-bounds reads/writes.
    {
        MockClass bad_na_cls{"Unity.Collections", "NativeArray`1", nullptr, int32_t(sizeof(MockNativeArray)),
                             int32_t(hdr + sizeof(MockNativeArray)), true, false, {}};
        bad_na_cls.fields.push_back({"m_Buffer", std::numeric_limits<size_t>::max(), 0, {IL2CPP_TYPE_PTR, nullptr}});
        bad_na_cls.fields.push_back({"m_Length", hdr + offsetof(MockNativeArray, m_Length), 0, {IL2CPP_TYPE_I4, nullptr}});
        bad_na_cls.fields.push_back(
            {"m_AllocatorLabel", hdr + offsetof(MockNativeArray, m_AllocatorLabel), 0, {IL2CPP_TYPE_I4, nullptr}});

        MockClass bad_job_cls{"Test", "MockBadOffsetsJob", nullptr, int32_t(sizeof(MockDeferredJob)),
                              int32_t(hdr + sizeof(MockDeferredJob)), true, false, {}};
        // 1. Unavailable field offset (SIZE_MAX from dn2cpp)
        bad_job_cls.fields.push_back(
            {"unavail", std::numeric_limits<size_t>::max(), 0, {IL2CPP_TYPE_GENERICINST, &native_array_cls}});
        // 2. Out-of-bounds field offset past job struct size
        bad_job_cls.fields.push_back(
            {"oob", hdr + sizeof(MockDeferredJob) + 64, 0, {IL2CPP_TYPE_GENERICINST, &native_array_cls}});
        // 3. Valid field offset but NativeArray itself has unavailable m_Buffer (SIZE_MAX)
        bad_job_cls.fields.push_back(
            {"bad_inner", hdr + offsetof(MockDeferredJob, items), 0, {IL2CPP_TYPE_GENERICINST, &bad_na_cls}});
        // 4. Valid deferred field at normal_items to prove valid siblings still work
        bad_job_cls.fields.push_back({"good_field",
                                      hdr + offsetof(MockDeferredJob, normal_items),
                                      0,
                                      {IL2CPP_TYPE_GENERICINST, &native_array_cls}});

        dom_state.classes.push_back(&bad_na_cls);
        dom_state.classes.push_back(&bad_job_cls);

        intptr_t rd_bad = create_rd5(nullptr, reinterpret_cast<Il2CppReflectionType*>(&bad_job_cls),
                                     reinterpret_cast<Il2CppObject*>(&defer_del), nullptr, nullptr);
        expect(rd_bad != 0, "CreateJobReflectionData ignores SIZE_MAX/OOB field offsets safely");

        MockDeferredJob bad_job{};
        bad_job.items = {tagged_list, 0, 0};         // bad_inner had SIZE_MAX m_Buffer -> not patched
        bad_job.normal_items = {tagged_list, 0, 0};  // good_field is valid -> patched!
        JobScheduleParameters bad_params{};
        bad_params.reflection_data = rd_bad;
        bad_params.job_data_ptr = reinterpret_cast<intptr_t>(&bad_job);
        schedule_defer(&bad_params, 4, &list_hdr, nullptr, &handle);
        expect_eq(bad_job.observed_items_len, 0, "field with SIZE_MAX inner m_Buffer was skipped safely");
        expect_eq(bad_job.observed_normal_len, 8, "valid sibling field still patched when bad fields are skipped");
        expect(bad_job.observed_normal_ptr == grown_backing.data(), "valid sibling field received UnsafeList.Ptr");
    }

    install_mock_reflection_api(nullptr);
}

// --- Legacy Unity 2019-2021 vs Unity 6 layout tests --------------------------------------

struct Legacy2020JobRanges {
    int32_t batch_size;
    int32_t num_jobs;
    int32_t total_iteration_count;
    int32_t num_phases;
    intptr_t start_end_index;
    intptr_t phase_data;
};

struct Legacy2019JobRanges {
    int32_t batch_size;
    int32_t num_jobs;
    int32_t total_iteration_count;
    int32_t num_phases;
    int32_t indices_per_phase;
    intptr_t start_end_index;
    intptr_t phase_data;
};

// Compact 8-byte JobHandle + non-standard JobScheduleParameters offsets (simulates ARMv7 legacy layout on x64).
struct CompactLegacyHandle {
    uint32_t job_group;
    int32_t version;
};
static_assert(sizeof(CompactLegacyHandle) == 8, "compact legacy handle is 8 bytes");

struct CompactLegacyParams {
    CompactLegacyHandle dependency;
    int32_t schedule_mode;
    intptr_t reflection_data;  // offset 16 on x64 (vs 24 in Unity 6!)
    intptr_t job_data_ptr;     // offset 24 on x64 (vs 32 in Unity 6!)
};

struct LegacyExecState {
    int32_t calls = 0;
    int32_t seen_num_phases = -1;
    int32_t seen_total_after = -1;
    intptr_t seen_phase_data = -1;
};

void mock_legacy2020_pfor_execute(void* /*target*/, void* data_ptr, intptr_t /*additional*/, intptr_t /*patch*/,
                                  void* ranges_raw, int32_t job_index) {
    auto* st = static_cast<LegacyExecState*>(data_ptr);
    auto* r = static_cast<const Legacy2020JobRanges*>(ranges_raw);
    st->seen_num_phases = r->num_phases;
    st->seen_phase_data = r->phase_data;
    int32_t begin = 0, end = 0;
    while (g_test_get_work_stealing_range && g_test_get_work_stealing_range(ranges_raw, job_index, &begin, &end)) {
        st->calls += (end - begin);
    }
    st->seen_total_after = r->total_iteration_count;
}

void mock_legacy2019_pfor_execute(void* /*target*/, void* data_ptr, intptr_t /*additional*/, intptr_t /*patch*/,
                                  void* ranges_raw, int32_t job_index) {
    auto* st = static_cast<LegacyExecState*>(data_ptr);
    auto* r = static_cast<const Legacy2019JobRanges*>(ranges_raw);
    st->seen_num_phases = r->num_phases;
    st->seen_phase_data = r->phase_data;
    int32_t begin = 0, end = 0;
    while (g_test_get_work_stealing_range && g_test_get_work_stealing_range(ranges_raw, job_index, &begin, &end)) {
        st->calls += (end - begin);
    }
    st->seen_total_after = r->total_iteration_count;
}

void test_jobs_legacy_vs_unity6_layouts() {
    auto create_rd5 = test_icall<intptr_t (*)(Il2CppReflectionType*, Il2CppReflectionType*, Il2CppObject*,
                                              Il2CppObject*, Il2CppObject*)>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::CreateJobReflectionData(System.Type,System.Type,System.Object,System.Object,System.Object)");
    auto schedule_pfor = test_icall<ScheduleParallelForFn>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::ScheduleParallelFor_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,System.Int32,System.Int32,Unity.Jobs.JobHandle&)");
    auto get_range = test_icall<GetWorkStealingRangeFn>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetWorkStealingRange(Unity.Jobs.LowLevel.Unsafe.JobRanges&,System.Int32,System.Int32&,System.Int32&)");
    auto jh_complete = test_icall<void (*)(void*)>(
        "Unity.Jobs.JobHandle::ScheduleBatchedJobsAndComplete(Unity.Jobs.JobHandle&)");
    auto jh_complete_all = test_icall<void (*)(void*, int32_t)>(
        "Unity.Jobs.JobHandle::ScheduleBatchedJobsAndCompleteAll(System.Void*,System.Int32)");
    auto jh_combine2 = test_icall<void (*)(void*, void*, void*)>(
        "Unity.Jobs.JobHandle::CombineDependenciesInternal2_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)");
    if (!create_rd5 || !schedule_pfor || !get_range || !jh_complete || !jh_complete_all || !jh_combine2) return;

    g_test_get_work_stealing_range = get_range;
    const size_t hdr = 2 * sizeof(void*);

    // --- 1. Legacy Unity 2020-2021 layout (8-byte JobHandle + nested JobScheduleParameters + NumPhases/PhaseData) ---
    {
        MockClass sys_obj{"System", "Object", nullptr, 0, int32_t(hdr), false, false, {}};
        MockClass jh_cls{"Unity.Jobs", "JobHandle", nullptr, int32_t(sizeof(CompactLegacyHandle)),
                         int32_t(hdr + sizeof(CompactLegacyHandle)), true, false, {}};
        MockClass jobs_util{"Unity.Jobs.LowLevel.Unsafe", "JobsUtility", nullptr, 0, int32_t(hdr), false, false, {}};
        MockClass params_cls{"", "JobScheduleParameters", &jobs_util, int32_t(sizeof(CompactLegacyParams)),
                             int32_t(hdr + sizeof(CompactLegacyParams)), true, false, {}};
        params_cls.fields.push_back(
            {"ReflectionData", hdr + offsetof(CompactLegacyParams, reflection_data), 0, {IL2CPP_TYPE_I, nullptr}});
        params_cls.fields.push_back(
            {"JobDataPtr", hdr + offsetof(CompactLegacyParams, job_data_ptr), 0, {IL2CPP_TYPE_I, nullptr}});

        MockClass ranges_cls{"Unity.Jobs.LowLevel.Unsafe", "JobRanges", nullptr, int32_t(sizeof(Legacy2020JobRanges)),
                             int32_t(hdr + sizeof(Legacy2020JobRanges)), true, false, {}};
        ranges_cls.fields.push_back(
            {"BatchSize", hdr + offsetof(Legacy2020JobRanges, batch_size), 0, {IL2CPP_TYPE_I4, nullptr}});
        ranges_cls.fields.push_back(
            {"NumJobs", hdr + offsetof(Legacy2020JobRanges, num_jobs), 0, {IL2CPP_TYPE_I4, nullptr}});
        ranges_cls.fields.push_back({"TotalIterationCount", hdr + offsetof(Legacy2020JobRanges, total_iteration_count),
                                     0, {IL2CPP_TYPE_I4, nullptr}});
        ranges_cls.fields.push_back(
            {"NumPhases", hdr + offsetof(Legacy2020JobRanges, num_phases), 0, {IL2CPP_TYPE_I4, nullptr}});
        ranges_cls.fields.push_back(
            {"StartEndIndex", hdr + offsetof(Legacy2020JobRanges, start_end_index), 0, {IL2CPP_TYPE_I, nullptr}});
        ranges_cls.fields.push_back(
            {"PhaseData", hdr + offsetof(Legacy2020JobRanges, phase_data), 0, {IL2CPP_TYPE_I, nullptr}});

        MockDomainState dom{};
        dom.domain_id = reinterpret_cast<Il2CppDomain*>(uintptr_t(0x2020));
        dom.assembly = reinterpret_cast<Il2CppAssembly*>(uintptr_t(0xA020));
        dom.image = reinterpret_cast<Il2CppImage*>(uintptr_t(0x1020));
        dom.classes = {&sys_obj, &jh_cls, &jobs_util, &params_cls, &ranges_cls};
        install_mock_reflection_api(&dom);

        FakeDn2CppDelegate del{};
        del.method = reinterpret_cast<void*>(&mock_legacy2020_pfor_execute);
        intptr_t rd = create_rd5(nullptr, nullptr, reinterpret_cast<Il2CppObject*>(&del), nullptr, nullptr);

        struct GuardedCompactHandle {
            CompactLegacyHandle h;
            uint64_t canary;
        };
        GuardedCompactHandle out_h{{0xAAAAAAAAu, 7}, 0xDEADBEEFCAFEBABEULL};

        LegacyExecState st{};
        CompactLegacyParams params{{0, 0}, 0, rd, reinterpret_cast<intptr_t>(&st)};
        schedule_pfor(&params, 9, 3, &out_h.h);

        expect_eq(out_h.h.job_group, uint32_t(0), "legacy 8B JobHandle job_group zeroed");
        expect_eq(out_h.h.version, 0, "legacy 8B JobHandle version zeroed");
        expect_eq(out_h.canary, 0xDEADBEEFCAFEBABEULL, "legacy 8B JobHandle write did NOT corrupt adjacent memory");
        expect_eq(st.calls, 9, "legacy 2020 ScheduleParallelFor executed all 9 iterations");
        expect_eq(st.seen_num_phases, 1, "legacy 2020 JobRanges.NumPhases initialized to 1");
        expect_eq(st.seen_phase_data, intptr_t(0), "legacy 2020 JobRanges.PhaseData zeroed");
        expect_eq(st.seen_total_after, 9, "legacy 2020 JobRanges.TotalIterationCount preserved");

        // Verify JobHandle helpers also respect 8-byte JobHandle size without touching trailing canary.
        struct GuardedHandleArray {
            CompactLegacyHandle arr[3];
            uint64_t canary;
        };
        GuardedHandleArray gha{{{1, 1}, {2, 2}, {3, 3}}, 0x1122334455667788ULL};
        jh_complete_all(gha.arr, 3);
        for (int i = 0; i < 3; ++i) {
            expect_eq(gha.arr[i].job_group, uint32_t(0), "legacy CompleteAll zeroed element");
            expect_eq(gha.arr[i].version, 0, "legacy CompleteAll zeroed version");
        }
        expect_eq(gha.canary, 0x1122334455667788ULL, "legacy CompleteAll did NOT corrupt trailing canary");

        out_h = {{0xBBBBBBBBu, 9}, 0x9988776655443322ULL};
        jh_complete(&out_h.h);
        expect_eq(out_h.h.job_group, uint32_t(0), "legacy Complete zeroed handle");
        expect_eq(out_h.canary, 0x9988776655443322ULL, "legacy Complete preserved canary");

        out_h = {{0xCCCCCCCCu, 11}, 0xABCDEF0123456789ULL};
        jh_combine2(&gha.arr[0], &gha.arr[1], &out_h.h);
        expect_eq(out_h.h.job_group, uint32_t(0), "legacy Combine2 zeroed handle");
        expect_eq(out_h.canary, 0xABCDEF0123456789ULL, "legacy Combine2 preserved canary");
    }

    // --- 2. Legacy Unity 2019 JobRanges layout (IndicesPerPhase shifts StartEndIndex to offset 24 on x64) ---
    {
        MockClass sys_obj{"System", "Object", nullptr, 0, int32_t(hdr), false, false, {}};
        MockClass jh_cls{"Unity.Jobs", "JobHandle", nullptr, int32_t(sizeof(JobHandle)),
                         int32_t(hdr + sizeof(JobHandle)), true, false, {}};
        MockClass jobs_util{"Unity.Jobs.LowLevel.Unsafe", "JobsUtility", nullptr, 0, int32_t(hdr), false, false, {}};
        MockClass params_cls{"", "JobScheduleParameters", &jobs_util, int32_t(sizeof(JobScheduleParameters)),
                             int32_t(hdr + sizeof(JobScheduleParameters)), true, false, {}};
        params_cls.fields.push_back(
            {"ReflectionData", hdr + offsetof(JobScheduleParameters, reflection_data), 0, {IL2CPP_TYPE_I, nullptr}});
        params_cls.fields.push_back(
            {"JobDataPtr", hdr + offsetof(JobScheduleParameters, job_data_ptr), 0, {IL2CPP_TYPE_I, nullptr}});

        MockClass ranges_cls{"Unity.Jobs.LowLevel.Unsafe", "JobRanges", nullptr, int32_t(sizeof(Legacy2019JobRanges)),
                             int32_t(hdr + sizeof(Legacy2019JobRanges)), true, false, {}};
        ranges_cls.fields.push_back(
            {"BatchSize", hdr + offsetof(Legacy2019JobRanges, batch_size), 0, {IL2CPP_TYPE_I4, nullptr}});
        ranges_cls.fields.push_back(
            {"NumJobs", hdr + offsetof(Legacy2019JobRanges, num_jobs), 0, {IL2CPP_TYPE_I4, nullptr}});
        ranges_cls.fields.push_back({"TotalIterationCount", hdr + offsetof(Legacy2019JobRanges, total_iteration_count),
                                     0, {IL2CPP_TYPE_I4, nullptr}});
        ranges_cls.fields.push_back(
            {"NumPhases", hdr + offsetof(Legacy2019JobRanges, num_phases), 0, {IL2CPP_TYPE_I4, nullptr}});
        ranges_cls.fields.push_back(
            {"IndicesPerPhase", hdr + offsetof(Legacy2019JobRanges, indices_per_phase), 0, {IL2CPP_TYPE_I4, nullptr}});
        ranges_cls.fields.push_back(
            {"StartEndIndex", hdr + offsetof(Legacy2019JobRanges, start_end_index), 0, {IL2CPP_TYPE_I, nullptr}});
        ranges_cls.fields.push_back(
            {"PhaseData", hdr + offsetof(Legacy2019JobRanges, phase_data), 0, {IL2CPP_TYPE_I, nullptr}});

        MockDomainState dom{};
        dom.domain_id = reinterpret_cast<Il2CppDomain*>(uintptr_t(0x2019));
        dom.assembly = reinterpret_cast<Il2CppAssembly*>(uintptr_t(0xA019));
        dom.image = reinterpret_cast<Il2CppImage*>(uintptr_t(0x1019));
        dom.classes = {&sys_obj, &jh_cls, &jobs_util, &params_cls, &ranges_cls};
        install_mock_reflection_api(&dom);

        FakeDn2CppDelegate del{};
        del.method = reinterpret_cast<void*>(&mock_legacy2019_pfor_execute);
        intptr_t rd = create_rd5(nullptr, nullptr, reinterpret_cast<Il2CppObject*>(&del), nullptr, nullptr);

        LegacyExecState st{};
        JobScheduleParameters params{};
        params.reflection_data = rd;
        params.job_data_ptr = reinterpret_cast<intptr_t>(&st);
        JobHandle h{0xABCDULL, 5};
        schedule_pfor(&params, 15, 5, &h);

        expect_eq(st.calls, 15, "legacy 2019 ScheduleParallelFor executed all 15 iterations");
        expect_eq(st.seen_num_phases, 1, "legacy 2019 JobRanges.NumPhases == 1");
        expect_eq(st.seen_phase_data, intptr_t(0), "legacy 2019 JobRanges.PhaseData == 0");
        expect_eq(st.seen_total_after, 15, "legacy 2019 JobRanges.TotalIterationCount preserved");
        expect_eq(h.job_group, uint64_t(0), "legacy 2019 JobHandle zeroed");
        expect_eq(h.version, 0, "legacy 2019 JobHandle version zeroed");
    }

    // --- 3. Switch back to Unity 6 layout and verify full 16-byte JobHandle zeroing ---
    {
        MockClass sys_obj{"System", "Object", nullptr, 0, int32_t(hdr), false, false, {}};
        MockClass jh_cls{"Unity.Jobs", "JobHandle", nullptr, int32_t(sizeof(JobHandle)),
                         int32_t(hdr + sizeof(JobHandle)), true, false, {}};
        MockClass jobs_util{"Unity.Jobs.LowLevel.Unsafe", "JobsUtility", nullptr, 0, int32_t(hdr), false, false, {}};
        MockClass params_cls{"", "JobScheduleParameters", &jobs_util, int32_t(sizeof(JobScheduleParameters)),
                             int32_t(hdr + sizeof(JobScheduleParameters)), true, false, {}};
        params_cls.fields.push_back(
            {"ReflectionData", hdr + offsetof(JobScheduleParameters, reflection_data), 0, {IL2CPP_TYPE_I, nullptr}});
        params_cls.fields.push_back(
            {"JobDataPtr", hdr + offsetof(JobScheduleParameters, job_data_ptr), 0, {IL2CPP_TYPE_I, nullptr}});

        MockClass ranges_cls{"Unity.Jobs.LowLevel.Unsafe", "JobRanges", nullptr, int32_t(sizeof(JobRanges)),
                             int32_t(hdr + sizeof(JobRanges)), true, false, {}};
        ranges_cls.fields.push_back(
            {"BatchSize", hdr + offsetof(JobRanges, batch_size), 0, {IL2CPP_TYPE_I4, nullptr}});
        ranges_cls.fields.push_back(
            {"NumJobs", hdr + offsetof(JobRanges, num_jobs), 0, {IL2CPP_TYPE_I4, nullptr}});
        ranges_cls.fields.push_back(
            {"TotalIterationCount", hdr + offsetof(JobRanges, total_iteration_count), 0, {IL2CPP_TYPE_I4, nullptr}});
        ranges_cls.fields.push_back(
            {"StartEndIndex", hdr + offsetof(JobRanges, start_end_index), 0, {IL2CPP_TYPE_I, nullptr}});

        MockDomainState dom{};
        dom.domain_id = reinterpret_cast<Il2CppDomain*>(uintptr_t(0x6000));
        dom.assembly = reinterpret_cast<Il2CppAssembly*>(uintptr_t(0xA600));
        dom.image = reinterpret_cast<Il2CppImage*>(uintptr_t(0x1600));
        dom.classes = {&sys_obj, &jh_cls, &jobs_util, &params_cls, &ranges_cls};
        install_mock_reflection_api(&dom);

        JobHandle h{0x123456789ABCDEF0ULL, 42};
        jh_complete(&h);
        expect_eq(h.job_group, uint64_t(0), "Unity 6 JobHandle 8-byte job_group zeroed");
        expect_eq(h.version, 0, "Unity 6 JobHandle version zeroed");
    }

    install_mock_reflection_api(nullptr);
}

}  // namespace

int main() {
    test_burst_shared_memory();
    test_burst_fallbacks_and_logging();
    test_unsafe_utility_helpers();
    test_jobs_get_work_stealing_range();
    test_jobs_and_job_handle();
    test_jobs_deferred_array_patching();
    test_jobs_legacy_vs_unity6_layouts();
    return radical::test::summary("jobs_burst");
}
