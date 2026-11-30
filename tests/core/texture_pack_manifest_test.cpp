// Unit tests of the texture pack manifest parser (render/texture_pack_manifest.h), its file access
// (render/texture_pack_file.h) and SHA-256 (core/sha256.h): known digests, a well-formed manifest,
// the damage the parser must refuse before it allocates for it (truncation, counts the file can't
// hold or the caps refuse, an index too big, zero sizes, sides that aren't powers of two or over
// the caps, bad names, frames outside their source or bigger than their page, pass declarations
// that don't make sense, page groups that don't, trailing bytes, duplicate sources, format 2), format
// 3 read as a pack with no groups, format 4 as pages with no codec, format 5's codecs (an unknown
// codec, an uncompressed page of another stored size, an LZ4 size of 0 or past the bound, reserved
// bytes that aren't 0), page files that aren't
// regular files right in the pack's folder, the folder pinned while open, and a read whose buffer
// can't be allocated. Format 6's sources with their XXH3-128 (two sources with one XXH3-128 refused,
// format 5 still read without it), and XXH3-128 itself (core/xxh3.h) against known digests: xxHash's
// own for no bytes, and the ones Python's `xxhash` package gives, which ports' packers write.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "core/sha256.h"
#include "core/xxh3.h"
#include "render/texture_pack_file.h"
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

struct Frame {
    int x, y, w, h, page, border;
};

struct PageRec {
    std::string name;
    int w, h, fmt;
    uint32_t bytes, stored;
    int codec, zero;
    uint8_t tag;
};

struct SourceRec {
    uint64_t size;
    uint8_t tag, xtag;
    int w, h, edge;
    std::vector<Frame> frames;
};

struct Builder {
    std::vector<PageRec> page_recs;
    std::vector<SourceRec> source_recs;
    std::vector<uint8_t> passes, groups;
    uint32_t npages = 0, npasses = 0, nsources = 0, ngroups = 0;
    void group(const std::string& name, const std::vector<int>& members, int count = -1) {
        put(groups, name.size(), 2);
        groups.insert(groups.end(), name.begin(), name.end());
        put(groups, uint32_t(count < 0 ? int(members.size()) : count), 4);
        for (int p : members) put(groups, uint32_t(p), 2);
        ngroups++;
    }
    // stored < 0: `bytes` (uncompressed). Format 4 and older have no codec and no stored size.
    void page(const std::string& name, int w, int h, int fmt, uint32_t bytes, int codec = kCodecNone, int64_t stored = -1,
              int zero = 0) {
        page_recs.push_back({name, w, h, fmt, bytes, stored < 0 ? bytes : uint32_t(stored), codec, zero, uint8_t(npages)});
        npages++;
    }
    std::vector<uint8_t> pages(uint32_t version) const {
        std::vector<uint8_t> o;
        for (const PageRec& r : page_recs) {
            put(o, r.name.size(), 2);
            o.insert(o.end(), r.name.begin(), r.name.end());
            put(o, r.w, 2);
            put(o, r.h, 2);
            put(o, r.fmt, 1);
            if (version >= 5) {
                put(o, r.codec, 1);
                put(o, r.zero, 2);
                put(o, r.bytes, 4);
                put(o, r.stored, 4);
            } else {
                put(o, 0, 3);
                put(o, r.bytes, 4);
            }
            uint8_t d[32] = {r.tag};
            o.insert(o.end(), d, d + 32);
        }
        return o;
    }
    void pass(uint8_t vs, uint8_t ps, int kind, int mask, const std::string& prop, uint8_t cg_vs = 0, uint8_t cg_ps = 0) {
        uint8_t d[32] = {vs};
        passes.insert(passes.end(), d, d + 32);
        d[0] = ps;
        passes.insert(passes.end(), d, d + 32);
        d[0] = cg_vs;
        passes.insert(passes.end(), d, d + 32);
        d[0] = cg_ps;
        passes.insert(passes.end(), d, d + 32);
        put(passes, kind, 1);
        put(passes, mask, 1);
        put(passes, prop.size(), 2);
        passes.insert(passes.end(), prop.begin(), prop.end());
        npasses++;
    }
    // tag: the SHA-256's first byte; xtag: the XXH3-128's (format 6 on), `tag` unless given.
    void source(uint64_t size, uint8_t tag, int w, int h, const std::vector<Frame>& frames, int edge = kEdgeRepeat, int xtag = -1) {
        source_recs.push_back({size, tag, uint8_t(xtag < 0 ? tag : xtag), w, h, edge, frames});
        nsources++;
    }
    std::vector<uint8_t> sources(uint32_t version) const {
        std::vector<uint8_t> o;
        for (const SourceRec& r : source_recs) {
            put(o, r.size, 8);
            uint8_t d[32] = {r.tag};
            o.insert(o.end(), d, d + 32);
            if (version >= 6) {
                uint8_t x[16] = {r.xtag};
                o.insert(o.end(), x, x + 16);
            }
            put(o, r.w, 2);
            put(o, r.h, 2);
            put(o, r.edge, 1);
            put(o, 0, 3);
            put(o, r.frames.size(), 4);
            for (const Frame& f : r.frames) {
                for (int v : {f.x, f.y, f.w, f.h, f.page}) put(o, uint32_t(v), 2);
                put(o, f.border, 1);
                put(o, 0, 1);
            }
        }
        return o;
    }
    std::vector<uint8_t> bytes(uint32_t version = kManifestVersion) const {
        std::vector<uint8_t> o = {'R', 'D', 'T', 'X', 'P', 'A', 'C', 'K'};
        put(o, version, 4);
        put(o, nsources, 4);
        put(o, npages, 4);
        put(o, npasses, 4);
        put(o, 0, 4);
        if (version >= 4) put(o, ngroups, 4);
        const std::vector<uint8_t> pg = pages(version);
        o.insert(o.end(), pg.begin(), pg.end());
        o.insert(o.end(), passes.begin(), passes.end());
        const std::vector<uint8_t> src = sources(version);
        o.insert(o.end(), src.begin(), src.end());
        if (version >= 4) o.insert(o.end(), groups.begin(), groups.end());
        return o;
    }
};

Builder good() {
    Builder b;
    b.page("p000.bin", 32, 32, kRGBA8, 32 * 32 * 4);
    b.page("p001.bin", 16, 8, kRGBA4444, 16 * 8 * 2);
    b.pass(1, 2, kSamplesUV0, 0, "", 5, 6);
    b.pass(3, 4, kSamplesUV0 | kZeroIndependent, 15, "_Color");
    b.source(1234, 1, 64, 64, {{2, 3, 10, 7, 0, 1}, {40, 40, 8, 6, 1, 2}});
    b.source(99, 2, 128, 32, {{0, 0, 16, 8, 1, 0}}, kEdgeClamp);
    b.group("scenes:1,2", {0, 1});
    b.group("lang-JP", {1});
    return b;
}

bool parses(const std::vector<uint8_t>& d, std::string& why) {
    Manifest m;
    return parse_manifest(d.data(), d.size(), m, why);
}

void refuses(const std::string& what, const std::vector<uint8_t>& d, const char* reason = nullptr) {
    std::string why;
    bool ok = parses(d, why);
    const bool right = !ok && (!reason || why.find(reason) != std::string::npos);
    expect(right, "refuses " + what + (ok ? "" : " (" + why + ")"));
}

Builder one_page(int w = 32, int h = 32) {
    Builder b;
    b.page("p.bin", w, h, kRGBA8, uint32_t(w * h * 4));
    return b;
}

#ifdef _WIN32
bool write(const std::string& path, const std::string& bytes) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fwrite(bytes.data(), 1, bytes.size(), f);
    return std::fclose(f) == 0;
}
#endif

void files() {
#ifdef _WIN32
    char tmp[MAX_PATH];
    GetTempPathA(MAX_PATH, tmp);
    const std::string base = std::string(tmp) + "radical-texture-pack-test-" + std::to_string(GetCurrentProcessId());
    const std::string dir = base + "\\pack", outside = base + "\\outside";
    CreateDirectoryA(base.c_str(), nullptr);
    CreateDirectoryA(dir.c_str(), nullptr);
    CreateDirectoryA(outside.c_str(), nullptr);
    write(dir + "\\page.bin", "0123456789");
    write(outside + "\\secret.bin", "0123456789");
    CreateDirectoryA((dir + "\\folder.bin").c_str(), nullptr);
    std::vector<uint8_t> out;
    std::string why;
    expect(read_contained_file(dir, "page.bin", 10, out, why) && out.size() == 10 && out[9] == '9', "reads a page in the pack's folder");
    expect(!read_contained_file(dir, "page.bin", 11, out, why), "refuses a page of another size before reading it (" + why + ")");
    expect(!read_contained_file(dir, "folder.bin", 10, out, why), "refuses a folder (" + why + ")");
    expect(!read_contained_file(dir, "missing.bin", 10, out, why), "refuses a missing page (" + why + ")");
    for (const char* n : {"..\\outside\\secret.bin", "../outside/secret.bin", "..", ".", "a:b", "C:\\x"})
        expect(!read_contained_file(dir, n, 10, out, why), std::string("refuses the name '") + n + "' (" + why + ")");
    expect(!read_contained_file(dir, "NUL", 0, out, why), "refuses a device name (" + why + ")");
    // A symbolic link out of the folder needs a privilege (or developer mode) to make; a junction
    // to a folder doesn't, and must be refused as a page too.
    const std::string link = dir + "\\link.bin";
    if (CreateSymbolicLinkA(link.c_str(), (outside + "\\secret.bin").c_str(), 0x2 /* allow unprivileged */)) {
        expect(!read_contained_file(dir, "link.bin", 10, out, why), "refuses a symbolic link out of the folder (" + why + ")");
        DeleteFileA(link.c_str());
    } else {
        std::printf("SKIP a symbolic link: this account can't make one (error %lu)\n", GetLastError());
    }
    const std::string junction = dir + "\\junction.bin";
    std::string cmd = "cmd /c mklink /J \"" + junction + "\" \"" + outside + "\" >NUL 2>&1";
    if (std::system(cmd.c_str()) == 0) {
        expect(!read_contained_file(dir, "junction.bin", 10, out, why), "refuses a junction out of the folder (" + why + ")");
        RemoveDirectoryA(junction.c_str());
    } else {
        std::printf("SKIP a junction: mklink /J failed\n");
    }
    expect(read_whole_file(dir + "\\page.bin", 10, out, why) && out.size() == 10, "reads a whole manifest");
    expect(!read_whole_file(dir + "\\page.bin", 9, out, why), "refuses a manifest over the limit (" + why + ")");
    {
        // The folder is pinned while open: it can't be moved, and its files are read through it.
        PackFolder f;
        why.clear();
        const bool opened = f.open(dir, why);
        expect(opened, "opens the pack's folder" + (why.empty() ? "" : " (" + why + ")"));
        const std::string moved = base + "\\moved";
        const bool could_move = MoveFileA(dir.c_str(), moved.c_str()) != 0;
        if (could_move) MoveFileA(moved.c_str(), dir.c_str());
        expect(!could_move, "the folder can't be moved while it is open");
        expect(f.read("page.bin", 10, true, out, why) == ReadResult::Ok && out.size() == 10, "reads a page through the open folder");
        expect(f.read("page.bin", 100, false, out, why) == ReadResult::Ok && out.size() == 10, "reads a file of at most n bytes");
        const bool folder_refused = f.read("folder.bin", 10, true, out, why) == ReadResult::Invalid;
        expect(folder_refused, "refuses a folder through it (" + why + ")");
        inject_read_alloc_failures(1);
        const bool no_memory = f.read("page.bin", 10, true, out, why) == ReadResult::NoMemory && out.empty();
        expect(no_memory, "a buffer that can't be allocated is NoMemory, not damage (" + why + ")");
        expect(f.read("page.bin", 10, true, out, why) == ReadResult::Ok, "... and the next read works");
        f.close();
        expect(!f.is_open() && f.read("page.bin", 10, true, out, why) == ReadResult::Invalid, "a closed folder reads nothing");
    }
    DeleteFileA((dir + "\\page.bin").c_str());
    RemoveDirectoryA((dir + "\\folder.bin").c_str());
    DeleteFileA((outside + "\\secret.bin").c_str());
    RemoveDirectoryA(dir.c_str());
    RemoveDirectoryA(outside.c_str());
    RemoveDirectoryA(base.c_str());
#endif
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
        for (int i = 0; i < 1000; i++) s.update(chunk.data(), 1000);
        s.finish(d);
        expect(hex(d, 32) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "SHA-256 of a million 'a's");
    }
    // XXH3-128, as core/xxh3.h gives it (XXH128_canonical_t's bytes): no bytes (xxHash's own test
    // value), and digests Python's xxhash 3.6.0 (xxHash 0.8.2) gives, `xxh3_128(data).hexdigest()`,
    // over lengths that take each of XXH3's paths (1-3, 4-8, 9-16, 17-128, 129-240, and longer, in
    // stripes and blocks).
    {
        uint8_t x[16];
        xxh3_128("", 0, x);
        expect(hex(x, 16) == "99aa06d3014798d86001c324468d497f", "XXH3-128 of nothing");
        xxh3_128("abc", 3, x);
        expect(hex(x, 16) == "06b05ab6733a618578af5f94892f3950", "XXH3-128 of \"abc\"");
        std::vector<uint8_t> data(size_t(1) << 20);
        for (size_t i = 0; i < data.size(); i++) data[i] = uint8_t((i * 7 + (i >> 8) * 13) & 255);
        struct Known {
            size_t n;
            const char* hex;
        };
        for (const Known& k : {Known{5, "f72d100531dfb71357c3cf21d8799995"}, Known{12, "e24b58c4560565d9279145497900c103"},
                               Known{17, "263f67af63088041735fe434ded90c3c"}, Known{100, "858be3b5082c7eb73dc31a0ba04530cd"},
                               Known{1000, "1bb8785e564e31a22770859dd531476d"}, Known{4099, "80f4f4bcf02c3dde7fada7925aabcb2b"}, Known{129, "00433635cf8d872e7f4accb76587485b"},
                               Known{240, "89e3a0a2ee355d25d10beb4e0599e4b3"}, Known{data.size(), "6cf0e255c2b2d21e0897bfa3a6d80f14"}}) {
            xxh3_128(data.data(), k.n, x);
            expect(hex(x, 16) == k.hex, "XXH3-128 of " + std::to_string(k.n) + " bytes of the pattern (" + hex(x, 16) + ")");
        }
        std::printf("XXH3-128 built for %s\n", xxh3_vector());
    }

    // A well-formed manifest.
    {
        std::vector<uint8_t> data = good().bytes();
        Manifest m;
        std::string why;
        bool ok = parse_manifest(data.data(), data.size(), m, why);
        expect(ok && m.pages.size() == 2 && m.sources.size() == 2 && m.pages[1].file == "p001.bin" &&
                   m.pages[1].format == kRGBA4444 && m.sources[0].size == 1234 && m.sources[0].frames.size() == 2 &&
                   m.sources[0].frames[1].x == 40 && m.sources[0].frames[1].border == 2 && m.sources[1].width == 128 &&
                   m.sources[0].sha256[0] == 1 && m.sources[0].xxh3[0] == 1 && m.sources[0].edge == kEdgeRepeat && m.sources[1].edge == kEdgeClamp &&
                   m.passes.size() == 2 && m.passes[1].zero_property == "_Color" && m.passes[1].mask == 15 &&
                   m.passes[0].kind == kSamplesUV0 && m.index_cells == 1 + 2 && m.index_entries == 3 &&
                   m.passes[0].gxm_declared() && m.passes[0].gxm_vs_sha256[0] == 5 && m.passes[0].gxm_ps_sha256[0] == 6 &&
                   !m.passes[1].gxm_declared() && m.version == 6 && m.sources_by_xxh3() && m.groups.size() == 2 && m.groups[0].name == "scenes:1,2" &&
                   m.groups[0].pages.size() == 2 && m.groups[0].pages[1] == 1 && m.groups[1].pages.size() == 1 &&
                   m.pages[0].codec == kCodecNone && m.pages[0].stored == m.pages[0].bytes && m.pages[1].stored == 16 * 8 * 2,
               "parses a well-formed manifest" + (ok ? std::string() : " (" + why + ")"));
    }
    // Format 5: sources without their XXH3-128, identified by SHA-256.
    {
        std::vector<uint8_t> data = good().bytes(5);
        Manifest m;
        std::string why;
        bool ok = parse_manifest(data.data(), data.size(), m, why);
        bool zero = true;
        for (const ManifestSource& s : m.sources)
            for (uint8_t b : s.xxh3) zero = zero && b == 0;
        expect(ok && m.version == 5 && !m.sources_by_xxh3() && m.sources.size() == 2 && m.sources[0].sha256[0] == 1 &&
                   m.sources[1].frames.size() == 1 && zero && m.groups.size() == 2,
               "parses format 5: sources without an XXH3-128, identified by SHA-256" + (ok ? std::string() : " (" + why + ")"));
        // The version decides the source record's layout.
        std::vector<uint8_t> v5 = good().bytes(5);
        v5[8] = 6;
        refuses("a format 5 manifest labelled format 6", v5);
        std::vector<uint8_t> v6 = good().bytes(6);
        v6[8] = 5;
        refuses("a format 6 manifest labelled format 5", v6);
        // Two sources with one XXH3-128 (and other SHA-256s): LoadImage, which matches by XXH3-128 from
        // format 6, couldn't tell them apart. Format 5 doesn't read the XXH3-128, so it doesn't care.
        Builder b = one_page();
        b.source(10, 1, 64, 64, {}, kEdgeRepeat, 7);
        b.source(11, 2, 64, 64, {}, kEdgeRepeat, 7);
        refuses("two sources with one XXH3-128", b.bytes(6), "XXH3-128");
        expect(parses(b.bytes(5), why), "parses the same two sources as format 5 (no XXH3-128 there)");
        Builder c = one_page();
        c.source(10, 1, 64, 64, {}, kEdgeRepeat, 7);
        c.source(11, 1, 64, 64, {}, kEdgeRepeat, 8);
        refuses("two sources with one SHA-256 and other XXH3-128s", c.bytes(6), "SHA-256");
    }
    // Format 3: the same records without groups, read as a pack with none.
    {
        std::vector<uint8_t> data = good().bytes(3);
        Manifest m;
        std::string why;
        bool ok = parse_manifest(data.data(), data.size(), m, why);
        expect(ok && m.version == 3 && m.groups.empty() && m.pages.size() == 2 && m.sources.size() == 2,
               "parses format 3 as a pack with no groups" + (ok ? std::string() : " (" + why + ")"));
        Builder b = good();
        b.ngroups = 0;
        b.groups.clear();
        data = b.bytes(4);
        ok = parse_manifest(data.data(), data.size(), m, why);
        expect(ok && m.version == 4 && m.groups.empty(), "parses format 4 with no groups");
        data = good().bytes(4);
        ok = parse_manifest(data.data(), data.size(), m, why);
        expect(ok && m.version == 4 && m.groups.size() == 2 && m.pages[0].codec == kCodecNone &&
                   m.pages[0].stored == 32 * 32 * 4 && m.pages[1].stored == 16 * 8 * 2,
               "parses format 4 as pages stored uncompressed" + (ok ? std::string() : " (" + why + ")"));
    }
    // Format 5's codecs.
    {
        const uint32_t texels = 32 * 32 * 4;
        auto lz4_page = [&](int codec, int64_t stored, int zero = 0) {
            Builder b;
            b.page("p.bin", 32, 32, kRGBA8, texels, codec, stored, zero);
            b.page("q.bin", 16, 16, kRGBA4444, 16 * 16 * 2, kCodecLz4, 40);
            b.source(10, 1, 64, 64, {{0, 0, 8, 4, 0, 0}, {8, 0, 8, 4, 1, 0}});
            return b.bytes();
        };
        std::vector<uint8_t> data = lz4_page(kCodecLz4, 100);
        Manifest m;
        std::string why;
        bool ok = parse_manifest(data.data(), data.size(), m, why);
        expect(ok && m.version == 6 && m.pages[0].codec == kCodecLz4 && m.pages[0].stored == 100 && m.pages[0].bytes == texels &&
                   m.pages[1].codec == kCodecLz4 && m.pages[1].stored == 40 && m.pages[1].format == kRGBA4444,
               "parses LZ4 pages: their stored and texel sizes" + (ok ? std::string() : " (" + why + ")"));
        data = lz4_page(kCodecLz4, int64_t(lz4_bound(texels)));
        expect(parses(data, why), "parses an LZ4 page of exactly the bound, " + std::to_string(lz4_bound(texels)) + " bytes");
        data = lz4_page(kCodecLz4, 1);
        expect(parses(data, why), "parses an LZ4 page of 1 byte (the decode decides whether it is one)");
        refuses("an LZ4 page past the bound", lz4_page(kCodecLz4, int64_t(lz4_bound(texels)) + 1), "LZ4 bytes");
        refuses("an LZ4 page of 0 bytes", lz4_page(kCodecLz4, 0), "LZ4 bytes");
        refuses("an unknown codec", lz4_page(2, 100), "unknown codec");
        refuses("an unknown codec (255)", lz4_page(255, 100), "unknown codec");
        refuses("an uncompressed page stored smaller than its texels", lz4_page(kCodecNone, texels - 1), "uncompressed");
        refuses("an uncompressed page stored bigger than its texels", lz4_page(kCodecNone, texels + 1), "uncompressed");
        refuses("a page whose reserved bytes aren't 0", lz4_page(kCodecLz4, 100, 1), "reserved");
        refuses("a page whose reserved bytes aren't 0 (high byte)", lz4_page(kCodecNone, -1, 0x100), "reserved");
        // A format 4 manifest's page record read as format 5 is damage, not a page: the version
        // decides the layout.
        Builder b = one_page();
        b.source(10, 1, 64, 64, {});
        std::vector<uint8_t> v4 = b.bytes(4);
        v4[8] = 5;
        refuses("a format 4 page record labelled format 5", v4);
        std::vector<uint8_t> v5 = b.bytes(5);
        v5[8] = 4;
        refuses("a format 5 page record labelled format 4", v5);
    }
    // Groups.
    {
        Builder b = good();
        b.group("x", {2});
        refuses("a group naming a page that isn't there", b.bytes(), "no page");
        Builder c = good();
        c.group("x", {1, 0});
        refuses("a group whose pages aren't increasing", c.bytes(), "increasing");
        Builder d = good();
        d.group("x", {1, 1});
        refuses("a group naming a page twice", d.bytes(), "increasing");
        Builder e = good();
        e.group("x", {});
        refuses("an empty group", e.bytes(), "no pages");
        Builder f = good();
        f.group("a b", {0});
        refuses("a group name that isn't one", f.bytes(), "bad name");
        Builder g = good();
        g.group("", {0});
        refuses("a group with no name", g.bytes(), "name");
        Builder h = good();
        h.group("x", {0}, 3);
        refuses("a group of more pages than the pack has", h.bytes(), "more than the pack's");
        Builder k = good();
        k.group("x", {0, 1}, 2);
        std::vector<uint8_t> cut = k.bytes();
        cut.resize(cut.size() - 1);
        refuses("a group cut short", cut);
        std::vector<uint8_t> many = good().bytes();
        many[28] = 0xff;
        many[29] = 0xff;  // 65535 groups of at least 9 bytes
        refuses("a group count the file can't hold", many, "don't fit");
        many[30] = 1;
        refuses("a group count over the cap", many, "more than");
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
        refuses("format 1", good().bytes(1));
        refuses("format 7", good().bytes(7), "version");
        refuses("format 2 (passes without Cg digests, and the weaker kSamplesUV0)", good().bytes(2), "version");
        std::vector<uint8_t> magic = data;
        magic[0] = 'X';
        refuses("another magic", magic);
        std::vector<uint8_t> huge = data;
        huge[16] = 0xfe;
        huge[17] = 0xff;  // pages: 65534
        refuses("a page count the file can't hold", huge, "don't fit");
        huge[18] = 1;  // pages: over the cap
        refuses("a page count over the cap", huge, "more than");
        std::vector<uint8_t> huge_sources = data;
        huge_sources[12] = 0xff;
        huge_sources[13] = 0x0f;  // 4095 sources
        refuses("a source count the file can't hold", huge_sources, "don't fit");
        huge_sources[13] = 0x10;  // 4351
        refuses("a source count over the cap", huge_sources, "more than");
        std::vector<uint8_t> huge_passes = data;
        huge_passes[20] = 0xff;
        huge_passes[21] = 0x03;  // 1023 passes of at least 132 bytes
        refuses("a pass count the file can't hold", huge_passes, "don't fit");
        huge_passes[21] = 0x04;
        refuses("a pass count over the cap", huge_passes, "more than");
    }
    {
        Builder b;
        b.page("p000.bin", 0, 32, kRGBA8, 0);
        b.source(10, 1, 64, 64, {});
        refuses("a page of width 0", b.bytes());
    }
    {
        Builder b;
        b.page("p000.bin", 24, 32, kRGBA8, 24 * 32 * 4);
        b.source(10, 1, 64, 64, {});
        refuses("a page side that isn't a power of two", b.bytes(), "power of two");
    }
    {
        Builder b = one_page();
        b.source(10, 1, 96, 64, {});
        refuses("a source side that isn't a power of two", b.bytes(), "power of two");
    }
    {
        Builder b;
        b.page("p.bin", 8192, 8192, kRGBA8, 8192u * 8192u * 4u);
        b.source(10, 1, 8192, 8192, {});
        refuses("an 8192 x 8192 page: over the 4096 every backend can make, and 256 MiB to read", b.bytes(), "over the 4096");
        Builder c;
        c.page("p.bin", kMaxPageSide, kMaxPageSide, kRGBA8, uint32_t(kMaxPageBytes));
        c.source(10, 1, kMaxPageSide, kMaxPageSide, {{0, 0, 16, 16, 0, 0}});
        std::string why;
        expect(parses(c.bytes(), why), "parses a 4096 x 4096 page" + (why.empty() ? "" : " (" + why + ")"));
    }
    {
        Builder b = one_page();
        b.source(10, 1, 32768, 32768, {});
        refuses("a 32768 x 32768 source: over kMaxSide", b.bytes(), "over 16384");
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
    for (const char* name : {"../p.bin", "a/b.bin", ".hidden", "p\\q", "", "a:b"}) {
        Builder b;
        b.page(name, 4, 4, kRGBA8, 64);
        b.source(10, 1, 64, 64, {});
        refuses(std::string("the page file name '") + name + "'", b.bytes());
    }
    {
        Builder b = one_page();
        b.source(0, 1, 64, 64, {});
        refuses("a source of 0 bytes", b.bytes());
    }
    {
        Builder b = one_page();
        b.source(10, 1, 0, 64, {});
        refuses("a source of width 0", b.bytes());
    }
    {
        Builder b = one_page();
        b.source(10, 1, 64, 64, {}, 3);
        refuses("an unknown edge", b.bytes());
    }
    {
        Builder b = one_page();
        b.source(10, 1, 64, 64, {{0, 0, 0, 4, 0, 0}});
        refuses("an empty frame", b.bytes());
    }
    {
        Builder b = one_page();
        b.source(10, 1, 64, 64, {{60, 0, 8, 4, 0, 0}});
        refuses("a frame outside its source", b.bytes());
    }
    {
        Builder b = one_page();
        b.source(10, 1, 64, 64, {{0, 0, 33, 4, 0, 0}});
        refuses("a frame bigger than its page", b.bytes(), "bigger than its page");
    }
    {
        Builder b = one_page(64, 32);
        b.source(10, 1, 32, 32, {{0, 0, 8, 4, 0, 0}});
        refuses("a page wider than its frame's source", b.bytes(), "bigger than the source");
    }
    {
        Builder b = one_page();
        b.source(10, 1, 64, 64, {{0, 0, 8, 4, 1, 0}});
        refuses("a frame on a page that isn't there", b.bytes());
    }
    {
        Builder b = one_page();
        b.source(10, 1, 64, 64, {{0, 0, 8, 4, 0, kMaxBorder + 1}});
        refuses("a border over the cap", b.bytes(), "border");
    }
    {
        Builder b = one_page();
        b.source(10, 1, 64, 64, {});
        b.source(11, 1, 64, 64, {});
        refuses("two sources with one digest", b.bytes(), "same digest");
    }
    {
        Builder b = one_page();
        b.source(10, 1, 64, 64, {});
        std::vector<uint8_t> data = b.bytes();
        // The frame count of the only source says 100000: more than the file holds.
        const size_t at = data.size() - 4;
        data[at] = 0xa0;
        data[at + 1] = 0x86;
        data[at + 2] = 0x01;
        refuses("a frame count the file can't hold", data, "don't fit");
        data[at] = data[at + 1] = 0xff;
        data[at + 2] = 0x3f;  // 4 million
        refuses("a frame count over the cap", data, "frames in all");
    }
    // Passes.
    {
        Builder b = one_page();
        b.pass(1, 2, 0, 0, "");
        refuses("a pass of no kind", b.bytes(), "kind");
        Builder c = one_page();
        c.pass(1, 2, 4, 0, "");
        refuses("a pass of an unknown kind", c.bytes(), "kind");
        Builder e = one_page();
        e.pass(1, 2, kZeroIndependent, 0, "_Color");
        refuses("a zero rule with no components", e.bytes(), "mask");
        Builder f = one_page();
        f.pass(1, 2, kZeroIndependent, 15, "");
        refuses("a zero rule with no property", f.bytes(), "property");
        Builder g = one_page();
        g.pass(1, 2, kSamplesUV0, 1, "");
        refuses("a mask without a zero rule", g.bytes());
        Builder h = one_page();
        h.pass(1, 2, kZeroIndependent, 1, "_Co lor");
        refuses("a property name that isn't one", h.bytes(), "property");
        Builder k = one_page();
        k.pass(1, 2, kSamplesUV0, 0, "");
        k.pass(1, 2, kZeroIndependent, 1, "_Color");
        refuses("two declarations of one pair of programs", k.bytes(), "same programs");
    }
    // The frame index's caps: 65 sources of 16384 x 16384 are 4.26 million cells; 520 frames of
    // 8192 x 8192 are 8.5 million entries.
    {
        Builder b = one_page();
        for (int s = 0; s < 65; s++) b.source(10 + s, uint8_t(s + 1), kMaxSide, kMaxSide, {});
        refuses("an index of too many cells", b.bytes(), "cells");
    }
    {
        Builder b;
        b.page("p.bin", 4096, 4096, kRGBA8, 4096u * 4096u * 4u);
        std::vector<Frame> frames(2049, Frame{0, 0, 4096, 4096, 0, 0});
        b.source(10, 1, 16384, 16384, frames);  // each frame: 64 x 64 cells, 8.39 million in all
        refuses("an index of too many entries", b.bytes(), "entries");
    }
    files();
    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
