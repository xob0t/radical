// Unit tests for BurstCompilerService shared memory, synchronous single-threaded Unity Jobs
// (JobsUtility + JobHandle), and UnsafeUtility MemCpyStride / MemCpyReplicate / Leak helpers.
#include <cstddef>
#include <cstdint>
#include <cstring>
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

    // Distinct keys (even differing in only u64_1 or swapped) return distinct buffers.
    Hash128 key_b{0x1122334455667788ULL, 0x99aabbccddeeff01ULL};
    Hash128 key_c{0x99aabbccddeeff00ULL, 0x1122334455667788ULL};
    void* pb = get_shared(&key_b, 32, 32);
    void* pc = get_shared(&key_c, 16, 16);
    expect(pb != nullptr && pb != p1, "distinct key_b returns distinct buffer");
    expect(pc != nullptr && pc != p1 && pc != pb, "swapped key_c returns distinct buffer");
    expect_eq(reinterpret_cast<uintptr_t>(pb) % 32u, uintptr_t(0), "key_b 32-byte aligned");
    expect_eq(reinterpret_cast<uintptr_t>(pc) % 16u, uintptr_t(0), "key_c 16-byte aligned");

    // Alignment edge cases: 0 (default), 256, non-power-of-two (24 -> 32), and size_of == 0.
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

        // Contiguous fast path (stride == elementSize).
        uint32_t csrc[5] = {1, 2, 3, 4, 5};
        uint32_t cdst[5] = {};
        memcpy_stride(cdst, 4, csrc, 4, 4, 5);
        for (int i = 0; i < 5; ++i) expect_eq(cdst[i], csrc[i], "MemCpyStride contiguous copy");

        // Benign edge cases: count <= 0, elementSize <= 0, null pointers.
        uint32_t sentinel = 0x12345678u;
        memcpy_stride(&sentinel, 4, csrc, 4, 4, 0);
        memcpy_stride(&sentinel, 4, csrc, 4, 4, -3);
        memcpy_stride(&sentinel, 4, csrc, 4, 0, 1);
        memcpy_stride(nullptr, 4, csrc, 4, 4, 1);
        memcpy_stride(&sentinel, 4, nullptr, 4, 4, 1);
        expect_eq(sentinel, 0x12345678u, "MemCpyStride ignores invalid/empty calls");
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

        // 1-byte fast path.
        uint8_t b = 0x3C;
        uint8_t bout[9];
        std::memset(bout, 0x99, sizeof(bout));
        memcpy_replicate(bout, &b, 1, 8);
        for (int i = 0; i < 8; ++i) expect_eq(bout[i], uint8_t(0x3C), "MemCpyReplicate 1-byte fast path");
        expect_eq(bout[8], uint8_t(0x99), "MemCpyReplicate 1-byte preserves trailing canary");

        // Benign edge cases.
        memcpy_replicate(bout, &b, 1, 0);
        memcpy_replicate(bout, &b, 0, 4);
        memcpy_replicate(nullptr, &b, 1, 4);
        memcpy_replicate(bout, nullptr, 1, 4);
        expect_eq(bout[8], uint8_t(0x99), "MemCpyReplicate ignores invalid/empty calls");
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
        log_error(&msg, &file, 77);
        ManagedSpanWrapper empty{nullptr, 0};
        log_error(&empty, &empty, 0);
        expect(true, "UnsafeUtility::LogError_Injected handles valid and empty spans");
    }
}

// --- JobsUtility & JobHandle tests -------------------------------------------------------

using GetWorkStealingRangeFn = bool (*)(JobRanges*, int32_t, int32_t*, int32_t*);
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
};

GetWorkStealingRangeFn g_test_get_work_stealing_range = nullptr;
IsExecutingJobFn g_test_is_executing_job = nullptr;

void mock_single_job_execute(void* /*target*/, void* data_ptr, intptr_t /*additional*/, intptr_t /*patch*/,
                             JobRanges* /*ranges*/, int32_t job_index) {
    auto* job = static_cast<SimpleJobData*>(data_ptr);
    job->output = job->input * 3 + 1;
    job->saw_executing = g_test_is_executing_job ? g_test_is_executing_job() : false;
    job->seen_job_index = job_index;
}

void mock_parallel_job_execute(void* /*target*/, void* data_ptr, intptr_t /*additional*/, intptr_t /*patch*/,
                               JobRanges* ranges, int32_t job_index) {
    auto* job = static_cast<ParallelJobData*>(data_ptr);
    if (g_test_is_executing_job && g_test_is_executing_job()) job->saw_executing = true;
    int32_t begin = 0, end = 0;
    while (g_test_get_work_stealing_range && g_test_get_work_stealing_range(ranges, job_index, &begin, &end)) {
        for (int32_t i = begin; i < end; ++i) {
            job->results[i] = i * 10 + 5;
            ++job->calls;
        }
    }
}

int g_mock_il2cpp_invoke_calls = 0;

Il2CppObject* mock_il2cpp_runtime_invoke(const MethodInfo* /*method*/, void* /*obj*/, void** params,
                                         Il2CppException** exc) {
    if (exc) *exc = nullptr;
    ++g_mock_il2cpp_invoke_calls;
    auto* job = static_cast<SimpleJobData*>(params[0]);
    auto* job_index = static_cast<int32_t*>(params[4]);
    job->output = job->input + 100;
    job->saw_executing = g_test_is_executing_job ? g_test_is_executing_job() : false;
    job->seen_job_index = *job_index;
    return nullptr;
}

void test_jobs_get_work_stealing_range() {
    auto get_range = test_icall<GetWorkStealingRangeFn>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetWorkStealingRange(Unity.Jobs.LowLevel.Unsafe.JobRanges&,System.Int32,System.Int32&,System.Int32&)");
    if (!get_range) return;

    JobRanges ranges{16, 1, 42, 0};
    int32_t begin = -1, end = -1;
    expect(get_range(&ranges, 0, &begin, &end), "GetWorkStealingRange first call returns true");
    expect_eq(begin, 0, "GetWorkStealingRange begin == 0");
    expect_eq(end, 42, "GetWorkStealingRange end == totalIterationCount");

    expect(!get_range(&ranges, 0, &begin, &end), "GetWorkStealingRange second call returns false");
    expect_eq(begin, 0, "GetWorkStealingRange exhausted begin == 0");
    expect_eq(end, 0, "GetWorkStealingRange exhausted end == 0");

    expect(!get_range(&ranges, 0, &begin, &end), "GetWorkStealingRange third call returns false");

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
    auto schedule = test_icall<void (*)(JobScheduleParameters*, JobHandle*)>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::Schedule_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,Unity.Jobs.JobHandle&)");
    auto schedule_pfor = test_icall<void (*)(JobScheduleParameters*, int32_t, int32_t, JobHandle*)>(
        "Unity.Jobs.LowLevel.Unsafe.JobsUtility::ScheduleParallelFor_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,System.Int32,System.Int32,Unity.Jobs.JobHandle&)");
    auto schedule_defer = test_icall<void (*)(JobScheduleParameters*, int32_t, void*, void*, JobHandle*)>(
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

    auto jh_complete = test_icall<void (*)(JobHandle*)>(
        "Unity.Jobs.JobHandle::ScheduleBatchedJobsAndComplete(Unity.Jobs.JobHandle&)");
    auto jh_schedule_batched = test_icall<void (*)()>(
        "Unity.Jobs.JobHandle::ScheduleBatchedJobs()");
    auto jh_is_completed = test_icall<bool (*)(JobHandle*)>(
        "Unity.Jobs.JobHandle::ScheduleBatchedJobsAndIsCompleted(Unity.Jobs.JobHandle&)");
    auto jh_complete_all = test_icall<void (*)(void*, int32_t)>(
        "Unity.Jobs.JobHandle::ScheduleBatchedJobsAndCompleteAll(System.Void*,System.Int32)");
    auto jh_combine2 = test_icall<void (*)(JobHandle*, JobHandle*, JobHandle*)>(
        "Unity.Jobs.JobHandle::CombineDependenciesInternal2_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)");
    auto jh_combine3 = test_icall<void (*)(JobHandle*, JobHandle*, JobHandle*, JobHandle*)>(
        "Unity.Jobs.JobHandle::CombineDependenciesInternal3_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)");
    auto jh_combine_ptr = test_icall<void (*)(void*, int32_t, JobHandle*)>(
        "Unity.Jobs.JobHandle::CombineDependenciesInternalPtr_Injected(System.Void*,System.Int32,Unity.Jobs.JobHandle&)");
    auto jh_check_fence = test_icall<bool (*)(JobHandle*, JobHandle*)>(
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

    // 2. IJobParallelFor via ScheduleParallelFor_Injected.
    FakeDn2CppDelegate pfor_del{};
    pfor_del.method = reinterpret_cast<void*>(&mock_parallel_job_execute);
    intptr_t rd_pfor = create_rd6(nullptr, nullptr, 1, reinterpret_cast<Il2CppObject*>(&pfor_del), nullptr, nullptr);
    expect(rd_pfor != 0, "CreateJobReflectionData (6-arg) returns non-zero handle");

    std::vector<int32_t> results(12, -1);
    ParallelJobData pdata{results.data(), 0, false};
    JobScheduleParameters pparams{};
    pparams.reflection_data = rd_pfor;
    pparams.job_data_ptr = reinterpret_cast<intptr_t>(&pdata);
    JobHandle phandle{0xBEEFULL, 5};
    schedule_pfor(&pparams, 12, 4, &phandle);
    expect_eq(pdata.calls, 12, "ScheduleParallelFor_Injected executed all 12 iterations");
    expect(pdata.saw_executing, "IsExecutingJob was true during ScheduleParallelFor_Injected");
    expect(!is_executing(), "IsExecutingJob restored to false after ScheduleParallelFor_Injected");
    expect_eq(phandle.job_group, uint64_t(0), "ScheduleParallelFor_Injected outputs completed handle");
    for (int i = 0; i < 12; ++i) expect_eq(results[size_t(i)], i * 10 + 5, "ParallelFor element result");

    // arrayLength == 0 should execute 0 iterations.
    pdata.calls = 0;
    schedule_pfor(&pparams, 0, 4, &phandle);
    expect_eq(pdata.calls, 0, "ScheduleParallelFor_Injected(0) executes 0 iterations");

    // 3. ScheduleParallelForDeferArraySize_Injected reads length at offset sizeof(void*).
    struct MockUnsafeListHeader {
        void* ptr;
        int32_t length;
    };
    std::vector<int32_t> dresults(6, -1);
    ParallelJobData ddata{dresults.data(), 0, false};
    JobScheduleParameters dparams{};
    dparams.reflection_data = rd_pfor;
    dparams.job_data_ptr = reinterpret_cast<intptr_t>(&ddata);
    MockUnsafeListHeader list_hdr{nullptr, 6};
    JobHandle dhandle{77, 3};
    schedule_defer(&dparams, 2, &list_hdr, nullptr, &dhandle);
    expect_eq(ddata.calls, 6, "ScheduleParallelForDeferArraySize_Injected executed all 6 iterations");
    expect_eq(dhandle.job_group, uint64_t(0), "ScheduleParallelForDeferArraySize_Injected outputs completed handle");
    for (int i = 0; i < 6; ++i) expect_eq(dresults[size_t(i)], i * 10 + 5, "ParallelForDefer element result");

    // 4. IL2CPP fallback path (il2cpp_array_data_ptr == nullptr -> il2cpp_runtime_invoke).
    il2cpp::il2cpp_array_data_ptr = nullptr;
    il2cpp::il2cpp_object_get_class = [](Il2CppObject*) -> Il2CppClass* {
        return reinterpret_cast<Il2CppClass*>(uintptr_t(0x4000));
    };
    il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass*, const char*, int argc) -> const MethodInfo* {
        return argc == 5 ? reinterpret_cast<const MethodInfo*>(uintptr_t(0x5000)) : nullptr;
    };
    il2cpp::il2cpp_runtime_invoke = &mock_il2cpp_runtime_invoke;
    g_mock_il2cpp_invoke_calls = 0;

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

    // 5. JobHandle helpers.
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

}  // namespace

int main() {
    test_burst_shared_memory();
    test_burst_fallbacks_and_logging();
    test_unsafe_utility_helpers();
    test_jobs_get_work_stealing_range();
    test_jobs_and_job_handle();
    return radical::test::summary("jobs_burst");
}
