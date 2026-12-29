// Icalls for Unity Burst shared memory (BurstCompilerService), synchronous single-threaded
// Unity Jobs (JobsUtility, JobHandle), and additional UnsafeUtility memory/leak helpers.
//
// Generic engine bindings shared identically across PC, Linux, Switch, and PS Vita.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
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

constexpr size_t kMaxBurstAlignment = size_t(1) << 20;  // 1 MiB maximum supported alignment

// Validates and normalizes the requested alignment. Never silently clamps alignments > kMaxBurstAlignment;
// returns false so callers can reject unsupported alignments cleanly instead of returning under-aligned memory.
bool normalize_alignment(uint32_t requested, size_t& out_align) {
    size_t align = requested == 0 ? alignof(std::max_align_t) : size_t(requested);
    if (align < sizeof(void*)) align = sizeof(void*);
    if (align > kMaxBurstAlignment) return false;
    if ((align & (align - 1u)) != 0u) {
        size_t pow2 = sizeof(void*);
        while (pow2 < align) {
            if (pow2 >= kMaxBurstAlignment) return false;
            pow2 <<= 1;
        }
        align = pow2;
    }
    out_align = align;
    return true;
}

struct SharedMemoryBlock {
    void* raw = nullptr;
    void* aligned = nullptr;
    size_t size = 0;
    size_t alignment = 0;

    SharedMemoryBlock() = default;
    SharedMemoryBlock(void* r, void* a, size_t s, size_t al) : raw(r), aligned(a), size(s), alignment(al) {}
    ~SharedMemoryBlock() {
        if (raw) std::free(raw);
    }
    SharedMemoryBlock(const SharedMemoryBlock&) = delete;
    SharedMemoryBlock& operator=(const SharedMemoryBlock&) = delete;
    SharedMemoryBlock(SharedMemoryBlock&& o) noexcept
        : raw(o.raw), aligned(o.aligned), size(o.size), alignment(o.alignment) {
        o.raw = nullptr;
        o.aligned = nullptr;
        o.size = 0;
        o.alignment = 0;
    }
    SharedMemoryBlock& operator=(SharedMemoryBlock&& o) noexcept {
        if (this != &o) {
            if (raw) std::free(raw);
            raw = o.raw;
            aligned = o.aligned;
            size = o.size;
            alignment = o.alignment;
            o.raw = nullptr;
            o.aligned = nullptr;
            o.size = 0;
            o.alignment = 0;
        }
        return *this;
    }
};

platform::Mutex g_burst_shared_memory_mutex;
std::unordered_map<Hash128Key, SharedMemoryBlock, Hash128KeyHash> g_burst_shared_memory;

void* burst_get_or_create_shared_memory_impl(const Hash128* key, uint32_t size_of, uint32_t alignment) {
    if (!key) return nullptr;
    size_t align = 0;
    if (!normalize_alignment(alignment, align)) {
        RERROR("burst", "GetOrCreateSharedMemory: unsupported alignment %u (max %zu)", alignment, kMaxBurstAlignment);
        return nullptr;
    }
    const size_t payload = size_of > 0 ? size_t(size_of) : size_t(1);
    const Hash128Key map_key{key->u64_0, key->u64_1};

    std::lock_guard<platform::Mutex> lock(g_burst_shared_memory_mutex);
    if (auto it = g_burst_shared_memory.find(map_key); it != g_burst_shared_memory.end()) {
        if (it->second.size < payload || it->second.alignment < align) {
            RERROR("burst",
                   "GetOrCreateSharedMemory: incompatible request for existing key "
                   "(requested size=%zu align=%zu, existing size=%zu align=%zu)",
                   payload, align, it->second.size, it->second.alignment);
            return nullptr;
        }
        return it->second.aligned;
    }

    const size_t max_size = std::numeric_limits<size_t>::max();
    if (payload > max_size - align) return nullptr;

    void* raw = std::malloc(payload + align);
    if (!raw) return nullptr;
    const uintptr_t base = reinterpret_cast<uintptr_t>(raw);
    const uintptr_t aligned_addr = (base + (align - 1u)) & ~(align - 1u);
    void* aligned = reinterpret_cast<void*>(aligned_addr);
    std::memset(aligned, 0, payload);
    g_burst_shared_memory.emplace(map_key, SharedMemoryBlock(raw, aligned, payload, align));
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

// --- Unity.Jobs structs & version-adaptive layout inspection -----------------------------

// Unity 2022.x / 6000.x Unity.Jobs.JobHandle (LayoutKind.Sequential).
// ARMv7 AAPCS gives uint64_t 8-byte alignment, so sizeof == 16 on both x64 and ARMv7.
struct JobHandleV6 {
    uint64_t job_group;
    int32_t version;
};
static_assert(offsetof(JobHandleV6, job_group) == 0, "JobHandleV6.jobGroup offset");
static_assert(offsetof(JobHandleV6, version) == 8, "JobHandleV6.version offset");
static_assert(sizeof(JobHandleV6) == (alignof(uint64_t) == 8 ? 16 : 12), "JobHandleV6 size");

// Unity 2019.4-2021.3 Unity.Jobs.JobHandle (IntPtr jobGroup, int version): 16B on x64, 8B on ARMv7.
struct JobHandleLegacy {
    intptr_t job_group;
    int32_t version;
};
static_assert(offsetof(JobHandleLegacy, job_group) == 0, "JobHandleLegacy.jobGroup offset");
static_assert(offsetof(JobHandleLegacy, version) == sizeof(intptr_t), "JobHandleLegacy.version offset");
static_assert(sizeof(JobHandleLegacy) == (sizeof(intptr_t) == 8 ? 16 : 8), "JobHandleLegacy size");

// Unity 2022.x / 6000.x Unity.Jobs.LowLevel.Unsafe.JobRanges.
struct JobRangesV6 {
    int32_t batch_size;
    int32_t num_jobs;
    int32_t total_iteration_count;
    intptr_t start_end_index;
};
static_assert(offsetof(JobRangesV6, batch_size) == 0, "JobRangesV6.BatchSize offset");
static_assert(offsetof(JobRangesV6, num_jobs) == 4, "JobRangesV6.NumJobs offset");
static_assert(offsetof(JobRangesV6, total_iteration_count) == 8, "JobRangesV6.TotalIterationCount offset");
static_assert(offsetof(JobRangesV6, start_end_index) == (sizeof(intptr_t) == 8 ? 16 : 12),
              "JobRangesV6.StartEndIndex offset");
static_assert(sizeof(JobRangesV6) == (sizeof(intptr_t) == 8 ? 24 : 16), "JobRangesV6 size");

// Unity 2020-2021 JobRanges (adds NumPhases and PhaseData).
struct JobRangesLegacy2020 {
    int32_t batch_size;
    int32_t num_jobs;
    int32_t total_iteration_count;
    int32_t num_phases;
    intptr_t start_end_index;
    intptr_t phase_data;
};
static_assert(offsetof(JobRangesLegacy2020, num_phases) == 12, "JobRangesLegacy2020.NumPhases offset");
static_assert(offsetof(JobRangesLegacy2020, start_end_index) == 16, "JobRangesLegacy2020.StartEndIndex offset");
static_assert(offsetof(JobRangesLegacy2020, phase_data) == (sizeof(intptr_t) == 8 ? 24 : 20),
              "JobRangesLegacy2020.PhaseData offset");
static_assert(sizeof(JobRangesLegacy2020) == (sizeof(intptr_t) == 8 ? 32 : 24), "JobRangesLegacy2020 size");

// Unity 2019 JobRanges (adds NumPhases, IndicesPerPhase, and PhaseData).
struct JobRangesLegacy2019 {
    int32_t batch_size;
    int32_t num_jobs;
    int32_t total_iteration_count;
    int32_t num_phases;
    int32_t indices_per_phase;
    intptr_t start_end_index;
    intptr_t phase_data;
};
static_assert(offsetof(JobRangesLegacy2019, indices_per_phase) == 16, "JobRangesLegacy2019.IndicesPerPhase offset");
static_assert(offsetof(JobRangesLegacy2019, start_end_index) == (sizeof(intptr_t) == 8 ? 24 : 20),
              "JobRangesLegacy2019.StartEndIndex offset");
static_assert(sizeof(JobRangesLegacy2019) == (sizeof(intptr_t) == 8 ? 40 : 28), "JobRangesLegacy2019 size");

// Unity 2022.x / 6000.x Unity.Jobs.LowLevel.Unsafe.JobsUtility.JobScheduleParameters.
// On ARMv7 AAPCS, JobHandleV6 has 8-byte alignment, adding 4 bytes of trailing padding -> 32 bytes (not 28).
struct JobScheduleParametersV6 {
    JobHandleV6 dependency;
    int32_t schedule_mode;
    intptr_t reflection_data;
    intptr_t job_data_ptr;
};
static_assert(offsetof(JobScheduleParametersV6, dependency) == 0, "JobScheduleParametersV6.Dependency offset");
static_assert(offsetof(JobScheduleParametersV6, schedule_mode) == sizeof(JobHandleV6),
              "JobScheduleParametersV6.ScheduleMode offset");
static_assert(offsetof(JobScheduleParametersV6, reflection_data) ==
                  (sizeof(intptr_t) == 8 ? 24 : sizeof(JobHandleV6) + 4),
              "JobScheduleParametersV6.ReflectionData offset");
static_assert(offsetof(JobScheduleParametersV6, job_data_ptr) ==
                  (sizeof(intptr_t) == 8 ? 32 : sizeof(JobHandleV6) + 8),
              "JobScheduleParametersV6.JobDataPtr offset");
static_assert(sizeof(JobScheduleParametersV6) == (sizeof(intptr_t) == 8 ? 40 : (alignof(uint64_t) == 8 ? 32 : 28)),
              "JobScheduleParametersV6 size");

// Unity 2019.4-2021.3 JobScheduleParameters (uses JobHandleLegacy): 40B on x64, 20B on ARMv7.
struct JobScheduleParametersLegacy {
    JobHandleLegacy dependency;
    int32_t schedule_mode;
    intptr_t reflection_data;
    intptr_t job_data_ptr;
};
static_assert(offsetof(JobScheduleParametersLegacy, dependency) == 0, "JobScheduleParametersLegacy.Dependency offset");
static_assert(offsetof(JobScheduleParametersLegacy, schedule_mode) == sizeof(JobHandleLegacy),
              "JobScheduleParametersLegacy.ScheduleMode offset");
static_assert(offsetof(JobScheduleParametersLegacy, reflection_data) == (sizeof(intptr_t) == 8 ? 24 : 12),
              "JobScheduleParametersLegacy.ReflectionData offset");
static_assert(offsetof(JobScheduleParametersLegacy, job_data_ptr) == (sizeof(intptr_t) == 8 ? 32 : 16),
              "JobScheduleParametersLegacy.JobDataPtr offset");
static_assert(sizeof(JobScheduleParametersLegacy) == (sizeof(intptr_t) == 8 ? 40 : 20),
              "JobScheduleParametersLegacy size");

constexpr size_t kNoField = std::numeric_limits<size_t>::max();
// Unaligned non-null sentinel stored in JobRanges.StartEndIndex when a standalone JobRanges
// (with StartEndIndex == 0) has been exhausted, so TotalIterationCount is never mutated.
constexpr intptr_t kExhaustedRangeSentinel = -1;

struct JobsLayout {
    size_t job_handle_size = sizeof(JobHandleV6);

    size_t params_size = sizeof(JobScheduleParametersV6);
    size_t params_schedule_mode_off = offsetof(JobScheduleParametersV6, schedule_mode);
    size_t params_reflection_data_off = offsetof(JobScheduleParametersV6, reflection_data);
    size_t params_job_data_ptr_off = offsetof(JobScheduleParametersV6, job_data_ptr);

    size_t ranges_size = sizeof(JobRangesV6);
    size_t ranges_batch_size_off = offsetof(JobRangesV6, batch_size);
    size_t ranges_num_jobs_off = offsetof(JobRangesV6, num_jobs);
    size_t ranges_total_iter_off = offsetof(JobRangesV6, total_iteration_count);
    size_t ranges_start_end_off = offsetof(JobRangesV6, start_end_index);
    size_t ranges_num_phases_off = kNoField;
};

Il2CppClass* find_class_in_domain(const Il2CppDomain* domain, const char* ns, const char* name) {
    if (!domain || !il2cpp::il2cpp_domain_get_assemblies || !il2cpp::il2cpp_assembly_get_image ||
        !il2cpp::il2cpp_class_from_name) {
        return nullptr;
    }
    size_t count = 0;
    const Il2CppAssembly** assemblies = il2cpp::il2cpp_domain_get_assemblies(domain, &count);
    if (!assemblies) return nullptr;
    for (size_t i = 0; i < count; ++i) {
        const Il2CppImage* image = il2cpp::il2cpp_assembly_get_image(assemblies[i]);
        if (!image) continue;
        if (Il2CppClass* k = il2cpp::il2cpp_class_from_name(image, ns, name)) return k;
    }
    return nullptr;
}

Il2CppClass* find_nested_class_in_domain(const Il2CppDomain* domain, const char* ns, const char* outer_name,
                                         const char* nested_name) {
    if (!domain || !il2cpp::il2cpp_domain_get_assemblies || !il2cpp::il2cpp_assembly_get_image ||
        !il2cpp::il2cpp_class_from_name) {
        return nullptr;
    }
    size_t count = 0;
    const Il2CppAssembly** assemblies = il2cpp::il2cpp_domain_get_assemblies(domain, &count);
    if (!assemblies) return nullptr;
    std::string slash_name = std::string(outer_name) + "/" + nested_name;
    for (size_t i = 0; i < count; ++i) {
        const Il2CppImage* image = il2cpp::il2cpp_assembly_get_image(assemblies[i]);
        if (!image) continue;
        Il2CppClass* outer = il2cpp::il2cpp_class_from_name(image, ns, outer_name);
        if (outer && il2cpp::il2cpp_image_get_class_count && il2cpp::il2cpp_image_get_class &&
            il2cpp::il2cpp_class_get_declaring_type && il2cpp::il2cpp_class_get_name) {
            const size_t ncls = il2cpp::il2cpp_image_get_class_count(image);
            for (size_t j = 0; j < ncls; ++j) {
                Il2CppClass* c = const_cast<Il2CppClass*>(il2cpp::il2cpp_image_get_class(image, j));
                if (c && il2cpp::il2cpp_class_get_declaring_type(c) == outer) {
                    const char* cname = il2cpp::il2cpp_class_get_name(c);
                    if (cname && std::strcmp(cname, nested_name) == 0) return c;
                }
            }
        }
        if (Il2CppClass* c = il2cpp::il2cpp_class_from_name(image, ns, slash_name.c_str())) return c;
    }
    return nullptr;
}

size_t domain_object_header_size(const Il2CppDomain* domain) {
    if (domain && il2cpp::il2cpp_class_instance_size) {
        if (Il2CppClass* sys_obj = find_class_in_domain(domain, "System", "Object")) {
            const int32_t sz = il2cpp::il2cpp_class_instance_size(sys_obj);
            if (sz > 0) return size_t(sz);
        }
    }
    return managed::object_header_size();
}

bool read_struct_field_offset(Il2CppClass* klass, const char* name, size_t hdr, size_t field_size, size_t struct_size,
                              size_t& out_off) {
    if (!klass || !il2cpp::il2cpp_class_get_field_from_name || !il2cpp::il2cpp_field_get_offset) return false;
    FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(klass, name);
    if (!f) return false;
    if (il2cpp::il2cpp_field_get_flags && (il2cpp::il2cpp_field_get_flags(f) & (kFieldStatic | kFieldLiteral))) {
        return false;
    }
    const size_t raw = il2cpp::il2cpp_field_get_offset(f);
    if (raw == kNoField || raw < hdr) return false;
    const size_t rel = raw - hdr;
    if (rel > struct_size || field_size > struct_size - rel) return false;
    out_off = rel;
    return true;
}

JobsLayout resolve_jobs_layout_for_domain(const Il2CppDomain* domain) {
    JobsLayout layout{};
    if (!domain) return layout;

    const size_t hdr = domain_object_header_size(domain);

    // 1. Unity.Jobs.JobHandle
    if (Il2CppClass* jh = find_class_in_domain(domain, "Unity.Jobs", "JobHandle")) {
        if (il2cpp::il2cpp_class_value_size) {
            const int32_t sz = il2cpp::il2cpp_class_value_size(jh, nullptr);
            if (sz >= 8 && sz <= 64) {
                layout.job_handle_size = size_t(sz);
                // If JobScheduleParameters isn't found below, align fallback offsets to the detected JobHandle size.
                if (layout.job_handle_size == sizeof(JobHandleLegacy) && sizeof(JobHandleLegacy) != sizeof(JobHandleV6)) {
                    layout.params_size = sizeof(JobScheduleParametersLegacy);
                    layout.params_schedule_mode_off = offsetof(JobScheduleParametersLegacy, schedule_mode);
                    layout.params_reflection_data_off = offsetof(JobScheduleParametersLegacy, reflection_data);
                    layout.params_job_data_ptr_off = offsetof(JobScheduleParametersLegacy, job_data_ptr);
                }
            }
        }
    }

    // 2. Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters
    if (Il2CppClass* jp = find_nested_class_in_domain(domain, "Unity.Jobs.LowLevel.Unsafe", "JobsUtility",
                                                      "JobScheduleParameters")) {
        if (il2cpp::il2cpp_class_value_size) {
            const int32_t sz = il2cpp::il2cpp_class_value_size(jp, nullptr);
            if (sz >= int32_t(sizeof(intptr_t) * 2) && sz <= 128) {
                size_t refl_off = 0;
                size_t data_off = 0;
                if (read_struct_field_offset(jp, "ReflectionData", hdr, sizeof(intptr_t), size_t(sz), refl_off) &&
                    read_struct_field_offset(jp, "JobDataPtr", hdr, sizeof(intptr_t), size_t(sz), data_off)) {
                    layout.params_size = size_t(sz);
                    layout.params_reflection_data_off = refl_off;
                    layout.params_job_data_ptr_off = data_off;
                    size_t mode_off = 0;
                    if (read_struct_field_offset(jp, "ScheduleMode", hdr, sizeof(int32_t), size_t(sz), mode_off)) {
                        layout.params_schedule_mode_off = mode_off;
                    }
                }
            }
        }
    }

    // 3. Unity.Jobs.LowLevel.Unsafe.JobRanges
    if (Il2CppClass* jr = find_class_in_domain(domain, "Unity.Jobs.LowLevel.Unsafe", "JobRanges")) {
        if (il2cpp::il2cpp_class_value_size) {
            const int32_t sz = il2cpp::il2cpp_class_value_size(jr, nullptr);
            if (sz >= 16 && sz <= 128) {
                size_t batch_off = 0, jobs_off = 0, total_off = 0, start_end_off = 0;
                if (read_struct_field_offset(jr, "BatchSize", hdr, sizeof(int32_t), size_t(sz), batch_off) &&
                    read_struct_field_offset(jr, "NumJobs", hdr, sizeof(int32_t), size_t(sz), jobs_off) &&
                    read_struct_field_offset(jr, "TotalIterationCount", hdr, sizeof(int32_t), size_t(sz), total_off) &&
                    read_struct_field_offset(jr, "StartEndIndex", hdr, sizeof(intptr_t), size_t(sz), start_end_off)) {
                    layout.ranges_size = size_t(sz);
                    layout.ranges_batch_size_off = batch_off;
                    layout.ranges_num_jobs_off = jobs_off;
                    layout.ranges_total_iter_off = total_off;
                    layout.ranges_start_end_off = start_end_off;
                    size_t num_phases_off = 0;
                    if (read_struct_field_offset(jr, "NumPhases", hdr, sizeof(int32_t), size_t(sz), num_phases_off)) {
                        layout.ranges_num_phases_off = num_phases_off;
                    }
                }
            }
        }
    }

    return layout;
}

platform::Mutex g_jobs_layout_mutex;
std::atomic<const Il2CppDomain*> g_jobs_layout_domain{nullptr};
JobsLayout g_jobs_layout_cached{};

JobsLayout get_jobs_layout() {
    const Il2CppDomain* dom = il2cpp::il2cpp_domain_get ? il2cpp::il2cpp_domain_get() : nullptr;
    if (!dom) return JobsLayout{};
    if (g_jobs_layout_domain.load(std::memory_order_acquire) == dom) {
        return g_jobs_layout_cached;
    }
    std::lock_guard<platform::Mutex> lock(g_jobs_layout_mutex);
    if (g_jobs_layout_domain.load(std::memory_order_relaxed) != dom) {
        g_jobs_layout_cached = resolve_jobs_layout_for_domain(dom);
        g_jobs_layout_domain.store(dom, std::memory_order_release);
    }
    return g_jobs_layout_cached;
}

void zero_job_handle(void* handle, const JobsLayout& layout) {
    if (handle) std::memset(handle, 0, layout.job_handle_size);
}

// --- Deferred NativeList -> NativeArray job struct patching ------------------------------

struct DeferredArrayPatch {
    size_t buffer_offset = 0;     // offset of NativeArray<T>.m_Buffer (void*) inside job struct
    size_t length_offset = 0;     // offset of NativeArray<T>.m_Length (int32_t) inside job struct
    size_t allocator_offset = 0;  // offset of NativeArray<T>.m_AllocatorLabel (int32_t) inside job struct
};

bool is_deferred_array_container(Il2CppClass* klass, Il2CppClass* deferred_attr_class) {
    if (!klass) return false;
    if (il2cpp::il2cpp_class_get_namespace && il2cpp::il2cpp_class_get_name) {
        const char* ns = il2cpp::il2cpp_class_get_namespace(klass);
        const char* nm = il2cpp::il2cpp_class_get_name(klass);
        if (ns && nm && std::strcmp(ns, "Unity.Collections") == 0 && std::strncmp(nm, "NativeArray`", 12) == 0) {
            return true;
        }
    }
    if (deferred_attr_class) {
        bool has_attr = false;
        const auto res = managed::for_each_class_attribute(klass, deferred_attr_class,
                                                           [&](Il2CppObject*) { has_attr = true; });
        if (res == managed::AttrLookup::ok && has_attr) return true;
    }
    return false;
}

void collect_deferred_array_patches(Il2CppClass* klass, size_t base_offset, size_t klass_size, size_t root_size,
                                    size_t hdr, Il2CppClass* deferred_attr_class,
                                    std::vector<DeferredArrayPatch>& out, int depth) {
    if (!klass || depth > 16 || klass_size == 0 || base_offset > root_size || klass_size > root_size - base_offset ||
        !il2cpp::il2cpp_class_get_fields || !il2cpp::il2cpp_field_get_flags || !il2cpp::il2cpp_field_get_offset ||
        !il2cpp::il2cpp_field_get_type || !il2cpp::il2cpp_type_get_type || !il2cpp::il2cpp_class_from_type ||
        !il2cpp::il2cpp_class_value_size) {
        return;
    }
    void* iter = nullptr;
    while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(klass, &iter)) {
        const int flags = il2cpp::il2cpp_field_get_flags(f);
        if (flags & (kFieldStatic | kFieldLiteral)) continue;
        const size_t raw = il2cpp::il2cpp_field_get_offset(f);
        if (raw == kNoField || raw < hdr) continue;
        const size_t rel = raw - hdr;
        if (rel >= klass_size) continue;
        const Il2CppType* ft = il2cpp::il2cpp_field_get_type(f);
        if (!ft) continue;
        const int et = il2cpp::il2cpp_type_get_type(ft);
        if (et != IL2CPP_TYPE_VALUETYPE && et != IL2CPP_TYPE_GENERICINST) continue;
        Il2CppClass* fk = il2cpp::il2cpp_class_from_type(ft);
        if (!fk) continue;
        if (il2cpp::il2cpp_class_is_valuetype && !il2cpp::il2cpp_class_is_valuetype(fk)) continue;
        if (il2cpp::il2cpp_class_is_enum && il2cpp::il2cpp_class_is_enum(fk)) continue;
        const int32_t fk_sz_i = il2cpp::il2cpp_class_value_size(fk, nullptr);
        if (fk_sz_i <= 0) continue;
        const size_t fk_size = size_t(fk_sz_i);
        if (fk_size > klass_size - rel) continue;
        const size_t field_off = base_offset + rel;

        if (is_deferred_array_container(fk, deferred_attr_class)) {
            size_t buf_rel = 0;
            size_t len_rel = 0;
            size_t alloc_rel = 0;
            if (read_struct_field_offset(fk, "m_Buffer", hdr, sizeof(void*), fk_size, buf_rel) &&
                read_struct_field_offset(fk, "m_Length", hdr, sizeof(int32_t), fk_size, len_rel) &&
                read_struct_field_offset(fk, "m_AllocatorLabel", hdr, sizeof(int32_t), fk_size, alloc_rel)) {
                out.push_back(DeferredArrayPatch{
                    field_off + buf_rel,
                    field_off + len_rel,
                    field_off + alloc_rel,
                });
            }
        } else {
            collect_deferred_array_patches(fk, field_off, fk_size, root_size, hdr, deferred_attr_class, out, depth + 1);
        }
    }
}

// NativeList<T>.AsDeferredJobArray() calls
//   NativeArrayUnsafeUtility.ConvertExistingDataToNativeArray((byte*)m_ListData + 1, 0, Allocator.Invalid)
// producing m_Buffer = (byte*)m_ListData + 1, m_Length = 0, and m_AllocatorLabel = Allocator.Invalid (0).
// In contrast, NativeArray<T>.GetSubArray(start, length) sets m_AllocatorLabel = Allocator.None (1),
// and owning NativeArrays require Allocator >= Temp (2). Checking m_Length == 0 && m_AllocatorLabel == 0
// before decoding the tagged pointer avoids false positives on empty odd-aligned subarrays such as
// NativeArray<byte>.GetSubArray(1, 0).
struct DeferredArrayPatchScope {
    struct Saved {
        size_t buffer_offset;
        size_t length_offset;
        uintptr_t orig_buffer;
        int32_t orig_length;
    };

    uint8_t* job_bytes = nullptr;
    std::vector<Saved> saved;

    DeferredArrayPatchScope(void* job_data_ptr, const std::vector<DeferredArrayPatch>& patches) {
        if (!job_data_ptr || patches.empty()) return;
        job_bytes = static_cast<uint8_t*>(job_data_ptr);
        for (const DeferredArrayPatch& p : patches) {
            int32_t old_len = 0;
            int32_t old_alloc = 0;
            std::memcpy(&old_len, job_bytes + p.length_offset, sizeof(old_len));
            std::memcpy(&old_alloc, job_bytes + p.allocator_offset, sizeof(old_alloc));
            constexpr int32_t kAllocatorInvalid = 0;
            if (old_len != 0 || old_alloc != kAllocatorInvalid) continue;
            uintptr_t raw_buf = 0;
            std::memcpy(&raw_buf, job_bytes + p.buffer_offset, sizeof(raw_buf));
            if ((raw_buf & uintptr_t(1)) == 0u) continue;
            const auto* unsafe_list = reinterpret_cast<const uint8_t*>(raw_buf & ~uintptr_t(1));
            if (!unsafe_list) continue;
            void* actual_ptr = nullptr;
            int32_t actual_len = 0;
            std::memcpy(&actual_ptr, unsafe_list, sizeof(actual_ptr));
            std::memcpy(&actual_len, unsafe_list + sizeof(void*), sizeof(actual_len));
            saved.push_back(Saved{p.buffer_offset, p.length_offset, raw_buf, old_len});
            std::memcpy(job_bytes + p.buffer_offset, &actual_ptr, sizeof(actual_ptr));
            std::memcpy(job_bytes + p.length_offset, &actual_len, sizeof(actual_len));
        }
    }

    ~DeferredArrayPatchScope() {
        if (!job_bytes) return;
        for (const Saved& s : saved) {
            std::memcpy(job_bytes + s.buffer_offset, &s.orig_buffer, sizeof(s.orig_buffer));
            std::memcpy(job_bytes + s.length_offset, &s.orig_length, sizeof(s.orig_length));
        }
    }

    DeferredArrayPatchScope(const DeferredArrayPatchScope&) = delete;
    DeferredArrayPatchScope& operator=(const DeferredArrayPatchScope&) = delete;
};

struct JobReflectionData {
    Il2CppReflectionType* wrapper_job_type = nullptr;
    Il2CppReflectionType* user_job_type = nullptr;
    Il2CppObject* managed_job_function0 = nullptr;
    Il2CppGCHandle gc_handle0 = nullptr;
    const MethodInfo* invoke_method = nullptr;  // IL2CPP: ExecuteJobFunction.Invoke (5 params)
    bool is_dn2cpp = false;
    size_t job_data_size = 0;
    std::vector<DeferredArrayPatch> deferred_array_patches;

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

    // JobDataPtr always points to wrapper_job_type (which equals user_job_type for IJob/IJobParallelFor,
    // and encloses user_job_type plus wrapper fields for IJobFilter/IJobChunk). Fall back to user_job_type
    // only when wrapper_job_type is null.
    Il2CppReflectionType* inspect_type = wrapper_job_type ? wrapper_job_type : user_job_type;
    if (inspect_type && il2cpp::il2cpp_class_from_system_type && il2cpp::il2cpp_class_value_size) {
        if (Il2CppClass* job_klass = il2cpp::il2cpp_class_from_system_type(inspect_type)) {
            const int32_t job_size_i = il2cpp::il2cpp_class_value_size(job_klass, nullptr);
            if (job_size_i > 0) {
                const size_t job_size = size_t(job_size_i);
                data->job_data_size = job_size;
                const Il2CppDomain* dom = il2cpp::il2cpp_domain_get ? il2cpp::il2cpp_domain_get() : nullptr;
                const size_t hdr = domain_object_header_size(dom);
                Il2CppClass* deferred_attr = find_class_in_domain(
                    dom, "Unity.Collections.LowLevel.Unsafe", "NativeContainerSupportsDeferredConvertListToArray");
                collect_deferred_array_patches(job_klass, 0, job_size, job_size, hdr, deferred_attr,
                                               data->deferred_array_patches, 0);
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

void execute_job_sync(const void* parameters, intptr_t additional_ptr, intptr_t buffer_range_patch_data,
                      int32_t total_iteration_count, int32_t batch_size, const JobsLayout& layout) {
    if (!parameters) return;
    const auto* params_bytes = static_cast<const uint8_t*>(parameters);
    int32_t schedule_mode = 0;
    intptr_t reflection_data_raw = 0;
    intptr_t job_data_raw = 0;
    std::memcpy(&schedule_mode, params_bytes + layout.params_schedule_mode_off, sizeof(schedule_mode));
    std::memcpy(&reflection_data_raw, params_bytes + layout.params_reflection_data_off, sizeof(reflection_data_raw));
    std::memcpy(&job_data_raw, params_bytes + layout.params_job_data_ptr_off, sizeof(job_data_raw));
    if (reflection_data_raw == 0) return;

    auto* data = reinterpret_cast<const JobReflectionData*>(reflection_data_raw);
    Il2CppObject* del = (data->gc_handle0 && il2cpp::il2cpp_gchandle_get_target)
                            ? il2cpp::il2cpp_gchandle_get_target(data->gc_handle0)
                            : data->managed_job_function0;
    if (!del) return;

    int32_t start_end[2] = {0, total_iteration_count};
    alignas(std::max_align_t) uint8_t ranges_inline[128]{};
    std::vector<uint8_t> ranges_heap;
    uint8_t* ranges_buf = ranges_inline;
    if (layout.ranges_size > sizeof(ranges_inline)) {
        ranges_heap.assign(layout.ranges_size, 0);
        ranges_buf = ranges_heap.data();
    }

    const int32_t eff_batch = batch_size > 0 ? batch_size : 1;
    const int32_t num_jobs = 1;
    const intptr_t start_end_ptr = reinterpret_cast<intptr_t>(start_end);
    std::memcpy(ranges_buf + layout.ranges_batch_size_off, &eff_batch, sizeof(eff_batch));
    std::memcpy(ranges_buf + layout.ranges_num_jobs_off, &num_jobs, sizeof(num_jobs));
    std::memcpy(ranges_buf + layout.ranges_total_iter_off, &total_iteration_count, sizeof(total_iteration_count));
    std::memcpy(ranges_buf + layout.ranges_start_end_off, &start_end_ptr, sizeof(start_end_ptr));
    if (layout.ranges_num_phases_off != kNoField) {
        const int32_t num_phases = 1;
        std::memcpy(ranges_buf + layout.ranges_num_phases_off, &num_phases, sizeof(num_phases));
    }

    void* job_data_ptr = reinterpret_cast<void*>(job_data_raw);
    void* exec_job_ptr = job_data_ptr;
    // Unity copies scheduled job structs (ScheduleMode != Run (0), including ScheduleByRef) so
    // scalar field writes inside Execute stay private to the scheduled copy while native-container
    // pointer writes still target shared memory. ScheduleMode.Run (0, Run/RunByRef) executes in-place.
    alignas(std::max_align_t) uint8_t job_copy_inline[256];
    std::vector<uint8_t> job_copy_heap;
    if (schedule_mode != 0 && job_data_ptr && data->job_data_size > 0) {
        if (data->job_data_size <= sizeof(job_copy_inline)) {
            std::memcpy(job_copy_inline, job_data_ptr, data->job_data_size);
            exec_job_ptr = job_copy_inline;
        } else {
            job_copy_heap.resize(data->job_data_size);
            std::memcpy(job_copy_heap.data(), job_data_ptr, data->job_data_size);
            exec_job_ptr = job_copy_heap.data();
        }
    }
    int32_t job_index = 0;

    DeferredArrayPatchScope patch_scope(exec_job_ptr, data->deferred_array_patches);
    ExecutingJobScope exec_scope;
    if (data->is_dn2cpp) {
        managed::invoke_dn2cpp_delegate(del, "JobsUtility.Execute", exec_job_ptr, additional_ptr,
                                        buffer_range_patch_data, static_cast<void*>(ranges_buf), job_index);
    } else if (data->invoke_method && il2cpp::il2cpp_runtime_invoke) {
        void* args[5] = {
            exec_job_ptr,               // ref T data (byref)
            &additional_ptr,            // IntPtr additionalPtr
            &buffer_range_patch_data,   // IntPtr bufferRangePatchData
            ranges_buf,                 // ref JobRanges ranges (byref)
            &job_index,                 // int jobIndex
        };
        managed::invoke(data->invoke_method, del, args, "JobsUtility.Execute");
    }
}

// --- UnsafeUtility overflow & range helpers ----------------------------------------------

bool check_strided_range(const void* base, int32_t stride, int32_t element_size, int32_t count) {
    if (!base || element_size <= 0 || count <= 0) return false;
    const int64_t last = int64_t(count) - 1;
    const int64_t end_off = last * int64_t(stride);  // int32 * int32 never overflows int64
    constexpr int64_t kMinDiff = std::numeric_limits<ptrdiff_t>::min();
    constexpr int64_t kMaxDiff = std::numeric_limits<ptrdiff_t>::max();
    if (end_off < kMinDiff || end_off > kMaxDiff) return false;

    const uintptr_t addr = reinterpret_cast<uintptr_t>(base);
    const uintptr_t max_addr = std::numeric_limits<uintptr_t>::max();
    const uint64_t elem = uint64_t(element_size);
    if (end_off >= 0) {
        const uint64_t span = uint64_t(end_off) + elem;
        if (span > uint64_t(std::numeric_limits<size_t>::max())) return false;
        if (span > uint64_t(max_addr - addr)) return false;
    } else {
        const uint64_t neg = uint64_t(-end_off);
        if (neg > uint64_t(addr)) return false;
        if (elem > uint64_t(max_addr - addr)) return false;
    }
    return true;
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
    void, jobs_schedule_injected, (void* parameters, void* ret)) {
    const JobsLayout layout = get_jobs_layout();
    zero_job_handle(ret, layout);
    execute_job_sync(parameters, 0, 0, 1, 1, layout);
}

RADICAL_ICALL(
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::ScheduleParallelFor_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,System.Int32,System.Int32,Unity.Jobs.JobHandle&)",
    void, jobs_schedule_parallel_for_injected,
    (void* parameters, int32_t array_length, int32_t inner_loop_batch_count, void* ret)) {
    const JobsLayout layout = get_jobs_layout();
    zero_job_handle(ret, layout);
    if (array_length <= 0) return;
    execute_job_sync(parameters, 0, 0, array_length, inner_loop_batch_count, layout);
}

RADICAL_ICALL(
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::ScheduleParallelForDeferArraySize_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,System.Int32,System.Void*,System.Void*,Unity.Jobs.JobHandle&)",
    void, jobs_schedule_parallel_for_defer_array_size_injected,
    (void* parameters, int32_t inner_loop_batch_count, void* list_data,
     void* /*list_data_atomic_safety_handle*/, void* ret)) {
    const JobsLayout layout = get_jobs_layout();
    zero_job_handle(ret, layout);
    if (!list_data) return;
    // Both NativeList (UnsafeList<T>*) and int* forEachCount overloads pass a pointer with the
    // int32 length at offset sizeof(void*) (immediately after UnsafeList.Ptr).
    int32_t array_length = 0;
    std::memcpy(&array_length, static_cast<const uint8_t*>(list_data) + sizeof(void*), sizeof(int32_t));
    if (array_length <= 0) return;
    execute_job_sync(parameters, 0, 0, array_length, inner_loop_batch_count, layout);
}

RADICAL_ICALL(
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetWorkStealingRange(Unity.Jobs.LowLevel.Unsafe.JobRanges&,System.Int32,System.Int32&,System.Int32&)",
    bool, jobs_get_work_stealing_range,
    (void* ranges, int32_t /*job_index*/, int32_t* begin_index, int32_t* end_index)) {
    if (!ranges) {
        if (begin_index) *begin_index = 0;
        if (end_index) *end_index = 0;
        return false;
    }
    const JobsLayout layout = get_jobs_layout();
    auto* ranges_bytes = static_cast<uint8_t*>(ranges);

    int32_t total_iter = 0;
    intptr_t start_end_raw = 0;
    std::memcpy(&total_iter, ranges_bytes + layout.ranges_total_iter_off, sizeof(total_iter));
    std::memcpy(&start_end_raw, ranges_bytes + layout.ranges_start_end_off, sizeof(start_end_raw));

    if (total_iter <= 0 || start_end_raw == kExhaustedRangeSentinel) {
        if (begin_index) *begin_index = 0;
        if (end_index) *end_index = 0;
        return false;
    }

    if (start_end_raw == 0) {
        if (begin_index) *begin_index = 0;
        if (end_index) *end_index = total_iter;
        const intptr_t exhausted = kExhaustedRangeSentinel;
        std::memcpy(ranges_bytes + layout.ranges_start_end_off, &exhausted, sizeof(exhausted));
        return true;
    }

    auto* pair = reinterpret_cast<int32_t*>(start_end_raw);
    const int32_t cur_begin = pair[0];
    const int32_t cur_end = pair[1];
    if (cur_begin >= cur_end) {
        if (begin_index) *begin_index = 0;
        if (end_index) *end_index = 0;
        return false;
    }
    if (begin_index) *begin_index = cur_begin;
    if (end_index) *end_index = cur_end;
    pair[0] = cur_end;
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
              job_handle_schedule_batched_jobs_and_complete, (void* job)) {
    zero_job_handle(job, get_jobs_layout());
}

RADICAL_ICALL("Unity.Jobs.JobHandle::ScheduleBatchedJobs()", void, job_handle_schedule_batched_jobs, ()) {}

RADICAL_ICALL("Unity.Jobs.JobHandle::ScheduleBatchedJobsAndIsCompleted(Unity.Jobs.JobHandle&)", bool,
              job_handle_schedule_batched_jobs_and_is_completed, (void* /*job*/)) {
    return true;
}

RADICAL_ICALL("Unity.Jobs.JobHandle::ScheduleBatchedJobsAndCompleteAll(System.Void*,System.Int32)", void,
              job_handle_schedule_batched_jobs_and_complete_all, (void* jobs, int32_t count)) {
    if (!jobs || count <= 0) return;
    const JobsLayout layout = get_jobs_layout();
    const uint64_t total = uint64_t(count) * uint64_t(layout.job_handle_size);
    if (total > uint64_t(std::numeric_limits<size_t>::max())) return;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(jobs);
    if (total > uint64_t(std::numeric_limits<uintptr_t>::max() - addr)) return;
    std::memset(jobs, 0, size_t(total));
}

RADICAL_ICALL(
    "Unity.Jobs.JobHandle::CombineDependenciesInternal2_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)",
    void, job_handle_combine_dependencies_2_injected, (void* /*job0*/, void* /*job1*/, void* ret)) {
    zero_job_handle(ret, get_jobs_layout());
}

RADICAL_ICALL(
    "Unity.Jobs.JobHandle::CombineDependenciesInternal3_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)",
    void, job_handle_combine_dependencies_3_injected, (void* /*job0*/, void* /*job1*/, void* /*job2*/, void* ret)) {
    zero_job_handle(ret, get_jobs_layout());
}

RADICAL_ICALL(
    "Unity.Jobs.JobHandle::CombineDependenciesInternalPtr_Injected(System.Void*,System.Int32,Unity.Jobs.JobHandle&)",
    void, job_handle_combine_dependencies_ptr_injected, (void* /*jobs*/, int32_t /*count*/, void* ret)) {
    zero_job_handle(ret, get_jobs_layout());
}

RADICAL_ICALL(
    "Unity.Jobs.JobHandle::CheckFenceIsDependencyOrDidSyncFence_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)",
    bool, job_handle_check_fence_is_dependency_or_did_sync_fence_injected,
    (void* /*job_handle*/, void* /*depends_on*/)) {
    return true;
}

// --- Unity.Collections.LowLevel.Unsafe.UnsafeUtility (additional helpers) ----------------

RADICAL_ICALL(
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCpyStride(System.Void*,System.Int32,System.Void*,System.Int32,System.Int32,System.Int32)",
    void, unsafe_utility_memcpy_stride,
    (void* destination, int32_t destination_stride, void* source, int32_t source_stride, int32_t element_size,
     int32_t count)) {
    if (!check_strided_range(destination, destination_stride, element_size, count) ||
        !check_strided_range(source, source_stride, element_size, count)) {
        return;
    }
    const size_t elem = size_t(element_size);
    if (destination_stride == element_size && source_stride == element_size) {
        const uint64_t total = uint64_t(elem) * uint64_t(count);
        if (total <= uint64_t(std::numeric_limits<size_t>::max())) {
            std::memmove(destination, source, size_t(total));
            return;
        }
    }
    auto* dst = static_cast<uint8_t*>(destination);
    const auto* src = static_cast<const uint8_t*>(source);

    auto range_bounds = [&](const void* base, int32_t stride, uintptr_t& lo, uintptr_t& hi) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(base);
        const int64_t end_off = (int64_t(count) - 1) * int64_t(stride);
        if (end_off >= 0) {
            lo = addr;
            hi = addr + size_t(uint64_t(end_off) + uint64_t(elem));
        } else {
            lo = addr - size_t(uint64_t(-end_off));
            hi = addr + elem;
        }
    };

    uintptr_t dst_lo = 0, dst_hi = 0, src_lo = 0, src_hi = 0;
    range_bounds(destination, destination_stride, dst_lo, dst_hi);
    range_bounds(source, source_stride, src_lo, src_hi);
    const bool overlaps = (dst_lo < src_hi) && (src_lo < dst_hi);

    if (!overlaps) {
        for (int32_t i = 0; i < count; ++i) {
            std::memcpy(dst + static_cast<ptrdiff_t>(i) * destination_stride,
                        src + static_cast<ptrdiff_t>(i) * source_stride, elem);
        }
        return;
    }

    // Overlapping source and destination: a direct forward/reverse loop is only safe when
    // strides match and consecutive elements do not overlap each other (|stride| >= elem).
    const uint64_t abs_dst_stride =
        destination_stride >= 0 ? uint64_t(destination_stride) : uint64_t(-int64_t(destination_stride));
    if (destination_stride == source_stride && abs_dst_stride >= uint64_t(elem)) {
        const uintptr_t dst_addr = reinterpret_cast<uintptr_t>(destination);
        const uintptr_t src_addr = reinterpret_cast<uintptr_t>(source);
        if (dst_addr == src_addr) return;
        const bool reverse = (destination_stride > 0) ? (dst_addr > src_addr) : (dst_addr < src_addr);
        if (reverse) {
            for (int32_t i = count - 1; i >= 0; --i) {
                std::memmove(dst + static_cast<ptrdiff_t>(i) * destination_stride,
                             src + static_cast<ptrdiff_t>(i) * source_stride, elem);
            }
        } else {
            for (int32_t i = 0; i < count; ++i) {
                std::memmove(dst + static_cast<ptrdiff_t>(i) * destination_stride,
                             src + static_cast<ptrdiff_t>(i) * source_stride, elem);
            }
        }
        return;
    }

    // Special case: zero source stride only reads one element, so snapshot just `elem` bytes.
    if (source_stride == 0) {
        uint8_t stack_buf[256];
        std::vector<uint8_t> heap_buf;
        uint8_t* snap = stack_buf;
        if (elem > sizeof(stack_buf)) {
            heap_buf.resize(elem);
            snap = heap_buf.data();
        }
        std::memcpy(snap, src, elem);
        for (int32_t i = 0; i < count; ++i) {
            std::memcpy(dst + static_cast<ptrdiff_t>(i) * destination_stride, snap, elem);
        }
        return;
    }

    // General overlapping case (e.g. in-place reversal dstStride=+4, srcStride=-4, or
    // differing/sub-element strides): snapshot all `count` source elements before writing.
    const uint64_t total_u64 = uint64_t(elem) * uint64_t(count);
    constexpr uint64_t kMaxSnap =
        std::min<uint64_t>(uint64_t(std::numeric_limits<size_t>::max()),
                           uint64_t(std::numeric_limits<ptrdiff_t>::max()));
    if (total_u64 > kMaxSnap) return;
    const size_t total = size_t(total_u64);
    uint8_t stack_buf[256];
    std::vector<uint8_t> heap_buf;
    uint8_t* snap = stack_buf;
    if (total > sizeof(stack_buf)) {
        heap_buf.resize(total);
        snap = heap_buf.data();
    }
    for (int32_t i = 0; i < count; ++i) {
        std::memcpy(snap + size_t(i) * elem, src + static_cast<ptrdiff_t>(i) * source_stride, elem);
    }
    for (int32_t i = 0; i < count; ++i) {
        std::memcpy(dst + static_cast<ptrdiff_t>(i) * destination_stride, snap + size_t(i) * elem, elem);
    }
}

RADICAL_ICALL(
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCpyReplicate(System.Void*,System.Void*,System.Int32,System.Int32)",
    void, unsafe_utility_memcpy_replicate, (void* destination, void* source, int32_t size, int32_t count)) {
    if (!destination || !source || size <= 0 || count <= 0) return;
    const size_t elem = size_t(size);
    const uint64_t total = uint64_t(elem) * uint64_t(count);
    constexpr uint64_t kMaxBytes =
        std::min<uint64_t>(uint64_t(std::numeric_limits<size_t>::max()),
                           uint64_t(std::numeric_limits<ptrdiff_t>::max()));
    if (total > kMaxBytes) return;

    const uintptr_t dst_addr = reinterpret_cast<uintptr_t>(destination);
    const uintptr_t src_addr = reinterpret_cast<uintptr_t>(source);
    const uintptr_t max_addr = std::numeric_limits<uintptr_t>::max();
    if (total > uint64_t(max_addr - dst_addr) || uint64_t(elem) > uint64_t(max_addr - src_addr)) return;

    if (elem == 1) {
        const uint8_t value = *static_cast<const uint8_t*>(source);
        std::memset(destination, value, size_t(count));
        return;
    }

    const uintptr_t dst_end = dst_addr + size_t(total);
    const uintptr_t src_end = src_addr + elem;
    const bool overlaps = (src_addr < dst_end) && (dst_addr < src_end);

    auto* dst = static_cast<uint8_t*>(destination);
    if (!overlaps) {
        for (int32_t i = 0; i < count; ++i) {
            std::memcpy(dst + size_t(i) * elem, source, elem);
        }
        return;
    }

    uint8_t stack_copy[256];
    std::vector<uint8_t> heap_copy;
    uint8_t* snapshot = stack_copy;
    if (elem > sizeof(stack_copy)) {
        heap_copy.resize(elem);
        snapshot = heap_copy.data();
    }
    std::memcpy(snapshot, source, elem);
    for (int32_t i = 0; i < count; ++i) {
        std::memcpy(dst + size_t(i) * elem, snapshot, elem);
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
    const char* msg_ptr = msg_utf8.empty() ? "" : msg_utf8.data();
    const char* file_ptr = file_utf8.empty() ? "" : file_utf8.data();
    if (!file_utf8.empty()) {
        RERROR("unsafe", "%.*s:%d: %.*s", int(file_utf8.size()), file_ptr, line_number, int(msg_utf8.size()),
               msg_ptr);
    } else {
        RERROR("unsafe", "%.*s", int(msg_utf8.size()), msg_ptr);
    }
}
