// UnityEngine.JsonUtility: ToJsonInternal / FromJsonInternal (Unity 6 _Injected and Unity 2020 direct).
//
// Serializes and deserializes Unity-serializable managed objects using IL2CPP field reflection:
// - Public instance fields and [SerializeField] private/protected/internal instance fields (excluding
//   static, const/literal, readonly/initonly, and [NonSerialized] fields), bases first.
// - Primitives (bool, char, sbyte/byte, short/ushort, int/uint, long/ulong, float, double with
//   RapidJSON Grisu2 shortest-round-trip formatting and NaN/Infinity support), <=32-bit enums,
//   strings (RFC 8259 escaping + \uXXXX surrogate pairs, C-string NUL truncation on write),
//   Unity built-in value types (Vector2/3/4, Quaternion, Color, Color32, Rect, Bounds,
//   Vector2Int, Vector3Int, RectInt, BoundsInt, LayerMask, Matrix4x4, Hash128),
//   UnityEngine.AnimationCurve, UnityEngine.Gradient, UnityEngine.Object references ({"instanceID":n}),
//   nested [Serializable] classes/structs (direct-cycle omitted, depth-limited to 10, declared-type
//   non-polymorphic serialization, default-constructed when null), single-dimensional arrays T[],
//   and System.Collections.Generic.List<T>.
// - Invokes ISerializationCallbackReceiver.OnBeforeSerialize (top-down) and OnAfterDeserialize
//   (bottom-up) on both classes and value-type structs.
// - Validates the entire input before mutating objectToOverwrite; malformed JSON, whitespace-only
//   JSON, non-object roots, and invalid target types raise System.ArgumentException without mutating
//   the target.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bindings/marshal.h"
#include "core/animation_curve.h"
#include "core/gradient.h"
#include "core/log.h"
#include "core/math.h"
#include "core/mutex.h"
#include "core/object.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

using namespace radical;
using managed::ManagedSpanWrapper;

namespace {

constexpr int kMaxJsonDepth = 64;
constexpr int kMaxUnityDepth = 10;

// --- RapidJSON-Compatible Grisu2 Double Formatting (MIT, Loitsch 2010) --------------------

struct DiyFp {
    uint64_t f = 0;
    int e = 0;

    DiyFp() = default;
    DiyFp(uint64_t fp, int exp) : f(fp), e(exp) {}

    explicit DiyFp(double d) {
        uint64_t u = 0;
        std::memcpy(&u, &d, sizeof u);
        const int biased_e = int((u & 0x7FF0000000000000ULL) >> 52);
        const uint64_t significand = u & 0x000FFFFFFFFFFFFFULL;
        if (biased_e != 0) {
            f = significand + (1ULL << 52);
            e = biased_e - 1075;
        } else {
            f = significand;
            e = -1074;
        }
    }

    DiyFp operator-(const DiyFp& rhs) const { return DiyFp(f - rhs.f, e); }

    DiyFp operator*(const DiyFp& rhs) const {
        const uint64_t a = f >> 32;
        const uint64_t b = f & 0xFFFFFFFFULL;
        const uint64_t c = rhs.f >> 32;
        const uint64_t d = rhs.f & 0xFFFFFFFFULL;
        const uint64_t ac = a * c;
        const uint64_t bc = b * c;
        const uint64_t ad = a * d;
        const uint64_t bd = b * d;
        uint64_t tmp = (bd >> 32) + (ad & 0xFFFFFFFFULL) + (bc & 0xFFFFFFFFULL);
        tmp += 1ULL << 31;  // round
        return DiyFp(ac + (ad >> 32) + (bc >> 32) + (tmp >> 32), e + rhs.e + 64);
    }

    DiyFp normalize() const {
        uint64_t nf = f;
        int ne = e;
        while ((nf & (0xFFC00000ULL << 32)) == 0) {
            nf <<= 10;
            ne -= 10;
        }
        while ((nf & (1ULL << 63)) == 0) {
            nf <<= 1;
            ne--;
        }
        return DiyFp(nf, ne);
    }

    DiyFp normalize_boundary() const {
        uint64_t nf = f;
        int ne = e;
        while ((nf & (1ULL << 53)) == 0) {
            nf <<= 1;
            ne--;
        }
        nf <<= 10;
        ne -= 10;
        return DiyFp(nf, ne);
    }

    void normalized_boundaries(DiyFp* minus, DiyFp* plus) const {
        DiyFp pl = DiyFp((f << 1) + 1, e - 1).normalize_boundary();
        DiyFp mi = (f == (1ULL << 52)) ? DiyFp((f << 2) - 1, e - 2) : DiyFp((f << 1) - 1, e - 1);
        mi.f <<= mi.e - pl.e;
        mi.e = pl.e;
        *plus = pl;
        *minus = mi;
    }
};

DiyFp get_cached_power(int e, int* K) {
    static constexpr uint64_t kCachedPowersF[87] = {
        0xfa8fd5a0081c0288ULL, 0xbaaee17fa23ebf76ULL, 0x8b16fb203055ac76ULL, 0xcf42894a5dce35eaULL,
        0x9a6bb0aa55653b2dULL, 0xe61acf033d1a45dfULL, 0xab70fe17c79ac6caULL, 0xff77b1fcbebcdc4fULL,
        0xbe5691ef416bd60cULL, 0x8dd01fad907ffc3cULL, 0xd3515c2831559a83ULL, 0x9d71ac8fada6c9b5ULL,
        0xea9c227723ee8bcbULL, 0xaecc49914078536dULL, 0x823c12795db6ce57ULL, 0xc21094364dfb5637ULL,
        0x9096ea6f3848984fULL, 0xd77485cb25823ac7ULL, 0xa086cfcd97bf97f4ULL, 0xef340a98172aace5ULL,
        0xb23867fb2a35b28eULL, 0x84c8d4dfd2c63f3bULL, 0xc5dd44271ad3cdbaULL, 0x936b9fcebb25c996ULL,
        0xdbac6c247d62a584ULL, 0xa3ab66580d5fdaf6ULL, 0xf3e2f893dec3f126ULL, 0xb5b5ada8aaff80b8ULL,
        0x87625f056c7c4a8bULL, 0xc9bcff6034c13053ULL, 0x964e858c91ba2655ULL, 0xdff9772470297ebdULL,
        0xa6dfbd9fb8e5b88fULL, 0xf8a95fcf88747d94ULL, 0xb94470938fa89bcfULL, 0x8a08f0f8bf0f156bULL,
        0xcdb02555653131b6ULL, 0x993fe2c6d07b7facULL, 0xe45c10c42a2b3b06ULL, 0xaa242499697392d3ULL,
        0xfd87b5f28300ca0eULL, 0xbce5086492111aebULL, 0x8cbccc096f5088ccULL, 0xd1b71758e219652cULL,
        0x9c40000000000000ULL, 0xe8d4a51000000000ULL, 0xad78ebc5ac620000ULL, 0x813f3978f8940984ULL,
        0xc097ce7bc90715b3ULL, 0x8f7e32ce7bea5c70ULL, 0xd5d238a4abe98068ULL, 0x9f4f2726179a2245ULL,
        0xed63a231d4c4fb27ULL, 0xb0de65388cc8ada8ULL, 0x83c7088e1aab65dbULL, 0xc45d1df942711d9aULL,
        0x924d692ca61be758ULL, 0xda01ee641a708deaULL, 0xa26da3999aef774aULL, 0xf209787bb47d6b85ULL,
        0xb454e4a179dd1877ULL, 0x865b86925b9bc5c2ULL, 0xc83553c5c8965d3dULL, 0x952ab45cfa97a0b3ULL,
        0xde469fbd99a05fe3ULL, 0xa59bc234db398c25ULL, 0xf6c69a72a3989f5cULL, 0xb7dcbf5354e9beceULL,
        0x88fcf317f22241e2ULL, 0xcc20ce9bd35c78a5ULL, 0x98165af37b2153dfULL, 0xe2a0b5dc971f303aULL,
        0xa8d9d1535ce3b396ULL, 0xfb9b7cd9a4a7443cULL, 0xbb764c4ca7a44410ULL, 0x8bab8eefb6409c1aULL,
        0xd01fef10a657842cULL, 0x9b10a4e5e9913129ULL, 0xe7109bfba19c0c9dULL, 0xac2820d9623bf429ULL,
        0x80444b5e7aa7cf85ULL, 0xbf21e44003acdd2dULL, 0x8e679c2f5e44ff8fULL, 0xd433179d9c8cb841ULL,
        0x9e19db92b4e31ba9ULL, 0xeb96bf6ebadf77d9ULL, 0xaf87023b9bf0ee6bULL,
    };
    static constexpr int16_t kCachedPowersE[87] = {
        -1220, -1193, -1166, -1140, -1113, -1087, -1060, -1034, -1007, -980, -954, -927,
        -901,  -874,  -847,  -821,  -794,  -768,  -741,  -715,  -688,  -661, -635, -608,
        -582,  -555,  -529,  -502,  -475,  -449,  -422,  -396,  -369,  -343, -316, -289,
        -263,  -236,  -210,  -183,  -157,  -130,  -103,  -77,   -50,   -24,  3,    30,
        56,    83,    109,   136,   162,   189,   216,   242,   269,   295,  322,  348,
        375,   402,   428,   455,   481,   508,   534,   561,   588,   614,  641,  667,
        694,   720,   747,   774,   800,   827,   853,   880,   907,   933,  960,  986,
        1013,  1039,  1066,
    };
    const double dk = (-61 - e) * 0.30102999566398114 + 347.0;
    unsigned k = static_cast<unsigned>(dk);
    if (dk - double(k) > 0.0) k++;
    unsigned index = (k >> 3) + 1;
    if (index >= 87) index = 86;
    *K = -(-348 + int(index << 3));
    return DiyFp(kCachedPowersF[index], kCachedPowersE[index]);
}

void grisu_round(char* buffer, int len, uint64_t delta, uint64_t rest, uint64_t ten_kappa, uint64_t wp_w) {
    while (rest < wp_w && delta - rest >= ten_kappa &&
           (rest + ten_kappa < wp_w || wp_w - rest > rest + ten_kappa - wp_w)) {
        buffer[len - 1]--;
        rest += ten_kappa;
    }
}

int count_decimal_digit32(uint32_t n) {
    if (n < 10u) return 1;
    if (n < 100u) return 2;
    if (n < 1000u) return 3;
    if (n < 10000u) return 4;
    if (n < 100000u) return 5;
    if (n < 1000000u) return 6;
    if (n < 10000000u) return 7;
    if (n < 100000000u) return 8;
    if (n < 1000000000u) return 9;
    return 10;
}

void grisu2_digit_gen(const DiyFp& W, const DiyFp& Mp, uint64_t delta, char* buffer, int* len, int* K) {
    static constexpr uint32_t kPow10[10] = {
        1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000,
    };
    const DiyFp one(1ULL << -Mp.e, Mp.e);
    const DiyFp wp_w = Mp - W;
    uint32_t p1 = static_cast<uint32_t>(Mp.f >> -one.e);
    uint64_t p2 = Mp.f & (one.f - 1);
    int kappa = count_decimal_digit32(p1);
    *len = 0;

    while (kappa > 0) {
        uint32_t d = 0;
        switch (kappa) {
            case 10: d = p1 / 1000000000u; p1 %= 1000000000u; break;
            case 9: d = p1 / 100000000u; p1 %= 100000000u; break;
            case 8: d = p1 / 10000000u; p1 %= 10000000u; break;
            case 7: d = p1 / 1000000u; p1 %= 1000000u; break;
            case 6: d = p1 / 100000u; p1 %= 100000u; break;
            case 5: d = p1 / 10000u; p1 %= 10000u; break;
            case 4: d = p1 / 1000u; p1 %= 1000u; break;
            case 3: d = p1 / 100u; p1 %= 100u; break;
            case 2: d = p1 / 10u; p1 %= 10u; break;
            case 1: d = p1; p1 = 0; break;
            default: break;
        }
        if (d || *len) buffer[(*len)++] = char('0' + d);
        kappa--;
        const uint64_t tmp = (uint64_t(p1) << -one.e) + p2;
        if (tmp <= delta) {
            *K += kappa;
            grisu_round(buffer, *len, delta, tmp, uint64_t(kPow10[kappa]) << -one.e, wp_w.f);
            return;
        }
    }

    for (;;) {
        p2 *= 10;
        delta *= 10;
        const char d = char(p2 >> -one.e);
        if (d || *len) buffer[(*len)++] = char('0' + d);
        p2 &= one.f - 1;
        kappa--;
        if (p2 < delta) {
            *K += kappa;
            const int idx = -kappa;
            // Matches RapidJSON's Grisu2 DigitGen exactly (kPow10 table cap at index < 9).
            grisu_round(buffer, *len, delta, p2, one.f, wp_w.f * (idx < 9 ? kPow10[idx] : 0u));
            return;
        }
    }
}

void format_rapidjson_double(std::string& out, double value) {
    if (std::isnan(value)) {
        out += "NaN";
        return;
    }
    if (std::isinf(value)) {
        out += (value < 0.0) ? "-Infinity" : "Infinity";
        return;
    }
    if (value == 0.0) {
        // Unity normalizes both +0.0 and -0.0 to "0.0".
        out += "0.0";
        return;
    }
    if (value < 0.0) {
        out.push_back('-');
        value = -value;
    }

    const DiyFp v(value);
    DiyFp w_m, w_p;
    v.normalized_boundaries(&w_m, &w_p);
    int K = 0;
    const DiyFp c_mk = get_cached_power(w_p.e, &K);
    const DiyFp W = v.normalize() * c_mk;
    DiyFp Wp = w_p * c_mk;
    DiyFp Wm = w_m * c_mk;
    Wm.f++;
    Wp.f--;

    char digits[32];
    int length = 0;
    grisu2_digit_gen(W, Wp, Wp.f - Wm.f, digits, &length, &K);

    // RapidJSON Prettify(digits, length, K)
    const int kk = length + K;
    if (length <= kk && kk <= 21) {
        out.append(digits, size_t(length));
        out.append(size_t(kk - length), '0');
        out += ".0";
    } else if (0 < kk && kk <= 21) {
        out.append(digits, size_t(kk));
        out.push_back('.');
        out.append(digits + kk, size_t(length - kk));
    } else if (-6 < kk && kk <= 0) {
        out += "0.";
        out.append(size_t(-kk), '0');
        out.append(digits, size_t(length));
    } else {
        out.push_back(digits[0]);
        if (length > 1) {
            out.push_back('.');
            out.append(digits + 1, size_t(length - 1));
        }
        out.push_back('e');
        char exp_buf[16];
        std::snprintf(exp_buf, sizeof exp_buf, "%d", kk - 1);
        out += exp_buf;
    }
}

// --- Number / String Coercion Helpers -----------------------------------------------------

std::string_view trim_ascii_ws(std::string_view s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
    return s.substr(a, b - a);
}

bool parse_double_lexeme(std::string_view raw, double& out) {
    const std::string_view s = trim_ascii_ws(raw);
    if (s.empty()) return false;
    if (s == "NaN") {
        out = std::numeric_limits<double>::quiet_NaN();
        return true;
    }
    if (s == "Infinity" || s == "+Infinity") {
        out = std::numeric_limits<double>::infinity();
        return true;
    }
    if (s == "-Infinity") {
        out = -std::numeric_limits<double>::infinity();
        return true;
    }
    std::string tmp(s);
    errno = 0;
    char* end = nullptr;
    double v = std::strtod(tmp.c_str(), &end);
    if (!end || end == tmp.c_str() || *end != '\0') return false;
    if (!std::isfinite(v)) return false;
    // Subnormal underflow (e.g. 5e-324, 1e-400) -> 0.0 (matching Unity's RapidJSON reader).
    // Check magnitude directly instead of relying on errno == ERANGE (newlib on Vita may not set it).
    if (v != 0.0 && std::fabs(v) < std::numeric_limits<double>::min()) {
        out = std::signbit(v) ? -0.0 : 0.0;
        return true;
    }
    out = v;
    return true;
}

bool ascii_iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

// --- RFC 8259 + RapidJSON NaN/Inf JSON DOM & Parser ---------------------------------------

struct JsonValue {
    enum class Kind : uint8_t { Null, Bool, Number, String, Array, Object };
    Kind kind = Kind::Null;
    bool bval = false;
    std::string sval;  // String contents, or raw number lexeme for Number (preserves 64-bit ints)
    std::vector<JsonValue> arr;
    std::vector<std::pair<std::string, JsonValue>> obj;

    const JsonValue* find(std::string_view key) const {
        if (kind != Kind::Object) return nullptr;
        // Duplicate keys: first occurrence wins, matching Unity / RapidJSON FindMember.
        for (const auto& kv : obj) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }

    bool to_double(double& out) const {
        if (kind == Kind::Number || kind == Kind::String) {
            if (parse_double_lexeme(sval, out)) return true;
        }
        out = 0.0;
        return false;
    }

    bool to_float(float& out) const {
        double d = 0.0;
        const bool ok = to_double(d);
        if (!ok) {
            out = 0.0f;
            return false;
        }
        if (std::isnan(d)) {
            out = std::numeric_limits<float>::quiet_NaN();
        } else if (d > double(std::numeric_limits<float>::max())) {
            out = std::numeric_limits<float>::infinity();
        } else if (d < -double(std::numeric_limits<float>::max())) {
            out = -std::numeric_limits<float>::infinity();
        } else {
            out = static_cast<float>(d);
        }
        return true;
    }

    bool to_bool(bool& out) const {
        if (kind == Kind::Bool) {
            out = bval;
            return true;
        }
        if (kind == Kind::Number) {
            double d = 0.0;
            out = parse_double_lexeme(sval, d) && d != 0.0;
            return true;
        }
        if (kind == Kind::String) {
            const std::string_view s = trim_ascii_ws(sval);
            if (ascii_iequals(s, "true")) {
                out = true;
                return true;
            }
            if (ascii_iequals(s, "false")) {
                out = false;
                return true;
            }
            double d = 0.0;
            if (parse_double_lexeme(s, d)) {
                out = (d != 0.0);
                return true;
            }
        }
        out = false;
        return false;
    }

    template <class T>
    bool to_signed(T& out) const {
        if (kind != Kind::Number && kind != Kind::String) {
            out = T(0);
            return false;
        }
        const std::string_view s = trim_ascii_ws(sval);
        if (s.empty()) {
            out = T(0);
            return false;
        }
        const bool has_frac = s.find('.') != std::string_view::npos || s.find('e') != std::string_view::npos ||
                              s.find('E') != std::string_view::npos;
        int64_t iv = 0;
        if (!has_frac) {
            std::string tmp(s);
            errno = 0;
            char* end = nullptr;
            const long long v = std::strtoll(tmp.c_str(), &end, 10);
            if (errno == ERANGE || !end || end == tmp.c_str() || *end != '\0') {
                out = T(0);
                return false;
            }
            iv = int64_t(v);
        } else {
            double d = 0.0;
            if (!parse_double_lexeme(s, d) || !std::isfinite(d)) {
                out = T(0);
                return false;
            }
            // Strict upper bound 2^63 (double(INT64_MAX) rounds up to 2^63, which is UB to cast).
            if (d < -9223372036854775808.0 || d >= 9223372036854775808.0) {
                out = T(0);
                return false;
            }
            iv = int64_t(d);
        }
        if constexpr (sizeof(T) <= 4) {
            // Unity's JSONRead reads 32-bit ints and narrows sub-32-bit types via C cast.
            if (iv < int64_t(std::numeric_limits<int32_t>::min()) ||
                iv > int64_t(std::numeric_limits<int32_t>::max())) {
                out = T(0);
                return false;
            }
            out = static_cast<T>(static_cast<int32_t>(iv));
            return true;
        } else {
            out = static_cast<T>(iv);
            return true;
        }
    }

    template <class T>
    bool to_unsigned(T& out) const {
        if (kind != Kind::Number && kind != Kind::String) {
            out = T(0);
            return false;
        }
        const std::string_view s = trim_ascii_ws(sval);
        if (s.empty()) {
            out = T(0);
            return false;
        }
        const bool has_frac = s.find('.') != std::string_view::npos || s.find('e') != std::string_view::npos ||
                              s.find('E') != std::string_view::npos;
        if constexpr (sizeof(T) < 4) {
            // Sub-32-bit unsigned (byte, ushort, char): Unity reads 32-bit signed/unsigned and truncates (e.g. 300->44, -5->251).
            int64_t iv = 0;
            if (!has_frac) {
                std::string tmp(s);
                errno = 0;
                char* end = nullptr;
                const long long v = std::strtoll(tmp.c_str(), &end, 10);
                if (errno == ERANGE || !end || end == tmp.c_str() || *end != '\0') {
                    out = T(0);
                    return false;
                }
                iv = int64_t(v);
            } else {
                double d = 0.0;
                if (!parse_double_lexeme(s, d) || !std::isfinite(d)) {
                    out = T(0);
                    return false;
                }
                if (d < double(std::numeric_limits<int32_t>::min()) ||
                    d > double(std::numeric_limits<uint32_t>::max())) {
                    out = T(0);
                    return false;
                }
                iv = int64_t(d);
            }
            if (iv < int64_t(std::numeric_limits<int32_t>::min()) ||
                iv > int64_t(std::numeric_limits<uint32_t>::max())) {
                out = T(0);
                return false;
            }
            out = static_cast<T>(iv);
            return true;
        } else {
            uint64_t uv = 0;
            if (!has_frac) {
                if (s[0] == '-') {
                    if (s == "-0") {
                        uv = 0;
                    } else if constexpr (sizeof(T) == 4) {
                        std::string tmp(s);
                        errno = 0;
                        char* end = nullptr;
                        const long long v = std::strtoll(tmp.c_str(), &end, 10);
                        if (errno == ERANGE || !end || end == tmp.c_str() || *end != '\0' ||
                            v < int64_t(std::numeric_limits<int32_t>::min())) {
                            out = T(0);
                            return false;
                        }
                        out = static_cast<T>(static_cast<uint32_t>(static_cast<int32_t>(v)));
                        return true;
                    } else {
                        out = T(0);
                        return false;
                    }
                } else {
                    std::string tmp(s);
                    errno = 0;
                    char* end = nullptr;
                    const unsigned long long v = std::strtoull(tmp.c_str(), &end, 10);
                    if (errno == ERANGE || !end || end == tmp.c_str() || *end != '\0') {
                        out = T(0);
                        return false;
                    }
                    uv = uint64_t(v);
                }
            } else {
                double d = 0.0;
                if (!parse_double_lexeme(s, d) || !std::isfinite(d)) {
                    out = T(0);
                    return false;
                }
                if (d < 0.0 || d >= 18446744073709551616.0) {
                    out = T(0);
                    return false;
                }
                uv = uint64_t(d);
            }
            if (uv > uint64_t(std::numeric_limits<T>::max())) {
                out = T(0);
                return false;
            }
            out = static_cast<T>(uv);
            return true;
        }
    }

    std::string to_string_coerced() const {
        switch (kind) {
            case Kind::String:
            case Kind::Number:
                return sval;
            case Kind::Bool:
                return bval ? "true" : "false";
            default:
                return {};
        }
    }
};

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(char(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(char(0xC0u | (cp >> 6)));
        out.push_back(char(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(char(0xE0u | (cp >> 12)));
        out.push_back(char(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(char(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(char(0xF0u | (cp >> 18)));
        out.push_back(char(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(char(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(char(0x80u | (cp & 0x3Fu)));
    }
}

class JsonParser {
public:
    explicit JsonParser(std::string_view src) : s_(src) {}

    bool parse(JsonValue& root, std::string& err) {
        skip_ws();
        if (!parse_value(root, 0, err)) return false;
        skip_ws();
        if (pos_ != s_.size()) {
            err = "unexpected trailing characters at offset " + std::to_string(pos_);
            return false;
        }
        return true;
    }

private:
    void skip_ws() {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') pos_++;
            else break;
        }
    }

    bool parse_hex4(uint32_t& out) {
        if (pos_ + 4 > s_.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; i++) {
            const char c = s_[pos_ + size_t(i)];
            uint32_t d = 0;
            if (c >= '0' && c <= '9') d = uint32_t(c - '0');
            else if (c >= 'a' && c <= 'f') d = uint32_t(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = uint32_t(c - 'A' + 10);
            else return false;
            v = (v << 4) | d;
        }
        pos_ += 4;
        out = v;
        return true;
    }

    bool parse_string(std::string& out, std::string& err) {
        if (pos_ >= s_.size() || s_[pos_] != '"') {
            err = "expected '\"' at offset " + std::to_string(pos_);
            return false;
        }
        pos_++;
        out.clear();
        while (pos_ < s_.size()) {
            const unsigned char c = static_cast<unsigned char>(s_[pos_++]);
            if (c == '"') return true;
            if (c < 0x20u) {
                err = "unescaped control character in string at offset " + std::to_string(pos_ - 1);
                return false;
            }
            if (c != '\\') {
                out.push_back(char(c));
                continue;
            }
            if (pos_ >= s_.size()) {
                err = "unterminated escape sequence in string";
                return false;
            }
            const char e = s_[pos_++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parse_hex4(cp)) {
                        err = "invalid \\uXXXX escape at offset " + std::to_string(pos_);
                        return false;
                    }
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') {
                            err = "unpaired high surrogate in string";
                            return false;
                        }
                        pos_ += 2;
                        uint32_t lo = 0;
                        if (!parse_hex4(lo) || lo < 0xDC00u || lo > 0xDFFFu) {
                            err = "invalid low surrogate in string";
                            return false;
                        }
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        err = "unpaired low surrogate in string";
                        return false;
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    err = "invalid escape '\\" + std::string(1, e) + "' at offset " + std::to_string(pos_ - 1);
                    return false;
            }
        }
        err = "unterminated string literal";
        return false;
    }

    bool parse_number(JsonValue& out, std::string& err) {
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') {
            pos_++;
            // RapidJSON kParseNanAndInfFlag accepts -Infinity
            if (s_.substr(pos_, 8) == "Infinity") {
                pos_ += 8;
                out.kind = JsonValue::Kind::Number;
                out.sval = "-Infinity";
                return true;
            }
        }
        if (pos_ >= s_.size()) {
            err = "unexpected end of number";
            return false;
        }
        if (s_[pos_] == '0') {
            pos_++;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') pos_++;
        } else {
            err = "invalid number at offset " + std::to_string(start);
            return false;
        }
        bool has_frac_or_exp = false;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            has_frac_or_exp = true;
            pos_++;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
                err = "expected digit after '.' at offset " + std::to_string(pos_);
                return false;
            }
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') pos_++;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            has_frac_or_exp = true;
            pos_++;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) pos_++;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
                err = "expected exponent digit at offset " + std::to_string(pos_);
                return false;
            }
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') pos_++;
        }
        out.kind = JsonValue::Kind::Number;
        out.sval.assign(s_.data() + start, pos_ - start);
        // RapidJSON rejects numeric literals that overflow double (e.g. 1e400) during parsing.
        if (has_frac_or_exp || out.sval.size() > 20) {
            errno = 0;
            char* end = nullptr;
            const double d = std::strtod(out.sval.c_str(), &end);
            if (!std::isfinite(d) || (errno == ERANGE && std::fabs(d) > 1.0)) {
                err = "number too big to be stored in double at offset " + std::to_string(start);
                return false;
            }
        }
        return true;
    }

    bool parse_array(JsonValue& out, int depth, std::string& err) {
        if (depth >= kMaxJsonDepth) {
            err = "JSON nesting depth exceeded";
            return false;
        }
        pos_++;  // '['
        out.kind = JsonValue::Kind::Array;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            pos_++;
            return true;
        }
        for (;;) {
            skip_ws();
            JsonValue elem;
            if (!parse_value(elem, depth + 1, err)) return false;
            out.arr.push_back(std::move(elem));
            skip_ws();
            if (pos_ >= s_.size()) {
                err = "unterminated array";
                return false;
            }
            if (s_[pos_] == ']') {
                pos_++;
                return true;
            }
            if (s_[pos_] != ',') {
                err = "expected ',' or ']' in array at offset " + std::to_string(pos_);
                return false;
            }
            pos_++;
        }
    }

    bool parse_object(JsonValue& out, int depth, std::string& err) {
        if (depth >= kMaxJsonDepth) {
            err = "JSON nesting depth exceeded";
            return false;
        }
        pos_++;  // '{'
        out.kind = JsonValue::Kind::Object;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            pos_++;
            return true;
        }
        for (;;) {
            skip_ws();
            std::string key;
            if (!parse_string(key, err)) return false;
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') {
                err = "expected ':' after key at offset " + std::to_string(pos_);
                return false;
            }
            pos_++;
            skip_ws();
            JsonValue val;
            if (!parse_value(val, depth + 1, err)) return false;
            out.obj.emplace_back(std::move(key), std::move(val));
            skip_ws();
            if (pos_ >= s_.size()) {
                err = "unterminated object";
                return false;
            }
            if (s_[pos_] == '}') {
                pos_++;
                return true;
            }
            if (s_[pos_] != ',') {
                err = "expected ',' or '}' in object at offset " + std::to_string(pos_);
                return false;
            }
            pos_++;
        }
    }

    bool parse_value(JsonValue& out, int depth, std::string& err) {
        if (pos_ >= s_.size()) {
            err = "unexpected end of input";
            return false;
        }
        const char c = s_[pos_];
        if (c == '{') return parse_object(out, depth, err);
        if (c == '[') return parse_array(out, depth, err);
        if (c == '"') {
            out.kind = JsonValue::Kind::String;
            return parse_string(out.sval, err);
        }
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number(out, err);
        if (s_.substr(pos_, 4) == "true") {
            pos_ += 4;
            out.kind = JsonValue::Kind::Bool;
            out.bval = true;
            return true;
        }
        if (s_.substr(pos_, 5) == "false") {
            pos_ += 5;
            out.kind = JsonValue::Kind::Bool;
            out.bval = false;
            return true;
        }
        if (s_.substr(pos_, 4) == "null") {
            pos_ += 4;
            out.kind = JsonValue::Kind::Null;
            return true;
        }
        if (s_.substr(pos_, 3) == "NaN") {
            pos_ += 3;
            out.kind = JsonValue::Kind::Number;
            out.sval = "NaN";
            return true;
        }
        if (s_.substr(pos_, 8) == "Infinity") {
            pos_ += 8;
            out.kind = JsonValue::Kind::Number;
            out.sval = "Infinity";
            return true;
        }
        err = "unexpected character '" + std::string(1, c) + "' at offset " + std::to_string(pos_);
        return false;
    }

    std::string_view s_;
    size_t pos_ = 0;
};

// --- JSON Writer --------------------------------------------------------------------------

class JsonWriter {
public:
    explicit JsonWriter(bool pretty) : pretty_(pretty) {}

    std::string take() { return std::move(out_); }

    void write_null() { out_ += "null"; }
    void write_bool(bool v) { out_ += v ? "true" : "false"; }

    void write_i64(int64_t v) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%lld", (long long)v);
        out_ += buf;
    }

    void write_u64(uint64_t v) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%llu", (unsigned long long)v);
        out_ += buf;
    }

    void write_float(float v) { format_rapidjson_double(out_, double(v)); }

    void write_double(double v) { format_rapidjson_double(out_, v); }

    void write_string(std::string_view s) {
        // Unity's JSONWrite passes C-strings to RapidJSON Writer::String(const char*), stopping at NUL.
        const size_t nul = s.find('\0');
        if (nul != std::string_view::npos) s = s.substr(0, nul);
        out_.push_back('"');
        for (unsigned char c : s) {
            switch (c) {
                case '"': out_ += "\\\""; break;
                case '\\': out_ += "\\\\"; break;
                case '\b': out_ += "\\b"; break;
                case '\f': out_ += "\\f"; break;
                case '\n': out_ += "\\n"; break;
                case '\r': out_ += "\\r"; break;
                case '\t': out_ += "\\t"; break;
                default:
                    if (c < 0x20u) {
                        char esc[8];
                        std::snprintf(esc, sizeof esc, "\\u%04x", unsigned(c));
                        out_ += esc;
                    } else {
                        out_.push_back(char(c));
                    }
                    break;
            }
        }
        out_.push_back('"');
    }

    void begin_object() {
        out_.push_back('{');
        indent_++;
        first_stack_.push_back(true);
    }

    void write_key(std::string_view key) {
        if (!first_stack_.back()) out_.push_back(',');
        first_stack_.back() = false;
        if (pretty_) {
            out_.push_back('\n');
            write_indent();
        }
        write_string(key);
        out_ += pretty_ ? ": " : ":";
    }

    void end_object() {
        const bool empty = first_stack_.back();
        first_stack_.pop_back();
        indent_--;
        if (pretty_ && !empty) {
            out_.push_back('\n');
            write_indent();
        }
        out_.push_back('}');
    }

    void begin_array() {
        out_.push_back('[');
        indent_++;
        first_stack_.push_back(true);
    }

    void begin_array_elem() {
        if (!first_stack_.back()) out_.push_back(',');
        first_stack_.back() = false;
        if (pretty_) {
            out_.push_back('\n');
            write_indent();
        }
    }

    void end_array() {
        const bool empty = first_stack_.back();
        first_stack_.pop_back();
        indent_--;
        if (pretty_ && !empty) {
            out_.push_back('\n');
            write_indent();
        }
        out_.push_back(']');
    }

private:
    void write_indent() {
        for (int i = 0; i < indent_; i++) out_ += "    ";
    }

    bool pretty_ = false;
    int indent_ = 0;
    std::vector<bool> first_stack_;
    std::string out_;
};

// --- IL2CPP Reflection Helpers for Unity JsonUtility --------------------------------------

struct JsonReflection {
    platform::Mutex mutex;
    std::atomic<bool> resolved_domain{false};
    Il2CppClass* serialize_field = nullptr;
    Il2CppClass* scriptable_object = nullptr;
    Il2CppClass* mono_behaviour = nullptr;
    Il2CppClass* unity_object = nullptr;
    Il2CppClass* callback_receiver = nullptr;
    uint32_t object_header = uint32_t(2 * sizeof(void*));

    void refresh() {
        if (resolved_domain.load(std::memory_order_acquire)) return;
        std::lock_guard<platform::Mutex> lock(mutex);
        if (resolved_domain.load(std::memory_order_relaxed)) return;
        if (!il2cpp::il2cpp_domain_get || !il2cpp::il2cpp_domain_get()) return;
        serialize_field = managed::find_class("UnityEngine", "SerializeField");
        scriptable_object = managed::find_class("UnityEngine", "ScriptableObject");
        mono_behaviour = managed::find_class("UnityEngine", "MonoBehaviour");
        unity_object = managed::find_class("UnityEngine", "Object");
        callback_receiver = managed::find_class("UnityEngine", "ISerializationCallbackReceiver");
        if (Il2CppClass* obj = managed::find_class("System", "Object")) {
            const int32_t sz = il2cpp::il2cpp_class_instance_size(obj);
            if (sz > 0) object_header = uint32_t(sz);
        }
        resolved_domain.store(true, std::memory_order_release);
    }
};

JsonReflection& jref() {
    static auto* r = new JsonReflection();
    r->refresh();
    return *r;
}

bool safe_cstr_eq(const char* a, const char* b) { return a && b && std::strcmp(a, b) == 0; }

bool is_unity_engine_ns(Il2CppClass* k) {
    return k && safe_cstr_eq(il2cpp::il2cpp_class_get_namespace(k), "UnityEngine");
}

bool is_animation_curve_class(Il2CppClass* k) {
    return k && !il2cpp::il2cpp_class_is_valuetype(k) && is_unity_engine_ns(k) &&
           safe_cstr_eq(il2cpp::il2cpp_class_get_name(k), "AnimationCurve");
}

bool is_gradient_class(Il2CppClass* k) {
    return k && !il2cpp::il2cpp_class_is_valuetype(k) && is_unity_engine_ns(k) &&
           safe_cstr_eq(il2cpp::il2cpp_class_get_name(k), "Gradient");
}

bool is_system_ns_non_serializable(Il2CppClass* k) {
    if (!k) return true;
    const char* ns = il2cpp::il2cpp_class_get_namespace(k);
    if (!ns) return false;
    return std::strcmp(ns, "System") == 0 || std::strncmp(ns, "System.", 7) == 0 ||
           std::strcmp(ns, "Microsoft") == 0 || std::strncmp(ns, "Microsoft.", 10) == 0;
}

bool is_list_class(Il2CppClass* k) {
    if (!k) return false;
    return safe_cstr_eq(il2cpp::il2cpp_class_get_namespace(k), "System.Collections.Generic") &&
           safe_cstr_eq(il2cpp::il2cpp_class_get_name(k), "List`1");
}

Il2CppClass* list_element_class(Il2CppClass* list_cls) {
    FieldInfo* items = il2cpp::il2cpp_class_get_field_from_name(list_cls, "_items");
    if (!items) return nullptr;
    Il2CppClass* arr_cls = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_field_get_type(items));
    return arr_cls ? il2cpp::il2cpp_class_get_element_class(arr_cls) : nullptr;
}

int element_stride(Il2CppClass* elem) {
    if (!elem) return 0;
    if (il2cpp::il2cpp_class_array_element_size) {
        int s = il2cpp::il2cpp_class_array_element_size(elem);
        if (s > 0) return s;
    }
    if (il2cpp::il2cpp_class_is_valuetype(elem)) {
        uint32_t align = 0;
        return il2cpp::il2cpp_class_value_size(elem, &align);
    }
    return int(sizeof(void*));
}

bool is_unity_object_class(Il2CppClass* k) {
    Il2CppClass* uobj = jref().unity_object ? jref().unity_object : managed::classes.object;
    return k && uobj && !il2cpp::il2cpp_class_is_valuetype(k) && managed::is_subclass(k, uobj);
}

enum class BuiltinStruct : uint8_t {
    None,
    Vector2,
    Vector3,
    Vector4,
    Quaternion,
    Color,
    Color32,
    Rect,
    Bounds,
    Vector2Int,
    Vector3Int,
    RectInt,
    BoundsInt,
    LayerMask,
    Matrix4x4,
    Hash128,
};

BuiltinStruct classify_builtin_struct(Il2CppClass* k) {
    if (!k || !il2cpp::il2cpp_class_is_valuetype(k) || !is_unity_engine_ns(k)) return BuiltinStruct::None;
    const char* n = il2cpp::il2cpp_class_get_name(k);
    if (!n) return BuiltinStruct::None;
    uint32_t align = 0;
    const int32_t sz = il2cpp::il2cpp_class_value_size(k, &align);
    if (std::strcmp(n, "Vector2") == 0 && sz == 8) return BuiltinStruct::Vector2;
    if (std::strcmp(n, "Vector3") == 0 && sz == 12) return BuiltinStruct::Vector3;
    if (std::strcmp(n, "Vector4") == 0 && sz == 16) return BuiltinStruct::Vector4;
    if (std::strcmp(n, "Quaternion") == 0 && sz == 16) return BuiltinStruct::Quaternion;
    if (std::strcmp(n, "Color") == 0 && sz == 16) return BuiltinStruct::Color;
    if (std::strcmp(n, "Color32") == 0 && sz == 4) return BuiltinStruct::Color32;
    if (std::strcmp(n, "Rect") == 0 && sz == 16) return BuiltinStruct::Rect;
    if (std::strcmp(n, "Bounds") == 0 && sz == 24) return BuiltinStruct::Bounds;
    if (std::strcmp(n, "Vector2Int") == 0 && sz == 8) return BuiltinStruct::Vector2Int;
    if (std::strcmp(n, "Vector3Int") == 0 && sz == 12) return BuiltinStruct::Vector3Int;
    if (std::strcmp(n, "RectInt") == 0 && sz == 16) return BuiltinStruct::RectInt;
    if (std::strcmp(n, "BoundsInt") == 0 && sz == 24) return BuiltinStruct::BoundsInt;
    if (std::strcmp(n, "LayerMask") == 0 && sz == 4) return BuiltinStruct::LayerMask;
    if (std::strcmp(n, "Matrix4x4") == 0 && sz == 64) return BuiltinStruct::Matrix4x4;
    if (std::strcmp(n, "Hash128") == 0 && sz == 16) return BuiltinStruct::Hash128;
    return BuiltinStruct::None;
}

bool is_primitive_type(int t) {
    switch (t) {
        case IL2CPP_TYPE_BOOLEAN:
        case IL2CPP_TYPE_CHAR:
        case IL2CPP_TYPE_I1:
        case IL2CPP_TYPE_U1:
        case IL2CPP_TYPE_I2:
        case IL2CPP_TYPE_U2:
        case IL2CPP_TYPE_I4:
        case IL2CPP_TYPE_U4:
        case IL2CPP_TYPE_I8:
        case IL2CPP_TYPE_U8:
        case IL2CPP_TYPE_R4:
        case IL2CPP_TYPE_R8:
            return true;
        default:
            return false;
    }
}

bool is_serializable_class(Il2CppClass* k, bool as_element);

bool is_serializable_field_type(const Il2CppType* type, bool as_element) {
    if (!type) return false;
    const int t = il2cpp::il2cpp_type_get_type(type);
    if (is_primitive_type(t) || t == IL2CPP_TYPE_STRING) return true;
    if (t == IL2CPP_TYPE_OBJECT || t == IL2CPP_TYPE_I || t == IL2CPP_TYPE_U || t == IL2CPP_TYPE_PTR ||
        t == IL2CPP_TYPE_FNPTR || t == IL2CPP_TYPE_VAR || t == IL2CPP_TYPE_MVAR || t == IL2CPP_TYPE_ARRAY)
        return false;
    Il2CppClass* k = il2cpp::il2cpp_class_from_type(type);
    return is_serializable_class(k, as_element);
}

bool is_serializable_class(Il2CppClass* k, bool as_element) {
    if (!k) return false;
    const Il2CppType* type = il2cpp::il2cpp_class_get_type(k);
    const int t = type ? il2cpp::il2cpp_type_get_type(type) : IL2CPP_TYPE_CLASS;
    if (is_primitive_type(t) || t == IL2CPP_TYPE_STRING) return true;
    if (il2cpp::il2cpp_class_is_valuetype(k) && il2cpp::il2cpp_class_is_enum(k)) {
        // Unity serialization rejects 64-bit (long/ulong) enums.
        const Il2CppType* bt = il2cpp::il2cpp_class_enum_basetype ? il2cpp::il2cpp_class_enum_basetype(k) : nullptr;
        const int et = bt ? il2cpp::il2cpp_type_get_type(bt) : IL2CPP_TYPE_I4;
        return et != IL2CPP_TYPE_I8 && et != IL2CPP_TYPE_U8;
    }
    if (t == IL2CPP_TYPE_SZARRAY) {
        if (as_element) return false;
        return is_serializable_class(il2cpp::il2cpp_class_get_element_class(k), true);
    }
    if (t == IL2CPP_TYPE_GENERICINST && is_list_class(k)) {
        if (as_element) return false;
        return is_serializable_class(list_element_class(k), true);
    }
    if (is_unity_object_class(k)) return true;
    if (is_animation_curve_class(k) || is_gradient_class(k)) return true;
    if (classify_builtin_struct(k) != BuiltinStruct::None) return true;
    if (is_system_ns_non_serializable(k)) return false;
    const int flags = il2cpp::il2cpp_class_get_flags(k);
    if (!(flags & kTypeSerializable)) return false;
    if (flags & 0x20 /* TYPE_ATTRIBUTE_INTERFACE */) return false;
    if (!il2cpp::il2cpp_class_is_valuetype(k) && il2cpp::il2cpp_class_is_abstract(k)) return false;
    return true;
}

std::vector<FieldInfo*> collect_serializable_fields(Il2CppClass* klass) {
    std::vector<Il2CppClass*> chain;
    const JsonReflection& r = jref();
    for (Il2CppClass* k = klass; k; k = il2cpp::il2cpp_class_get_parent(k)) {
        if (k == r.mono_behaviour || k == r.scriptable_object || k == r.unity_object) break;
        const char* ns = il2cpp::il2cpp_class_get_namespace(k);
        const char* n = il2cpp::il2cpp_class_get_name(k);
        if (safe_cstr_eq(ns, "System") && (safe_cstr_eq(n, "Object") || safe_cstr_eq(n, "ValueType"))) break;
        chain.push_back(k);
    }
    std::reverse(chain.begin(), chain.end());

    std::vector<FieldInfo*> out;
    for (Il2CppClass* k : chain) {
        void* iter = nullptr;
        while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(k, &iter)) {
            const int flags = il2cpp::il2cpp_field_get_flags(f);
            if (flags & (kFieldStatic | kFieldLiteral | kFieldInitOnly | kFieldNotSerialized)) continue;
            const bool is_public = (flags & kFieldAccessMask) == kFieldPublic;
            const bool has_attr = r.serialize_field && il2cpp::il2cpp_field_has_attribute &&
                                  il2cpp::il2cpp_field_has_attribute(f, r.serialize_field);
            if (!is_public && !has_attr) continue;
            if (!is_serializable_field_type(il2cpp::il2cpp_field_get_type(f), false)) continue;
            out.push_back(f);
        }
    }
    return out;
}

bool implements_callback_receiver(Il2CppClass* klass) {
    if (!klass) return false;
    Il2CppClass* cb = jref().callback_receiver;
    return cb && managed::is_subclass(klass, cb);
}

void invoke_callback(Il2CppObject* obj, Il2CppClass* klass, const char* iface_name, const char* short_name) {
    if (!obj || !klass || !il2cpp::il2cpp_class_get_method_from_name || !il2cpp::il2cpp_runtime_invoke) return;
    if (!implements_callback_receiver(klass)) return;
    const MethodInfo* m = nullptr;
    for (Il2CppClass* k = klass; k && !m; k = il2cpp::il2cpp_class_get_parent(k)) {
        m = il2cpp::il2cpp_class_get_method_from_name(k, iface_name, 0);
        if (!m) m = il2cpp::il2cpp_class_get_method_from_name(k, short_name, 0);
    }
    if (m) managed::invoke(m, obj, nullptr, short_name);
}

Il2CppObject* construct_instance(Il2CppClass* klass) {
    if (!klass || !il2cpp::il2cpp_object_new) return nullptr;
    Il2CppObject* obj = il2cpp::il2cpp_object_new(klass);
    if (!obj) return nullptr;
    if (!il2cpp::il2cpp_class_is_valuetype(klass) && il2cpp::il2cpp_class_get_method_from_name &&
        il2cpp::il2cpp_runtime_invoke) {
        if (const MethodInfo* ctor = il2cpp::il2cpp_class_get_method_from_name(klass, ".ctor", 0)) {
            const bool own_ctor =
                !il2cpp::il2cpp_method_get_class || il2cpp::il2cpp_method_get_class(ctor) == klass;
            if (own_ctor && (!il2cpp::radical_method_invokable || il2cpp::radical_method_invokable(ctor))) {
                managed::invoke(ctor, obj, nullptr, "JsonUtility..ctor");
            }
        }
    }
    return obj;
}

// Copies a struct payload from `src_slot` into `dst_slot` (inside `holder`), issuing GC write barriers
// for any managed reference fields inside the struct.
void copy_struct_with_barriers(Il2CppObject* holder, uint8_t* dst_slot, const uint8_t* src_slot, Il2CppClass* klass,
                               size_t vsz) {
    std::memcpy(dst_slot, src_slot, vsz);
    if (!holder || !klass || !il2cpp::il2cpp_class_get_fields) return;
    const uint32_t hdr = jref().object_header;
    void* iter = nullptr;
    while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(klass, &iter)) {
        const int flags = il2cpp::il2cpp_field_get_flags(f);
        if (flags & (kFieldStatic | kFieldLiteral)) continue;
        const size_t foff = il2cpp::il2cpp_field_get_offset(f);
        if (foff < hdr || foff - hdr >= vsz) continue;
        const Il2CppType* ft = il2cpp::il2cpp_field_get_type(f);
        if (!ft) continue;
        const int t = il2cpp::il2cpp_type_get_type(ft);
        if (t == IL2CPP_TYPE_STRING || t == IL2CPP_TYPE_OBJECT || t == IL2CPP_TYPE_CLASS || t == IL2CPP_TYPE_SZARRAY ||
            t == IL2CPP_TYPE_ARRAY) {
            Il2CppObject* ref = nullptr;
            std::memcpy(&ref, src_slot + (foff - hdr), sizeof ref);
            managed::store_ref(holder, dst_slot + (foff - hdr), ref);
        } else if (t == IL2CPP_TYPE_GENERICINST || t == IL2CPP_TYPE_VALUETYPE) {
            Il2CppClass* fk = il2cpp::il2cpp_class_from_type(ft);
            if (!fk) continue;
            if (!il2cpp::il2cpp_class_is_valuetype(fk)) {
                Il2CppObject* ref = nullptr;
                std::memcpy(&ref, src_slot + (foff - hdr), sizeof ref);
                managed::store_ref(holder, dst_slot + (foff - hdr), ref);
            } else if (!il2cpp::il2cpp_class_is_enum(fk)) {
                uint32_t a = 0;
                const int32_t sub_sz = il2cpp::il2cpp_class_value_size(fk, &a);
                if (sub_sz > 0 && (foff - hdr) + size_t(sub_sz) <= vsz) {
                    copy_struct_with_barriers(holder, dst_slot + (foff - hdr), src_slot + (foff - hdr), fk,
                                              size_t(sub_sz));
                }
            }
        }
    }
}

// Checks whether a field should be omitted due to Unity's depth limit (10) or a direct (non-container) class cycle.
bool should_skip_nested_field(const Il2CppType* ft, int depth, const std::vector<Il2CppClass*>& direct_ancestors) {
    if (!ft) return true;
    const int t = il2cpp::il2cpp_type_get_type(ft);
    if (is_primitive_type(t) || t == IL2CPP_TYPE_STRING) return false;
    Il2CppClass* k = il2cpp::il2cpp_class_from_type(ft);
    if (!k) return true;
    if (il2cpp::il2cpp_class_is_valuetype(k) && il2cpp::il2cpp_class_is_enum(k)) return false;
    if (is_unity_object_class(k)) return false;
    if (is_animation_curve_class(k) || is_gradient_class(k)) return false;
    if (classify_builtin_struct(k) != BuiltinStruct::None) return false;
    // Containers (T[], List<T>) and nested [Serializable] classes/structs obey kMaxUnityDepth (10).
    if (depth > kMaxUnityDepth) return true;
    if (t == IL2CPP_TYPE_SZARRAY || (t == IL2CPP_TYPE_GENERICINST && is_list_class(k))) return false;
    // Direct non-container reference cycle (e.g. RecNode.next -> RecNode): omitted by Unity's serializer.
    if (!il2cpp::il2cpp_class_is_valuetype(k)) {
        for (Il2CppClass* anc : direct_ancestors) {
            if (anc == k) return true;
        }
    }
    return false;
}

// --- AnimationCurve & Gradient Serialization Helpers --------------------------------------

// Unity serialized AnimationCurve m_PreInfinity / m_PostInfinity:
//   0 = WrapMode.PingPong (4), 1 = WrapMode.Loop (2), 2 = WrapMode.ClampForever (8, default).
int32_t wrap_mode_to_json_infinity(int32_t wm) {
    if (wm == 4) return 0;  // WrapMode.PingPong
    if (wm == 2) return 1;  // WrapMode.Loop
    return 2;               // WrapMode.ClampForever / Once / Default
}

int32_t json_infinity_to_wrap_mode(int32_t inf) {
    if (inf == 0) return 4;  // WrapMode.PingPong
    if (inf == 1) return 2;  // WrapMode.Loop
    return 8;                // WrapMode.ClampForever
}

void write_animation_curve(JsonWriter& w, Il2CppObject* obj, Il2CppClass* klass) {
    std::vector<NativeKeyframe> keys;
    int32_t pre_wrap = 8;
    int32_t post_wrap = 8;
    int32_t rot_order = 4;
    if (obj && klass) {
        if (FieldInfo* fp = il2cpp::il2cpp_class_get_field_from_name(klass, "m_Ptr")) {
            intptr_t ptr = 0;
            std::memcpy(&ptr, reinterpret_cast<const uint8_t*>(obj) + il2cpp::il2cpp_field_get_offset(fp), sizeof ptr);
            if (std::shared_ptr<NativeAnimationCurve> held = acquire_animation_curve(ptr)) {
                held->mutex.lock_shared();
                keys = held->keys;
                pre_wrap = held->pre_wrap_mode;
                post_wrap = held->post_wrap_mode;
                rot_order = held->rotation_order;
                held->mutex.unlock_shared();
            }
        }
    }
    w.begin_object();
    w.write_key("serializedVersion");
    w.write_string("2");
    w.write_key("m_Curve");
    w.begin_array();
    for (const NativeKeyframe& kf : keys) {
        w.begin_array_elem();
        w.begin_object();
        w.write_key("serializedVersion"); w.write_string("3");
        w.write_key("time"); w.write_float(kf.time);
        w.write_key("value"); w.write_float(kf.value);
        w.write_key("inSlope"); w.write_float(kf.in_tangent);
        w.write_key("outSlope"); w.write_float(kf.out_tangent);
        w.write_key("weightedMode"); w.write_i64(kf.weighted_mode);
        w.write_key("inWeight"); w.write_float(kf.in_weight);
        w.write_key("outWeight"); w.write_float(kf.out_weight);
        w.end_object();
    }
    w.end_array();
    w.write_key("m_PreInfinity"); w.write_i64(wrap_mode_to_json_infinity(pre_wrap));
    w.write_key("m_PostInfinity"); w.write_i64(wrap_mode_to_json_infinity(post_wrap));
    w.write_key("m_RotationOrder"); w.write_i64(rot_order);
    w.end_object();
}

void write_gradient(JsonWriter& w, Il2CppObject* obj, Il2CppClass* klass) {
    NativeGradient ng;
    if (obj && klass) {
        if (FieldInfo* fp = il2cpp::il2cpp_class_get_field_from_name(klass, "m_Ptr")) {
            intptr_t ptr = 0;
            std::memcpy(&ptr, reinterpret_cast<const uint8_t*>(obj) + il2cpp::il2cpp_field_get_offset(fp), sizeof ptr);
            copy_gradient(ptr, ng);
        }
    }
    w.begin_object();
    w.write_key("serializedVersion"); w.write_string("2");
    for (int i = 0; i < 8; i++) {
        char kname[8];
        std::snprintf(kname, sizeof kname, "key%d", i);
        w.write_key(kname);
        const Color col = (i < ng.color_count) ? ng.colors[i] : Color{0.0f, 0.0f, 0.0f, 0.0f};
        const float alpha = (i < ng.alpha_count) ? ng.alphas[i] : 0.0f;
        w.begin_object();
        w.write_key("r"); w.write_float(col.r);
        w.write_key("g"); w.write_float(col.g);
        w.write_key("b"); w.write_float(col.b);
        w.write_key("a"); w.write_float(alpha);
        w.end_object();
    }
    for (int i = 0; i < 8; i++) {
        char cname[10];
        std::snprintf(cname, sizeof cname, "ctime%d", i);
        w.write_key(cname);
        const uint16_t ct = (i < ng.color_count)
                                ? uint16_t(std::lround(std::clamp(ng.color_times[i], 0.0f, 1.0f) * 65535.0f))
                                : uint16_t(0);
        w.write_u64(ct);
    }
    for (int i = 0; i < 8; i++) {
        char aname[10];
        std::snprintf(aname, sizeof aname, "atime%d", i);
        w.write_key(aname);
        const uint16_t at = (i < ng.alpha_count)
                                ? uint16_t(std::lround(std::clamp(ng.alpha_times[i], 0.0f, 1.0f) * 65535.0f))
                                : uint16_t(0);
        w.write_u64(at);
    }
    w.write_key("m_Mode"); w.write_i64(ng.mode);
    w.write_key("m_ColorSpace"); w.write_i64(ng.color_space);
    w.write_key("m_NumColorKeys"); w.write_u64(ng.color_count);
    w.write_key("m_NumAlphaKeys"); w.write_u64(ng.alpha_count);
    w.end_object();
}

// --- Serialization (Managed -> JSON) ------------------------------------------------------

void write_primitive(JsonWriter& w, int t, const uint8_t* slot) {
    switch (t) {
        case IL2CPP_TYPE_BOOLEAN: w.write_bool(slot[0] != 0); return;
        case IL2CPP_TYPE_CHAR: {
            uint16_t v = 0;
            std::memcpy(&v, slot, 2);
            w.write_u64(v);
            return;
        }
        case IL2CPP_TYPE_I1: {
            int8_t v = 0;
            std::memcpy(&v, slot, 1);
            w.write_i64(v);
            return;
        }
        case IL2CPP_TYPE_U1: {
            uint8_t v = 0;
            std::memcpy(&v, slot, 1);
            w.write_u64(v);
            return;
        }
        case IL2CPP_TYPE_I2: {
            int16_t v = 0;
            std::memcpy(&v, slot, 2);
            w.write_i64(v);
            return;
        }
        case IL2CPP_TYPE_U2: {
            uint16_t v = 0;
            std::memcpy(&v, slot, 2);
            w.write_u64(v);
            return;
        }
        case IL2CPP_TYPE_I4: {
            int32_t v = 0;
            std::memcpy(&v, slot, 4);
            w.write_i64(v);
            return;
        }
        case IL2CPP_TYPE_U4: {
            uint32_t v = 0;
            std::memcpy(&v, slot, 4);
            w.write_u64(v);
            return;
        }
        case IL2CPP_TYPE_I8: {
            int64_t v = 0;
            std::memcpy(&v, slot, 8);
            w.write_i64(v);
            return;
        }
        case IL2CPP_TYPE_U8: {
            uint64_t v = 0;
            std::memcpy(&v, slot, 8);
            w.write_u64(v);
            return;
        }
        case IL2CPP_TYPE_R4: {
            float v = 0.0f;
            std::memcpy(&v, slot, 4);
            w.write_float(v);
            return;
        }
        case IL2CPP_TYPE_R8: {
            double v = 0.0;
            std::memcpy(&v, slot, 8);
            w.write_double(v);
            return;
        }
        default: w.write_null(); return;
    }
}

void write_builtin_struct(JsonWriter& w, BuiltinStruct bs, const uint8_t* slot) {
    auto write_vec3 = [&](const Vector3& v) {
        w.begin_object();
        w.write_key("x"); w.write_float(v.x);
        w.write_key("y"); w.write_float(v.y);
        w.write_key("z"); w.write_float(v.z);
        w.end_object();
    };
    auto write_vec3i = [&](const int32_t v[3]) {
        w.begin_object();
        w.write_key("x"); w.write_i64(v[0]);
        w.write_key("y"); w.write_i64(v[1]);
        w.write_key("z"); w.write_i64(v[2]);
        w.end_object();
    };
    switch (bs) {
        case BuiltinStruct::Vector2: {
            Vector2 v{};
            std::memcpy(&v, slot, sizeof v);
            w.begin_object();
            w.write_key("x"); w.write_float(v.x);
            w.write_key("y"); w.write_float(v.y);
            w.end_object();
            return;
        }
        case BuiltinStruct::Vector3: {
            Vector3 v{};
            std::memcpy(&v, slot, sizeof v);
            write_vec3(v);
            return;
        }
        case BuiltinStruct::Vector4:
        case BuiltinStruct::Quaternion: {
            Vector4 v{};
            std::memcpy(&v, slot, sizeof v);
            w.begin_object();
            w.write_key("x"); w.write_float(v.x);
            w.write_key("y"); w.write_float(v.y);
            w.write_key("z"); w.write_float(v.z);
            w.write_key("w"); w.write_float(v.w);
            w.end_object();
            return;
        }
        case BuiltinStruct::Color: {
            Color c{};
            std::memcpy(&c, slot, sizeof c);
            w.begin_object();
            w.write_key("r"); w.write_float(c.r);
            w.write_key("g"); w.write_float(c.g);
            w.write_key("b"); w.write_float(c.b);
            w.write_key("a"); w.write_float(c.a);
            w.end_object();
            return;
        }
        case BuiltinStruct::Color32: {
            w.begin_object();
            w.write_key("r"); w.write_u64(slot[0]);
            w.write_key("g"); w.write_u64(slot[1]);
            w.write_key("b"); w.write_u64(slot[2]);
            w.write_key("a"); w.write_u64(slot[3]);
            w.end_object();
            return;
        }
        case BuiltinStruct::Rect: {
            Rect r{};
            std::memcpy(&r, slot, sizeof r);
            w.begin_object();
            w.write_key("serializedVersion"); w.write_string("2");
            w.write_key("x"); w.write_float(r.x);
            w.write_key("y"); w.write_float(r.y);
            w.write_key("width"); w.write_float(r.width);
            w.write_key("height"); w.write_float(r.height);
            w.end_object();
            return;
        }
        case BuiltinStruct::Bounds: {
            bindings::Bounds b{};
            std::memcpy(&b, slot, sizeof b);
            w.begin_object();
            w.write_key("m_Center"); write_vec3(b.center);
            w.write_key("m_Extent"); write_vec3(b.extents);
            w.end_object();
            return;
        }
        case BuiltinStruct::Vector2Int: {
            int32_t v[2]{};
            std::memcpy(v, slot, sizeof v);
            w.begin_object();
            w.write_key("x"); w.write_i64(v[0]);
            w.write_key("y"); w.write_i64(v[1]);
            w.end_object();
            return;
        }
        case BuiltinStruct::Vector3Int: {
            int32_t v[3]{};
            std::memcpy(v, slot, sizeof v);
            write_vec3i(v);
            return;
        }
        case BuiltinStruct::RectInt: {
            int32_t v[4]{};
            std::memcpy(v, slot, sizeof v);
            w.begin_object();
            w.write_key("x"); w.write_i64(v[0]);
            w.write_key("y"); w.write_i64(v[1]);
            w.write_key("width"); w.write_i64(v[2]);
            w.write_key("height"); w.write_i64(v[3]);
            w.end_object();
            return;
        }
        case BuiltinStruct::BoundsInt: {
            int32_t v[6]{};
            std::memcpy(v, slot, sizeof v);
            w.begin_object();
            w.write_key("m_Position"); write_vec3i(v);
            w.write_key("m_Size"); write_vec3i(v + 3);
            w.end_object();
            return;
        }
        case BuiltinStruct::LayerMask: {
            int32_t bits = 0;
            std::memcpy(&bits, slot, 4);
            w.begin_object();
            w.write_key("serializedVersion"); w.write_string("2");
            w.write_key("m_Bits"); w.write_i64(bits);
            w.end_object();
            return;
        }
        case BuiltinStruct::Matrix4x4: {
            float m[16]{};
            std::memcpy(m, slot, sizeof m);
            w.begin_object();
            for (int r = 0; r < 4; r++) {
                for (int c = 0; c < 4; c++) {
                    char key[4] = {'e', char('0' + r), char('0' + c), '\0'};
                    w.write_key(key);
                    w.write_float(m[c * 4 + r]);
                }
            }
            w.end_object();
            return;
        }
        case BuiltinStruct::Hash128: {
            static constexpr char kHex[] = "0123456789abcdef";
            char hex[32];
            for (int i = 0; i < 16; i++) {
                hex[i * 2] = kHex[(slot[i] >> 4) & 0xFu];
                hex[i * 2 + 1] = kHex[slot[i] & 0xFu];
            }
            w.begin_object();
            w.write_key("serializedVersion"); w.write_string("2");
            w.write_key("Hash"); w.write_string(std::string_view(hex, 32));
            w.end_object();
            return;
        }
        case BuiltinStruct::None:
            return;
    }
}

void write_object_fields(JsonWriter& w, Il2CppClass* klass, const uint8_t* base, int depth,
                         std::vector<Il2CppClass*>& direct_ancestors);
void write_value(JsonWriter& w, const Il2CppType* type, Il2CppClass* klass, const uint8_t* slot, int depth,
                 std::vector<Il2CppClass*>& direct_ancestors);

void write_sequence(JsonWriter& w, Il2CppClass* elem_cls, Il2CppArray* arr, size_t count, int depth) {
    w.begin_array();
    if (arr && count > 0 && elem_cls) {
        const auto* data = static_cast<const uint8_t*>(managed::array_data(arr));
        const int stride = element_stride(elem_cls);
        const Il2CppType* elem_type = il2cpp::il2cpp_class_get_type(elem_cls);
        if (data && stride > 0) {
            // Containers break direct non-container cycle checks; depth still bounds recursion.
            std::vector<Il2CppClass*> elem_ancestors;
            for (size_t i = 0; i < count; i++) {
                w.begin_array_elem();
                write_value(w, elem_type, elem_cls, data + i * size_t(stride), depth, elem_ancestors);
            }
        }
    }
    w.end_array();
}

void write_value(JsonWriter& w, const Il2CppType* type, Il2CppClass* klass, const uint8_t* slot, int depth,
                 std::vector<Il2CppClass*>& direct_ancestors) {
    const int t = type ? il2cpp::il2cpp_type_get_type(type) : IL2CPP_TYPE_CLASS;
    if (is_primitive_type(t)) {
        write_primitive(w, t, slot);
        return;
    }
    if (t == IL2CPP_TYPE_STRING) {
        Il2CppString* str = nullptr;
        std::memcpy(&str, slot, sizeof str);
        w.write_string(str ? managed::to_utf8(str) : std::string());
        return;
    }
    if (!klass && type) klass = il2cpp::il2cpp_class_from_type(type);
    if (!klass) {
        w.write_null();
        return;
    }
    if (il2cpp::il2cpp_class_is_valuetype(klass) && il2cpp::il2cpp_class_is_enum(klass)) {
        const Il2CppType* bt = il2cpp::il2cpp_class_enum_basetype ? il2cpp::il2cpp_class_enum_basetype(klass) : nullptr;
        write_primitive(w, bt ? il2cpp::il2cpp_type_get_type(bt) : IL2CPP_TYPE_I4, slot);
        return;
    }
    if (t == IL2CPP_TYPE_SZARRAY) {
        Il2CppArray* arr = nullptr;
        std::memcpy(&arr, slot, sizeof arr);
        const size_t n = arr ? size_t(il2cpp::il2cpp_array_length(arr)) : 0u;
        write_sequence(w, il2cpp::il2cpp_class_get_element_class(klass), arr, n, depth);
        return;
    }
    if (t == IL2CPP_TYPE_GENERICINST && is_list_class(klass)) {
        Il2CppObject* list = nullptr;
        std::memcpy(&list, slot, sizeof list);
        Il2CppArray* items = nullptr;
        int32_t size = 0;
        if (list) {
            if (FieldInfo* fi = il2cpp::il2cpp_class_get_field_from_name(klass, "_items"))
                std::memcpy(&items, reinterpret_cast<const uint8_t*>(list) + il2cpp::il2cpp_field_get_offset(fi),
                            sizeof items);
            if (FieldInfo* fs = il2cpp::il2cpp_class_get_field_from_name(klass, "_size"))
                std::memcpy(&size, reinterpret_cast<const uint8_t*>(list) + il2cpp::il2cpp_field_get_offset(fs),
                            sizeof size);
        }
        const size_t cap = items ? size_t(il2cpp::il2cpp_array_length(items)) : 0u;
        const size_t n = (size > 0 && size_t(size) <= cap) ? size_t(size) : (size > 0 ? cap : 0u);
        write_sequence(w, list_element_class(klass), items, n, depth);
        return;
    }
    if (is_unity_object_class(klass)) {
        Il2CppObject* ref = nullptr;
        std::memcpy(&ref, slot, sizeof ref);
        int32_t id = 0;
        if (ref) {
            if (Object* o = object_from_ptr(managed::cached_ptr(ref))) id = o->instance_id;
        }
        w.begin_object();
        w.write_key("instanceID");
        w.write_i64(id);
        w.end_object();
        return;
    }
    if (is_animation_curve_class(klass)) {
        Il2CppObject* ref = nullptr;
        std::memcpy(&ref, slot, sizeof ref);
        write_animation_curve(w, ref, klass);
        return;
    }
    if (is_gradient_class(klass)) {
        Il2CppObject* ref = nullptr;
        std::memcpy(&ref, slot, sizeof ref);
        write_gradient(w, ref, klass);
        return;
    }
    if (const BuiltinStruct bs = classify_builtin_struct(klass); bs != BuiltinStruct::None) {
        write_builtin_struct(w, bs, slot);
        return;
    }
    if (il2cpp::il2cpp_class_is_valuetype(klass)) {
        if (implements_callback_receiver(klass) && il2cpp::il2cpp_object_new) {
            uint32_t align = 0;
            const int32_t vsz = il2cpp::il2cpp_class_value_size(klass, &align);
            Il2CppObject* boxed = il2cpp::il2cpp_object_new(klass);
            if (boxed && vsz > 0) {
                copy_struct_with_barriers(boxed, reinterpret_cast<uint8_t*>(boxed) + jref().object_header, slot,
                                          klass, size_t(vsz));
                invoke_callback(boxed, klass, "UnityEngine.ISerializationCallbackReceiver.OnBeforeSerialize",
                                "OnBeforeSerialize");
                write_object_fields(w, klass, reinterpret_cast<const uint8_t*>(boxed), depth + 1, direct_ancestors);
                return;
            }
        }
        write_object_fields(w, klass, slot - jref().object_header, depth + 1, direct_ancestors);
        return;
    }
    // Nested [Serializable] reference type: serialize by declared type `klass` (Unity is non-polymorphic
    // without [SerializeReference]); if null, construct a temporary default instance so field initializers
    // and OnBeforeSerialize match Unity's serialization.
    Il2CppObject* nested = nullptr;
    std::memcpy(&nested, slot, sizeof nested);
    if (!nested) {
        nested = construct_instance(klass);
        if (!nested) {
            w.begin_object();
            w.end_object();
            return;
        }
    }
    Il2CppClass* actual = il2cpp::il2cpp_object_get_class(nested);
    invoke_callback(nested, actual ? actual : klass, "UnityEngine.ISerializationCallbackReceiver.OnBeforeSerialize",
                    "OnBeforeSerialize");
    direct_ancestors.push_back(klass);
    write_object_fields(w, klass, reinterpret_cast<const uint8_t*>(nested), depth + 1, direct_ancestors);
    direct_ancestors.pop_back();
}

void write_object_fields(JsonWriter& w, Il2CppClass* klass, const uint8_t* base, int depth,
                         std::vector<Il2CppClass*>& direct_ancestors) {
    w.begin_object();
    const std::vector<FieldInfo*> fields = collect_serializable_fields(klass);
    for (FieldInfo* f : fields) {
        const char* name = il2cpp::il2cpp_field_get_name(f);
        if (!name) continue;
        const Il2CppType* ft = il2cpp::il2cpp_field_get_type(f);
        if (should_skip_nested_field(ft, depth, direct_ancestors)) continue;
        const size_t off = il2cpp::il2cpp_field_get_offset(f);
        w.write_key(name);
        write_value(w, ft, nullptr, base + off, depth, direct_ancestors);
    }
    w.end_object();
}

// --- Deserialization (JSON -> Managed) ----------------------------------------------------

void read_primitive(const JsonValue& jv, int t, uint8_t* slot) {
    switch (t) {
        case IL2CPP_TYPE_BOOLEAN: {
            bool b = false;
            jv.to_bool(b);
            slot[0] = b ? 1 : 0;
            return;
        }
        case IL2CPP_TYPE_CHAR: {
            uint16_t v = 0;
            jv.to_unsigned(v);
            std::memcpy(slot, &v, 2);
            return;
        }
        case IL2CPP_TYPE_I1: {
            int8_t v = 0;
            jv.to_signed(v);
            std::memcpy(slot, &v, 1);
            return;
        }
        case IL2CPP_TYPE_U1: {
            uint8_t v = 0;
            jv.to_unsigned(v);
            std::memcpy(slot, &v, 1);
            return;
        }
        case IL2CPP_TYPE_I2: {
            int16_t v = 0;
            jv.to_signed(v);
            std::memcpy(slot, &v, 2);
            return;
        }
        case IL2CPP_TYPE_U2: {
            uint16_t v = 0;
            jv.to_unsigned(v);
            std::memcpy(slot, &v, 2);
            return;
        }
        case IL2CPP_TYPE_I4: {
            int32_t v = 0;
            jv.to_signed(v);
            std::memcpy(slot, &v, 4);
            return;
        }
        case IL2CPP_TYPE_U4: {
            uint32_t v = 0;
            jv.to_unsigned(v);
            std::memcpy(slot, &v, 4);
            return;
        }
        case IL2CPP_TYPE_I8: {
            int64_t v = 0;
            jv.to_signed(v);
            std::memcpy(slot, &v, 8);
            return;
        }
        case IL2CPP_TYPE_U8: {
            uint64_t v = 0;
            jv.to_unsigned(v);
            std::memcpy(slot, &v, 8);
            return;
        }
        case IL2CPP_TYPE_R4: {
            float v = 0.0f;
            jv.to_float(v);
            std::memcpy(slot, &v, 4);
            return;
        }
        case IL2CPP_TYPE_R8: {
            double d = 0.0;
            jv.to_double(d);
            std::memcpy(slot, &d, 8);
            return;
        }
        default:
            return;
    }
}

void read_f32_field(const JsonValue& obj, std::string_view k1, std::string_view k2, float& dst) {
    const JsonValue* v = obj.find(k1);
    if (!v && !k2.empty()) v = obj.find(k2);
    if (v) {
        float f = 0.0f;
        v->to_float(f);
        dst = f;
    }
}

void read_i32_field(const JsonValue& obj, std::string_view k1, std::string_view k2, int32_t& dst) {
    const JsonValue* v = obj.find(k1);
    if (!v && !k2.empty()) v = obj.find(k2);
    if (v) {
        int32_t iv = 0;
        v->to_signed(iv);
        dst = iv;
    }
}

void read_u8_field(const JsonValue& obj, std::string_view k, uint8_t& dst) {
    const JsonValue* v = obj.find(k);
    if (v) {
        uint8_t uv = 0;
        v->to_unsigned(uv);
        dst = uv;
    }
}

int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void read_builtin_struct(const JsonValue& jv, BuiltinStruct bs, uint8_t* slot) {
    if (jv.kind != JsonValue::Kind::Object) return;
    auto read_vec3 = [&](const JsonValue& o, Vector3& v) {
        if (o.kind != JsonValue::Kind::Object) return;
        read_f32_field(o, "x", "", v.x);
        read_f32_field(o, "y", "", v.y);
        read_f32_field(o, "z", "", v.z);
    };
    auto read_vec3i = [&](const JsonValue& o, int32_t v[3]) {
        if (o.kind != JsonValue::Kind::Object) return;
        read_i32_field(o, "x", "m_X", v[0]);
        read_i32_field(o, "y", "m_Y", v[1]);
        read_i32_field(o, "z", "m_Z", v[2]);
    };
    switch (bs) {
        case BuiltinStruct::Vector2: {
            Vector2 v{};
            std::memcpy(&v, slot, sizeof v);
            read_f32_field(jv, "x", "", v.x);
            read_f32_field(jv, "y", "", v.y);
            std::memcpy(slot, &v, sizeof v);
            return;
        }
        case BuiltinStruct::Vector3: {
            Vector3 v{};
            std::memcpy(&v, slot, sizeof v);
            read_vec3(jv, v);
            std::memcpy(slot, &v, sizeof v);
            return;
        }
        case BuiltinStruct::Vector4:
        case BuiltinStruct::Quaternion: {
            Vector4 v{};
            std::memcpy(&v, slot, sizeof v);
            read_f32_field(jv, "x", "", v.x);
            read_f32_field(jv, "y", "", v.y);
            read_f32_field(jv, "z", "", v.z);
            read_f32_field(jv, "w", "", v.w);
            std::memcpy(slot, &v, sizeof v);
            return;
        }
        case BuiltinStruct::Color: {
            Color c{};
            std::memcpy(&c, slot, sizeof c);
            read_f32_field(jv, "r", "", c.r);
            read_f32_field(jv, "g", "", c.g);
            read_f32_field(jv, "b", "", c.b);
            read_f32_field(jv, "a", "", c.a);
            std::memcpy(slot, &c, sizeof c);
            return;
        }
        case BuiltinStruct::Color32: {
            read_u8_field(jv, "r", slot[0]);
            read_u8_field(jv, "g", slot[1]);
            read_u8_field(jv, "b", slot[2]);
            read_u8_field(jv, "a", slot[3]);
            return;
        }
        case BuiltinStruct::Rect: {
            Rect r{};
            std::memcpy(&r, slot, sizeof r);
            read_f32_field(jv, "x", "m_XMin", r.x);
            read_f32_field(jv, "y", "m_YMin", r.y);
            read_f32_field(jv, "width", "m_Width", r.width);
            read_f32_field(jv, "height", "m_Height", r.height);
            std::memcpy(slot, &r, sizeof r);
            return;
        }
        case BuiltinStruct::Bounds: {
            bindings::Bounds b{};
            std::memcpy(&b, slot, sizeof b);
            if (const JsonValue* c = jv.find("m_Center"); c) read_vec3(*c, b.center);
            else if (const JsonValue* c2 = jv.find("center"); c2) read_vec3(*c2, b.center);
            if (const JsonValue* e = jv.find("m_Extent"); e) read_vec3(*e, b.extents);
            else if (const JsonValue* e2 = jv.find("extents"); e2) read_vec3(*e2, b.extents);
            std::memcpy(slot, &b, sizeof b);
            return;
        }
        case BuiltinStruct::Vector2Int: {
            int32_t v[2]{};
            std::memcpy(v, slot, sizeof v);
            read_i32_field(jv, "x", "m_X", v[0]);
            read_i32_field(jv, "y", "m_Y", v[1]);
            std::memcpy(slot, v, sizeof v);
            return;
        }
        case BuiltinStruct::Vector3Int: {
            int32_t v[3]{};
            std::memcpy(v, slot, sizeof v);
            read_vec3i(jv, v);
            std::memcpy(slot, v, sizeof v);
            return;
        }
        case BuiltinStruct::RectInt: {
            int32_t v[4]{};
            std::memcpy(v, slot, sizeof v);
            read_i32_field(jv, "x", "m_XMin", v[0]);
            read_i32_field(jv, "y", "m_YMin", v[1]);
            read_i32_field(jv, "width", "m_Width", v[2]);
            read_i32_field(jv, "height", "m_Height", v[3]);
            std::memcpy(slot, v, sizeof v);
            return;
        }
        case BuiltinStruct::BoundsInt: {
            int32_t v[6]{};
            std::memcpy(v, slot, sizeof v);
            if (const JsonValue* p = jv.find("m_Position"); p) read_vec3i(*p, v);
            else if (const JsonValue* p2 = jv.find("position"); p2) read_vec3i(*p2, v);
            if (const JsonValue* s = jv.find("m_Size"); s) read_vec3i(*s, v + 3);
            else if (const JsonValue* s2 = jv.find("size"); s2) read_vec3i(*s2, v + 3);
            std::memcpy(slot, v, sizeof v);
            return;
        }
        case BuiltinStruct::LayerMask: {
            int32_t bits = 0;
            std::memcpy(&bits, slot, 4);
            read_i32_field(jv, "m_Bits", "m_Mask", bits);
            if (const JsonValue* val = jv.find("value"); val) {
                int32_t iv = 0;
                val->to_signed(iv);
                bits = iv;
            }
            std::memcpy(slot, &bits, 4);
            return;
        }
        case BuiltinStruct::Matrix4x4: {
            float m[16]{};
            std::memcpy(m, slot, sizeof m);
            for (int r = 0; r < 4; r++) {
                for (int c = 0; c < 4; c++) {
                    char ke[4] = {'e', char('0' + r), char('0' + c), '\0'};
                    char km[4] = {'m', char('0' + r), char('0' + c), '\0'};
                    read_f32_field(jv, ke, km, m[c * 4 + r]);
                }
            }
            std::memcpy(slot, m, sizeof m);
            return;
        }
        case BuiltinStruct::Hash128: {
            uint8_t bytes[16]{};
            if (const JsonValue* h = jv.find("Hash"); h && h->kind == JsonValue::Kind::String) {
                const std::string& s = h->sval;
                for (int i = 0; i < 16 && size_t(i * 2 + 1) < s.size(); i++) {
                    const int hi = hex_nibble(s[size_t(i * 2)]);
                    const int lo = hex_nibble(s[size_t(i * 2 + 1)]);
                    if (hi < 0 || lo < 0) break;
                    bytes[i] = uint8_t((hi << 4) | lo);
                }
            }
            std::memcpy(slot, bytes, 16);
            return;
        }
        case BuiltinStruct::None:
            return;
    }
}

void read_animation_curve(const JsonValue& jv, Il2CppClass* klass, uint8_t* slot, Il2CppObject* holder) {
    if (jv.kind != JsonValue::Kind::Object) return;
    std::vector<NativeKeyframe> keys;
    if (const JsonValue* arr = jv.find("m_Curve"); arr && arr->kind == JsonValue::Kind::Array) {
        keys.reserve(arr->arr.size());
        for (const JsonValue& elem : arr->arr) {
            if (elem.kind != JsonValue::Kind::Object) continue;
            NativeKeyframe kf{};
            read_f32_field(elem, "time", "", kf.time);
            read_f32_field(elem, "value", "", kf.value);
            read_f32_field(elem, "inSlope", "", kf.in_tangent);
            read_f32_field(elem, "outSlope", "", kf.out_tangent);
            read_i32_field(elem, "weightedMode", "", kf.weighted_mode);
            read_f32_field(elem, "inWeight", "", kf.in_weight);
            read_f32_field(elem, "outWeight", "", kf.out_weight);
            keys.push_back(kf);
        }
    }
    int32_t pre_inf = 2;
    int32_t post_inf = 2;
    int32_t rot_order = 4;
    read_i32_field(jv, "m_PreInfinity", "", pre_inf);
    read_i32_field(jv, "m_PostInfinity", "", post_inf);
    read_i32_field(jv, "m_RotationOrder", "", rot_order);
    const int32_t pre_wrap = json_infinity_to_wrap_mode(pre_inf);
    const int32_t post_wrap = json_infinity_to_wrap_mode(post_inf);

    Il2CppObject* curve = nullptr;
    std::memcpy(&curve, slot, sizeof curve);
    if (!curve) curve = il2cpp::il2cpp_object_new(klass);
    if (!curve) return;
    if (FieldInfo* fp = il2cpp::il2cpp_class_get_field_from_name(klass, "m_Ptr")) {
        auto* cb = reinterpret_cast<uint8_t*>(curve);
        const size_t ptr_off = il2cpp::il2cpp_field_get_offset(fp);
        intptr_t ptr = 0;
        std::memcpy(&ptr, cb + ptr_off, sizeof ptr);
        if (std::shared_ptr<NativeAnimationCurve> held = acquire_animation_curve(ptr)) {
            std::lock_guard<NativeAnimationCurve::Mutex> lock(held->mutex);
            held->keys = std::move(keys);
            held->pre_wrap_mode = pre_wrap;
            held->post_wrap_mode = post_wrap;
            held->rotation_order = rot_order;
        } else {
            const intptr_t np = create_animation_curve(keys.data(), keys.size(), pre_wrap, post_wrap, rot_order);
            std::memcpy(cb + ptr_off, &np, sizeof np);
            if (FieldInfo* fc = il2cpp::il2cpp_class_get_field_from_name(klass, "m_RequiresNativeCleanup")) {
                const uint8_t one = 1;
                std::memcpy(cb + il2cpp::il2cpp_field_get_offset(fc), &one, 1);
            }
        }
    }
    managed::store_ref(holder, slot, curve);
}

void read_gradient(const JsonValue& jv, Il2CppClass* klass, uint8_t* slot, Il2CppObject* holder) {
    if (jv.kind != JsonValue::Kind::Object) return;
    NativeGradient ng;
    int32_t mode = ng.mode;
    int32_t color_space = ng.color_space;
    int32_t num_ck = int32_t(ng.color_count);
    int32_t num_ak = int32_t(ng.alpha_count);
    read_i32_field(jv, "m_Mode", "", mode);
    read_i32_field(jv, "m_ColorSpace", "", color_space);
    read_i32_field(jv, "m_NumColorKeys", "", num_ck);
    read_i32_field(jv, "m_NumAlphaKeys", "", num_ak);
    ng.mode = mode;
    ng.color_space = color_space;
    ng.color_count = uint8_t(std::clamp(num_ck, 1, 8));
    ng.alpha_count = uint8_t(std::clamp(num_ak, 1, 8));
    for (int i = 0; i < 8; i++) {
        char kname[8];
        std::snprintf(kname, sizeof kname, "key%d", i);
        if (const JsonValue* kv = jv.find(kname); kv && kv->kind == JsonValue::Kind::Object) {
            Color c{0.0f, 0.0f, 0.0f, 0.0f};
            read_f32_field(*kv, "r", "", c.r);
            read_f32_field(*kv, "g", "", c.g);
            read_f32_field(*kv, "b", "", c.b);
            read_f32_field(*kv, "a", "", c.a);
            ng.colors[i] = {c.r, c.g, c.b, 1.0f};
            ng.alphas[i] = c.a;
        }
        char cname[10];
        std::snprintf(cname, sizeof cname, "ctime%d", i);
        int32_t ct = 0;
        read_i32_field(jv, cname, "", ct);
        ng.color_times[i] = float(std::clamp(ct, 0, 65535)) / 65535.0f;

        char aname[10];
        std::snprintf(aname, sizeof aname, "atime%d", i);
        int32_t at = 0;
        read_i32_field(jv, aname, "", at);
        ng.alpha_times[i] = float(std::clamp(at, 0, 65535)) / 65535.0f;
    }

    Il2CppObject* grad = nullptr;
    std::memcpy(&grad, slot, sizeof grad);
    if (!grad) grad = il2cpp::il2cpp_object_new(klass);
    if (!grad) return;
    if (FieldInfo* fp = il2cpp::il2cpp_class_get_field_from_name(klass, "m_Ptr")) {
        auto* gb = reinterpret_cast<uint8_t*>(grad);
        const size_t ptr_off = il2cpp::il2cpp_field_get_offset(fp);
        intptr_t ptr = 0;
        std::memcpy(&ptr, gb + ptr_off, sizeof ptr);
        if (!update_gradient(ptr, ng)) {
            const intptr_t np = create_gradient(ng);
            std::memcpy(gb + ptr_off, &np, sizeof np);
            if (FieldInfo* fc = il2cpp::il2cpp_class_get_field_from_name(klass, "m_RequiresNativeCleanup")) {
                const uint8_t one = 1;
                std::memcpy(gb + il2cpp::il2cpp_field_get_offset(fc), &one, 1);
            }
        }
    }
    managed::store_ref(holder, slot, grad);
}

void read_object_fields(const JsonValue& jv, Il2CppClass* klass, uint8_t* base, Il2CppObject* holder, int depth,
                        std::vector<Il2CppClass*>& direct_ancestors);
void read_value(const JsonValue& jv, const Il2CppType* type, Il2CppClass* klass, uint8_t* slot, Il2CppObject* holder,
                int depth, std::vector<Il2CppClass*>& direct_ancestors);

Il2CppArray* read_array_elements(const JsonValue& jv, Il2CppClass* elem_cls, int depth) {
    if (!elem_cls || !il2cpp::il2cpp_array_new) return nullptr;
    const size_t n = (jv.kind == JsonValue::Kind::Array) ? jv.arr.size() : 0u;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem_cls, n);
    if (!arr || n == 0) return arr;
    auto* data = static_cast<uint8_t*>(managed::array_data(arr));
    const int stride = element_stride(elem_cls);
    const Il2CppType* elem_type = il2cpp::il2cpp_class_get_type(elem_cls);
    if (data && stride > 0) {
        auto* holder = reinterpret_cast<Il2CppObject*>(arr);
        std::vector<Il2CppClass*> elem_ancestors;
        for (size_t i = 0; i < n; i++) {
            read_value(jv.arr[i], elem_type, elem_cls, data + i * size_t(stride), holder, depth, elem_ancestors);
        }
    }
    return arr;
}

void ensure_empty_list(Il2CppClass* klass, uint8_t* slot, Il2CppObject* holder) {
    Il2CppObject* list = nullptr;
    std::memcpy(&list, slot, sizeof list);
    if (list) return;
    list = construct_instance(klass);
    if (!list) return;
    Il2CppClass* elem_cls = list_element_class(klass);
    auto* lb = reinterpret_cast<uint8_t*>(list);
    if (FieldInfo* fi = il2cpp::il2cpp_class_get_field_from_name(klass, "_items")) {
        Il2CppArray* existing = nullptr;
        std::memcpy(&existing, lb + il2cpp::il2cpp_field_get_offset(fi), sizeof existing);
        if (!existing && elem_cls && il2cpp::il2cpp_array_new) {
            Il2CppArray* empty = il2cpp::il2cpp_array_new(elem_cls, 0);
            managed::store_ref(list, lb + il2cpp::il2cpp_field_get_offset(fi), reinterpret_cast<Il2CppObject*>(empty));
        }
    }
    managed::store_ref(holder, slot, list);
}

void read_value(const JsonValue& jv, const Il2CppType* type, Il2CppClass* klass, uint8_t* slot, Il2CppObject* holder,
                int depth, std::vector<Il2CppClass*>& direct_ancestors) {
    const int t = type ? il2cpp::il2cpp_type_get_type(type) : IL2CPP_TYPE_CLASS;
    if (is_primitive_type(t)) {
        read_primitive(jv, t, slot);
        return;
    }
    if (t == IL2CPP_TYPE_STRING) {
        const std::string coerced = jv.to_string_coerced();
        Il2CppString* s = il2cpp::il2cpp_string_new_len(coerced.data(), uint32_t(coerced.size()));
        managed::store_ref(holder, slot, reinterpret_cast<Il2CppObject*>(s));
        return;
    }
    if (!klass && type) klass = il2cpp::il2cpp_class_from_type(type);
    if (!klass) return;

    if (il2cpp::il2cpp_class_is_valuetype(klass) && il2cpp::il2cpp_class_is_enum(klass)) {
        const Il2CppType* bt = il2cpp::il2cpp_class_enum_basetype ? il2cpp::il2cpp_class_enum_basetype(klass) : nullptr;
        read_primitive(jv, bt ? il2cpp::il2cpp_type_get_type(bt) : IL2CPP_TYPE_I4, slot);
        return;
    }
    if (t == IL2CPP_TYPE_SZARRAY) {
        if (jv.kind != JsonValue::Kind::Array && jv.kind != JsonValue::Kind::Null) return;
        Il2CppArray* arr = read_array_elements(jv, il2cpp::il2cpp_class_get_element_class(klass), depth);
        managed::store_ref(holder, slot, reinterpret_cast<Il2CppObject*>(arr));
        return;
    }
    if (t == IL2CPP_TYPE_GENERICINST && is_list_class(klass)) {
        if (jv.kind != JsonValue::Kind::Array && jv.kind != JsonValue::Kind::Null) return;
        Il2CppClass* elem_cls = list_element_class(klass);
        if (!elem_cls) return;
        Il2CppObject* list = nullptr;
        std::memcpy(&list, slot, sizeof list);
        if (!list) {
            list = construct_instance(klass);
            if (!list) return;
        }
        Il2CppArray* arr = read_array_elements(jv, elem_cls, depth);
        const int32_t count = (jv.kind == JsonValue::Kind::Array) ? int32_t(jv.arr.size()) : 0;
        auto* lb = reinterpret_cast<uint8_t*>(list);
        if (FieldInfo* fi = il2cpp::il2cpp_class_get_field_from_name(klass, "_items")) {
            managed::store_ref(list, lb + il2cpp::il2cpp_field_get_offset(fi), reinterpret_cast<Il2CppObject*>(arr));
        }
        if (FieldInfo* fs = il2cpp::il2cpp_class_get_field_from_name(klass, "_size")) {
            std::memcpy(lb + il2cpp::il2cpp_field_get_offset(fs), &count, sizeof count);
        }
        if (FieldInfo* fv = il2cpp::il2cpp_class_get_field_from_name(klass, "_version")) {
            int32_t ver = 0;
            const size_t off = il2cpp::il2cpp_field_get_offset(fv);
            std::memcpy(&ver, lb + off, sizeof ver);
            ver++;
            std::memcpy(lb + off, &ver, sizeof ver);
        }
        managed::store_ref(holder, slot, list);
        return;
    }
    if (is_unity_object_class(klass)) {
        Il2CppObject* resolved = nullptr;
        if (jv.kind == JsonValue::Kind::Object) {
            int32_t id = 0;
            read_i32_field(jv, "instanceID", "", id);
            if (id != 0) {
                if (Object* o = find_object(id)) {
                    Il2CppObject* w = managed::wrapper_of(o);
                    if (w) {
                        Il2CppClass* wk = il2cpp::il2cpp_object_get_class(w);
                        if (!wk || wk == klass || managed::is_subclass(wk, klass)) resolved = w;
                    }
                }
            }
        }
        managed::store_ref(holder, slot, resolved);
        return;
    }
    if (is_animation_curve_class(klass)) {
        read_animation_curve(jv, klass, slot, holder);
        return;
    }
    if (is_gradient_class(klass)) {
        read_gradient(jv, klass, slot, holder);
        return;
    }
    if (const BuiltinStruct bs = classify_builtin_struct(klass); bs != BuiltinStruct::None) {
        read_builtin_struct(jv, bs, slot);
        return;
    }
    if (il2cpp::il2cpp_class_is_valuetype(klass)) {
        if (jv.kind == JsonValue::Kind::Object) {
            read_object_fields(jv, klass, slot - jref().object_header, holder, depth + 1, direct_ancestors);
        }
        if (implements_callback_receiver(klass) && il2cpp::il2cpp_object_new) {
            uint32_t align = 0;
            const int32_t vsz = il2cpp::il2cpp_class_value_size(klass, &align);
            Il2CppObject* boxed = il2cpp::il2cpp_object_new(klass);
            if (boxed && vsz > 0) {
                copy_struct_with_barriers(boxed, reinterpret_cast<uint8_t*>(boxed) + jref().object_header, slot,
                                          klass, size_t(vsz));
                invoke_callback(boxed, klass, "UnityEngine.ISerializationCallbackReceiver.OnAfterDeserialize",
                                "OnAfterDeserialize");
                copy_struct_with_barriers(holder, slot,
                                          reinterpret_cast<const uint8_t*>(boxed) + jref().object_header, klass,
                                          size_t(vsz));
            }
        }
        return;
    }
    // Nested [Serializable] reference type: Unity keeps/creates a non-null instance even on JSON null,
    // deserializing fields of the declared type `klass` (non-polymorphic).
    Il2CppObject* nested = nullptr;
    std::memcpy(&nested, slot, sizeof nested);
    if (!nested) {
        nested = construct_instance(klass);
        if (!nested) return;
        managed::store_ref(holder, slot, nested);
    }
    if (jv.kind == JsonValue::Kind::Object) {
        direct_ancestors.push_back(klass);
        read_object_fields(jv, klass, reinterpret_cast<uint8_t*>(nested), nested, depth + 1, direct_ancestors);
        direct_ancestors.pop_back();
    }
    Il2CppClass* actual = il2cpp::il2cpp_object_get_class(nested);
    invoke_callback(nested, actual ? actual : klass, "UnityEngine.ISerializationCallbackReceiver.OnAfterDeserialize",
                    "OnAfterDeserialize");
}

void read_object_fields(const JsonValue& jv, Il2CppClass* klass, uint8_t* base, Il2CppObject* holder, int depth,
                        std::vector<Il2CppClass*>& direct_ancestors) {
    if (jv.kind != JsonValue::Kind::Object) return;
    static const JsonValue kEmptyObj{JsonValue::Kind::Object, false, {}, {}, {}};
    const std::vector<FieldInfo*> fields = collect_serializable_fields(klass);
    for (FieldInfo* f : fields) {
        const char* name = il2cpp::il2cpp_field_get_name(f);
        if (!name) continue;
        const Il2CppType* ft = il2cpp::il2cpp_field_get_type(f);
        if (should_skip_nested_field(ft, depth, direct_ancestors)) continue;
        const size_t off = il2cpp::il2cpp_field_get_offset(f);
        const JsonValue* fv = jv.find(name);
        if (fv) {
            read_value(*fv, ft, nullptr, base + off, holder, depth, direct_ancestors);
            continue;
        }
        // Field absent from JSON: Unity leaves primitives/strings/arrays/engine objects untouched,
        // while ensuring List<T> and nested [Serializable] class fields are non-null (initialized
        // to defaults) and invoking OnAfterDeserialize on nested serializable types.
        const int t = ft ? il2cpp::il2cpp_type_get_type(ft) : IL2CPP_TYPE_VOID;
        if (is_primitive_type(t) || t == IL2CPP_TYPE_STRING || t == IL2CPP_TYPE_SZARRAY) continue;
        Il2CppClass* fk = ft ? il2cpp::il2cpp_class_from_type(ft) : nullptr;
        if (!fk) continue;
        if (t == IL2CPP_TYPE_GENERICINST && is_list_class(fk)) {
            ensure_empty_list(fk, base + off, holder);
            continue;
        }
        if ((il2cpp::il2cpp_class_is_valuetype(fk) && il2cpp::il2cpp_class_is_enum(fk)) ||
            is_unity_object_class(fk) || is_animation_curve_class(fk) || is_gradient_class(fk) ||
            classify_builtin_struct(fk) != BuiltinStruct::None) {
            continue;
        }
        if (il2cpp::il2cpp_class_is_valuetype(fk)) {
            read_value(kEmptyObj, ft, fk, base + off, holder, depth, direct_ancestors);
        } else {
            read_value(kEmptyObj, ft, fk, base + off, holder, depth, direct_ancestors);
        }
    }
}

// --- Core ToJson / FromJson Entrypoints ---------------------------------------------------

Il2CppObject* raise_arg_error(const std::string& message) {
    if (il2cpp::il2cpp_raise_exception && il2cpp::il2cpp_exception_from_name_msg) {
        managed::raise("System", "ArgumentException", message);
    }
    RWARN("json", "%s", message.c_str());
    return nullptr;
}

std::string to_json_utf8(Il2CppObject* obj, bool pretty_print) {
    if (!obj) return {};
    Il2CppClass* klass = il2cpp::il2cpp_object_get_class(obj);
    if (!klass) return {};
    JsonWriter w(pretty_print);
    invoke_callback(obj, klass, "UnityEngine.ISerializationCallbackReceiver.OnBeforeSerialize", "OnBeforeSerialize");
    std::vector<Il2CppClass*> ancestors;
    if (!il2cpp::il2cpp_class_is_valuetype(klass)) ancestors.push_back(klass);
    write_object_fields(w, klass, reinterpret_cast<const uint8_t*>(obj), 0, ancestors);
    return w.take();
}

Il2CppObject* from_json_utf8(std::string_view json, Il2CppObject* object_to_overwrite, Il2CppReflectionType* type) {
    if (json.empty()) return object_to_overwrite;

    JsonValue root;
    std::string err;
    JsonParser parser(json);
    if (!parser.parse(root, err)) {
        return raise_arg_error("JSON parse error: " + err);
    }
    if (root.kind != JsonValue::Kind::Object) {
        return raise_arg_error("JSON must represent an object type.");
    }

    Il2CppClass* klass = nullptr;
    if (object_to_overwrite) {
        klass = il2cpp::il2cpp_object_get_class(object_to_overwrite);
    }
    if (!klass && type) {
        klass = il2cpp::il2cpp_class_from_system_type(type);
    }
    if (!klass) return nullptr;

    Il2CppObject* target = object_to_overwrite;
    if (!target) {
        const Il2CppType* kt = il2cpp::il2cpp_class_get_type(klass);
        const int t = kt ? il2cpp::il2cpp_type_get_type(kt) : IL2CPP_TYPE_CLASS;
        if (t == IL2CPP_TYPE_SZARRAY || t == IL2CPP_TYPE_ARRAY) {
            return raise_arg_error("Cannot deserialize JSON to new instances of type '" +
                                   managed::class_full_name(klass) + "'.");
        }
        if (t == IL2CPP_TYPE_STRING) {
            return reinterpret_cast<Il2CppObject*>(il2cpp::il2cpp_string_new_len("", 0));
        }
        const int flags = il2cpp::il2cpp_class_get_flags(klass);
        if ((flags & 0x20 /* interface */) ||
            (!il2cpp::il2cpp_class_is_valuetype(klass) && il2cpp::il2cpp_class_is_abstract(klass))) {
            return raise_arg_error("Cannot deserialize JSON to new instances of type '" +
                                   managed::class_full_name(klass) + "'.");
        }
        target = construct_instance(klass);
        if (!target) return nullptr;
    }

    std::vector<Il2CppClass*> ancestors;
    if (!il2cpp::il2cpp_class_is_valuetype(klass)) ancestors.push_back(klass);
    read_object_fields(root, klass, reinterpret_cast<uint8_t*>(target), target, 0, ancestors);
    invoke_callback(target, klass, "UnityEngine.ISerializationCallbackReceiver.OnAfterDeserialize",
                    "OnAfterDeserialize");
    return target;
}

}  // namespace

// --- Unity 6 _Injected icalls -------------------------------------------------------------

RADICAL_ICALL("UnityEngine.JsonUtility::ToJsonInternal_Injected(System.Object,System.Boolean,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, json_utility_to_json_injected, (Il2CppObject* obj, bool pretty_print, ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, to_json_utf8(obj, pretty_print));
}

RADICAL_ICALL("UnityEngine.JsonUtility::FromJsonInternal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,System.Type)",
              Il2CppObject*, json_utility_from_json_injected,
              (ManagedSpanWrapper* json, Il2CppObject* object_to_overwrite, Il2CppReflectionType* type)) {
    const std::string utf8 = managed::to_utf8(json);
    return from_json_utf8(utf8, object_to_overwrite, type);
}

// --- Unity 2020/2021/2022 direct icalls ---------------------------------------------------

RADICAL_ICALL("UnityEngine.JsonUtility::ToJsonInternal(System.Object,System.Boolean)", Il2CppString*,
              json_utility_to_json_direct, (Il2CppObject* obj, bool pretty_print)) {
    const std::string utf8 = to_json_utf8(obj, pretty_print);
    return il2cpp::il2cpp_string_new_len(utf8.data(), uint32_t(utf8.size()));
}

RADICAL_ICALL("UnityEngine.JsonUtility::FromJsonInternal(System.String,System.Object,System.Type)", Il2CppObject*,
              json_utility_from_json_direct,
              (Il2CppString* json, Il2CppObject* object_to_overwrite, Il2CppReflectionType* type)) {
    const std::string utf8 = managed::to_utf8(json);
    return from_json_utf8(utf8, object_to_overwrite, type);
}
