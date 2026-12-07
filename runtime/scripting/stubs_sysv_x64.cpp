// System V AMD64 (Linux x86-64) thunks for icalls, the counterpart of stubs_win64.cpp.
//
// Every icall we register is a tiny thunk in executable memory (mmap):
//
//   stub:      movabs index, %r10 ; movabs radical_stub_entry, %rax ; jmp *%rax
//   counting:  movabs index, %r10 ; movabs target, %r11 ; movabs radical_counting_entry, %rax ; jmp *%rax
//
// The thunk does not touch the stack, so at the common entry %rsp is 8 mod 16 with the caller's
// return address at (%rsp) and any stack arguments above it.
//
// radical_stub_entry calls radical_stub_called(index, rdi, return_address), returning its result
// in %rax with %rdx, %xmm0 and %xmm1 zeroed so scalar, float, and <= 16-byte struct returns all
// read zero, and > 16-byte hidden-pointer struct returns get the zeroed buffer pointer back in %rax.
//
// radical_counting_entry saves all six integer argument registers, %r11, %rax, and %xmm0-%xmm7,
// calls radical_icall_entered(index, return_address, save_area), restores them, and tail-jumps to
// the target in %r11. Both entries carry DWARF CFI directives so C++ exceptions unwind cleanly.
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sys/mman.h>

#include "core/log.h"
#include "scripting/icalls.h"

#if !defined(__x86_64__)
#error "stubs_sysv_x64.cpp requires x86-64 System V ABI"
#endif

extern "C" void radical_stub_entry();
extern "C" void radical_counting_entry();

asm(R"(
    .text
    .p2align 4
    .globl radical_stub_entry
    .type radical_stub_entry, @function
radical_stub_entry:
    .cfi_startproc
    subq $8, %rsp
    .cfi_def_cfa_offset 16
    movq 8(%rsp), %rdx
    movq %rdi, %rsi
    movq %r10, %rdi
    call radical_stub_called@PLT
    xorl %edx, %edx
    xorps %xmm0, %xmm0
    xorps %xmm1, %xmm1
    addq $8, %rsp
    .cfi_def_cfa_offset 8
    ret
    .cfi_endproc
    .size radical_stub_entry, .-radical_stub_entry

    .p2align 4
    .globl radical_counting_entry
    .type radical_counting_entry, @function
radical_counting_entry:
    .cfi_startproc
    pushq %rdi
    .cfi_def_cfa_offset 16
    pushq %rsi
    .cfi_def_cfa_offset 24
    pushq %rdx
    .cfi_def_cfa_offset 32
    pushq %rcx
    .cfi_def_cfa_offset 40
    pushq %r8
    .cfi_def_cfa_offset 48
    pushq %r9
    .cfi_def_cfa_offset 56
    pushq %r11
    .cfi_def_cfa_offset 64
    pushq %rax
    .cfi_def_cfa_offset 72
    subq $136, %rsp
    .cfi_def_cfa_offset 208
    movups %xmm0, 0(%rsp)
    movups %xmm1, 16(%rsp)
    movups %xmm2, 32(%rsp)
    movups %xmm3, 48(%rsp)
    movups %xmm4, 64(%rsp)
    movups %xmm5, 80(%rsp)
    movups %xmm6, 96(%rsp)
    movups %xmm7, 112(%rsp)
    movq %r10, %rdi
    movq 200(%rsp), %rsi
    movq %rsp, %rdx
    call radical_icall_entered@PLT
    movups 0(%rsp), %xmm0
    movups 16(%rsp), %xmm1
    movups 32(%rsp), %xmm2
    movups 48(%rsp), %xmm3
    movups 64(%rsp), %xmm4
    movups 80(%rsp), %xmm5
    movups 96(%rsp), %xmm6
    movups 112(%rsp), %xmm7
    addq $136, %rsp
    .cfi_def_cfa_offset 72
    popq %rax
    .cfi_def_cfa_offset 64
    popq %r11
    .cfi_def_cfa_offset 56
    popq %r9
    .cfi_def_cfa_offset 48
    popq %r8
    .cfi_def_cfa_offset 40
    popq %rcx
    .cfi_def_cfa_offset 32
    popq %rdx
    .cfi_def_cfa_offset 24
    popq %rsi
    .cfi_def_cfa_offset 16
    popq %rdi
    .cfi_def_cfa_offset 8
    jmp *%r11
    .cfi_endproc
    .size radical_counting_entry, .-radical_counting_entry
)");

namespace radical::icalls {

namespace {

constexpr size_t kThunkSize = 48;
constexpr size_t kBlockSize = 64 * 1024;
uint8_t* g_block = nullptr;
size_t g_used = kBlockSize;

uint8_t* alloc_thunk() {
    if (g_used + kThunkSize > kBlockSize) {
        void* mem = ::mmap(nullptr, kBlockSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) {
            RERROR("stubs", "mmap failed: %d (%s)", errno, std::strerror(errno));
            return nullptr;
        }
        std::memset(mem, 0xcc, kBlockSize);
        g_block = static_cast<uint8_t*>(mem);
        g_used = 0;
    } else if (::mprotect(g_block, kBlockSize, PROT_READ | PROT_WRITE) != 0) {
        RERROR("stubs", "mprotect RW failed: %d (%s)", errno, std::strerror(errno));
        return nullptr;
    }
    uint8_t* p = g_block + g_used;
    g_used += kThunkSize;
    return p;
}

bool seal_thunk_block() {
    if (::mprotect(g_block, kBlockSize, PROT_READ | PROT_EXEC) != 0) {
        RERROR("stubs", "mprotect RX failed: %d (%s)", errno, std::strerror(errno));
        return false;
    }
    return true;
}

uint8_t* emit_mov_imm64(uint8_t* p, uint8_t rex, uint8_t opcode, uint64_t value) {
    *p++ = rex;
    *p++ = opcode;
    std::memcpy(p, &value, 8);
    return p + 8;
}

}  // namespace

size_t thunk_capacity() { return std::numeric_limits<size_t>::max(); }

void* make_stub_thunk(size_t index) {
    uint8_t* start = alloc_thunk();
    if (!start) return nullptr;
    uint8_t* p = start;
    p = emit_mov_imm64(p, 0x49, 0xba, uint64_t(index));                               // movabs index, %r10
    p = emit_mov_imm64(p, 0x48, 0xb8, reinterpret_cast<uintptr_t>(&radical_stub_entry));  // movabs entry, %rax
    *p++ = 0xff;
    *p++ = 0xe0;  // jmp *%rax
    if (!seal_thunk_block()) return nullptr;
    return start;
}

void* make_counting_thunk(size_t index, void* target) {
    uint8_t* start = alloc_thunk();
    if (!start) return nullptr;
    uint8_t* p = start;
    p = emit_mov_imm64(p, 0x49, 0xba, uint64_t(index));                                    // movabs index, %r10
    p = emit_mov_imm64(p, 0x49, 0xbb, reinterpret_cast<uintptr_t>(target));                // movabs target, %r11
    p = emit_mov_imm64(p, 0x48, 0xb8, reinterpret_cast<uintptr_t>(&radical_counting_entry));  // movabs entry, %rax
    *p++ = 0xff;
    *p++ = 0xe0;  // jmp *%rax
    if (!seal_thunk_block()) return nullptr;
    return start;
}

void trace_init() {}
void trace_frame(int) {}
void trace_close() {}
void trace_call(size_t, const void*) {}
void trace_stub(size_t) {}

}  // namespace radical::icalls
