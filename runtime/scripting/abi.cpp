#include "scripting/abi.h"

#include <algorithm>

namespace radical::icalls::abi {

bool aapcs_vfp_returns_in_memory(int32_t size, const std::vector<Leaf>& leaves) {
    if (size <= 4) return false;
    if (leaves.empty()) return true;
    const LeafKind kind = leaves[0].kind;
    if (kind == LeafKind::Other) return true;
    const uint32_t base = kind == LeafKind::Float32 ? 4 : 8;
    std::vector<uint32_t> offsets;
    for (const Leaf& l : leaves) {
        if (l.kind != kind) return true;
        offsets.push_back(l.offset);
    }
    std::sort(offsets.begin(), offsets.end());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
    if (offsets.size() > 4) return true;
    for (size_t i = 0; i < offsets.size(); i++)
        if (offsets[i] != i * base) return true;  // padding, or a misaligned (packed) member
    return uint32_t(size) != offsets.size() * base;
}

bool win64_returns_in_memory(int32_t size) { return !(size == 1 || size == 2 || size == 4 || size == 8); }

bool sysv_x64_returns_in_memory(int32_t size) { return size > 16; }

}  // namespace radical::icalls::abi
