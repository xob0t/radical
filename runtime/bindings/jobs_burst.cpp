// Icalls for Unity Burst shared memory (BurstCompilerService), synchronous single-threaded
// Unity Jobs (JobsUtility, JobHandle), and additional UnsafeUtility memory/leak helpers.
//
// Generic engine bindings shared identically across PC, Linux, Switch, and PS Vita.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "core/mutex.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

using namespace radical;
using managed::ManagedSpanWrapper;

namespace {

// --- UnityEngine.Hash128 -----------------------------------------------------------------

struct Hash128 {
    uint64_t u64_0;
    uint64_t u64_1;
};
static_assert(sizeof(Hash128) == 16, "UnityEngine.Hash128 layout");

struct Hash128Key {
    uint64_t u64_0 = 0;
    uint64_t u64_1 = 0;

    bool operator==(const Hash128Key& o) const noexcept { return u64_0 == o.u64_0 && u64_1 == o.u64_1; }
};

struct Hash128KeyHash {
    size_t operator()(const Hash128Key& k) const noexcept {
        uint64_t h = k.u64_0 ^ (k.u64_1 + 0x9e3779b97f4a7c15ULL + (k.u64_0 << 6) + (k.u64_0 >> 2));
        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33;
        return static_cast<size_t>(h);
    }
};

// --- BurstCompilerService shared memory --------------------------------------------------

constexpr size_t kMaxBurstAlignment = size_t(1) << 20;  // 1 MiB cap

size_t normalize_alignment(uint32_t requested) {
    size_t align = requested == 0 ? alignof(std::max_align_t) : size_t(requested);
    if (align < sizeof(void*)) align = sizeof(void*);
    if (align > kMaxBurstAlignment) align = kMaxBurstAlignment;
    // Round up to next power of two if needed.
    if ((align & (align - 1u)) != 0u) {
        size_t pow2 = sizeof(void*);
        while (pow2 < align && pow2 < kMaxBurstAlignment) pow2 <<= 1;
        align = pow2;
    }
    return align;
}

struct SharedMemoryBlock {
    void* raw = nullptr;
    void* aligned = nullptr;
    size_t size = 0;

    SharedMemoryBlock() = default;
    SharedMemoryBlock(void* r, void* a, size_t s) : raw(r), aligned(a), size(s) {}
    ~SharedMemoryBlock() {
        if (raw) std::free(raw);
    }
    SharedMemoryBlock(const SharedMemoryBlock&) = delete;
    SharedMemoryBlock& operator=(const SharedMemoryBlock&) = delete;
    SharedMemoryBlock(SharedMemoryBlock&& o) noexcept : raw(o.raw), aligned(o.aligned), size(o.size) {
        o.raw = nullptr;
        o.aligned = nullptr;
        o.size = 0;
    }
    SharedMemoryBlock& operator=(SharedMemoryBlock&& o) noexcept {
        if (this != &o) {
            if (raw) std::free(raw);
            raw = o.raw;
            aligned = o.aligned;
            size = o.size;
            o.raw = nullptr;
            o.aligned = nullptr;
            o.size = 0;
        }
        return *this;
    }
};

platform::Mutex g_burst_shared_memory_mutex;
std::unordered_map<Hash128Key, SharedMemoryBlock, Hash128KeyHash> g_burst_shared_memory;

void* burst_get_or_create_shared_memory_impl(const Hash128* key, uint32_t size_of, uint32_t alignment) {
    if (!key) return nullptr;
    const Hash128Key map_key{key->u64_0, key->u64_1};
    std::lock_guard<platform::Mutex> lock(g_burst_shared_memory_mutex);
    if (auto it = g_burst_shared_memory.find(map_key); it != g_burst_shared_memory.end()) {
        return it->second.aligned;
    }

    const size_t align = normalize_alignment(alignment);
    const size_t payload = size_of > 0 ? size_t(size_of) : size_t(1);
    const size_t max_size = std::numeric_limits<size_t>::max();
    if (align > max_size || payload > max_size - align) return nullptr;

    void* raw = std::malloc(payload + align);
    if (!raw) return nullptr;
    const uintptr_t base = reinterpret_cast<uintptr_t>(raw);
    const uintptr_t aligned_addr = (base + (align - 1u)) & ~(align - 1u);
    void* aligned = reinterpret_cast<void*>(aligned_addr);
    std::memset(aligned, 0, payload);
    g_burst_shared_memory.emplace(map_key, SharedMemoryBlock(raw, aligned, payload));
    return aligned;
}

// Unity.Burst.LowLevel.BurstCompilerService.BurstLogType: Info = 0, Warning = 1, Error = 2.
void burst_log_impl(int32_t log_type, const uint8_t* message, const uint8_t* filename, int32_t line_number) {
    if (!message) return;
    const char* msg = reinterpret_cast<const char*>(message);
    const char* file = filename ? reinterpret_cast<const char*>(filename) : "";
    if (*file) {
        if (log_type == 2) RERROR("burst", "%s:%d: %s", file, line_number, msg);
        else if (log_type == 1) RWARN("burst", "%s:%d: %s", file, line_number, msg);
        else RLOG("burst", "%s:%d: %s", file, line_number, msg);
    } else {
        if (log_type == 2) RERROR("burst", "%s", msg);
        else if (log_type == 1) RWARN("burst", "%s", msg);
        else RLOG("burst", "%s", msg);
    }
}

// --- Unity.Jobs structs & synchronous execution ------------------------------------------

// Unity.Jobs.JobHandle (LayoutKind.Sequential).
struct JobHandle {
    uint64_t job_group;
    int32_t version;
};
static_assert(offsetof(JobHandle, job_group) == 0, "JobHandle.jobGroup offset");
static_assert(offsetof(JobHandle, version) == 8, "JobHandle.version offset");
static_assert(sizeof(JobHandle) == 16, "JobHandle size");

// Unity.Jobs.LowLevel.Unsafe.JobRanges (LayoutKind.Sequential).
struct JobRanges {
    int32_t batch_size;
    int32_t num_jobs;
    int32_t total_iteration_count;
    intptr_t start_end_index;
};
static_assert(offsetof(JobRanges, batch_size) == 0, "JobRanges.BatchSize offset");
static_assert(offsetof(JobRanges, num_jobs) == 4, "JobRanges.NumJobs offset");
static_assert(offsetof(JobRanges, total_iteration_count) == 8, "JobRanges.TotalIterationCount offset");
static_assert(sizeof(JobRanges) == (sizeof(intptr_t) == 8 ? 24 : 16), "JobRanges size");

// Unity.Jobs.LowLevel.Unsafe.JobsUtility.JobScheduleParameters (LayoutKind.Sequential).
struct JobScheduleParameters {
    JobHandle dependency;
    int32_t schedule_mode;
    intptr_t reflection_data;
    intptr_t job_data_ptr;
};
static_assert(offsetof(JobScheduleParameters, dependency) == 0, "JobScheduleParameters.Dependency offset");
static_assert(offsetof(JobScheduleParameters, schedule_mode) == 16, "JobScheduleParameters.ScheduleMode offset");
static_assert(sizeof(JobScheduleParameters) == (sizeof(intptr_t) == 8 ? 40 : 28), "JobScheduleParameters size");

struct JobReflectionData {
    Il2CppReflectionType* wrapper_job_type = nullptr;
    Il2CppReflectionType* user_job_type = nullptr;
    Il2CppObject* managed_job_function0 = nullptr;
    Il2CppGCHandle gc_handle0 = nullptr;
    const MethodInfo* invoke_method = nullptr;  // IL2CPP: ExecuteJobFunction.Invoke (5 params)
    bool is_dn2cpp = false;

    ~JobReflectionData() {
        if (gc_handle0 && il2cpp::il2cpp_gchandle_free) {
            il2cpp::il2cpp_gchandle_free(gc_handle0);
            gc_handle0 = nullptr;
        }
    }
};

platform::Mutex g_job_reflection_mutex;
std::vector<std::unique_ptr<JobReflectionData>> g_job_reflection_pool;

thread_local int g_executing_job_depth = 0;

struct ExecutingJobScope {
    ExecutingJobScope() noexcept { ++g_executing_job_depth; }
    ~ExecutingJobScope() noexcept { --g_executing_job_depth; }
    ExecutingJobScope(const ExecutingJobScope&) = delete;
    ExecutingJobScope& operator=(const ExecutingJobScope&) = delete;
};

intptr_t create_job_reflection_data_impl(Il2CppReflectionType* wrapper_job_type, Il2CppReflectionType* user_job_type,
                                         Il2CppObject* managed_job_function0) {
    auto data = std::make_unique<JobReflectionData>();
    data->wrapper_job_type = wrapper_job_type;
    data->user_job_type = user_job_type;
    data->managed_job_function0 = managed_job_function0;
    data->is_dn2cpp = (il2cpp::il2cpp_array_data_ptr != nullptr);
    if (managed_job_function0) {
        if (il2cpp::il2cpp_gchandle_new) {
            data->gc_handle0 = il2cpp::il2cpp_gchandle_new(managed_job_function0, false);
        }
        if (!data->is_dn2cpp && il2cpp::il2cpp_object_get_class && il2cpp::il2cpp_class_get_method_from_name) {
            Il2CppClass* del_class = il2cpp::il2cpp_object_get_class(managed_job_function0);
            if (del_class) {
                data->invoke_method = il2cpp::il2cpp_class_get_method_from_name(del_class, "Invoke", 5);
            }
        }
    }
    JobReflectionData* raw = data.get();
    {
        std::lock_guard<platform::Mutex> lock(g_job_reflection_mutex);
        g_job_reflection_pool.push_back(std::move(data));
    }
    return reinterpret_cast<intptr_t>(raw);
}

void execute_job_sync(const JobScheduleParameters* parameters, intptr_t additional_ptr, intptr_t buffer_range_patch_data,
                      int32_t total_iteration_count, int32_t batch_size) {
    if (!parameters || parameters->reflection_data == 0) return;
    auto* data = reinterpret_cast<const JobReflectionData*>(parameters->reflection_data);
    Il2CppObject* del = (data->gc_handle0 && il2cpp::il2cpp_gchandle_get_target)
                            ? il2cpp::il2cpp_gchandle_get_target(data->gc_handle0)
                            : data->managed_job_function0;
    if (!del) return;

    int32_t start_end[2] = {0, total_iteration_count};
    JobRanges ranges{};
    ranges.batch_size = batch_size > 0 ? batch_size : 1;
    ranges.num_jobs = 1;
    ranges.total_iteration_count = total_iteration_count;
    ranges.start_end_index = reinterpret_cast<intptr_t>(start_end);

    void* job_data_ptr = reinterpret_cast<void*>(parameters->job_data_ptr);
    int32_t job_index = 0;

    ExecutingJobScope exec_scope;
    if (data->is_dn2cpp) {
        managed::invoke_dn2cpp_delegate(del, "JobsUtility.Execute", job_data_ptr, additional_ptr,
                                        buffer_range_patch_data, &ranges, job_index);
    } else if (data->invoke_method && il2cpp::il2cpp_runtime_invoke) {
        void* args[5] = {
            job_data_ptr,             // ref T data (byref)
            &additional_ptr,          // IntPtr additionalPtr
            &buffer_range_patch_data, // IntPtr bufferRangePatchData
            &ranges,                  // ref JobRanges ranges (byref)
            &job_index,               // int jobIndex
        };
        managed::invoke(data->invoke_method, del, args, "JobsUtility.Execute");
    }
}

// NativeLeakDetectionMode: Disabled = 1, Enabled = 2, EnabledWithStackTrace = 3.
std::atomic<int32_t> g_leak_detection_mode{1};

}  // namespace

// --- Unity.Burst.LowLevel.BurstCompilerService -------------------------------------------

RADICAL_ICALL(
    "Unity.Burst.LowLevel.BurstCompilerService::GetOrCreateSharedMemory(UnityEngine.Hash128&,System.UInt32,System.UInt32)",
    void*, burst_get_or_create_shared_memory, (Hash128* key, uint32_t size_of, uint32_t alignment)) {
    return burst_get_or_create_shared_memory_impl(key, size_of, alignment);
}

RADICAL_ICALL(
    "Unity.Burst.LowLevel.BurstCompilerService::CompileAsyncDelegateMethod_Injected(System.Object,UnityEngine.Bindings.ManagedSpanWrapper&)",
    int32_t, burst_compile_async_delegate_method_injected,
    (Il2CppObject* /*delegate_method*/, ManagedSpanWrapper* /*compiler_options*/)) {
    return 0;
}

RADICAL_ICALL("Unity.Burst.LowLevel.BurstCompilerService::CompileAsyncDelegateMethod(System.Object,System.String)",
              int32_t, burst_compile_async_delegate_method,
              (Il2CppObject* /*delegate_method*/, Il2CppString* /*compiler_options*/)) {
    return 0;
}

RADICAL_ICALL("Unity.Burst.LowLevel.BurstCompilerService::GetAsyncCompiledAsyncDelegateMethod(System.Int32)", void*,
              burst_get_async_compiled_async_delegate_method, (int32_t /*user_id*/)) {
    return nullptr;
}

RADICAL_ICALL(
    "Unity.Burst.LowLevel.BurstCompilerService::Log(System.Void*,Unity.Burst.LowLevel.BurstCompilerService/BurstLogType,System.Byte*,System.Byte*,System.Int32)",
    void, burst_log,
    (void* /*user_data*/, int32_t log_type, const uint8_t* message, const uint8_t* filename, int32_t line_number)) {
    burst_log_impl(log_type, message, filename, line_number);
}

RADICAL_ICALL(
    "Unity.Burst.LowLevel.BurstCompilerService::RuntimeLog(System.Void*,Unity.Burst.LowLevel.BurstCompilerService/BurstLogType,System.Byte*,System.Byte*,System.Int32)",
    void, burst_runtime_log,
    (void* /*user_data*/, int32_t log_type, const uint8_t* message, const uint8_t* filename, int32_t line_number)) {
    burst_log_impl(log_type, message, filename, line_number);
}

RADICAL_ICALL(
    "Unity.Burst.LowLevel.BurstCompilerService::LoadBurstLibrary_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
    bool, burst_load_burst_library_injected, (ManagedSpanWrapper* /*full_path*/)) {
    return false;
}

RADICAL_ICALL(
    "Unity.Burst.LowLevel.BurstCompilerService::InitializeInternal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,Unity.Burst.LowLevel.BurstCompilerService/ExtractCompilerFlags,UnityEngine.Bindings.ManagedSpanWrapper&)",
    void, burst_initialize_internal_injected,
    (ManagedSpanWrapper* /*path*/, Il2CppObject* /*extract_compiler_flags*/, ManagedSpanWrapper* ret)) {
    if (ret) managed::set_out_string(ret, "");
}

RADICAL_ICALL(
    "Unity.Burst.LowLevel.BurstCompilerService::GetDisassembly_Injected(System.Reflection.MethodInfo,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&)",
    void, burst_get_disassembly_injected,
    (Il2CppObject* /*method*/, ManagedSpanWrapper* /*compiler_options*/, ManagedSpanWrapper* ret)) {
    if (ret) managed::set_out_string(ret, "");
}

RADICAL_ICALL(
    "Unity.Burst.LowLevel.BurstCompilerService::GetMethodSignature_Injected(System.Reflection.MethodInfo,UnityEngine.Bindings.ManagedSpanWrapper&)",
    void, burst_get_method_signature_injected, (Il2CppObject* /*method*/, ManagedSpanWrapper* ret)) {
    if (ret) managed::set_out_string(ret, "");
}

// --- Unity.Jobs.LowLevel.Unsafe.JobsUtility ----------------------------------------------

RADICAL_ICALL(
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::CreateJobReflectionData(System.Type,System.Type,System.Object,System.Object,System.Object)",
    intptr_t, jobs_create_job_reflection_data_5,
    (Il2CppReflectionType* wrapper_job_type, Il2CppReflectionType* user_job_type, Il2CppObject* managed_job_function0,
     Il2CppObject* /*managed_job_function1*/, Il2CppObject* /*managed_job_function2*/)) {
    return create_job_reflection_data_impl(wrapper_job_type, user_job_type, managed_job_function0);
}

// Unity 2020/2021 overload with JobType enum before managedJobFunction0.
RADICAL_ICALL(
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::CreateJobReflectionData(System.Type,System.Type,Unity.Jobs.LowLevel.Unsafe.JobType,System.Object,System.Object,System.Object)",
    intptr_t, jobs_create_job_reflection_data_6,
    (Il2CppReflectionType* wrapper_job_type, Il2CppReflectionType* user_job_type, int32_t /*job_type*/,
     Il2CppObject* managed_job_function0, Il2CppObject* /*managed_job_function1*/,
     Il2CppObject* /*managed_job_function2*/)) {
    return create_job_reflection_data_impl(wrapper_job_type, user_job_type, managed_job_function0);
}

RADICAL_ICALL(
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::Schedule_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,Unity.Jobs.JobHandle&)",
    void, jobs_schedule_injected, (JobScheduleParameters* parameters, JobHandle* ret)) {
    if (ret) *ret = JobHandle{0, 0};
    execute_job_sync(parameters, 0, 0, 1, 1);
}

RADICAL_ICALL(
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::ScheduleParallelFor_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,System.Int32,System.Int32,Unity.Jobs.JobHandle&)",
    void, jobs_schedule_parallel_for_injected,
    (JobScheduleParameters* parameters, int32_t array_length, int32_t inner_loop_batch_count, JobHandle* ret)) {
    if (ret) *ret = JobHandle{0, 0};
    if (array_length <= 0) return;
    execute_job_sync(parameters, 0, 0, array_length, inner_loop_batch_count);
}

RADICAL_ICALL(
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::ScheduleParallelForDeferArraySize_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,System.Int32,System.Void*,System.Void*,Unity.Jobs.JobHandle&)",
    void, jobs_schedule_parallel_for_defer_array_size_injected,
    (JobScheduleParameters* parameters, int32_t inner_loop_batch_count, void* list_data,
     void* /*list_data_atomic_safety_handle*/, JobHandle* ret)) {
    if (ret) *ret = JobHandle{0, 0};
    if (!list_data) return;
    // Both NativeList (UnsafeList<T>*) and int* forEachCount overloads pass a pointer with the
    // int32 length at offset sizeof(void*) (immediately after UnsafeList.Ptr).
    int32_t array_length = 0;
    std::memcpy(&array_length, static_cast<const uint8_t*>(list_data) + sizeof(void*), sizeof(int32_t));
    if (array_length <= 0) return;
    execute_job_sync(parameters, 0, 0, array_length, inner_loop_batch_count);
}

RADICAL_ICALL(
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetWorkStealingRange(Unity.Jobs.LowLevel.Unsafe.JobRanges&,System.Int32,System.Int32&,System.Int32&)",
    bool, jobs_get_work_stealing_range,
    (JobRanges* ranges, int32_t /*job_index*/, int32_t* begin_index, int32_t* end_index)) {
    if (!ranges || ranges->total_iteration_count <= 0) {
        if (begin_index) *begin_index = 0;
        if (end_index) *end_index = 0;
        return false;
    }
    if (begin_index) *begin_index = 0;
    if (end_index) *end_index = ranges->total_iteration_count;
    ranges->total_iteration_count = 0;
    return true;
}

RADICAL_ICALL("Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_ThreadIndexCount()", int32_t,
              jobs_get_thread_index_count, ()) {
    return 1;
}

RADICAL_ICALL("Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_ThreadIndex()", int32_t, jobs_get_thread_index, ()) {
    return 0;
}

RADICAL_ICALL("Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_IsExecutingJob()", bool, jobs_get_is_executing_job, ()) {
    return g_executing_job_depth > 0;
}

RADICAL_ICALL("Unity.Jobs.LowLevel.Unsafe.JobsUtility::set_JobCompilerEnabled(System.Boolean)", void,
              jobs_set_job_compiler_enabled, (bool /*enabled*/)) {}

RADICAL_ICALL("Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_JobCompilerEnabled()", bool,
              jobs_get_job_compiler_enabled, ()) {
    return false;
}

RADICAL_ICALL("Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_JobWorkerMaximumCount()", int32_t,
              jobs_get_job_worker_maximum_count, ()) {
    return 1;
}

RADICAL_ICALL("Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetJobQueueWorkerThreadCount()", int32_t,
              jobs_get_job_queue_worker_thread_count, ()) {
    return 0;
}

RADICAL_ICALL("Unity.Jobs.LowLevel.Unsafe.JobsUtility::SetJobQueueMaximumActiveThreadCount(System.Int32)", void,
              jobs_set_job_queue_maximum_active_thread_count, (int32_t /*count*/)) {}

RADICAL_ICALL("Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetJobBatchingEnabled()", bool,
              jobs_get_job_batching_enabled, ()) {
    return false;
}

// --- Unity.Jobs.JobHandle ----------------------------------------------------------------

RADICAL_ICALL("Unity.Jobs.JobHandle::ScheduleBatchedJobsAndComplete(Unity.Jobs.JobHandle&)", void,
              job_handle_schedule_batched_jobs_and_complete, (JobHandle* job)) {
    if (job) *job = JobHandle{0, 0};
}

RADICAL_ICALL("Unity.Jobs.JobHandle::ScheduleBatchedJobs()", void, job_handle_schedule_batched_jobs, ()) {}

RADICAL_ICALL("Unity.Jobs.JobHandle::ScheduleBatchedJobsAndIsCompleted(Unity.Jobs.JobHandle&)", bool,
              job_handle_schedule_batched_jobs_and_is_completed, (JobHandle* /*job*/)) {
    return true;
}

RADICAL_ICALL("Unity.Jobs.JobHandle::ScheduleBatchedJobsAndCompleteAll(System.Void*,System.Int32)", void,
              job_handle_schedule_batched_jobs_and_complete_all, (void* jobs, int32_t count)) {
    if (!jobs || count <= 0) return;
    auto* handles = static_cast<JobHandle*>(jobs);
    for (int32_t i = 0; i < count; ++i) handles[i] = JobHandle{0, 0};
}

RADICAL_ICALL(
    "Unity.Jobs.JobHandle::CombineDependenciesInternal2_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)",
    void, job_handle_combine_dependencies_2_injected,
    (JobHandle* /*job0*/, JobHandle* /*job1*/, JobHandle* ret)) {
    if (ret) *ret = JobHandle{0, 0};
}

RADICAL_ICALL(
    "Unity.Jobs.JobHandle::CombineDependenciesInternal3_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)",
    void, job_handle_combine_dependencies_3_injected,
    (JobHandle* /*job0*/, JobHandle* /*job1*/, JobHandle* /*job2*/, JobHandle* ret)) {
    if (ret) *ret = JobHandle{0, 0};
}

RADICAL_ICALL(
    "Unity.Jobs.JobHandle::CombineDependenciesInternalPtr_Injected(System.Void*,System.Int32,Unity.Jobs.JobHandle&)",
    void, job_handle_combine_dependencies_ptr_injected, (void* /*jobs*/, int32_t /*count*/, JobHandle* ret)) {
    if (ret) *ret = JobHandle{0, 0};
}

RADICAL_ICALL(
    "Unity.Jobs.JobHandle::CheckFenceIsDependencyOrDidSyncFence_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)",
    bool, job_handle_check_fence_is_dependency_or_did_sync_fence_injected,
    (JobHandle* /*job_handle*/, JobHandle* /*depends_on*/)) {
    return true;
}

// --- Unity.Collections.LowLevel.Unsafe.UnsafeUtility (additional helpers) ----------------

RADICAL_ICALL(
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCpyStride(System.Void*,System.Int32,System.Void*,System.Int32,System.Int32,System.Int32)",
    void, unsafe_utility_memcpy_stride,
    (void* destination, int32_t destination_stride, void* source, int32_t source_stride, int32_t element_size,
     int32_t count)) {
    if (!destination || !source || element_size <= 0 || count <= 0) return;
    const size_t elem = size_t(element_size);
    if (destination_stride == element_size && source_stride == element_size) {
        const uint64_t total = uint64_t(elem) * uint64_t(count);
        if (total <= uint64_t(std::numeric_limits<size_t>::max())) {
            std::memcpy(destination, source, size_t(total));
            return;
        }
    }
    auto* dst = static_cast<uint8_t*>(destination);
    const auto* src = static_cast<const uint8_t*>(source);
    for (int32_t i = 0; i < count; ++i) {
        std::memcpy(dst + static_cast<ptrdiff_t>(i) * destination_stride,
                    src + static_cast<ptrdiff_t>(i) * source_stride, elem);
    }
}

RADICAL_ICALL(
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCpyReplicate(System.Void*,System.Void*,System.Int32,System.Int32)",
    void, unsafe_utility_memcpy_replicate, (void* destination, void* source, int32_t size, int32_t count)) {
    if (!destination || !source || size <= 0 || count <= 0) return;
    const size_t elem = size_t(size);
    const uint64_t total = uint64_t(elem) * uint64_t(count);
    if (total > uint64_t(std::numeric_limits<size_t>::max())) return;
    if (elem == 1) {
        std::memset(destination, *static_cast<const uint8_t*>(source), size_t(count));
        return;
    }
    auto* dst = static_cast<uint8_t*>(destination);
    for (int32_t i = 0; i < count; ++i) {
        std::memcpy(dst + size_t(i) * elem, source, elem);
    }
}

RADICAL_ICALL(
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::LeakRecord(System.IntPtr,Unity.Collections.LeakCategory,System.Int32)",
    int32_t, unsafe_utility_leak_record,
    (intptr_t /*handle*/, int32_t /*category*/, int32_t /*callstacks_to_skip*/)) {
    return 0;
}

RADICAL_ICALL(
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::LeakErase(System.IntPtr,Unity.Collections.LeakCategory)",
    int32_t, unsafe_utility_leak_erase, (intptr_t /*handle*/, int32_t /*category*/)) {
    return 0;
}

RADICAL_ICALL("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::GetLeakDetectionMode()", int32_t,
              unsafe_utility_get_leak_detection_mode, ()) {
    return g_leak_detection_mode.load(std::memory_order_relaxed);
}

RADICAL_ICALL(
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::SetLeakDetectionMode(Unity.Collections.NativeLeakDetectionMode)",
    void, unsafe_utility_set_leak_detection_mode, (int32_t mode)) {
    g_leak_detection_mode.store(mode, std::memory_order_relaxed);
}

RADICAL_ICALL(
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::LogError_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)",
    void, unsafe_utility_log_error_injected,
    (ManagedSpanWrapper* msg, ManagedSpanWrapper* filename, int32_t line_number)) {
    managed::SpanUtf8 msg_utf8(msg);
    managed::SpanUtf8 file_utf8(filename);
    if (!file_utf8.empty()) {
        RERROR("unsafe", "%.*s:%d: %.*s", int(file_utf8.size()), file_utf8.data(), line_number, int(msg_utf8.size()),
               msg_utf8.data());
    } else {
        RERROR("unsafe", "%.*s", int(msg_utf8.size()), msg_utf8.data());
    }
}
