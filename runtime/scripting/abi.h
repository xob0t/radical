// Calling-convention rules the icall binder needs, as pure functions of a struct's native layout, so they can be
// tested on any host (tests/scripting/abi_test.cpp). The layout comes from IL2CPP's metadata (field offsets and value
// sizes), which is what the generated C++ structs are laid out by.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace radical::icalls::abi {

enum class LeafKind : uint8_t { Other, Float32, Float64 };

// One scalar of a struct, nested structs flattened: its offset from the struct's start and its kind.
struct Leaf {
    uint32_t offset;
    LeafKind kind;
};

// 32-bit ARM, AAPCS with VFP arguments (-mfloat-abi=hard, the PS Vita): a struct result of `size` bytes comes back
// in r0 when it is at most 4 bytes, in s0-s3 or d0-d3 when it is a homogeneous floating-point aggregate (one to four
// leaves, all float or all double, that tile the struct with no padding: GCC's aapcs_vfp_sub_candidate), and through
// memory at the address the caller passes in r0 otherwise. Overlapping leaves (an explicit-layout union) count once
// per offset. Returns true for memory.
bool aapcs_vfp_returns_in_memory(int32_t size, const std::vector<Leaf>& leaves);

// AAPCS64 returns up to 16 bytes in x0/x1, and up to four homogeneous floating-point
// members in v0-v3 regardless of size. Other large results use the pointer in x8.
inline bool aapcs64_returns_in_memory(int32_t size, const std::vector<Leaf>& leaves) {
    return size > 16 && aapcs_vfp_returns_in_memory(size, leaves);
}

// Win64: a struct of 1, 2, 4 or 8 bytes comes back in RAX, any other through the pointer the caller passes in RCX.
bool win64_returns_in_memory(int32_t size);

// System V AMD64 (Linux x86-64): trivial structs up to 16 bytes come back in registers (RAX/RDX and/or XMM0/XMM1);
// larger structs come back through the hidden pointer the caller passes in RDI (returned in RAX).
bool sysv_x64_returns_in_memory(int32_t size);

// The thunk tables have room for `capacity` icalls (stubs_arm.S's fixed tables; Win64's pool). Binding `needed`
// icalls that need thunks must fail, not fall back, when they don't fit.
inline bool thunks_fit(size_t needed, size_t capacity) { return needed <= capacity; }

}  // namespace radical::icalls::abi
