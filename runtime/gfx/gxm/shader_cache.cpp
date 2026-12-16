#include "gfx/gxm/shader_cache.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace radical::gfx::gxm {

const char* const kClearVertexCg = R"(
void main(float2 position : POSITION, uniform float depth, out float4 out_position : POSITION) {
    out_position = float4(position, depth, 1.0);
}
)";

const char* const kClearFragmentCg = R"(
float4 main(uniform float4 color) : COLOR { return color; }
)";

const CgCompileJob& sprite_grid_job() {
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Fragment;
        j.label = "<sprite-grid> fragment";
        j.source = R"(
uniform sampler2D _MainTex;
uniform sampler2D _Grid;
uniform float4 _GridST;
half4 main(float2 uv : TEXCOORD0, half4 color : COLOR0, float4 pixel : WPOS) : COLOR {
    half4 c = (half4)tex2D(_MainTex, uv) * color;
    half3 light = (half3)tex2D(_Grid, pixel.xy * _GridST.xy + _GridST.zw).rgb;
    return half4(c.rgb * c.a * light * half(4), c.a);
}
)";
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

const CgCompileJob& sprite_grid_base_job() {
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Fragment;
        j.label = "<sprite-grid-base> fragment";
        j.source = R"(
uniform sampler2D _MainTex;
uniform sampler2D _Grid;
uniform float4 _GridST;
uniform float4 _LightColor0;
uniform float4 _WorldSpaceLightPos0;
half4 main(float2 uv : TEXCOORD0, half4 color : COLOR0, float3 world_normal : TEXCOORD1,
           half3 indirect : TEXCOORD2, float4 pixel : WPOS) : COLOR {
    half4 c = (half4)tex2D(_MainTex, uv) * color;
    half3 premul = c.rgb * c.a;
    half ndotl = max(half(0.0), dot((half3)world_normal, (half3)_WorldSpaceLightPos0.xyz));
    half3 base_lit = saturate(premul * ((half3)_LightColor0.rgb * ndotl + indirect));
    half3 grid_lit = saturate(premul * ((half3)tex2D(_Grid, pixel.xy * _GridST.xy + _GridST.zw).rgb * half(4.0)));
    return half4(base_lit + grid_lit, c.a);
}
)";
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

const CgCompileJob& sprite_alpha_job() {
    // Only the alpha channel is enabled. Keep the base pass's full half4 sample and tint multiply.
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Fragment;
        j.label = "<sprite-alpha> fragment";
        j.source = R"(
uniform sampler2D _MainTex;
half4 main(float2 uv : TEXCOORD0, half4 color : COLOR0) : COLOR {
    return (half4)tex2D(_MainTex, uv) * color;
}
)";
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

namespace {

constexpr uint64_t kFnvBasis = 1469598103934665603ull;
constexpr char kJobsMagic[4] = {'R', 'C', 'G', 'J'};
constexpr uint32_t kJobsVersion = 1;
constexpr uint32_t kMaxJobs = 65536;
constexpr uint32_t kMaxJobString = 1 << 20;
constexpr uint32_t kMaxJobDefines = 1024;
constexpr char kPackMagic[4] = {'R', 'G', 'X', 'P'};
constexpr uint32_t kPackVersion = 1;
constexpr uint32_t kMaxPackEntries = 65536;

uint64_t fnv1a(uint64_t h, const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; i++) v.push_back(uint8_t(x >> (8 * i)));
}

void put64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 0; i < 8; i++) v.push_back(uint8_t(x >> (8 * i)));
}

uint32_t get32(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

uint64_t get64(const uint8_t* p) { return uint64_t(get32(p)) | uint64_t(get32(p + 4)) << 32; }

void put_str(std::vector<uint8_t>& v, const std::string& s) {
    put32(v, uint32_t(s.size()));
    v.insert(v.end(), s.begin(), s.end());
}

bool get_str(const uint8_t* d, size_t n, size_t& pos, uint32_t limit, std::string& out) {
    if (pos + 4 > n) return false;
    const uint32_t len = get32(d + pos);
    pos += 4;
    if (len > limit || pos + len > n) return false;
    out.assign(reinterpret_cast<const char*>(d + pos), len);
    pos += len;
    return true;
}

}  // namespace

std::string compile_options_text() {
    char t[160];
    std::snprintf(t, sizeof t, "entry=%s fx=%d O%d fastmath=%d fastprecision=%d fastint=%d W%d locale=en", kCompileEntry,
                  kCompileUseFx, kCompileOptimizationLevel, kCompileFastmath, kCompileFastprecision, kCompileFastint,
                  kCompileWarningLevel);
    return t;
}

uint64_t cache_key(Stage stage, const std::string& source, const std::vector<std::string>& defines) {
    uint64_t h = kFnvBasis;
    h = fnv1a(h, &kCacheSchema, sizeof kCacheSchema);
    const std::string opts = compile_options_text();
    h = fnv1a(h, opts.c_str(), opts.size() + 1);
    const char* profile = stage == Stage::Vertex ? "sce_vp_psp2" : "sce_fp_psp2";
    h = fnv1a(h, profile, std::strlen(profile) + 1);
    const uint32_t n = uint32_t(source.size());
    h = fnv1a(h, &n, sizeof n);
    h = fnv1a(h, source.data(), source.size());
    for (const std::string& d : defines) h = fnv1a(h, d.c_str(), d.size() + 1);
    return h;
}

std::string cache_filename(uint64_t key) {
    char name[32];
    std::snprintf(name, sizeof name, "%016llx.gxp", (unsigned long long)key);
    return name;
}

std::vector<uint8_t> wrap_entry(uint64_t key, const std::string& identity, const std::vector<uint8_t>& gxp) {
    std::vector<uint8_t> f(kCacheMagic, kCacheMagic + 4);
    put32(f, kCacheSchema);
    put64(f, key);
    put32(f, uint32_t(identity.size()));
    f.insert(f.end(), identity.begin(), identity.end());
    put32(f, uint32_t(gxp.size()));
    put64(f, fnv1a(kFnvBasis, gxp.data(), gxp.size()));
    f.insert(f.end(), gxp.begin(), gxp.end());
    return f;
}

bool unwrap_entry(const std::vector<uint8_t>& f, uint64_t key, const std::string& identity, bool check_identity,
                  std::vector<uint8_t>& gxp, std::string& why) {
    if (f.size() < 20 || std::memcmp(f.data(), kCacheMagic, 4) != 0) return why = "not a cache entry", false;
    if (get32(&f[4]) != kCacheSchema) return why = "an older cache schema", false;
    if (get64(&f[8]) != key) return why = "another program's key", false;
    const size_t id_len = get32(&f[16]);
    if (id_len > 1024 || f.size() < 20 + id_len + 12) return why = "truncated header", false;
    const std::string made_by(reinterpret_cast<const char*>(&f[20]), id_len);
    const size_t at = 20 + id_len;
    const size_t n = get32(&f[at]);
    const uint64_t sum = get64(&f[at + 4]);
    if (f.size() != at + 12 + n) return why = "truncated or padded GXP", false;
    if (fnv1a(kFnvBasis, &f[at + 12], n) != sum) return why = "checksum mismatch", false;
    // With no compiler installed, or for pre-compiled VPK entries, skip the local module mtime check.
    if (check_identity && !identity.empty() && made_by != identity)
        return why = "made by another compiler (" + made_by + ")", false;
    gxp.assign(f.begin() + ptrdiff_t(at + 12), f.end());
    if (!validate_gxp(gxp.data(), gxp.size(), &why)) {
        gxp.clear();
        return false;
    }
    return true;
}

bool validate_gxp(const uint8_t* d, size_t n, std::string* why) {
    // The layout is SceGxmProgram's as Vita3K reads it (vita3k/gxm/include/gxm/types.h): every
    // offset is in bytes from its own field. 156 bytes of header.
    constexpr size_t kHeader = 156;
    char msg[128];
    auto fail = [&](const char* m) {
        if (why) *why = m;
        return false;
    };
    if (!d || n < kHeader) return fail("shorter than a GXP header");
    if (std::memcmp(d, "GXP\0", 4) != 0) return fail("no GXP magic");
    auto at = [&](size_t off) { return get32(d + off); };
    const size_t size = at(8);
    if (size < kHeader || size > n) {
        // (newlib's printf has no %zu: see core/log.cpp)
        std::snprintf(msg, sizeof msg, "the header says %u bytes, the blob has %u", unsigned(size), unsigned(n));
        return fail(msg);
    }
    // A table of `count` elements of `elem` bytes at the offset stored in `field`.
    auto table = [&](size_t field, uint32_t count, size_t elem, const char* what, uint64_t* start_out = nullptr) {
        if (count == 0) return true;
        const uint64_t start = uint64_t(field) + at(field);
        if (count > 65536 || start < kHeader || start + uint64_t(count) * elem > size) {
            std::snprintf(msg, sizeof msg, "%s (%u x %u bytes at %llu) outside the %u-byte program", what,
                          unsigned(count), unsigned(elem), (unsigned long long)start, unsigned(size));
            return fail(msg);
        }
        if (start_out) *start_out = start;
        return true;
    };
    uint64_t params = 0;
    const uint32_t param_count = at(36);
    if (!table(40, param_count, 16, "the parameter table", &params)) return false;
    for (uint32_t i = 0; i < param_count; i++) {
        const uint64_t p = params + uint64_t(i) * 16;
        const int64_t name = int64_t(p) + int32_t(at(size_t(p)));
        if (name < int64_t(kHeader) || uint64_t(name) >= size || !std::memchr(d + name, 0, size - size_t(name))) {
            std::snprintf(msg, sizeof msg, "parameter %u's name is outside the program", i);
            return fail(msg);
        }
    }
    if (at(44) && !table(44, 1, 32, "the varyings")) return false;
    if (!table(64, at(60), 8, "the primary program")) return false;
    if (!table(72, at(68), 8, "the secondary program")) return false;
    if (!table(116, at(112), 8, "the literals")) return false;
    if (!table(124, at(120), 8, "the uniform buffers")) return false;
    if (!table(132, at(128), 4, "the dependent samplers")) return false;
    if (!table(140, at(136), 4, "the texture-buffer samplers")) return false;
    if (!table(148, at(144), 8, "the parameter containers")) return false;
    return true;
}

std::vector<uint8_t> encode_cg_jobs(const std::vector<CgCompileJob>& jobs) {
    std::vector<uint8_t> out(kJobsMagic, kJobsMagic + 4);
    put32(out, kJobsVersion);
    put32(out, uint32_t(jobs.size()));
    for (const CgCompileJob& j : jobs) {
        put64(out, j.key);
        out.push_back(j.stage == Stage::Vertex ? 0 : 1);
        put_str(out, j.label);
        put_str(out, j.source);
        put32(out, uint32_t(j.defines.size()));
        for (const std::string& d : j.defines) put_str(out, d);
    }
    return out;
}

bool decode_cg_jobs(const uint8_t* data, size_t size, std::vector<CgCompileJob>& out, std::string& why) {
    out.clear();
    if (!data || size < 12 || std::memcmp(data, kJobsMagic, 4) != 0) return why = "bad RCGJ magic", false;
    const uint32_t ver = get32(data + 4);
    if (ver != kJobsVersion) return why = "unsupported RCGJ version", false;
    const uint32_t count = get32(data + 8);
    if (count > kMaxJobs) return why = "too many compile jobs", false;
    size_t pos = 12;
    out.reserve(count);
    for (uint32_t i = 0; i < count; i++) {
        if (pos + 9 > size) return why = "truncated job header", false;
        CgCompileJob j;
        j.key = get64(data + pos);
        pos += 8;
        const uint8_t st = data[pos++];
        if (st > 1) return why = "bad shader stage", false;
        j.stage = st == 0 ? Stage::Vertex : Stage::Fragment;
        if (!get_str(data, size, pos, kMaxJobString, j.label)) return why = "bad job label", false;
        if (!get_str(data, size, pos, kMaxJobString, j.source)) return why = "bad job source", false;
        if (pos + 4 > size) return why = "truncated defines count", false;
        const uint32_t ndefs = get32(data + pos);
        pos += 4;
        if (ndefs > kMaxJobDefines) return why = "too many defines", false;
        j.defines.reserve(ndefs);
        for (uint32_t k = 0; k < ndefs; k++) {
            std::string d;
            if (!get_str(data, size, pos, 4096, d)) return why = "bad define string", false;
            j.defines.push_back(std::move(d));
        }
        out.push_back(std::move(j));
    }
    if (pos != size) return why = "trailing bytes in RCGJ bundle", false;
    return true;
}

std::vector<uint8_t> encode_cache_pack(const std::vector<std::pair<uint64_t, std::vector<uint8_t>>>& entries) {
    std::vector<size_t> order(entries.size());
    for (size_t i = 0; i < order.size(); i++) order[i] = i;
    std::sort(order.begin(), order.end(),
              [&](size_t a, size_t b) { return entries[a].first < entries[b].first; });
    const size_t header_bytes = 12 + entries.size() * 16;
    size_t total = header_bytes;
    for (size_t idx : order) total += entries[idx].second.size();
    std::vector<uint8_t> out;
    out.reserve(total);
    out.insert(out.end(), kPackMagic, kPackMagic + 4);
    put32(out, kPackVersion);
    put32(out, uint32_t(entries.size()));
    uint32_t off = uint32_t(header_bytes);
    for (size_t idx : order) {
        const uint32_t sz = uint32_t(entries[idx].second.size());
        put64(out, entries[idx].first);
        put32(out, off);
        put32(out, sz);
        off += sz;
    }
    for (size_t idx : order) out.insert(out.end(), entries[idx].second.begin(), entries[idx].second.end());
    return out;
}

bool parse_cache_pack_index(const uint8_t* data, size_t size, size_t total_file_size,
                            std::vector<CachePackEntry>& out, std::string& why) {
    out.clear();
    if (!data || size < 12 || std::memcmp(data, kPackMagic, 4) != 0) return why = "bad RGXP magic", false;
    const uint32_t ver = get32(data + 4);
    if (ver != kPackVersion) return why = "unsupported RGXP version", false;
    const uint32_t count = get32(data + 8);
    if (count > kMaxPackEntries) return why = "too many RGXP entries", false;
    const size_t index_end = 12 + size_t(count) * 16;
    if (index_end > size || index_end > total_file_size) return why = "truncated RGXP index", false;
    out.reserve(count);
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* p = data + 12 + size_t(i) * 16;
        CachePackEntry e;
        e.key = get64(p);
        e.offset = get32(p + 8);
        e.size = get32(p + 12);
        if (i > 0 && e.key <= out.back().key) return why = "unsorted or duplicate RGXP keys", false;
        if (e.offset < index_end || uint64_t(e.offset) + e.size > total_file_size)
            return why = "RGXP entry range outside file", false;
        out.push_back(e);
    }
    return true;
}

const CachePackEntry* find_in_cache_pack(const std::vector<CachePackEntry>& index, uint64_t key) {
    auto it = std::lower_bound(index.begin(), index.end(), key,
                               [](const CachePackEntry& e, uint64_t k) { return e.key < k; });
    if (it != index.end() && it->key == key) return &*it;
    return nullptr;
}

}  // namespace radical::gfx::gxm
