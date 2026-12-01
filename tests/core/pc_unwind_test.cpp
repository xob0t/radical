// Unit tests for Win64 crash stack unwinding (hosts/pc/unwind.h):
// - unwinding a frame-pointer function at its prologue (before rbp is set) and epilogue (after pop rbp)
//   succeeds even when rbp holds an unreadable non-pointer value;
// - chained UNWIND_INFO validation accepts valid chains and rejects unreadable chain targets.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <windows.h>

#include "pc/unwind.h"

extern "C" void unwind_test_fp_func();
extern "C" char unwind_test_fp_prologue[];
extern "C" char unwind_test_fp_epilogue[];

__asm__(
    ".text\n"
    ".globl unwind_test_fp_func\n"
    ".def unwind_test_fp_func; .scl 2; .type 32; .endef\n"
    ".seh_proc unwind_test_fp_func\n"
    "unwind_test_fp_func:\n"
    "unwind_test_fp_prologue:\n"
    "  pushq %rbp\n"
    "  .seh_pushreg %rbp\n"
    "  movq %rsp, %rbp\n"
    "  .seh_setframe %rbp, 0\n"
    "  .seh_endprologue\n"
    "  nop\n"
    "  popq %rbp\n"
    "unwind_test_fp_epilogue:\n"
    "  ret\n"
    ".seh_endproc\n");

namespace {

int g_passed = 0, g_failed = 0;

void expect(bool ok, const char* what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what);
        std::fflush(stdout);
    }
}

}  // namespace

int main() {
    using namespace radical::pc_unwind;

    // Sanity: verify our test function has a real RUNTIME_FUNCTION with frame_reg == RBP (5).
    DWORD64 image_base = 0;
    const uintptr_t prologue_rip = reinterpret_cast<uintptr_t>(unwind_test_fp_prologue);
    const uintptr_t epilogue_rip = reinterpret_cast<uintptr_t>(unwind_test_fp_epilogue);
    PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(prologue_rip, &image_base, nullptr);
    expect(fn != nullptr && !(fn->UnwindData & 1u), "test function has a RUNTIME_FUNCTION entry");
    if (fn && !(fn->UnwindData & 1u)) {
        const auto* hdr = reinterpret_cast<const uint8_t*>(uintptr_t(image_base) + uintptr_t(fn->UnwindData));
        expect((hdr[3] & 0x0fu) == 5, "test function UNWIND_INFO uses RBP as frame register");
    }

    // 1. Prologue fault: RBP still holds caller's non-pointer integer (0x1234), [RSP] holds return address.
    {
        const DWORD64 fake_ret = reinterpret_cast<DWORD64>(&main);
        alignas(16) DWORD64 fake_stack[8] = {fake_ret, 0, 0, 0, 0, 0, 0, 0};
        CONTEXT ctx{};
        ctx.Rip = prologue_rip;
        ctx.Rsp = reinterpret_cast<DWORD64>(&fake_stack[0]);
        ctx.Rbp = 0x1234;  // unreadable non-pointer value
        const bool stepped = step_frame(ctx);
        expect(stepped && ctx.Rip == fake_ret && ctx.Rsp == reinterpret_cast<DWORD64>(&fake_stack[1]),
               "step_frame unwinds a prologue frame even when frame_reg (RBP) is unreadable");
    }

    // 2. Epilogue fault (after pop rbp, at ret): RBP already restored to caller's non-pointer integer (0x1234).
    {
        const DWORD64 fake_ret = reinterpret_cast<DWORD64>(&main);
        alignas(16) DWORD64 fake_stack[8] = {fake_ret, 0, 0, 0, 0, 0, 0, 0};
        CONTEXT ctx{};
        ctx.Rip = epilogue_rip;
        ctx.Rsp = reinterpret_cast<DWORD64>(&fake_stack[0]);
        ctx.Rbp = 0x1234;  // unreadable non-pointer value
        const bool stepped = step_frame(ctx);
        expect(stepped && ctx.Rip == fake_ret && ctx.Rsp == reinterpret_cast<DWORD64>(&fake_stack[1]),
               "step_frame unwinds an epilogue frame even when frame_reg (RBP) is unreadable");
    }

    // 3. Chained UNWIND_INFO validation: reject unreadable chain target, accept valid chain.
    {
        alignas(8) uint8_t buf[64] = {};
        const uintptr_t base = reinterpret_cast<uintptr_t>(buf);

        // Put a valid leaf UNWIND_INFO at offset 32: version=1, flags=0, prolog=0, codes=0, frame=0.
        buf[32 + 0] = 1;  // version 1, flags 0
        buf[32 + 1] = 0;
        buf[32 + 2] = 0;
        buf[32 + 3] = 0;

        // Put a chained UNWIND_INFO at offset 0: version=1, flags=UNW_FLAG_CHAININFO (0x04 << 3 = 0x20), codes=0.
        // Followed immediately at offset 4 by a chained RUNTIME_FUNCTION (12 bytes).
        buf[0] = 1 | (UNW_FLAG_CHAININFO << 3);
        buf[1] = 0;
        buf[2] = 0;
        buf[3] = 0;
        auto* chained = reinterpret_cast<RUNTIME_FUNCTION*>(buf + 4);
        chained->BeginAddress = 0;
        chained->EndAddress = 16;
        chained->UnwindData = 32;  // points to valid UNWIND_INFO at buf + 32

        RUNTIME_FUNCTION outer{};
        outer.BeginAddress = 0;
        outer.EndAddress = 16;
        outer.UnwindData = 0;  // buf + 0
        expect(validate_unwind_chain(base, &outer), "validate_unwind_chain accepts a valid chained UNWIND_INFO");

        // Now point the chained RUNTIME_FUNCTION at an unreadable RVA (e.g., 0x70000000 past buf).
        chained->UnwindData = 0x70000000u;
        expect(!validate_unwind_chain(base, &outer),
               "validate_unwind_chain rejects a chained UNWIND_INFO whose target is unreadable");

        // Also test primary indirection (UnwindData bit 0 set) pointing to a bad UNWIND_INFO.
        auto* primary = reinterpret_cast<RUNTIME_FUNCTION*>(buf + 48);
        primary->BeginAddress = 0;
        primary->EndAddress = 16;
        primary->UnwindData = 0x70000000u;  // unreadable UNWIND_INFO
        RUNTIME_FUNCTION indirect{};
        indirect.BeginAddress = 0;
        indirect.EndAddress = 16;
        indirect.UnwindData = 48u | 1u;  // points to primary at buf + 48
        expect(!validate_unwind_chain(base, &indirect),
               "validate_unwind_chain follows primary RUNTIME_FUNCTION indirection and rejects bad target");
    }

    std::printf("pc_unwind: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
