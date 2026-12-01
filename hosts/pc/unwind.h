// Win64 stack frame stepping for PC crash handlers (hosts/pc/main.cpp).
// Allocation-free and lock-free so it is safe to call from VEH / SEH / unhandled exception filters.
#pragma once

#include <cstddef>
#include <cstdint>
#include <windows.h>

namespace radical::pc_unwind {

inline bool readable_memory(uintptr_t addr, size_t n) {
    if (!addr || n == 0) return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const DWORD prot = mbi.Protect & 0xffu;
    const bool ok = prot == PAGE_READONLY || prot == PAGE_READWRITE || prot == PAGE_WRITECOPY ||
                    prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
    if (!ok) return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t end = base + mbi.RegionSize;
    return addr >= base && n <= end - addr;
}

// Validates a RUNTIME_FUNCTION and its UNWIND_INFO chain (both primary-entry indirection via
// UnwindData bit 0 and chained UNWIND_INFO via UNW_FLAG_CHAININFO) before calling RtlVirtualUnwind.
inline bool validate_unwind_chain(DWORD64 image_base, const RUNTIME_FUNCTION* fn) {
    constexpr int kMaxChainDepth = 16;
    for (int depth = 0; depth < kMaxChainDepth; depth++) {
        if (!readable_memory(uintptr_t(fn), sizeof(RUNTIME_FUNCTION))) return false;
        if (fn->UnwindData & 1u) {
            const uintptr_t primary = uintptr_t(image_base) + uintptr_t(fn->UnwindData & ~DWORD(1u));
            fn = reinterpret_cast<const RUNTIME_FUNCTION*>(primary);
            continue;
        }
        const uintptr_t unwind_addr = uintptr_t(image_base) + uintptr_t(fn->UnwindData);
        if (!readable_memory(unwind_addr, 4)) return false;
        const auto* hdr = reinterpret_cast<const uint8_t*>(unwind_addr);
        const uint8_t version = hdr[0] & 0x07u;
        const uint8_t flags = hdr[0] >> 3;
        if (version != 1 && version != 2) return false;
        const size_t code_slots = (size_t(hdr[2]) + 1u) & ~size_t(1u);
        const size_t codes_end = 4 + code_slots * 2;
        if (!readable_memory(unwind_addr, codes_end)) return false;
        if (flags & UNW_FLAG_CHAININFO) {
            fn = reinterpret_cast<const RUNTIME_FUNCTION*>(unwind_addr + codes_end);
            continue;
        }
        return true;
    }
    return false;
}

inline bool step_frame(CONTEXT& ctx) {
    const DWORD64 prev_rsp = ctx.Rsp;
    if (!readable_memory(uintptr_t(ctx.Rsp), sizeof(DWORD64))) return false;
    DWORD64 image_base = 0;
    PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image_base, nullptr);
    if (!fn) {
        // Leaf function: the return address is at [rsp].
        ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
        ctx.Rsp += 8;
        return ctx.Rip != 0 && ctx.Rsp > prev_rsp;
    }
    // Validate the runtime function entry and any chained UNWIND_INFO before calling RtlVirtualUnwind.
    // Do not require frame_reg to be readable here: during function prologues (before UWOP_SET_FPREG)
    // and epilogues (after restoring the frame register), frame_reg holds the caller's value, which
    // may be an arbitrary non-pointer integer; RtlVirtualUnwind handles prologue/epilogue unwinding
    // via RSP.
    if (!validate_unwind_chain(image_base, fn)) return false;
    void* handler_data = nullptr;
    DWORD64 establisher = 0;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx.Rip, fn, &ctx, &handler_data, &establisher, nullptr);
    return ctx.Rip != 0 && ctx.Rsp > prev_rsp;
}

}  // namespace radical::pc_unwind
