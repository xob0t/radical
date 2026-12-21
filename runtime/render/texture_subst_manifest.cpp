#include "render/texture_subst_manifest.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace radical::render::texture_subst {

bool is_block(uint8_t f) { return f == kDXT1 || f == kDXT1A || f == kDXT5; }
bool is_paletted(uint8_t f) { return f == kP4_ABGR || f == kP8_ABGR; }
bool layout_supported(uint8_t layout, uint8_t f) {
    if (layout == kLayoutLinear) return f >= kDXT1 && f <= kP8_ABGR;
    if (layout == kLayoutGxmSwizzled) return is_block(f);
    return false;
}

uint64_t level_bytes(uint8_t f, uint32_t w, uint32_t h) {
    w = std::max(1u, w);
    h = std::max(1u, h);
    switch (f) {
        case kDXT1: case kDXT1A: return uint64_t((w + 3) / 4) * ((h + 3) / 4) * 8;
        case kDXT5: return uint64_t((w + 3) / 4) * ((h + 3) / 4) * 16;
        case kRGBA4444: return uint64_t(w) * h * 2;
        case kRGBA8: return uint64_t(w) * h * 4;
        case kA8: case kR8: return uint64_t(w) * h;
        case kP4_ABGR: return 64 + uint64_t((w + 1) / 2) * h;
        case kP8_ABGR: return 1024 + uint64_t(w) * h;
        default: return 0;
    }
}

uint64_t chain_bytes(uint8_t f, uint32_t w, uint32_t h, uint32_t mips) {
    uint64_t n = 0;
    for (uint32_t m = 0; m < mips; m++) n += level_bytes(f, std::max(1u, w >> m), std::max(1u, h >> m));
    return n;
}

namespace {

bool iequal(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        unsigned char x = (unsigned char)a[i], y = (unsigned char)b[i];
        if (x < 0x80 && y < 0x80 && std::tolower(x) != std::tolower(y)) return false;
        if ((x >= 0x80 || y >= 0x80) && x != y) return false;
    }
    return true;
}

struct Reader {
    const uint8_t* p;
    size_t size, pos = 0;
    bool bad = false;
    size_t left() const { return size - pos; }
    bool take(void* out, size_t n) {
        if (bad || n > left()) {
            bad = true;
            return false;
        }
        std::memcpy(out, p + pos, n);
        pos += n;
        return true;
    }
    uint64_t le(size_t n) {
        uint8_t b[8] = {};
        if (!take(b, n)) return 0;
        uint64_t v = 0;
        for (size_t i = n; i-- > 0;) v = v << 8 | b[i];
        return v;
    }
    uint8_t u8() { return uint8_t(le(1)); }
    uint16_t u16() { return uint16_t(le(2)); }
    uint32_t u32() { return uint32_t(le(4)); }
    uint64_t u64() { return le(8); }
    // A u16-prefixed string of min..max bytes.
    bool str(std::string& out, size_t min, size_t max) {
        const uint16_t n = u16();
        if (bad || n < min || n > max || n > left()) return bad = true, false;
        out.assign(reinterpret_cast<const char*>(p + pos), n);
        pos += n;
        return true;
    }
};

bool fail(std::string& why, const std::string& what) {
    why = what;
    return false;
}

bool pow2(uint32_t v) { return v && !(v & (v - 1)); }

// A plain file name: no separators, not "." or "..", no control characters.
bool plain_name(const std::string& s) {
    if (s.empty() || s == "." || s == "..") return false;
    for (unsigned char c : s)
        if (c < 0x20 || c == '/' || c == '\\' || c == ':') return false;
    return true;
}

// A data-relative name: '/'-separated plain components.
bool data_name(const std::string& s) {
    if (s.empty()) return false;
    size_t start = 0;
    while (start <= s.size()) {
        size_t end = s.find('/', start);
        if (end == std::string::npos) end = s.size();
        if (!plain_name(s.substr(start, end - start))) return false;
        start = end + 1;
    }
    return true;
}

}  // namespace

long Manifest::find(const std::string& file, int64_t path_id) const {
    uint32_t idx = kNone;
    for (size_t i = 0; i < names.size(); i++)
        if (iequal(names[i], file)) {
            idx = uint32_t(i);
            break;
        }
    if (idx == kNone) return -1;
    auto it = std::lower_bound(textures.begin(), textures.end(), std::make_pair(idx, path_id),
                               [](const Texture& t, const std::pair<uint32_t, int64_t>& k) {
                                   return t.file != k.first ? t.file < k.first : t.path_id < k.second;
                               });
    if (it == textures.end() || it->file != idx || it->path_id != path_id) return -1;
    return long(it - textures.begin());
}

bool parse(const uint8_t* data, size_t size, Manifest& m, std::string& why) {
    m = Manifest{};
    Reader r{data, size};
    char magic[4];
    if (!r.take(magic, 4) || std::memcmp(magic, "RTXS", 4) != 0) return fail(why, "not a texture substitution manifest");
    m.format = r.u32();
    if (r.bad) return fail(why, "truncated header");
    if (m.format != kFormat) return fail(why, "format " + std::to_string(m.format) + " (this Radical reads 1)");
    if (r.u32() != 0) return fail(why, "unknown flags");
    if (!r.str(m.build, 1, 128)) return fail(why, "bad build name");
    const uint32_t nc = r.u32(), nn = r.u32(), nt = r.u32();
    if (r.bad) return fail(why, "truncated header");
    if (nc == 0 || nc > kMaxContainers) return fail(why, std::to_string(nc) + " containers (1 to 256)");
    if (nn == 0 || nn > kMaxNames) return fail(why, std::to_string(nn) + " names (1 to 65535)");
    if (nt > kMaxTextures) return fail(why, std::to_string(nt) + " textures (at most 2^20)");
    // Every record takes at least its fixed bytes: a count the file can't hold is refused before allocating for it.
    if (uint64_t(nc) * 10 + uint64_t(nn) * 3 + uint64_t(nt) * 150 > r.left()) return fail(why, "counts past the file's end");

    m.containers.resize(nc);
    for (uint32_t i = 0; i < nc; i++) {
        Container& c = m.containers[i];
        if (!r.str(c.name, 1, 255) || !plain_name(c.name)) return fail(why, "container " + std::to_string(i) + ": bad name");
        c.size = r.u64();
        if (r.bad) return fail(why, "truncated container table");
        if (c.size == 0) return fail(why, "container " + c.name + ": 0 bytes");
        for (uint32_t j = 0; j < i; j++)
            if (iequal(m.containers[j].name, c.name))
                return fail(why, "containers " + m.containers[j].name + " and " + c.name + " are one file");
    }
    m.names.resize(nn);
    for (uint32_t i = 0; i < nn; i++)
        if (!r.str(m.names[i], 1, 255) || !data_name(m.names[i])) return fail(why, "name " + std::to_string(i) + ": bad");

    m.textures.resize(nt);
    struct Range {
        uint64_t offset, size;
    };
    std::vector<std::vector<Range>> ranges(nc);
    for (uint32_t i = 0; i < nt; i++) {
        Texture& t = m.textures[i];
        const std::string at = "texture " + std::to_string(i);
        t.file = r.u32();
        t.path_id = int64_t(r.u64());
        if (!r.str(t.asset_name, 0, 65535)) return fail(why, at + ": bad name");
        t.width = r.u32();
        t.height = r.u32();
        t.texture_format = int32_t(r.u32());
        t.mip_count = int32_t(r.u32());
        t.complete_image_size = r.u32();
        t.data_kind = r.u8();
        t.flags = r.u8();
        uint8_t res[2] = {};
        r.take(res, 2);
        t.stream_file = r.u32();
        t.data_offset = r.u64();
        t.data_size = r.u64();
        r.take(t.source_sha256, 32);
        t.format = r.u8();
        t.codec = r.u8();
        t.mips = r.u8();
        t.layout = r.u8();
        t.stored_width = r.u16();
        t.stored_height = r.u16();
        t.container = r.u32();
        t.offset = r.u64();
        t.stored_size = r.u64();
        r.take(t.sha256, 32);
        if (r.bad) return fail(why, at + ": truncated");
        if (res[0] | res[1]) return fail(why, at + ": reserved bytes aren't 0");
        if (t.flags & ~kApprovedReadable) return fail(why, at + ": unknown flags");
        if (t.file >= nn) return fail(why, at + ": file index past the names");
        const std::string key = at + " (" + m.names[t.file] + " " + std::to_string((long long)t.path_id) + ")";
        if (i > 0) {
            const Texture& p = m.textures[i - 1];
            if (p.file > t.file || (p.file == t.file && p.path_id >= t.path_id))
                return fail(why, key + ": out of order or repeated");
        }
        if (t.width == 0 || t.height == 0 || t.width > kMaxLogicalSide || t.height > kMaxLogicalSide)
            return fail(why, key + ": logical size out of range");
        if (t.mip_count < 1 || t.mip_count > 15) return fail(why, key + ": asset mip count out of range");
        if (t.data_kind == kStream) {
            if (t.stream_file >= nn) return fail(why, key + ": stream file index past the names");
            if (t.data_size == 0) return fail(why, key + ": a stream of 0 bytes");
        } else if (t.data_kind == kInline) {
            if (t.stream_file != kNone || t.data_offset != 0) return fail(why, key + ": inline data with a stream");
        } else {
            return fail(why, key + ": unknown data kind");
        }
        if (t.format < kDXT1 || t.format > kP8_ABGR) return fail(why, key + ": unknown stored format");
        if (t.layout > kLayoutGxmSwizzled) return fail(why, key + ": unknown layout");
        if (!layout_supported(t.layout, t.format))
            return fail(why, key + ": GXM swizzled layout is only supported for DXT formats");
        if (t.format == kA8 && t.texture_format != kTextureFormatAlpha8) return fail(why, key + ": A8 for an asset that isn't Alpha8");
        if (t.format == kR8 && t.texture_format != kTextureFormatR8) return fail(why, key + ": R8 for an asset that isn't R8");
        if (t.stored_width == 0 || t.stored_height == 0 || t.stored_width > kMaxSide || t.stored_height > kMaxSide)
            return fail(why, key + ": stored sides must be 1 to 4096");
        const bool pot = pow2(t.stored_width) && pow2(t.stored_height);
        if (is_block(t.format) && !pot) return fail(why, key + ": a block format's sides must be powers of two");
        if (is_block(t.format) && (t.stored_width < 4 || t.stored_height < 4))
            return fail(why, key + ": a block format's sides must be at least 4");
        static const uint8_t kZero[32] = {};
        if (std::memcmp(t.source_sha256, kZero, 32) == 0) return fail(why, key + ": no SHA-256 of the asset's texels");
        uint32_t max_mips = 1;
        for (uint32_t s = std::max<uint32_t>(t.stored_width, t.stored_height); s > 1; s >>= 1) max_mips++;
        if (t.mips < 1 || t.mips > max_mips) return fail(why, key + ": more mips than the stored size has");
        if (is_paletted(t.format) && t.mips != 1) return fail(why, key + ": paletted formats take one mip");
        if (!pot && t.mips != 1) return fail(why, key + ": sides that aren't powers of two take one mip");
        t.texel_bytes = chain_bytes(t.format, t.stored_width, t.stored_height, t.mips);
        if (t.codec == kCodecNone) {
            if (t.stored_size != t.texel_bytes) return fail(why, key + ": stored size isn't its texels' bytes");
        } else if (t.codec == kCodecLz4) {
            if (t.stored_size == 0 || t.stored_size > t.texel_bytes + t.texel_bytes / 255 + 16)
                return fail(why, key + ": LZ4 block size out of range");
        } else {
            return fail(why, key + ": unknown codec");
        }
        if (t.container >= nc) return fail(why, key + ": container index past the containers");
        const Container& c = m.containers[t.container];
        if (t.offset > c.size || t.stored_size > c.size - t.offset) return fail(why, key + ": range past its container's end");
        ranges[t.container].push_back({t.offset, t.stored_size});
    }
    if (r.left()) return fail(why, "trailing bytes");
    for (uint32_t c = 0; c < nc; c++) {
        auto& v = ranges[c];
        if (v.empty()) return fail(why, "container " + m.containers[c].name + ": no texture is in it");
        std::sort(v.begin(), v.end(), [](const Range& a, const Range& b) { return a.offset < b.offset; });
        uint64_t end = 0;
        for (const Range& x : v) {
            if (x.offset < end) return fail(why, "container " + m.containers[c].name + ": two ranges overlap");
            if (x.offset > end) return fail(why, "container " + m.containers[c].name + ": a gap no texture covers");
            end = x.offset + x.size;
        }
        if (end != m.containers[c].size) return fail(why, "container " + m.containers[c].name + ": its ranges don't add up to its size");
    }
    return true;
}

}  // namespace radical::render::texture_subst
