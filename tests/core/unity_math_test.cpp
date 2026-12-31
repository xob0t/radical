// Unit tests of core/unity_math.h: the native halves of UnityEngine's Quaternion, Vector3,
// Matrix4x4, Mathf and Random, checked against values Unity's documented behaviour gives.
#include <cmath>
#include <cstdio>
#include <string>

#include "core/unity_math.h"
#include "test_assert.h"
#include "test_runner.h"

using namespace radical;
namespace um = radical::unity_math;

namespace {

using radical::test::expect;

bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }
bool near(const Vector3& a, const Vector3& b, float eps = 1e-4f) {
    return near(a.x, b.x, eps) && near(a.y, b.y, eps) && near(a.z, b.z, eps);
}
// q and -q are the same rotation.
bool same_rotation(const Quaternion& a, const Quaternion& b, float eps = 1e-4f) {
    return std::fabs(std::fabs(um::qdot(a, b)) - 1) <= eps;
}
std::string str(const Vector3& v) {
    char b[96];
    std::snprintf(b, sizeof b, "(%g, %g, %g)", v.x, v.y, v.z);
    return b;
}

constexpr float D = um::kPi / 180;

void euler_round_trips() {
    const Vector3 cases[] = {{0, 0, 0}, {10, 20, 30}, {-45, 170, 5}, {80, -100, 270}, {0, 90, 0}, {30, 0, -60}};
    for (const Vector3& e : cases) {
        Quaternion q = um::from_euler_rad({e.x * D, e.y * D, e.z * D});
        Vector3 back = um::to_euler_rad(q);
        Quaternion q2 = um::from_euler_rad(back);
        expect(same_rotation(q, q2), "euler round trip " + str(e) + " -> " + str({back.x / D, back.y / D, back.z / D}));
    }
    // Gimbal lock: x = 90 degrees still gives the same rotation back.
    Quaternion g = um::from_euler_rad({90 * D, 40 * D, 10 * D});
    expect(same_rotation(g, um::from_euler_rad(um::to_euler_rad(g))), "euler round trip at x = 90");
    // Unity: Quaternion.Euler(0, 90, 0) * forward = right.
    expect(near(rotate(um::from_euler_rad({0, 90 * D, 0}), {0, 0, 1}), {1, 0, 0}), "Euler(0,90,0) * forward = right");
    // Euler(0, 0, 90) * right = up.
    expect(near(rotate(um::from_euler_rad({0, 0, 90 * D}), {1, 0, 0}), {0, 1, 0}), "Euler(0,0,90) * right = up");
}

void ortho_normalize() {
    Vector3 n{3, 4, 0}, t{4, 2, 3};
    um::ortho_normalize(n, t);
    expect(near(n, {0.6f, 0.8f, 0}) && near(t, um::normalized({1.6f, -1.2f, 3})),
           "OrthoNormalize keeps the normal and projects the tangent");
    n = t = {0, 0, 0};
    um::ortho_normalize(n, t);
    expect(near(n, {1, 0, 0}) && near(t, {0, 1, 0}), "OrthoNormalize supplies axes for zero inputs");
    n = t = {0, 0, 2};
    um::ortho_normalize(n, t);
    expect(near(n, {0, 0, 1}) && near(t, {0, -1, 0}), "OrthoNormalize chooses a tangent for parallel inputs");
}

void inverse_and_look() {
    Quaternion q = um::from_euler_rad({10 * D, 20 * D, 30 * D});
    Quaternion id = q * um::inverse(q);
    expect(same_rotation(id, {0, 0, 0, 1}), "q * Inverse(q) = identity");

    Quaternion l = um::look_rotation({1, 0, 0}, {0, 1, 0});
    expect(near(rotate(l, {0, 0, 1}), {1, 0, 0}), "LookRotation(right) * forward = right");
    expect(near(rotate(l, {0, 1, 0}), {0, 1, 0}), "LookRotation(right) keeps up");
    Quaternion l2 = um::look_rotation({0, 0, -1}, {0, 1, 0});
    expect(near(rotate(l2, {0, 0, 1}), {0, 0, -1}), "LookRotation(back) * forward = back");
    Quaternion l3 = um::look_rotation({0, 1, 0}, {0, 1, 0});  // up parallel to forward
    expect(near(rotate(l3, {0, 0, 1}), {0, 1, 0}), "LookRotation(up, up) * forward = up");
    expect(same_rotation(um::look_rotation({0, 0, 0}, {0, 1, 0}), {0, 0, 0, 1}), "LookRotation(zero) = identity");

    Quaternion ft = um::from_to({1, 0, 0}, {0, 1, 0});
    expect(near(rotate(ft, {1, 0, 0}), {0, 1, 0}), "FromToRotation(right, up)");
    Quaternion opp = um::from_to({1, 0, 0}, {-1, 0, 0});
    expect(near(rotate(opp, {1, 0, 0}), {-1, 0, 0}), "FromToRotation(right, left)");

    Vector3 axis;
    float angle;
    um::to_axis_angle(um::axis_angle({0, 0, 1}, 60 * D), &axis, &angle);
    expect(near(angle, 60 * D) && near(axis, {0, 0, 1}), "ToAngleAxis(AngleAxis(60, z))");
}

void interpolation() {
    Quaternion a{0, 0, 0, 1}, b = um::axis_angle({0, 0, 1}, 90 * D);
    Quaternion half = um::slerp_unclamped(a, b, 0.5f);
    expect(same_rotation(half, um::axis_angle({0, 0, 1}, 45 * D)), "Slerp halfway = 45 degrees");
    expect(same_rotation(um::lerp_unclamped(a, b, 0), a), "Lerp at 0");
    expect(same_rotation(um::lerp_unclamped(a, b, 1), b), "Lerp at 1");

    Vector3 s = um::slerp({1, 0, 0}, {0, 2, 0}, 0.5f);
    expect(near(um::length(s), 1.5f) && near(s.x, s.y), "Vector3.Slerp: direction halfway, length lerped " + str(s));
    Vector3 rt = um::rotate_towards({1, 0, 0}, {0, 1, 0}, 30 * D, 0);
    expect(near(rt, {std::cos(30 * D), std::sin(30 * D), 0}), "RotateTowards 30 degrees " + str(rt));
    Vector3 rt2 = um::rotate_towards({1, 0, 0}, {0, 3, 0}, um::kPi, 1);
    expect(near(rt2, {0, 2, 0}), "RotateTowards reaches the direction, length +1 " + str(rt2));
}

void mathf() {
    // Integer lattice points are 0.5 (every gradient term is 0 there).
    expect(near(um::perlin_noise(3, 7), 0.5f), "PerlinNoise at a lattice point is 0.5");
    float lo = 1, hi = 0;
    for (int i = 0; i < 2000; i++) {
        float v = um::perlin_noise(i * 0.173f, i * 0.091f + 0.3f);
        lo = std::fmin(lo, v);
        hi = std::fmax(hi, v);
    }
    expect(lo >= -0.05f && hi <= 1.05f && hi - lo > 0.4f, "PerlinNoise spans about [0, 1]");
    expect(near(um::perlin_noise(1.25f, 2.5f), um::perlin_noise(1.25f, 2.5f)), "PerlinNoise is a function");

    const float halves[] = {0.0f, 1.0f, -2.5f, 65504.0f, 0.333251953125f, 6.103515625e-05f, 5.9604644775390625e-08f};
    for (float f : halves) expect(um::half_to_float(um::float_to_half(f)) == f, "half round trip " + std::to_string(f));
    expect(um::float_to_half(1.0f) == 0x3c00, "FloatToHalf(1) = 0x3c00");
    expect(um::float_to_half(1e6f) == 0x7c00, "FloatToHalf overflows to +inf");

    expect(near(um::gamma_to_linear(0.5f), 0.21404f), "GammaToLinearSpace(0.5)");
    expect(near(um::linear_to_gamma(um::gamma_to_linear(0.7f)), 0.7f), "gamma round trip");

    // Power-of-two helpers: exact match to Unity's Mathf.NextPowerOfTwo / ClosestPowerOfTwo / IsPowerOfTwo.
    struct PotCase {
        int32_t v, next, closest;
        bool is_pot;
    };
    const PotCase pot_cases[] = {
        {INT32_MIN, INT32_MIN, -1073741824, true},
        {-100, 0, 0, false},
        {-1, 0, 0, false},
        {0, 0, 0, true},
        {1, 1, 1, true},
        {2, 2, 2, true},
        {3, 4, 4, false},
        {4, 4, 4, true},
        {5, 8, 4, false},
        {6, 8, 8, false},
        {7, 8, 8, false},
        {8, 8, 8, true},
        {9, 16, 8, false},
        {1023, 1024, 1024, false},
        {1024, 1024, 1024, true},
        {1025, 2048, 1024, false},
        {0x3fffffff, 0x40000000, 0x40000000, false},
        {0x40000000, 0x40000000, 0x40000000, true},
        {0x40000001, INT32_MIN, -1073741824, false},
        {INT32_MAX, INT32_MIN, -1073741824, false},
    };
    for (const auto& c : pot_cases) {
        expect(um::next_power_of_two(c.v) == c.next, "NextPowerOfTwo(" + std::to_string(c.v) + ")");
        expect(um::closest_power_of_two(c.v) == c.closest, "ClosestPowerOfTwo(" + std::to_string(c.v) + ")");
        expect(um::is_power_of_two(c.v) == c.is_pot, "IsPowerOfTwo(" + std::to_string(c.v) + ")");
    }
}

void random_replay_state() {
    um::RandomState st{};
    expect(um::parse_random_state("00000000,00000001,Fedcba98,ffffffff", st) &&
               st.s[0] == 0 && st.s[1] == 1 && st.s[2] == 0xfedcba98u && st.s[3] == 0xffffffffu,
           "replay preserves unsigned state words in s0..s3 order");
    const char* invalid[] = {
        nullptr, "", "00000000,00000000,00000000,00000000", "00000001,00000002,00000003",
        "00000001,00000002,00000003,00000004,00000005", "00000001,00000002,00000003,00000004 ",
        "00000001,0000002,00000003,00000004", "000000001,00000002,00000003,00000004",
        "00000001,00000002:00000003,00000004", "00000001,00000002,00000003,0000000g",
        "0x000001,00000002,00000003,00000004", "+0000001,00000002,00000003,00000004",
    };
    for (const char* text : invalid) {
        expect(!um::parse_random_state(text, st), "invalid replay state rejected");
        expect(st.s[0] == 0 && st.s[1] == 1 && st.s[2] == 0xfedcba98u && st.s[3] == 0xffffffffu,
               "rejected state leaves all four words unchanged");
    }
    expect(um::parse_random_state("00000000,00000000,00000000,00000001", st) && um::random_next(st) == 1,
           "a single nonzero word suffices and parsing consumes no draws");
}

void random_tests() {
    um::RandomState a = um::random_seeded(42), b = um::random_seeded(42);
    bool same = true;
    for (int i = 0; i < 100; i++) same = same && um::random_next(a) == um::random_next(b);
    expect(same, "same seed, same sequence");
    um::RandomState c = um::random_seeded(43);
    expect(um::random_next(c) != um::random_next(a), "another seed, another sequence");

    um::RandomState st = um::random_seeded(1);
    bool in_range = true, int_range = true, neg_range = true;
    int hits[5] = {};
    float vmin = 1, vmax = 0;
    for (int i = 0; i < 20000; i++) {
        float f = um::random_range(st, -2, 3);
        in_range = in_range && f >= -2 && f <= 3;
        int n = um::random_range_int(st, 0, 5);
        int_range = int_range && n >= 0 && n < 5;
        if (n >= 0 && n < 5) hits[n]++;
        int m = um::random_range_int(st, 5, 2);  // (2, 5]
        neg_range = neg_range && m > 2 && m <= 5;
        float v = um::random_value(st);
        vmin = std::fmin(vmin, v);
        vmax = std::fmax(vmax, v);
    }
    expect(in_range, "Range(float) stays in [min, max]");
    expect(int_range, "Range(int) stays in [min, max)");
    expect(neg_range, "Range(int) with min > max stays in (max, min]");
    bool spread = true;
    for (int h : hits) spread = spread && h > 3500 && h < 4500;
    expect(spread, "Range(0, 5) hits each value about equally");
    expect(vmin < 0.01f && vmax > 0.99f, "value covers [0, 1]");
    expect(um::random_range_int(st, 7, 7) == 7, "Range(7, 7) = 7");
}

// Values captured from Unity's own UnityEngine.Random (seed 1234; published capture of Unity's
// Xorshift128: gist.github.com/macklinb/a00be6b616cbf20fa95e4227575fe50b).
void random_matches_unity() {
    um::RandomState st = um::random_seeded(1234);
    expect(um::random_range_int(st, 0, 2147483647) == 1315917191, "seed 1234: Range(0, int.MaxValue) = 1315917191");
    expect(um::random_range_int(st, 0, 2147483647) == 1348720129, "seed 1234: second Range(0, int.MaxValue) = 1348720129");
    st = um::random_seeded(1234);
    uint32_t words[30];
    for (uint32_t& w : words) w = um::random_next(st);
    expect(words[20] == 3593715923u && words[25] == 3760331560u && words[28] == 745993129u,
           "seed 1234: the captured words at draws 21, 26 and 29");
    expect(near(um::random_word_to_value(3593715923u), 0.4043221f, 1e-6f), "value for word 3593715923 = 0.4043221");
    expect(near(um::random_word_to_range(745993129u, 0, 100), 7.068896f, 1e-5f), "Range(0, 100) for word 745993129 = 7.068896");
    expect(near(um::random_word_to_range(3760331560u, 0, 100), 73.35463f, 1e-4f), "Range(0, 100) for word 3760331560 = 73.35463");

    um::RandomState r1 = um::random_seeded(7), r2 = um::random_seeded(7);
    Quaternion q = um::random_rotation(r1);
    for (int i = 0; i < 4; i++) um::random_next(r2);
    expect(um::random_next(r1) == um::random_next(r2), "Random.rotation takes four draws");
    expect(near(um::qdot(q, q), 1.0f), "Random.rotation is a unit quaternion");
    for (int i = 0; i < 64; i++) expect(um::random_rotation(r1).w >= 0, "Random.rotation has w >= 0, as Unity's");
}

void matrices() {
    float singular[16] = {1, 2, 3, 0, 2, 4, 6, 0, 0, 0, 1, 0, 0, 0, 0, 1};  // two parallel columns
    float out[16];
    um::matrix_inverse(singular, out);
    bool zero = true;
    for (float f : out) zero = zero && f == 0;
    expect(zero, "Matrix4x4.inverse of a singular matrix is the zero matrix");
    expect(!um::matrix_inverse_3d_affine(singular, out), "Inverse3DAffine of a singular matrix is false");
    bool copied = true;
    for (int i = 0; i < 16; i++) copied = copied && out[i] == singular[i];
    expect(copied, "Inverse3DAffine of a singular matrix copies the input");

    // An affine matrix: scale 2 on x, then translate (1, 2, 3); column-major.
    float m[16] = {2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 2, 3, 1};
    float inv[16], inv4[16];
    expect(um::matrix_inverse_3d_affine(m, inv), "Inverse3DAffine of an invertible affine matrix is true");
    um::matrix_inverse(m, inv4);
    bool same = true;
    for (int i = 0; i < 16; i++) same = same && near(inv[i], inv4[i]);
    expect(same, "Inverse3DAffine agrees with the full inverse");
}

void edge_cases() {
    // Close to gimbal lock, but not in it: the angles come back.
    Quaternion q = um::from_euler_rad({89.2f * D, 40 * D, 90 * D});
    Vector3 e = um::to_euler_rad(q);
    Vector3 deg{e.x / D, e.y / D, e.z / D};
    expect(near(deg, {89.2f, 40, 90}, 0.01f), "Euler(89.2, 40, 90) round trips, got " + str(deg));

    // FromToRotation keeps a 0.05 degree turn.
    Vector3 b = rotate(um::axis_angle({0, 0, 1}, 0.05f * D), {1, 0, 0});
    Quaternion ft = um::from_to({1, 0, 0}, b);
    float angle = 2 * std::asin(std::sqrt(ft.x * ft.x + ft.y * ft.y + ft.z * ft.z)) / D;  // acos(w) loses it in float
    expect(near(angle, 0.05f, 0.005f), "FromToRotation of 0.05 degrees is not the identity");

    // Vector3.Slerp at t = 1 ends at b, even for nearly parallel inputs.
    Vector3 nb = rotate(um::axis_angle({0, 1, 0}, 0.02f * D), {0, 0, 2});
    expect(near(um::slerp({0, 0, 1}, nb, 1), nb, 1e-5f), "Slerp(a, b, 1) = b for nearly parallel a, b");

    // RotateTowards with a negative angle turns away from the target, and stops at its opposite.
    Vector3 away = um::rotate_towards({1, 0, 0}, {0, 1, 0}, -30 * D, 0);
    expect(near(away, {std::cos(30 * D), -std::sin(30 * D), 0}), "RotateTowards(-30 degrees) turns away: " + str(away));
    Vector3 far = um::rotate_towards({1, 0, 0}, {0, 1, 0}, -1000 * D, 0);
    expect(near(far, {0, -1, 0}), "RotateTowards with a large negative angle stops at the opposite: " + str(far));
}

}  // namespace

RADICAL_TEST_MAIN() {
    random_replay_state();
    random_matches_unity();
    matrices();
    edge_cases();
    euler_round_trips();
    ortho_normalize();
    inverse_and_look();
    interpolation();
    mathf();
    random_tests();
    return radical::test::summary("unity_math");
}
