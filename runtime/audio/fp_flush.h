// Denormal floats: recursive filters (a reverb's, a compressor's envelope) decaying towards zero pass through the
// subnormal range, where x86 arithmetic costs many times more. The mixer thread runs its blocks inside this scope,
// which sets the SSE control register's flush-to-zero and denormals-are-zero bits and puts them back after. Elsewhere
// it does nothing (the PS Vita's mixer keeps the reverbs off by default, and they flush their own filter states).
#pragma once

#if defined(__SSE__) || defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#define RADICAL_AUDIO_HAS_FTZ 1
#endif

namespace radical::audio {

class ScopedFlushDenormals {
public:
#if defined(RADICAL_AUDIO_HAS_FTZ)
    ScopedFlushDenormals() : saved_(_mm_getcsr()) { _mm_setcsr(saved_ | 0x8040u); }  // FTZ (bit 15) | DAZ (bit 6)
    ~ScopedFlushDenormals() { _mm_setcsr(saved_); }
#else
    ScopedFlushDenormals() {}
#endif
    ScopedFlushDenormals(const ScopedFlushDenormals&) = delete;
    ScopedFlushDenormals& operator=(const ScopedFlushDenormals&) = delete;

private:
#if defined(RADICAL_AUDIO_HAS_FTZ)
    unsigned saved_;
#endif
};

}  // namespace radical::audio
