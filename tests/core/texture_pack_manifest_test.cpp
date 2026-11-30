// Unit tests of the texture pack manifest parser (render/texture_pack_manifest.h) and SHA-256
// (core/sha256.h): known digests, a well-formed manifest, and the damage the parser must refuse
// before it allocates for it: truncation, counts the file can't hold, zero sizes, bad names,
// frames outside their source or page, trailing bytes, duplicate sources.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/sha256.h"
#include "render/texture_pack_manifest.h"

using namespace radical;
using namespace radical::render::texture_pack;

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    (ok ? g_passed : g_failed)++;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
}

void put(std::vector<uint8_t>& o, uint64_t v, int n) {
    for (int i = 0; i < n; i++) o.push_back(uint8_t(v >> (8 * i)));
}

struct Builder {
    std::vector<uint8_t> pages, sources;
    uint32_t npages = 0, nsources = 0;
    void page(const std::string& name, int w, int h, int fmt, uint32_t bytes) {
        put(pages, name.size(), 2);
        pages.insert(pages.end(), name.begin(), name.end());
        put(pages, w, 2);
        put(pages, h, 2);
        put(pages, fmt, 1);
        put(pages, 0, 3);
        put(pages, bytes, 4);
        uint8_t d[32] = {uint8_t(npages)};
        pages.insert(pages.end(), d, d + 32);
        npages++;
    }
    void source(uint64_t size, uint8_t tag, int w, int h, const std::vector<std::vector<int>>& frames) {
        put(sources, size, 8);
        uint8_t d[32] = {tag};
        sources.insert(sources.end(), d, d + 32);
        put(sources, w, 2);
        put(sources, h, 2);
        put(sources, frames.size(), 4);
        for (const auto& f : frames)
            for (int v : f) put(sources, uint32_t(v), 2);
        nsources++;
    }
    std::vector<uint8_t> bytes(uint32_t version = 1) const {
        std::vector<uint8_t> o = {'R', 'D', 'T', 'X', 'P', 'A', 'C', 'K'};
        put(o, version, 4);
        put(o, nsources, 4);
        put(o, npages, 4);
        put(o, 0, 4);
        o.insert(o.end(), pages.begin(), pages.end());
        o.insert(o.end(), sources.begin(), sources.end());
        return o;
    }
};

Builder good() {
    Builder b;
    b.page("p000.bin", 32, 32, kRGBA8, 32 * 32 * 4);
    b.page("p001.bin", 16, 8, kRGBA4444, 16 * 8 * 2);
    b.source(1234, 1, 64, 64, {{2, 3, 10, 7, 0, 1, 1}, {40, 40, 8, 6, 1, 2, 1}});
    b.source(99, 2, 128, 32, {{0, 0, 16, 8, 1, 0, 0}});
    return b;
}

bool parses(const std::vector<uint8_t>& d, std::string& why) {
    Manifest m;
    return parse_manifest(d.data(), d.size(), m, why);
}

void refuses(const std::string& what, const std::vector<uint8_t>& d) {
    std::string why;
    bool ok = parses(d, why);
    expect(!ok, "refuses " + what + (ok ? "" : " (" + why + ")"));
}

}  // namespace

int main() {
    // SHA-256: FIPS 180-4's examples, and a million 'a's across block boundaries.
    uint8_t d[32];
    sha256("abc", 3, d);
    expect(hex(d, 32) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256 of \"abc\"");
    sha256("", 0, d);
    expect(hex(d, 32) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "SHA-256 of nothing");
    const char* two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256(two, std::strlen(two), d);
    expect(hex(d, 32) == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", "SHA-256 of two blocks");
    {
        Sha256 s;
        std::string chunk(1000, 'a');
        for (int i = 0; i < 1000; i++) s.update(chunk.data(), i % 2 ? 1000 : 1000);
        s.finish(d);
        expect(hex(d, 32) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "SHA-256 of a million 'a's");
    }

    // A well-formed manifest.
    {
        std::vector<uint8_t> data = good().bytes();
        Manifest m;
        std::string why;
        bool ok = parse_manifest(data.data(), data.size(), m, why);
        expect(ok && m.pages.size() == 2 && m.sources.size() == 2 && m.pages[1].file == "p001.bin" &&
                   m.pages[1].format == kRGBA4444 && m.sources[0].size == 1234 && m.sources[0].frames.size() == 2 &&
                   m.sources[0].frames[1].x == 40 && m.sources[1].width == 128 && m.sources[0].sha256[0] == 1,
               "parses a well-formed manifest" + (ok ? std::string() : " (" + why + ")"));
    }
    // Damage.
    {
        std::vector<uint8_t> data = good().bytes();
        for (size_t n : {size_t(0), size_t(7), size_t(20), size_t(40), data.size() / 2, data.size() - 1}) {
            std::vector<uint8_t> t(data.begin(), data.begin() + ptrdiff_t(n));
            refuses("a manifest cut to " + std::to_string(n) + " bytes", t);
        }
        std::vector<uint8_t> extra = data;
        extra.push_back(0);
        refuses("a byte after the last record", extra);
        refuses("another version", good().bytes(2));
        std::vector<uint8_t> magic = data;
        magic[0] = 'X';
        refuses("another magic", magic);
        std::vector<uint8_t> huge = data;
        huge[16] = huge[17] = huge[18] = 0xff;  // pages: 16 million
        refuses("a page count the file can't hold", huge);
        std::vector<uint8_t> huge_sources = data;
        huge_sources[12] = huge_sources[13] = huge_sources[14] = huge_sources[15] = 0xff;
        refuses("a source count the file can't hold", huge_sources);
    }
    {
        Builder b;
        b.page("p000.bin", 0, 32, kRGBA8, 0);
        b.source(10, 1, 64, 64, {});
        refuses("a page of width 0", b.bytes());
    }
    {
        Builder b;
        b.page("p000.bin", 32, 32, kRGBA8, 32 * 32 * 2);
        b.source(10, 1, 64, 64, {});
        refuses("a page whose byte count isn't its size's", b.bytes());
    }
    {
        Builder b;
        b.page("p000.bin", 32, 32, 3, 32 * 32 * 4);
        b.source(10, 1, 64, 64, {});
        refuses("an unknown texel format", b.bytes());
    }
    for (const char* name : {"../p.bin", "a/b.bin", ".hidden", "p\\q", ""}) {
        Builder b;
        b.page(name, 4, 4, kRGBA8, 64);
        b.source(10, 1, 64, 64, {});
        refuses(std::string("the page file name '") + name + "'", b.bytes());
    }
    {
        Builder b;
        b.page("p.bin", 32, 32, kRGBA8, 4096);
        b.source(0, 1, 64, 64, {});
        refuses("a source of 0 bytes", b.bytes());
    }
    {
        Builder b;
        b.page("p.bin", 32, 32, kRGBA8, 4096);
        b.source(10, 1, 0, 64, {});
        refuses("a source of width 0", b.bytes());
    }
    {
        Builder b;
        b.page("p.bin", 32, 32, kRGBA8, 4096);
        b.source(10, 1, 64, 64, {{0, 0, 0, 4, 0, 0, 0}});
        refuses("an empty frame", b.bytes());
    }
    {
        Builder b;
        b.page("p.bin", 32, 32, kRGBA8, 4096);
        b.source(10, 1, 64, 64, {{60, 0, 8, 4, 0, 0, 0}});
        refuses("a frame outside its source", b.bytes());
    }
    {
        Builder b;
        b.page("p.bin", 32, 32, kRGBA8, 4096);
        b.source(10, 1, 64, 64, {{0, 0, 8, 4, 0, 30, 0}});
        refuses("a frame outside its page", b.bytes());
    }
    {
        Builder b;
        b.page("p.bin", 32, 32, kRGBA8, 4096);
        b.source(10, 1, 64, 64, {{0, 0, 8, 4, 1, 0, 0}});
        refuses("a frame on a page that isn't there", b.bytes());
    }
    {
        Builder b;
        b.page("p.bin", 32, 32, kRGBA8, 4096);
        b.source(10, 1, 64, 64, {});
        b.source(11, 1, 64, 64, {});
        refuses("two sources with one digest", b.bytes());
    }
    {
        Builder b;
        b.page("p.bin", 32, 32, kRGBA8, 4096);
        b.source(10, 1, 64, 64, {});
        std::vector<uint8_t> data = b.bytes();
        // The frame count of the only source says 100000: more than the file holds.
        const size_t at = data.size() - 4;
        data[at] = 0xa0;
        data[at + 1] = 0x86;
        data[at + 2] = 0x01;
        refuses("a frame count the file can't hold", data);
    }
    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
