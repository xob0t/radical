// Unit tests of the texture substitution manifest parser (render/texture_subst_manifest.h): a well-formed manifest and
// its lookups, and every kind of damage the parser must refuse. tools/texture-subst/tests/test_subst.py writes
// manifests with the Python writer and checks the same cases there, so the two agree.
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "render/texture_subst_manifest.h"
#include "test_runner.h"

using namespace radical::render::texture_subst;

namespace {

int g_failed = 0, g_passed = 0;

void check(bool ok, const std::string& what) {
    if (ok) g_passed++;
    else {
        g_failed++;
        std::printf("FAIL %s\n", what.c_str());
    }
}

struct W {
    std::vector<uint8_t> b;
    void le(uint64_t v, int n) {
        for (int i = 0; i < n; i++) b.push_back(uint8_t(v >> (8 * i)));
    }
    void str(const std::string& s) {
        le(s.size(), 2);
        b.insert(b.end(), s.begin(), s.end());
    }
    void raw(const void* p, size_t n) { b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n); }
};

struct Tex {
    uint32_t file = 0;
    int64_t path_id = 1;
    std::string name = "tex";
    uint32_t w = 100, h = 60;
    int32_t tf = 4, mipc = 1;
    uint32_t complete = 24000;
    uint8_t kind = kStream, flags = 0, res1 = 0;
    uint32_t stream = 1;
    uint64_t off = 0, size = 24000;
    uint8_t fmt = kDXT5, codec = kCodecNone, mips = 1, layout = kLayoutLinear;
    uint16_t sw = 128, sh = 64;
    uint32_t container = 0;
    uint64_t coff = 0, csize = 0;  // csize 0: the texels' bytes
    uint8_t source_sha = 1;        // the first byte of the asset texels' SHA-256 (0: all 0, not given)
};

struct Spec {
    std::string magic = "RTXS";
    uint32_t format = 1, flags = 0;
    std::string build = "test build";
    std::vector<std::pair<std::string, uint64_t>> containers;  // size 0: the sum of its textures
    std::vector<std::string> names = {"sharedassets0.assets", "sharedassets0.assets.resS"};
    std::vector<Tex> tex;
    size_t trailing = 0;
};

std::vector<uint8_t> build(Spec s) {
    // Lay textures out back to back in their containers unless a test placed them.
    if (s.containers.empty()) s.containers = {{"textures.bin", 0}};
    std::vector<uint64_t> at(s.containers.size(), 0);
    for (Tex& t : s.tex) {
        if (!t.csize) t.csize = chain_bytes(t.fmt, t.sw, t.sh, t.mips);
        if (t.container < at.size()) {
            if (!t.coff) t.coff = at[t.container];
            at[t.container] = t.coff + t.csize;
        }
    }
    for (size_t c = 0; c < s.containers.size(); c++)
        if (!s.containers[c].second) s.containers[c].second = at[c];
    W w;
    w.raw(s.magic.data(), 4);
    w.le(s.format, 4);
    w.le(s.flags, 4);
    w.str(s.build);
    w.le(s.containers.size(), 4);
    w.le(s.names.size(), 4);
    w.le(s.tex.size(), 4);
    for (auto& c : s.containers) {
        w.str(c.first);
        w.le(c.second, 8);
    }
    for (auto& n : s.names) w.str(n);
    for (const Tex& t : s.tex) {
        w.le(t.file, 4);
        w.le(uint64_t(t.path_id), 8);
        w.str(t.name);
        w.le(t.w, 4);
        w.le(t.h, 4);
        w.le(uint32_t(t.tf), 4);
        w.le(uint32_t(t.mipc), 4);
        w.le(t.complete, 4);
        w.le(t.kind, 1);
        w.le(t.flags, 1);
        w.le(t.res1, 1);
        w.le(0, 1);
        w.le(t.stream, 4);
        w.le(t.off, 8);
        w.le(t.size, 8);
        uint8_t src[32] = {t.source_sha};
        w.raw(src, 32);
        uint8_t z[32] = {1};
        w.le(t.fmt, 1);
        w.le(t.codec, 1);
        w.le(t.mips, 1);
        w.le(t.layout, 1);
        w.le(t.sw, 2);
        w.le(t.sh, 2);
        w.le(t.container, 4);
        w.le(t.coff, 8);
        w.le(t.csize, 8);
        w.raw(z, 32);
    }
    w.le(0, int(s.trailing));
    return w.b;
}

Spec good() {
    Spec s;
    Tex a;
    a.path_id = -5;
    Tex b;
    b.path_id = 7;
    b.fmt = kRGBA4444;
    b.mips = 8;
    Tex c;
    c.file = 0;
    c.path_id = 9;
    c.kind = kInline;
    c.stream = kNone;
    c.tf = kTextureFormatAlpha8;
    c.fmt = kA8;
    c.codec = kCodecLz4;
    c.csize = 100;
    s.tex = {a, b, c};
    return s;
}

void refused(const std::string& what, const std::function<void(Spec&)>& edit, const char* expect = nullptr) {
    Spec s = good();
    edit(s);
    auto bytes = build(s);
    Manifest m;
    std::string why;
    const bool ok = parse(bytes.data(), bytes.size(), m, why);
    check(!ok && (!expect || why.find(expect) != std::string::npos), "refused: " + what + " (" + (ok ? "accepted" : why) + ")");
}

}  // namespace

RADICAL_TEST_MAIN() {
    {
        auto bytes = build(good());
        Manifest m;
        std::string why;
        check(parse(bytes.data(), bytes.size(), m, why), "a good manifest parses (" + why + ")");
        check(m.textures.size() == 3 && m.build == "test build", "its textures and build");
        check(m.find("sharedassets0.assets", 7) == 1, "find by name and path ID");
        check(m.find("SharedAssets0.Assets", -5) == 0, "names compare without case");
        check(m.find("sharedassets0.assets", 8) == -1, "a path ID it doesn't list");
        check(m.find("level0", 7) == -1, "a file it doesn't name");
        check(m.textures[1].texel_bytes == chain_bytes(kRGBA4444, 128, 64, 8), "texel bytes of a mip chain");
        check(m.textures[0].flags == 0 && m.textures[0].layout == kLayoutLinear, "no flags and legacy linear layout");
        check(layout_supported(kLayoutGxmSwizzled, kDXT1) && layout_supported(kLayoutGxmSwizzled, kDXT1A) &&
                  layout_supported(kLayoutGxmSwizzled, kDXT5) && !layout_supported(kLayoutGxmSwizzled, kRGBA4444) &&
                  !layout_supported(kLayoutGxmSwizzled, kRGBA8) && !layout_supported(kLayoutGxmSwizzled, kA8) &&
                  !layout_supported(kLayoutGxmSwizzled, kR8) && !layout_supported(kLayoutGxmSwizzled, kP4_ABGR) &&
                  !layout_supported(kLayoutGxmSwizzled, kP8_ABGR) && !layout_supported(2, kDXT1),
              "layout_supported matrix");
        {
            Spec n = good();
            n.tex[0].layout = kLayoutGxmSwizzled;  // DXT5 swizzled alongside linear RGBA4444 and A8
            Tex d1;
            d1.path_id = 11;
            d1.fmt = kDXT1;
            d1.layout = kLayoutGxmSwizzled;
            d1.sw = 64;
            d1.sh = 16;
            d1.mips = 7;
            Tex d1a;
            d1a.path_id = 12;
            d1a.fmt = kDXT1A;
            d1a.layout = kLayoutGxmSwizzled;
            d1a.sw = 16;
            d1a.sh = 64;
            d1a.mips = 7;
            n.tex.push_back(d1);
            n.tex.push_back(d1a);
            auto nb = build(n);
            Manifest nm;
            check(parse(nb.data(), nb.size(), nm, why) && nm.textures[0].layout == kLayoutGxmSwizzled &&
                      nm.textures[1].layout == kLayoutLinear && nm.textures[2].layout == kLayoutLinear &&
                      nm.textures[3].layout == kLayoutGxmSwizzled && nm.textures[4].layout == kLayoutGxmSwizzled,
                  "mixed linear and GXM-swizzled DXT1/DXT1A/DXT5 manifest parses (" + why + ")");
        }
        {
            Spec n = good();
            n.tex[1].flags = kApprovedReadable;
            auto nb = build(n);
            Manifest nm;
            check(parse(nb.data(), nb.size(), nm, why) && nm.textures[1].flags == kApprovedReadable &&
                      nm.textures[0].flags == 0,
                  "a texture approved readable (" + why + ")");
        }
        {
            Spec n = good();
            n.tex[1].sw = 100;  // RGBA 4444, one mip: any size
            n.tex[1].sh = 60;
            n.tex[1].mips = 1;
            auto nb = build(n);
            Manifest nm;
            check(parse(nb.data(), nb.size(), nm, why), "an uncompressed texture of any size, one mip (" + why + ")");
        }
        check(chain_bytes(kDXT1, 4, 4, 3) == 24, "DXT chains round each level up to a block");
        check(level_bytes(kDXT5, 1, 1) == 16 && level_bytes(kA8, 3, 5) == 15, "level sizes");
        check(level_bytes(kP4_ABGR, 1, 1) == 65 && level_bytes(kP4_ABGR, 15, 7) == 64 + 8 * 7 &&
                  level_bytes(kP4_ABGR, 16, 16) == 64 + 8 * 16,
              "P4_ABGR level sizes (64B palette + ((w+1)/2)*h)");
        check(level_bytes(kP8_ABGR, 1, 1) == 1025 && level_bytes(kP8_ABGR, 17, 9) == 1024 + 17 * 9 &&
                  level_bytes(kP8_ABGR, 256, 256) == 1024 + 256 * 256,
              "P8_ABGR level sizes (1024B palette + w*h)");
        {
            Spec n = good();
            n.tex[0].fmt = kP4_ABGR;
            n.tex[0].sw = 15;
            n.tex[0].sh = 7;
            n.tex[0].mips = 1;
            n.tex[1].fmt = kP8_ABGR;
            n.tex[1].sw = 17;
            n.tex[1].sh = 9;
            n.tex[1].mips = 1;
            auto nb = build(n);
            Manifest nm;
            check(parse(nb.data(), nb.size(), nm, why) && nm.textures[0].format == kP4_ABGR &&
                      nm.textures[0].texel_bytes == 64 + 8 * 7 && nm.textures[1].format == kP8_ABGR &&
                      nm.textures[1].texel_bytes == 1024 + 17 * 9,
                  "NPOT odd-width P4_ABGR and P8_ABGR parse (" + why + ")");
        }
        // Every truncation is refused.
        bool all = true;
        for (size_t n = 0; n < bytes.size(); n++) {
            Manifest t;
            if (parse(bytes.data(), n, t, why)) all = false;
        }
        check(all, "every truncation refused");
    }
    refused("magic", [](Spec& s) { s.magic = "RTXT"; });
    refused("format 2", [](Spec& s) { s.format = 2; }, "format 2");
    refused("flags", [](Spec& s) { s.flags = 1; });
    refused("empty build", [](Spec& s) { s.build = ""; });
    refused("trailing bytes", [](Spec& s) { s.trailing = 1; }, "trailing");
    refused("out of order", [](Spec& s) { std::swap(s.tex[0].path_id, s.tex[1].path_id); }, "order");
    refused("repeated", [](Spec& s) { s.tex[1].path_id = s.tex[0].path_id; }, "order");
    refused("file index", [](Spec& s) { s.tex[2].file = 2; });
    refused("stream index", [](Spec& s) { s.tex[0].stream = 5; });
    refused("inline with a stream", [](Spec& s) { s.tex[2].stream = 1; });
    refused("data kind", [](Spec& s) { s.tex[0].kind = 2; });
    refused("stored format", [](Spec& s) { s.tex[0].fmt = 10; });
    refused("P4_ABGR with multiple mips", [](Spec& s) {
        s.tex[0].fmt = kP4_ABGR;
        s.tex[0].sw = 16;
        s.tex[0].sh = 16;
        s.tex[0].mips = 2;
    }, "one mip");
    refused("P8_ABGR with multiple mips", [](Spec& s) {
        s.tex[0].fmt = kP8_ABGR;
        s.tex[0].sw = 16;
        s.tex[0].sh = 16;
        s.tex[0].mips = 2;
    }, "one mip");
    refused("A8 for a non-Alpha8 asset", [](Spec& s) { s.tex[2].tf = 4; }, "A8");
    refused("R8 for a non-R8 asset", [](Spec& s) { s.tex[0].fmt = kR8; });
    refused("a DXT side that isn't a power of two", [](Spec& s) { s.tex[0].sw = 96; }, "powers of two");
    refused("mips on sides that aren't powers of two", [](Spec& s) { s.tex[1].sw = 192; }, "one mip");
    refused("a side of 0", [](Spec& s) { s.tex[2].sw = 0; });
    refused("side over 4096", [](Spec& s) { s.tex[0].sw = 8192; });
    refused("too many mips", [](Spec& s) { s.tex[0].mips = 9; }, "mips");
    refused("zero mips", [](Spec& s) { s.tex[0].mips = 0; });
    refused("logical size 0", [](Spec& s) { s.tex[0].w = 0; });
    refused("uncompressed of another size", [](Spec& s) { s.tex[0].csize = 100; });
    refused("LZ4 past its bound", [](Spec& s) { s.tex[2].csize = 128 * 64 + 128 * 64 / 255 + 17; });
    refused("codec", [](Spec& s) { s.tex[0].codec = 2; });
    refused("unknown layout 2", [](Spec& s) { s.tex[0].layout = 2; }, "unknown layout");
    refused("unknown layout 255", [](Spec& s) { s.tex[0].layout = 255; }, "unknown layout");
    refused("GXM swizzled RGBA4444", [](Spec& s) { s.tex[1].layout = kLayoutGxmSwizzled; }, "GXM swizzled");
    refused("GXM swizzled A8", [](Spec& s) { s.tex[2].layout = kLayoutGxmSwizzled; }, "GXM swizzled");
    refused("GXM swizzled RGBA8", [](Spec& s) {
        s.tex[1].fmt = kRGBA8;
        s.tex[1].layout = kLayoutGxmSwizzled;
    }, "GXM swizzled");
    refused("GXM swizzled R8", [](Spec& s) {
        s.tex[2].tf = kTextureFormatR8;
        s.tex[2].fmt = kR8;
        s.tex[2].layout = kLayoutGxmSwizzled;
    }, "GXM swizzled");
    refused("GXM swizzled P4_ABGR", [](Spec& s) {
        s.tex[0].fmt = kP4_ABGR;
        s.tex[0].mips = 1;
        s.tex[0].layout = kLayoutGxmSwizzled;
    }, "GXM swizzled");
    refused("GXM swizzled P8_ABGR", [](Spec& s) {
        s.tex[0].fmt = kP8_ABGR;
        s.tex[0].mips = 1;
        s.tex[0].layout = kLayoutGxmSwizzled;
    }, "GXM swizzled");
    refused("reserved byte after the flags", [](Spec& s) { s.tex[0].res1 = 1; }, "reserved");
    refused("unknown texture flags", [](Spec& s) { s.tex[0].flags = 2; }, "unknown flags");
    refused("container name with a separator", [](Spec& s) { s.containers = {{"a/b.bin", 0}}; });
    refused("two containers of one name but case", [](Spec& s) {
        s.containers = {{"t.bin", 0}, {"T.BIN", 0}};
        s.tex[2].container = 1;
    });
    refused("container index", [](Spec& s) { s.tex[0].container = 3; });
    refused("a container no texture is in", [](Spec& s) { s.containers = {{"t.bin", 0}, {"u.bin", 10}}; });
    refused("a gap", [](Spec& s) { s.tex[1].coff = chain_bytes(kDXT5, 128, 64, 1) + 4; }, "gap");
    refused("an overlap", [](Spec& s) { s.tex[1].coff = chain_bytes(kDXT5, 128, 64, 1) - 4; }, "overlap");
    refused("a container longer than its ranges", [](Spec& s) {
        s.containers = {{"t.bin", 0}};
        uint64_t n = 0;
        for (Tex& t : s.tex) n += t.csize ? t.csize : chain_bytes(t.fmt, t.sw, t.sh, t.mips);
        s.containers[0].second = n + 1;
    });
    refused("a range past the end", [](Spec& s) {
        uint64_t n = 0;
        for (Tex& t : s.tex) n += t.csize ? t.csize : chain_bytes(t.fmt, t.sw, t.sh, t.mips);
        s.containers = {{"t.bin", n - 1}};
    }, "past");
    refused("a data name with ..", [](Spec& s) { s.names[1] = "../x.resS"; });
    refused("a DXT side under 4", [](Spec& s) { s.tex[0].sw = 2; }, "at least 4");
    refused("no SHA-256 of the asset's texels", [](Spec& s) { s.tex[0].source_sha = 0; }, "SHA-256");
    {
        Spec s = good();
        s.tex[0].name = std::string(339, 'x');
        auto bytes = build(s);
        Manifest m;
        std::string why;
        check(parse(bytes.data(), bytes.size(), m, why) && m.textures[0].asset_name.size() == 339,
              "a 339-byte name is read whole (" + why + ")");
    }
    {
        Spec s = good();
        auto bytes = build(s);
        // A texture count the file can't hold is refused before anything is allocated for it.
        const size_t at = 4 + 4 + 4 + 2 + s.build.size() + 8;
        bytes[at] = 0xff;
        bytes[at + 1] = 0xff;
        bytes[at + 2] = 0x0f;
        Manifest m;
        std::string why;
        check(!parse(bytes.data(), bytes.size(), m, why), "a texture count past the file refused (" + why + ")");
    }
    std::printf("texture_subst_manifest: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
