"""Verifies PC and PS Vita (-D__vita__) icall registration parity for runtime/bindings/jobs_burst.cpp."""

from __future__ import annotations

import importlib.util
import sys
from pathlib import Path

EXPECTED_ICALLS = (
    # BurstCompilerService
    "Unity.Burst.LowLevel.BurstCompilerService::GetOrCreateSharedMemory(UnityEngine.Hash128&,System.UInt32,System.UInt32)",
    "Unity.Burst.LowLevel.BurstCompilerService::CompileAsyncDelegateMethod_Injected(System.Object,UnityEngine.Bindings.ManagedSpanWrapper&)",
    "Unity.Burst.LowLevel.BurstCompilerService::CompileAsyncDelegateMethod(System.Object,System.String)",
    "Unity.Burst.LowLevel.BurstCompilerService::GetAsyncCompiledAsyncDelegateMethod(System.Int32)",
    "Unity.Burst.LowLevel.BurstCompilerService::Log(System.Void*,Unity.Burst.LowLevel.BurstCompilerService/BurstLogType,System.Byte*,System.Byte*,System.Int32)",
    "Unity.Burst.LowLevel.BurstCompilerService::RuntimeLog(System.Void*,Unity.Burst.LowLevel.BurstCompilerService/BurstLogType,System.Byte*,System.Byte*,System.Int32)",
    "Unity.Burst.LowLevel.BurstCompilerService::LoadBurstLibrary_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
    "Unity.Burst.LowLevel.BurstCompilerService::InitializeInternal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,Unity.Burst.LowLevel.BurstCompilerService/ExtractCompilerFlags,UnityEngine.Bindings.ManagedSpanWrapper&)",
    "Unity.Burst.LowLevel.BurstCompilerService::GetDisassembly_Injected(System.Reflection.MethodInfo,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&)",
    "Unity.Burst.LowLevel.BurstCompilerService::GetMethodSignature_Injected(System.Reflection.MethodInfo,UnityEngine.Bindings.ManagedSpanWrapper&)",
    # JobsUtility
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::CreateJobReflectionData(System.Type,System.Type,System.Object,System.Object,System.Object)",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::CreateJobReflectionData(System.Type,System.Type,Unity.Jobs.LowLevel.Unsafe.JobType,System.Object,System.Object,System.Object)",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::Schedule_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,Unity.Jobs.JobHandle&)",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::ScheduleParallelFor_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,System.Int32,System.Int32,Unity.Jobs.JobHandle&)",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::ScheduleParallelForDeferArraySize_Injected(Unity.Jobs.LowLevel.Unsafe.JobsUtility/JobScheduleParameters&,System.Int32,System.Void*,System.Void*,Unity.Jobs.JobHandle&)",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetWorkStealingRange(Unity.Jobs.LowLevel.Unsafe.JobRanges&,System.Int32,System.Int32&,System.Int32&)",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_ThreadIndexCount()",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_ThreadIndex()",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_IsExecutingJob()",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::set_JobCompilerEnabled(System.Boolean)",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_JobCompilerEnabled()",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_JobWorkerMaximumCount()",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetJobQueueWorkerThreadCount()",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::SetJobQueueMaximumActiveThreadCount(System.Int32)",
    "Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetJobBatchingEnabled()",
    # JobHandle
    "Unity.Jobs.JobHandle::ScheduleBatchedJobsAndComplete(Unity.Jobs.JobHandle&)",
    "Unity.Jobs.JobHandle::ScheduleBatchedJobs()",
    "Unity.Jobs.JobHandle::ScheduleBatchedJobsAndIsCompleted(Unity.Jobs.JobHandle&)",
    "Unity.Jobs.JobHandle::ScheduleBatchedJobsAndCompleteAll(System.Void*,System.Int32)",
    "Unity.Jobs.JobHandle::CombineDependenciesInternal2_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)",
    "Unity.Jobs.JobHandle::CombineDependenciesInternal3_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)",
    "Unity.Jobs.JobHandle::CombineDependenciesInternalPtr_Injected(System.Void*,System.Int32,Unity.Jobs.JobHandle&)",
    "Unity.Jobs.JobHandle::CheckFenceIsDependencyOrDidSyncFence_Injected(Unity.Jobs.JobHandle&,Unity.Jobs.JobHandle&)",
    # UnsafeUtility helpers
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCpyStride(System.Void*,System.Int32,System.Void*,System.Int32,System.Int32,System.Int32)",
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCpyReplicate(System.Void*,System.Void*,System.Int32,System.Int32)",
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::LeakRecord(System.IntPtr,Unity.Collections.LeakCategory,System.Int32)",
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::LeakErase(System.IntPtr,Unity.Collections.LeakCategory)",
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::GetLeakDetectionMode()",
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::SetLeakDetectionMode(Unity.Collections.NativeLeakDetectionMode)",
    "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::LogError_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)",
)


def main() -> int:
    repo_root = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path(__file__).resolve().parents[2]
    audit_path = repo_root / "tools" / "audit_icalls.py"
    spec = importlib.util.spec_from_file_location("audit_icalls", audit_path)
    audit = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(audit)

    pc_icalls, vita_icalls, backend = audit.extract_registered_icalls(
        repo_root, physics3d=False, navmesh=False, backend="auto"
    )

    failures: list[str] = []
    for name in EXPECTED_ICALLS:
        pc_src = pc_icalls.get(name)
        vita_src = vita_icalls.get(name)
        if pc_src != "runtime/bindings/jobs_burst.cpp":
            failures.append(f"PC missing or wrong source for {name}: {pc_src!r}")
        if vita_src != "runtime/bindings/jobs_burst.cpp":
            failures.append(f"Vita missing or wrong source for {name}: {vita_src!r}")

    pc_jobs_burst = {k for k, v in pc_icalls.items() if v == "runtime/bindings/jobs_burst.cpp"}
    vita_jobs_burst = {k for k, v in vita_icalls.items() if v == "runtime/bindings/jobs_burst.cpp"}
    if pc_jobs_burst != vita_jobs_burst:
        only_pc = sorted(pc_jobs_burst - vita_jobs_burst)
        only_vita = sorted(vita_jobs_burst - pc_jobs_burst)
        failures.append(f"PC/Vita mismatch in jobs_burst.cpp: only_pc={only_pc}, only_vita={only_vita}")

    if failures:
        for line in failures:
            print(f"FAIL: {line}", file=sys.stderr)
        return 1

    print(f"jobs_burst_parity: ok ({len(EXPECTED_ICALLS)} icalls verified on PC and Vita via {backend})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
