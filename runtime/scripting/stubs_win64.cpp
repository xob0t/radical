// Win64 thunks for icalls.
//
// Every icall we register is a tiny thunk in executable memory:
//
//   stub:      mov r10, index ; mov rax, radical_stub_entry ; jmp rax
//   counting:  mov r10, index ; mov r11, target ; mov rax, radical_counting_entry ; jmp rax
//
// The thunk does not touch the stack, so at the common entry the stack is exactly as the
// caller left it: the return address at [rsp], the shadow space above it, any stack
// arguments above that.
//
// radical_stub_entry calls radical_stub_called(index, rcx, return address) and returns its
// result in RAX with XMM0 zeroed, so integer, pointer, float and small-struct returns all read
// zero, and hidden-pointer struct returns get a zeroed buffer back in RAX (the C side zeroes
// the buffer at RCX and returns RCX).
//
// radical_counting_entry saves the four argument registers (integer and XMM), calls
// radical_icall_entered(index, return address, save area), restores them and tail-jumps to the target,
// which then sees the original arguments, stack and return address.
//
// Both entries carry SEH unwind info (.seh_*), so native stack walks and C++ exception
// unwinding can pass through them.
#include <windows.h>

#include <cstdint>
#include <cstring>

#include "core/log.h"
#include "scripting/icalls.h"

extern "C" void radical_stub_entry();
extern "C" void radical_counting_entry();

asm(R"(
    .text
    .p2align 4
    .globl radical_stub_entry
    .def radical_stub_entry; .scl 2; .type 32; .endef
    .seh_proc radical_stub_entry
radical_stub_entry:
    subq $40, %rsp
    .seh_stackalloc 40
    .seh_endprologue
    movq 40(%rsp), %r8
    movq %rcx, %rdx
    movq %r10, %rcx
    call radical_stub_called
    xorps %xmm0, %xmm0
    addq $40, %rsp
    ret
    .seh_endproc

    .p2align 4
    .globl radical_counting_entry
    .def radical_counting_entry; .scl 2; .type 32; .endef
    .seh_proc radical_counting_entry
radical_counting_entry:
    pushq %rcx
    .seh_pushreg %rcx
    pushq %rdx
    .seh_pushreg %rdx
    pushq %r8
    .seh_pushreg %r8
    pushq %r9
    .seh_pushreg %r9
    pushq %r11
    .seh_pushreg %r11
    subq $96, %rsp
    .seh_stackalloc 96
    .seh_endprologue
    movups %xmm0, 32(%rsp)
    movups %xmm1, 48(%rsp)
    movups %xmm2, 64(%rsp)
    movups %xmm3, 80(%rsp)
    movq %r10, %rcx
    movq 136(%rsp), %rdx
    leaq 32(%rsp), %r8
    call radical_icall_entered
    movups 32(%rsp), %xmm0
    movups 48(%rsp), %xmm1
    movups 64(%rsp), %xmm2
    movups 80(%rsp), %xmm3
    addq $96, %rsp
    popq %r11
    popq %r9
    popq %r8
    popq %rdx
    popq %rcx
    jmp *%r11
    .seh_endproc
)");

namespace radical::icalls {

namespace {

constexpr size_t kThunkSize = 48;
constexpr size_t kBlockSize = 64 * 1024;
uint8_t* g_block = nullptr;
size_t g_used = kBlockSize;

uint8_t* alloc_thunk() {
    if (g_used + kThunkSize > kBlockSize) {
        g_block = static_cast<uint8_t*>(VirtualAlloc(nullptr, kBlockSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!g_block) {
            RERROR("stubs", "VirtualAlloc failed: %lu", GetLastError());
            return nullptr;
        }
        g_used = 0;
    }
    uint8_t* p = g_block + g_used;
    g_used += kThunkSize;
    std::memset(p, 0xcc, kThunkSize);
    return p;
}

uint8_t* emit_mov_imm64(uint8_t* p, uint8_t rex, uint8_t opcode, uint64_t value) {
    *p++ = rex;
    *p++ = opcode;
    std::memcpy(p, &value, 8);
    return p + 8;
}

}  // namespace

size_t thunk_capacity() { return SIZE_MAX; }  // made as needed; alloc_thunk failing fails the binding

void* make_stub_thunk(size_t index) {
    uint8_t* start = alloc_thunk();
    if (!start) return nullptr;
    uint8_t* p = start;
    p = emit_mov_imm64(p, 0x49, 0xba, index);                                          // mov r10, imm64
    p = emit_mov_imm64(p, 0x48, 0xb8, reinterpret_cast<uint64_t>(&radical_stub_entry));  // mov rax, imm64
    *p++ = 0xff;                                                                         // jmp rax
    *p++ = 0xe0;
    FlushInstructionCache(GetCurrentProcess(), start, kThunkSize);
    return start;
}

void* make_counting_thunk(size_t index, void* target) {
    uint8_t* start = alloc_thunk();
    if (!start) return nullptr;
    uint8_t* p = start;
    p = emit_mov_imm64(p, 0x49, 0xba, index);                                              // mov r10, imm64
    p = emit_mov_imm64(p, 0x49, 0xbb, reinterpret_cast<uint64_t>(target));                 // mov r11, imm64
    p = emit_mov_imm64(p, 0x48, 0xb8, reinterpret_cast<uint64_t>(&radical_counting_entry));  // mov rax, imm64
    *p++ = 0xff;                                                                             // jmp rax
    *p++ = 0xe0;
    FlushInstructionCache(GetCurrentProcess(), start, kThunkSize);
    return start;
}

}  // namespace radical::icalls
