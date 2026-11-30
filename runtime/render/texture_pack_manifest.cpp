#include "render/texture_pack_manifest.h"

#include <cstring>

namespace radical::render::texture_pack {

int texel_bytes(TexelFormat f) { return f == kRGBA4444 ? 2 : 4; }

namespace {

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
    uint16_t u16() { return uint16_t(le(2)); }
    uint32_t u32() { return uint32_t(le(4)); }
    uint64_t u64() { return le(8); }
};

bool valid_name(const std::string& s) {
    if (s.empty() || s.size() > 64 || s[0] == '.') return false;
    for (char c : s)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-'))
            return false;
    return true;
}

bool fail(std::string& why, const std::string& w) {
    why = w;
    return false;
}

}  // namespace

bool parse_manifest(const uint8_t* data, size_t size, Manifest& out, std::string& why) {
    out = Manifest();
    Reader r{data, size};
    char magic[8];
    if (!r.take(magic, 8) || std::memcmp(magic, "RDTXPACK", 8) != 0) return fail(why, "not a texture pack manifest");
    const uint32_t version = r.u32(), nsources = r.u32(), npages = r.u32(), flags = r.u32();
    if (r.bad) return fail(why, "truncated header");
    if (version != kManifestVersion) return fail(why, "version " + std::to_string(version) + ", not " + std::to_string(kManifestVersion));
    if (flags != 0) return fail(why, "unknown flags");
    // The smallest page record is 2 + 1 + 44 bytes, the smallest source 48: counts beyond what the
    // file can hold are damage, found before anything is allocated for them.
    if (npages > r.left() / 47) return fail(why, std::to_string(npages) + " pages don't fit the file");
    out.pages.resize(npages);
    for (uint32_t i = 0; i < npages; i++) {
        ManifestPage& pg = out.pages[i];
        const uint16_t n = r.u16();
        if (r.bad || n == 0 || n > 64 || n > r.left()) return fail(why, "page " + std::to_string(i) + ": bad name length");
        pg.file.assign(reinterpret_cast<const char*>(data + r.pos), n);
        r.pos += n;
        if (!valid_name(pg.file)) return fail(why, "page " + std::to_string(i) + ": bad file name");
        pg.width = r.u16();
        pg.height = r.u16();
        const uint32_t fmt = uint32_t(r.le(4));  // the format byte and three zeros
        pg.bytes = r.u32();
        r.take(pg.sha256, 32);
        if (r.bad) return fail(why, "truncated page records");
        if (pg.width < 1 || pg.height < 1 || pg.width > kMaxSide || pg.height > kMaxSide)
            return fail(why, "page " + std::to_string(i) + ": bad size");
        if (fmt != kRGBA4444 && fmt != kRGBA8) return fail(why, "page " + std::to_string(i) + ": unknown texel format");
        pg.format = TexelFormat(fmt);
        if (uint64_t(pg.width) * uint64_t(pg.height) * uint64_t(texel_bytes(pg.format)) != pg.bytes)
            return fail(why, "page " + std::to_string(i) + ": byte count isn't width x height x texel size");
    }
    if (nsources > r.left() / 48) return fail(why, std::to_string(nsources) + " sources don't fit the file");
    out.sources.resize(nsources);
    for (uint32_t s = 0; s < nsources; s++) {
        ManifestSource& src = out.sources[s];
        src.size = r.u64();
        r.take(src.sha256, 32);
        src.width = r.u16();
        src.height = r.u16();
        const uint32_t nframes = r.u32();
        if (r.bad) return fail(why, "truncated source records");
        const std::string at = "source " + std::to_string(s);
        if (src.size == 0) return fail(why, at + ": no encoded size");
        if (src.width < 1 || src.height < 1) return fail(why, at + ": bad size");
        for (uint32_t k = 0; k < s; k++)
            if (std::memcmp(out.sources[k].sha256, src.sha256, 32) == 0) return fail(why, at + ": the same digest as source " + std::to_string(k));
        if (nframes > r.left() / 14) return fail(why, at + ": " + std::to_string(nframes) + " frames don't fit the file");
        src.frames.resize(nframes);
        for (uint32_t i = 0; i < nframes; i++) {
            ManifestFrame& f = src.frames[i];
            f.x = r.u16();
            f.y = r.u16();
            f.w = r.u16();
            f.h = r.u16();
            f.page = r.u16();
            f.px = r.u16();
            f.py = r.u16();
            const std::string fat = at + " frame " + std::to_string(i);
            if (f.w == 0 || f.h == 0) return fail(why, fat + ": empty");
            if (f.x + f.w > src.width || f.y + f.h > src.height) return fail(why, fat + ": outside the source");
            if (f.page >= npages) return fail(why, fat + ": no page " + std::to_string(f.page));
            const ManifestPage& pg = out.pages[f.page];
            if (f.px + f.w > pg.width || f.py + f.h > pg.height) return fail(why, fat + ": outside its page");
        }
    }
    if (r.bad) return fail(why, "truncated");
    if (r.pos != size) return fail(why, std::to_string(size - r.pos) + " bytes after the last record");
    return true;
}

}  // namespace radical::render::texture_pack
