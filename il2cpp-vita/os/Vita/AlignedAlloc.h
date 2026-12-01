// Radical: POSIX posix_memalign validation and allocation wrapper (os/Vita/Stubs.cpp).
// Plain C++ with no Vita headers so it can be unit-tested on PC (tests/vita-il2cpp/device_path_test.cpp).
#pragma once

#include <cerrno>
#include <cstddef>

namespace radical_vita {

// POSIX requires alignment to be a power of two and a multiple of sizeof(void*).
// Because sizeof(void*) is a power of two, those two conditions are equivalent to
// alignment >= sizeof(void*) and (alignment & (alignment - 1)) == 0.
inline bool valid_posix_memalign_alignment(size_t alignment) {
    return alignment >= sizeof(void*) && (alignment & (alignment - 1)) == 0;
}

template <class AllocFn>
int posix_memalign_with(void** out, size_t alignment, size_t size, AllocFn&& alloc_aligned) {
    if (!out || !valid_posix_memalign_alignment(alignment)) return EINVAL;
    void* p = alloc_aligned(alignment, size ? size : 1);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}

}  // namespace radical_vita
