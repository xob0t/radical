// Float transcendental functions that give the same bits on every platform Radical runs on.
//
// The C library's sinf, cosf, atan2f, powf ... differ between libms in the last bit (MinGW's UCRT, glibc,
// the Vita's newlib), and a 2D game's state carries such a bit forward: a body's rotation from Box2D's
// sinf/cosf, a pose's angle from atan2f, an Euler curve's quaternion. A route replayed on Windows and on
// Linux then parted after a few thousand frames (a Rubinite boss died 1,700 frames apart). These are
// computed with IEEE double arithmetic only (no libm call, no fused multiply-add; det_math.cpp is built
// with -ffp-contract=off), so they are bit-identical wherever the arithmetic is IEEE: MinGW and glibc on x86-64,
// Vita3K, and a PS Vita console with its float mode set to IEEE (the digest in core/det_math_digest.h, checked by the
// unit test and the Vita's engine probes). A console starts its threads with flush-to-zero and default NaN on (FPSCR
// FZ, DN): there exp, log, pow and atan2 differ from the PC's where an input, an intermediate or the result is
// subnormal (|x| < 1.2e-38), as plain float arithmetic does; everything else is the same bits.
//
// Accuracy: the value is evaluated in double precision with fdlibm's kernels and rounded once to float,
// so it is the correctly rounded float except, rarely, when the exact value lies within about 2^-50 of
// a rounding boundary (and, for |x| >= 2^20, sin/cos/tan carry about 33 bits). Special values follow C99
// Annex F (NaN, infinities, signed zeros).
//
// Engine code whose result reaches simulated state (physics, animation, transforms, Random, particles)
// calls these instead of std::sin and friends. The double overloads are deleted so a call with a double
// argument doesn't narrow silently.
#pragma once

namespace radical::detmath {

float sin(float x);
float cos(float x);
void sincos(float x, float& s, float& c);
struct SinCos {
    float s, c;
};
inline SinCos sincos(float x) {
    SinCos r;
    sincos(x, r.s, r.c);
    return r;
}
float tan(float x);
float asin(float x);
float acos(float x);
float atan(float x);
float atan2(float y, float x);
float exp(float x);
float log(float x);
float pow(float x, float y);
float hypot(float x, float y);

double sin(double) = delete;
double cos(double) = delete;
double tan(double) = delete;
double asin(double) = delete;
double acos(double) = delete;
double atan(double) = delete;
double atan2(double, double) = delete;
double exp(double) = delete;
double log(double) = delete;
double pow(double, double) = delete;
double hypot(double, double) = delete;

}  // namespace radical::detmath
