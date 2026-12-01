#include "render/texture_pack_manifest.h"

#include <algorithm>
#include <cstring>

namespace radical::render::texture_pack {

int texel_bytes(TexelFormat f) { return f == kRGBA4444 ? 2 : 4; }

std::string page_location(const Manifest& m, size_t page) {
    if (page >= m.pages.size()) return "page " + std::to_string(page);
    const ManifestPage& p = m.pages[page];
    if (p.container < 0 || size_t(p.container) >= m.containers.size()) return p.file;
    return m.containers[size_t(p.container)].file + "@" + std::to_string((unsigned long long)p.offset);
}

bool ManifestPass::gxm_declared() const {
    for (int i = 0; i < 32; i++)
        if (gxm_vs_sha256[i] | gxm_ps_sha256[i]) return true;
    return false;
}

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
    uint8_t u8() { return uint8_t(le(1)); }
    uint16_t u16() { return uint16_t(le(2)); }
    uint32_t u32() { return uint32_t(le(4)); }
    uint64_t u64() { return le(8); }
    // A name of `n` bytes (1..64).
    bool name(uint16_t n, std::string& out) {
        if (bad || n == 0 || n > 64 || n > left()) return bad = true, false;
        out.assign(reinterpret_cast<const char*>(p + pos), n);
        pos += n;
        return true;
    }
};

bool valid_group_name(const std::string& s) {
    if (s.empty() || s.size() > 64) return false;
    for (char c : s)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == ':' ||
              c == ',' || c == '+' || c == '-'))
            return false;
    return true;
}

bool valid_name(const std::string& s, bool file) {
    if (s.empty() || s.size() > 64 || (file && s[0] == '.')) return false;
    for (char c : s)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || (file && (c == '.' || c == '-'))))
            return false;
    return true;
}

bool fail(std::string& why, const std::string& w) {
    why = w;
    return false;
}

// Index cells [first, last] that [lo, hi) covers, clipped to a source side.
void cells(int lo, int hi, int side, int& first, int& last) {
    lo = std::max(lo, 0);
    hi = std::min(hi, side);
    first = lo / kIndexCell;
    last = (std::max(hi, lo + 1) - 1) / kIndexCell;
}

}  // namespace

namespace {
// ASCII letters compared without their case (container names are ASCII).
bool same_name_folded(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = char(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = char(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}
}  // namespace

bool parse_manifest(const uint8_t* data, size_t size, Manifest& out, std::string& why) {
    out = Manifest();
    Reader r{data, size};
    char magic[8];
    if (!r.take(magic, 8) || std::memcmp(magic, "RDTXPACK", 8) != 0) return fail(why, "not a texture pack manifest");
    const uint32_t version = r.u32(), nsources = r.u32(), npages = r.u32(), npasses = r.u32(), flags = r.u32();
    if (r.bad) return fail(why, "truncated header");
    if (version < kOldestManifestVersion || version > kManifestVersion)
        return fail(why, "version " + std::to_string(version) + ", not " + std::to_string(kOldestManifestVersion) + " to " +
                             std::to_string(kManifestVersion));
    const uint32_t ngroups = version >= 4 ? r.u32() : 0;
    const uint32_t ncontainers = version >= 7 ? r.u32() : 0;
    if (r.bad) return fail(why, "truncated header");
    out.version = version;
    if (flags != 0) return fail(why, "unknown flags");
    if (ngroups > kMaxGroups) return fail(why, std::to_string(ngroups) + " groups: more than " + std::to_string(kMaxGroups));
    if (npages > kMaxPages) return fail(why, std::to_string(npages) + " pages: more than " + std::to_string(kMaxPages));
    if (nsources > kMaxSources) return fail(why, std::to_string(nsources) + " sources: more than " + std::to_string(kMaxSources));
    if (npasses > kMaxPasses) return fail(why, std::to_string(npasses) + " passes: more than " + std::to_string(kMaxPasses));
    // Format 7's containers. The smallest record is 2 + 1 + 8 bytes.
    if (version >= 7) {
        if (ncontainers > kMaxContainers)
            return fail(why, std::to_string(ncontainers) + " containers: more than " + std::to_string(kMaxContainers));
        if (ncontainers == 0 && npages > 0) return fail(why, "pages and no container");
        if (ncontainers > r.left() / 11) return fail(why, std::to_string(ncontainers) + " containers don't fit the file");
        out.containers.resize(ncontainers);
        for (uint32_t i = 0; i < ncontainers; i++) {
            ManifestContainer& c = out.containers[i];
            const std::string at = "container " + std::to_string(i);
            if (!r.name(r.u16(), c.file)) return fail(why, at + ": bad name length");
            if (!valid_name(c.file, true)) return fail(why, at + ": bad file name");
            c.size = r.u64();
            if (r.bad) return fail(why, "truncated container records");
            if (c.size == 0) return fail(why, at + ": no bytes");
            // Names are ASCII ([A-Za-z0-9_.-]), and the PC's and the Vita's file systems (NTFS opened
            // case-insensitively, exFAT on ux0:) take "pages.bin" and "PAGES.BIN" for one file: names
            // equal but for case are the same name.
            for (uint32_t k = 0; k < i; k++)
                if (same_name_folded(out.containers[k].file, c.file))
                    return fail(why, at + ": the same name as container " + std::to_string(k) + " (letter case aside)");
        }
    }
    // The smallest page record is 2 + 1 + 44 bytes (formats 5 and 6: 2 + 1 + 48; format 7: 56), the
    // smallest pass 132 and the smallest source 52 (format 6 on: 68): counts beyond what the file can
    // hold are damage, found before anything is allocated.
    const size_t min_page = version >= 7 ? 56 : version >= 5 ? 51 : 47;
    if (npages > r.left() / min_page) return fail(why, std::to_string(npages) + " pages don't fit the file");
    out.pages.resize(npages);
    for (uint32_t i = 0; i < npages; i++) {
        ManifestPage& pg = out.pages[i];
        const std::string at = "page " + std::to_string(i);
        if (version < 7) {
            if (!r.name(r.u16(), pg.file)) return fail(why, at + ": bad name length");
            if (!valid_name(pg.file, true)) return fail(why, at + ": bad file name");
        }
        pg.width = r.u16();
        pg.height = r.u16();
        uint32_t fmt, codec = kCodecNone, zero = 0;
        if (version >= 7) {
            fmt = r.u8();
            codec = r.u8();
            pg.container = r.u16();
        } else if (version >= 5) {
            fmt = r.u8();
            codec = r.u8();
            zero = r.u16();
        } else {
            fmt = r.u32();  // the format byte and three zeros
        }
        pg.bytes = r.u32();
        pg.stored = version >= 5 ? r.u32() : pg.bytes;
        if (version >= 7) pg.offset = r.u64();
        r.take(pg.sha256, 32);
        if (r.bad) return fail(why, "truncated page records");
        if (pg.width < 1 || pg.height < 1) return fail(why, at + ": bad size");
        if (pg.width > kMaxPageSide || pg.height > kMaxPageSide)
            return fail(why, at + ": " + std::to_string(pg.width) + "x" + std::to_string(pg.height) + " is over the " +
                                 std::to_string(kMaxPageSide) + " a page may be on every backend");
        if (!is_pow2(pg.width) || !is_pow2(pg.height)) return fail(why, at + ": a side isn't a power of two");
        if (fmt != kRGBA4444 && fmt != kRGBA8) return fail(why, at + ": unknown texel format");
        pg.format = TexelFormat(fmt);
        if (uint64_t(pg.width) * uint64_t(pg.height) * uint64_t(texel_bytes(pg.format)) != pg.bytes)
            return fail(why, at + ": byte count isn't width x height x texel size");
        if (zero != 0) return fail(why, at + ": reserved bytes not 0");
        if (codec != kCodecNone && codec != kCodecLz4) return fail(why, at + ": unknown codec " + std::to_string(codec));
        pg.codec = Codec(codec);
        if (pg.codec == kCodecNone && pg.stored != pg.bytes)
            return fail(why, at + ": stored " + std::to_string(pg.stored) + " bytes uncompressed, not its " + std::to_string(pg.bytes));
        if (pg.codec == kCodecLz4 && (pg.stored == 0 || pg.stored > lz4_bound(pg.bytes)))
            return fail(why, at + ": " + std::to_string(pg.stored) + " LZ4 bytes, not 1 to " + std::to_string(lz4_bound(pg.bytes)) +
                                 " for " + std::to_string(pg.bytes));
        if (version >= 7) {
            if (pg.container >= int(ncontainers)) return fail(why, at + ": no container " + std::to_string(pg.container));
            const uint64_t size = out.containers[size_t(pg.container)].size;
            if (pg.offset > size || pg.stored > size - pg.offset)
                return fail(why, at + ": bytes " + std::to_string(pg.offset) + " + " + std::to_string(pg.stored) +
                                     " are past its container's " + std::to_string(size));
        }
    }
    if (version >= 7) {
        // Each container is exactly its pages: no two ranges overlap, and they add up to its size.
        std::vector<uint32_t> order(npages);
        for (uint32_t i = 0; i < npages; i++) order[i] = i;
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            const ManifestPage &x = out.pages[a], &y = out.pages[b];
            return x.container != y.container ? x.container < y.container : x.offset != y.offset ? x.offset < y.offset : a < b;
        });
        std::vector<uint64_t> held(ncontainers, 0);
        for (size_t k = 0; k < order.size(); k++) {
            const ManifestPage& pg = out.pages[order[k]];
            if (k > 0) {
                const ManifestPage& prev = out.pages[order[k - 1]];
                if (prev.container == pg.container && prev.offset + prev.stored > pg.offset)
                    return fail(why, "page " + std::to_string(std::max(order[k - 1], order[k])) + ": its bytes overlap page " +
                                         std::to_string(std::min(order[k - 1], order[k])) + "'s");
            }
            held[size_t(pg.container)] += pg.stored;
        }
        for (uint32_t c = 0; c < ncontainers; c++)
            if (held[c] != out.containers[c].size)
                return fail(why, "container " + std::to_string(c) + ": " + std::to_string(out.containers[c].size) +
                                     " bytes, and its pages hold " + std::to_string(held[c]));
    }
    if (npasses > r.left() / 132) return fail(why, std::to_string(npasses) + " passes don't fit the file");
    out.passes.resize(npasses);
    for (uint32_t i = 0; i < npasses; i++) {
        ManifestPass& ps = out.passes[i];
        const std::string at = "pass " + std::to_string(i);
        r.take(ps.vs_sha256, 32);
        r.take(ps.ps_sha256, 32);
        r.take(ps.gxm_vs_sha256, 32);
        r.take(ps.gxm_ps_sha256, 32);
        ps.kind = r.u8();
        ps.mask = r.u8();
        const uint16_t n = r.u16();
        if (r.bad) return fail(why, "truncated pass records");
        if (ps.kind == 0 || (ps.kind & ~(kSamplesUV0 | kZeroIndependent))) return fail(why, at + ": unknown kind");
        if (ps.kind & kZeroIndependent) {
            if (ps.mask == 0 || ps.mask > 15) return fail(why, at + ": bad component mask");
            if (!r.name(n, ps.zero_property) || !valid_name(ps.zero_property, false)) return fail(why, at + ": bad property name");
        } else if (ps.mask != 0 || n != 0) {
            return fail(why, at + ": a mask or a property without kZeroIndependent");
        }
        for (uint32_t k = 0; k < i; k++)
            if (std::memcmp(out.passes[k].vs_sha256, ps.vs_sha256, 32) == 0 && std::memcmp(out.passes[k].ps_sha256, ps.ps_sha256, 32) == 0)
                return fail(why, at + ": the same programs as pass " + std::to_string(k));
    }
    const size_t min_source = version >= 6 ? 68 : 52;
    if (nsources > r.left() / min_source) return fail(why, std::to_string(nsources) + " sources don't fit the file");
    out.sources.resize(nsources);
    uint64_t frames_total = 0;
    for (uint32_t s = 0; s < nsources; s++) {
        ManifestSource& src = out.sources[s];
        src.size = r.u64();
        r.take(src.sha256, 32);
        if (version >= 6) r.take(src.xxh3, 16);
        src.width = r.u16();
        src.height = r.u16();
        const uint32_t edge = r.u32();  // the edge byte and three zeros
        const uint32_t nframes = r.u32();
        if (r.bad) return fail(why, "truncated source records");
        const std::string at = "source " + std::to_string(s);
        if (src.size == 0) return fail(why, at + ": no encoded size");
        if (src.width < 1 || src.height < 1 || src.width > kMaxSide || src.height > kMaxSide)
            return fail(why, at + ": " + std::to_string(src.width) + "x" + std::to_string(src.height) + ": a side is 0 or over " +
                                 std::to_string(kMaxSide));
        if (!is_pow2(src.width) || !is_pow2(src.height)) return fail(why, at + ": a side isn't a power of two");
        if (edge > kEdgeRepeat) return fail(why, at + ": unknown edge");
        src.edge = Edge(edge);
        frames_total += nframes;
        if (frames_total > kMaxFrames) return fail(why, at + ": more than " + std::to_string(kMaxFrames) + " frames in all");
        if (nframes > r.left() / 12) return fail(why, at + ": " + std::to_string(nframes) + " frames don't fit the file");
        const uint64_t cols = uint64_t(src.width + kIndexCell - 1) / kIndexCell, rows = uint64_t(src.height + kIndexCell - 1) / kIndexCell;
        out.index_cells += cols * rows;
        if (out.index_cells > kMaxIndexCells) return fail(why, at + ": the frame index would be too big (cells)");
        src.frames.resize(nframes);
        for (uint32_t i = 0; i < nframes; i++) {
            ManifestFrame& f = src.frames[i];
            f.x = r.u16();
            f.y = r.u16();
            f.w = r.u16();
            f.h = r.u16();
            f.page = r.u16();
            f.border = r.u8();
            const uint8_t zero = r.u8();
            const std::string fat = at + " frame " + std::to_string(i);
            if (r.bad) return fail(why, "truncated frame records");
            if (f.w == 0 || f.h == 0) return fail(why, fat + ": empty");
            if (zero != 0) return fail(why, fat + ": reserved byte not 0");
            if (f.x + f.w > src.width || f.y + f.h > src.height) return fail(why, fat + ": outside the source");
            if (f.border > kMaxBorder) return fail(why, fat + ": border over " + std::to_string(kMaxBorder));
            if (f.page >= npages) return fail(why, fat + ": no page " + std::to_string(f.page));
            const ManifestPage& pg = out.pages[f.page];
            // Powers of two, so "divides" is "not bigger".
            if (pg.width > src.width || pg.height > src.height) return fail(why, fat + ": its page is bigger than the source");
            if (f.w > pg.width || f.h > pg.height) return fail(why, fat + ": bigger than its page");
            int cx0, cx1, cy0, cy1;
            cells(f.x - f.border, f.x + f.w + f.border, src.width, cx0, cx1);
            cells(f.y - f.border, f.y + f.h + f.border, src.height, cy0, cy1);
            out.index_entries += uint64_t(cx1 - cx0 + 1) * uint64_t(cy1 - cy0 + 1);
            if (out.index_entries > kMaxIndexEntries) return fail(why, fat + ": the frame index would be too big (entries)");
        }
    }
    // The smallest group record is 2 + 1 + 4 + 2 bytes (format 8: and 4 of flags).
    const bool group_flags = version >= 8;
    if (ngroups > r.left() / (group_flags ? 13 : 9)) return fail(why, std::to_string(ngroups) + " groups don't fit the file");
    out.groups.resize(ngroups);
    uint64_t group_entries = 0;
    // Format 8: a named group's pages may come in any order (its read order), each once; `seen` marks
    // the group's pages (by the group's index + 1), allocated once a named group is met.
    std::vector<uint32_t> seen;
    for (uint32_t i = 0; i < ngroups; i++) {
        ManifestGroup& gr = out.groups[i];
        const std::string at = "group " + std::to_string(i);
        if (!r.name(r.u16(), gr.name)) return fail(why, at + ": bad name length");
        if (!valid_group_name(gr.name)) return fail(why, at + ": bad name");
        gr.flags = group_flags ? r.u32() : 0;
        const uint32_t n = r.u32();
        if (r.bad) return fail(why, "truncated group records");
        if (gr.flags & ~uint32_t(kGroupNamed)) return fail(why, at + ": unknown flags");
        if (n == 0) return fail(why, at + ": no pages");
        if (n > npages) return fail(why, at + ": " + std::to_string(n) + " pages, more than the pack's");
        group_entries += n;
        if (group_entries > kMaxGroupEntries) return fail(why, at + ": more than " + std::to_string(kMaxGroupEntries) + " group entries in all");
        if (n > r.left() / 2) return fail(why, at + ": " + std::to_string(n) + " pages don't fit the file");
        const bool any_order = gr.named();
        if (any_order && seen.empty()) seen.assign(npages, 0);
        gr.pages.resize(n);
        for (uint32_t k = 0; k < n; k++) {
            gr.pages[k] = r.u16();
            if (gr.pages[k] >= npages) return fail(why, at + ": no page " + std::to_string(gr.pages[k]));
            if (any_order) {
                if (seen[gr.pages[k]] == i + 1) return fail(why, at + ": page " + std::to_string(gr.pages[k]) + " twice");
                seen[gr.pages[k]] = i + 1;
            } else if (k > 0 && gr.pages[k] <= gr.pages[k - 1]) {
                return fail(why, at + ": pages not strictly increasing");
            }
        }
    }
    if (r.bad) return fail(why, "truncated");
    if (r.pos != size) return fail(why, std::to_string(size - r.pos) + " bytes after the last record");
    // Format 8 names groups for the game's code to read ahead (texture_pack::preload_group): one name, one group.
    if (group_flags && ngroups > 1) {
        std::vector<uint32_t> by_name(ngroups);
        for (uint32_t i = 0; i < ngroups; i++) by_name[i] = i;
        std::sort(by_name.begin(), by_name.end(), [&](uint32_t a, uint32_t b) { return out.groups[a].name < out.groups[b].name; });
        for (uint32_t i = 1; i < ngroups; i++)
            if (out.groups[by_name[i - 1]].name == out.groups[by_name[i]].name)
                return fail(why, "group " + std::to_string(std::max(by_name[i - 1], by_name[i])) + ": the same name as group " +
                                     std::to_string(std::min(by_name[i - 1], by_name[i])));
    }
    // Two sources with one digest would make LoadImage's match ambiguous: refused for the SHA-256, and
    // from format 6 for the XXH3-128 that LoadImage matches by.
    std::vector<uint32_t> order(nsources);
    auto same_digest = [&](const uint8_t* (*digest)(const ManifestSource&), size_t n, const char* what) {
        auto at = [&](uint32_t s) { return digest(out.sources[s]); };
        for (uint32_t s = 0; s < nsources; s++) order[s] = s;
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return std::memcmp(at(a), at(b), n) < 0; });
        for (size_t i = 1; i < order.size(); i++)
            if (std::memcmp(at(order[i - 1]), at(order[i]), n) == 0) {
                const uint32_t a = std::min(order[i - 1], order[i]), b = std::max(order[i - 1], order[i]);
                return fail(why, "source " + std::to_string(b) + ": the same " + what + " as source " + std::to_string(a)), true;
            }
        return false;
    };
    if (same_digest([](const ManifestSource& s) -> const uint8_t* { return s.sha256; }, 32, "digest (SHA-256)")) return false;
    if (version >= 6 && same_digest([](const ManifestSource& s) -> const uint8_t* { return s.xxh3; }, 16, "digest (XXH3-128)"))
        return false;
    return true;
}

}  // namespace radical::render::texture_pack
