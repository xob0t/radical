// Tests format 8 parsing and version rejection, shader and source records, groups and codecs.
// The file tests cover pinned directories, container checks, positional reads and allocation failures.
// The digest tests compare the engine's SHA-256 and XXH3-128 with known results.
#include <algorithm>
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
#include "test_runner.h"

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
    int w, h, fmt;
    uint32_t bytes, stored;
    int codec;
    uint8_t tag;
    int container = 0;
    int64_t offset = -1;  // after the container's last page, unless given
};

// A container: its name, and its size (-1: its pages' stored bytes).
struct ContainerRec {
    std::string name;
    int64_t size = -1;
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
    std::vector<uint8_t> passes;
    // Groups as records.
    struct GroupRec {
        std::string name;
        std::vector<int> members;
        int count;
        uint32_t flags;
    };
    std::vector<GroupRec> groups;
    // Containers; with none given, one called "pages.bin" holds every page.
    std::vector<ContainerRec> container_recs;
    uint32_t npages = 0, npasses = 0, nsources = 0, ngroups = 0;
    std::vector<ContainerRec> containers() const {
        std::vector<ContainerRec> out = container_recs;
        if (out.empty() && npages > 0) out.push_back(ContainerRec{"pages.bin", -1});
        return out;
    }
    // Each page's offset in its container: as given, or after the last one.
    std::vector<uint64_t> offsets() const {
        std::vector<uint64_t> at, end(containers().size() + 1, 0);
        for (const PageRec& r : page_recs) {
            const size_t c = size_t(r.container) < end.size() ? size_t(r.container) : 0;
            const uint64_t o = r.offset >= 0 ? uint64_t(r.offset) : end[c];
            at.push_back(o);
            end[c] = std::max(end[c], o + r.stored);
        }
        return at;
    }
    void group(const std::string& name, const std::vector<int>& members, int count = -1, uint32_t flags = 0) {
        groups.push_back({name, members, count, flags});
        ngroups++;
    }
    std::vector<uint8_t> group_bytes() const {
        std::vector<uint8_t> o;
        for (const GroupRec& r : groups) {
            put(o, r.name.size(), 2);
            o.insert(o.end(), r.name.begin(), r.name.end());
            put(o, r.flags, 4);
            put(o, uint32_t(r.count < 0 ? int(r.members.size()) : r.count), 4);
            for (int p : r.members) put(o, uint32_t(p), 2);
        }
        return o;
    }
    // stored < 0 uses the uncompressed size.
    void page(int w, int h, int fmt, uint32_t bytes, int codec = kCodecNone, int64_t stored = -1) {
        page_recs.push_back({w, h, fmt, bytes, stored < 0 ? bytes : uint32_t(stored), codec, uint8_t(npages)});
        npages++;
    }
    std::vector<uint8_t> pages() const {
        std::vector<uint8_t> o;
        const std::vector<uint64_t> at = offsets();
        for (size_t i = 0; i < page_recs.size(); i++) {
            const PageRec& r = page_recs[i];
            put(o, r.w, 2);
            put(o, r.h, 2);
            put(o, r.fmt, 1);
            put(o, r.codec, 1);
            put(o, r.container, 2);
            put(o, r.bytes, 4);
            put(o, r.stored, 4);
            put(o, at[i], 8);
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
    // tag: the SHA-256's first byte; xtag: the XXH3-128's, `tag` unless given.
    void source(uint64_t size, uint8_t tag, int w, int h, const std::vector<Frame>& frames, int edge = kEdgeRepeat, int xtag = -1) {
        source_recs.push_back({size, tag, uint8_t(xtag < 0 ? tag : xtag), w, h, edge, frames});
        nsources++;
    }
    std::vector<uint8_t> sources() const {
        std::vector<uint8_t> o;
        for (const SourceRec& r : source_recs) {
            put(o, r.size, 8);
            uint8_t d[32] = {r.tag};
            o.insert(o.end(), d, d + 32);
            uint8_t x[16] = {r.xtag};
            o.insert(o.end(), x, x + 16);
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
    std::vector<uint8_t> bytes() const {
        std::vector<uint8_t> o = {'R', 'D', 'T', 'X', 'P', 'A', 'C', 'K'};
        put(o, kManifestVersion, 4);
        put(o, nsources, 4);
        put(o, npages, 4);
        put(o, npasses, 4);
        put(o, 0, 4);
        put(o, ngroups, 4);
        const std::vector<ContainerRec> cs = containers();
        put(o, cs.size(), 4);
        for (size_t c = 0; c < cs.size(); c++) {
            uint64_t size = 0;
            if (cs[c].size >= 0) {
                size = uint64_t(cs[c].size);
            } else {
                const std::vector<uint64_t> at = offsets();
                for (size_t i = 0; i < page_recs.size(); i++)
                    if (size_t(page_recs[i].container) == c) size = std::max(size, at[i] + page_recs[i].stored);
            }
            put(o, cs[c].name.size(), 2);
            o.insert(o.end(), cs[c].name.begin(), cs[c].name.end());
            put(o, size, 8);
        }
        const std::vector<uint8_t> pg = pages();
        o.insert(o.end(), pg.begin(), pg.end());
        o.insert(o.end(), passes.begin(), passes.end());
        const std::vector<uint8_t> src = sources();
        o.insert(o.end(), src.begin(), src.end());
        const std::vector<uint8_t> gr = group_bytes();
        o.insert(o.end(), gr.begin(), gr.end());
        return o;
    }
};

Builder good() {
    Builder b;
    b.page(32, 32, kRGBA8, 32 * 32 * 4);
    b.page(16, 8, kRGBA4444, 16 * 8 * 2);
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
    b.page(w, h, kRGBA8, uint32_t(w * h * 4));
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
    write(dir + "\\manifest.bin", "0123456789");
    write(outside + "\\secret.bin", "0123456789");
    CreateDirectoryA((dir + "\\folder.bin").c_str(), nullptr);
    std::vector<uint8_t> out;
    std::string why;
    PackFolder manifest_folder;
    expect(manifest_folder.open(dir, why), "opens the manifest folder");
    expect(manifest_folder.read_manifest("manifest.bin", 9, out, why) == ReadResult::Invalid, "refuses an oversized manifest (" + why + ")");
    expect(manifest_folder.read_manifest("folder.bin", 10, out, why) == ReadResult::Invalid, "refuses a folder (" + why + ")");
    expect(manifest_folder.read_manifest("missing.bin", 10, out, why) == ReadResult::Invalid, "refuses a missing manifest (" + why + ")");
    for (const char* n : {"..\\outside\\secret.bin", "../outside/secret.bin", "..", ".", "a:b", "C:\\x"})
        expect(manifest_folder.read_manifest(n, 10, out, why) == ReadResult::Invalid, std::string("refuses the name '") + n + "' (" + why + ")");
    expect(manifest_folder.read_manifest("NUL", 0, out, why) == ReadResult::Invalid, "refuses a device name (" + why + ")");
    // A symbolic link out of the folder needs a privilege (or developer mode) to make; a junction
    // to a folder doesn't, and must be refused as a manifest too.
    const std::string link = dir + "\\link.bin";
    if (CreateSymbolicLinkA(link.c_str(), (outside + "\\secret.bin").c_str(), 0x2 /* allow unprivileged */)) {
        expect(manifest_folder.read_manifest("link.bin", 10, out, why) == ReadResult::Invalid, "refuses a symbolic link out of the folder (" + why + ")");
        DeleteFileA(link.c_str());
    } else {
        std::printf("SKIP a symbolic link: this account can't make one (error %lu)\n", GetLastError());
    }
    const std::string junction = dir + "\\junction.bin";
    std::string cmd = "cmd /c mklink /J \"" + junction + "\" \"" + outside + "\" >NUL 2>&1";
    if (std::system(cmd.c_str()) == 0) {
        expect(manifest_folder.read_manifest("junction.bin", 10, out, why) == ReadResult::Invalid, "refuses a junction out of the folder (" + why + ")");
        RemoveDirectoryA(junction.c_str());
    } else {
        std::printf("SKIP a junction: mklink /J failed\n");
    }
    manifest_folder.close();
    expect(read_whole_file(dir + "\\manifest.bin", 10, out, why) && out.size() == 10, "reads a whole manifest");
    expect(!read_whole_file(dir + "\\manifest.bin", 9, out, why), "refuses a manifest over the limit (" + why + ")");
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
        expect(f.read_manifest("manifest.bin", 10, out, why) == ReadResult::Ok && out.size() == 10, "reads the manifest through the open folder");
        expect(f.read_manifest("manifest.bin", 100, out, why) == ReadResult::Ok && out.size() == 10, "reads a file of at most n bytes");
        const bool folder_refused = f.read_manifest("folder.bin", 10, out, why) == ReadResult::Invalid;
        expect(folder_refused, "refuses a folder through it (" + why + ")");
        inject_read_alloc_failures(1);
        const bool no_memory = f.read_manifest("manifest.bin", 10, out, why) == ReadResult::NoMemory && out.empty();
        expect(no_memory, "a buffer that can't be allocated is NoMemory, not damage (" + why + ")");
        expect(f.read_manifest("manifest.bin", 10, out, why) == ReadResult::Ok, "... and the next read works");
        f.close();
        expect(!f.is_open() && f.read_manifest("manifest.bin", 10, out, why) == ReadResult::Invalid, "a closed folder reads nothing");
    }
    {
        // Containers: opened once, checked on their handle, held, and read at offsets in pieces.
        std::string big(kReadChunk * 2 + 1000, '\0');
        for (size_t i = 0; i < big.size(); i++) big[i] = char(i * 31 + (i >> 9));
        write(dir + "\\pages.bin", big);
        PackFolder f;
        f.open(dir, why);
        expect(f.open_container("pages.bin", big.size() + 1, why) < 0, "refuses a container of another size (" + why + ")");
        expect(f.open_container("folder.bin", 10, why) < 0, "refuses a folder as a container (" + why + ")");
        expect(f.open_container("missing.bin", 10, why) < 0, "refuses a missing container (" + why + ")");
        expect(f.open_container("../outside/secret.bin", 10, why) < 0, "refuses a container name with a separator (" + why + ")");
        const std::string junction = dir + "\\junction.bin";
        std::string cmd = "cmd /c mklink /J \"" + junction + "\" \"" + outside + "\" >NUL 2>&1";
        if (std::system(cmd.c_str()) == 0) {
            expect(f.open_container("junction.bin", 10, why) < 0, "refuses a junction as a container (" + why + ")");
            RemoveDirectoryA(junction.c_str());
        }
        const int c = f.open_container("pages.bin", big.size(), why);
        expect(c == 0 && f.containers() == 1, "opens a container of its size" + (c < 0 ? " (" + why + ")" : ""));
        // Counts the calls the gate lets through, and checks each one leaves before the next enters.
        struct Counting : ReadGate {
            mutable int calls = 0, inside = 0, nested = 0;
            void enter() const override {
                calls++;
                if (inside++) nested++;
            }
            void leave() const override { inside--; }
        } gate;
        ReadTimes t;
        bool ok = f.read_at(c, 0, big.size(), out, why, &gate, &t) == ReadResult::Ok && out.size() == big.size() &&
                  std::memcmp(out.data(), big.data(), big.size()) == 0;
        expect(ok && gate.calls == 3 && gate.inside == 0 && gate.nested == 0 && t.read > 0,
               "reads a whole container in 3 pieces of at most " + std::to_string(kReadChunk) +
                   " bytes, each one call through the gate, left before the next (" + std::to_string(gate.calls) + ")");
        gate = Counting();
        ok = f.read_at(c, big.size() - 3, 4, out, why, &gate, &t) == ReadResult::Invalid && gate.calls == 0;
        expect(ok, "a range past a container's end: no call");
        ok = f.read_at(c, 70000, 5, out, why) == ReadResult::Ok && out.size() == 5 && std::memcmp(out.data(), big.data() + 70000, 5) == 0;
        expect(ok, "reads 5 bytes at an offset");
        ok = f.read_at(c, big.size() - 3, 3, out, why) == ReadResult::Ok && out.size() == 3;
        expect(ok, "reads the last 3 bytes");
        expect(f.read_at(c, big.size() - 3, 4, out, why) == ReadResult::Invalid && out.empty(),
               "refuses a range past the container's end (" + why + ")");
        expect(f.read_at(c, uint64_t(-1), 2, out, why) == ReadResult::Invalid, "refuses an offset that would wrap (" + why + ")");
        expect(f.read_at(1, 0, 1, out, why) == ReadResult::Invalid, "refuses a container that isn't open (" + why + ")");
        inject_read_alloc_failures(1);
        expect(f.read_at(c, 0, 10, out, why) == ReadResult::NoMemory && out.empty(), "a range whose buffer can't be allocated is NoMemory");
        // Held: it can't be deleted, renamed or written while the pack is open.
        const bool deleted = DeleteFileA((dir + "\\pages.bin").c_str()) != 0;
        const bool renamed = !deleted && MoveFileA((dir + "\\pages.bin").c_str(), (dir + "\\moved.bin").c_str()) != 0;
        if (renamed) MoveFileA((dir + "\\moved.bin").c_str(), (dir + "\\pages.bin").c_str());
        std::FILE* w = std::fopen((dir + "\\pages.bin").c_str(), "r+b");
        if (w) std::fclose(w);
        expect(!deleted && !renamed && !w, "an open container can't be deleted, renamed or opened for writing");
        f.close();
        expect(f.containers() == 0 && DeleteFileA((dir + "\\pages.bin").c_str()) != 0, "closing the folder closes its containers");
    }
    DeleteFileA((dir + "\\manifest.bin").c_str());
    RemoveDirectoryA((dir + "\\folder.bin").c_str());
    DeleteFileA((outside + "\\secret.bin").c_str());
    RemoveDirectoryA(dir.c_str());
    RemoveDirectoryA(outside.c_str());
    RemoveDirectoryA(base.c_str());
#endif
}

}  // namespace

RADICAL_TEST_MAIN() {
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
    // Padding boundaries (55, 56, 63, 64, 129 bytes) at unaligned pointer offsets.
    {
        std::vector<uint8_t> buf(133);
        for (size_t i = 0; i < 129; i++) buf[i + 1] = uint8_t((i * 37 + 11) & 0xff);
        const struct {
            size_t n;
            const char* want;
        } cases[] = {
            {55, "2900465fcb533e05a158fd2b3be0e5e3b03740d83060aa3580e0d98a96bf2384"},
            {56, "31454ff48ef36af2f08fd511bdc37d9d5855ac23e992e5ff5445cb6b7674a674"},
            {63, "5f6401b96532c36de4e65beec0409b69b1d181864c8009b7a04f43e5d56350d1"},
            {64, "94eb5de4943613fd048dc93393ab06877405faa39c11f53e9386083339833e7e"},
            {129, "4f1757ae4bffbae86d775b831765b75af154d52f7deaa46dd378051a2d3ad57f"},
        };
        for (const auto& c : cases) {
            sha256(buf.data() + 1, c.n, d);
            expect(hex(d, 32) == c.want, "SHA-256 unaligned boundary length");
        }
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
        expect(ok && m.pages.size() == 2 && m.sources.size() == 2 &&
                   m.containers.size() == 1 && m.containers[0].file == "pages.bin" &&
                   m.containers[0].size == 32 * 32 * 4 + 16 * 8 * 2 && m.pages[0].container == 0 && m.pages[0].offset == 0 &&
                   m.pages[1].container == 0 && m.pages[1].offset == 32 * 32 * 4 &&
                   page_location(m, 1) == "pages.bin@4096" &&
                   m.pages[1].format == kRGBA4444 && m.sources[0].size == 1234 && m.sources[0].frames.size() == 2 &&
                   m.sources[0].frames[1].x == 40 && m.sources[0].frames[1].border == 2 && m.sources[1].width == 128 &&
                   m.sources[0].sha256[0] == 1 && m.sources[0].xxh3[0] == 1 && m.sources[0].edge == kEdgeRepeat && m.sources[1].edge == kEdgeClamp &&
                   m.passes.size() == 2 && m.passes[1].zero_property == "_Color" && m.passes[1].mask == 15 &&
                   m.passes[0].kind == kSamplesUV0 && m.index_cells == 1 + 2 && m.index_entries == 3 &&
                   m.passes[0].gxm_declared() && m.passes[0].gxm_vs_sha256[0] == 5 && m.passes[0].gxm_ps_sha256[0] == 6 &&
                   !m.passes[1].gxm_declared() && m.groups.size() == 2 && m.groups[0].name == "scenes:1,2" &&
                   !m.groups[0].named() && m.groups[0].flags == 0 &&
                   m.groups[0].pages.size() == 2 && m.groups[0].pages[1] == 1 && m.groups[1].pages.size() == 1 &&
                   m.pages[0].codec == kCodecNone && m.pages[0].stored == m.pages[0].bytes && m.pages[1].stored == 16 * 8 * 2,
               "parses a well-formed manifest" + (ok ? std::string() : " (" + why + ")"));
    }
    // Containers.
    // Container layout.
    {
        std::string why;
        auto two_pages = [](int64_t size0 = -1, int64_t off1 = -1) {
            Builder b;
            b.page(32, 32, kRGBA8, 32 * 32 * 4, kCodecLz4, 100);
            b.page(16, 16, kRGBA4444, 16 * 16 * 2, kCodecLz4, 40);
            b.page_recs[1].offset = off1;
            b.container_recs = {{"pages.bin", size0}};
            b.source(10, 1, 64, 64, {{0, 0, 8, 4, 0, 0}, {8, 0, 8, 4, 1, 0}});
            return b;
        };
        Manifest m;
        std::vector<uint8_t> data = two_pages().bytes();
        bool ok = parse_manifest(data.data(), data.size(), m, why);
        expect(ok && m.containers[0].size == 140 && m.pages[1].offset == 100 && m.pages[1].stored == 40,
               "parses two LZ4 pages in one container, 140 bytes" + (ok ? std::string() : " (" + why + ")"));
        // Laid out in another order than the pages': page 1 first.
        Builder r = two_pages();
        r.page_recs[0].offset = 40;
        r.page_recs[1].offset = 0;
        data = r.bytes();
        ok = parse_manifest(data.data(), data.size(), m, why);
        expect(ok && m.pages[0].offset == 40 && m.pages[1].offset == 0, "parses pages laid out in another order than their indices");
        refuses("a container bigger than its pages (a gap)", two_pages(141).bytes(), "pages hold");
        refuses("a container with a gap between pages", two_pages(141, 101).bytes(), "pages hold");
        refuses("a page past its container's end", two_pages(139).bytes(), "past its container");
        refuses("two pages whose bytes overlap", two_pages(140, 99).bytes(), "overlap");
        refuses("two pages at one offset", two_pages(100, 0).bytes(), "overlap");
        refuses("an offset past any container (overflow)", two_pages(140, int64_t(0x7fffffffffffffffLL)).bytes(), "past its container");
        Builder z = two_pages();
        z.container_recs = {{"pages.bin", 0}};
        refuses("a container of 0 bytes", z.bytes(), "no bytes");
        Builder u = two_pages();
        u.page_recs[1].container = 1;
        refuses("a page in a container that isn't there", u.bytes(), "no container");
        Builder two = two_pages();
        two.container_recs = {{"a.bin", -1}, {"b.bin", -1}};
        two.page_recs[1].container = 1;
        two.page_recs[1].offset = 0;
        data = two.bytes();
        ok = parse_manifest(data.data(), data.size(), m, why);
        expect(ok && m.containers.size() == 2 && m.containers[0].size == 100 && m.containers[1].size == 40 &&
                   page_location(m, 1) == "b.bin@0",
               "parses two containers, one page each" + (ok ? std::string() : " (" + why + ")"));
        Builder same = two;
        same.container_recs = {{"a.bin", -1}, {"a.bin", -1}};
        refuses("two containers of one name", same.bytes(), "same name");
        same.container_recs = {{"pages.bin", -1}, {"PAGES.BIN", -1}};
        refuses("two containers whose names differ only in case (one file on NTFS and exFAT)", same.bytes(), "same name");
        same.container_recs = {{"a.bin", -1}, {"A.bin", -1}};
        refuses("... a.bin and A.bin", same.bytes(), "same name");
        Builder empty = two;
        empty.container_recs.push_back({"c.bin", 10});
        refuses("a container no page is in", empty.bytes(), "pages hold");
        for (const char* name : {"../c.bin", "a/b.bin", ".hidden", "", "a:b"}) {
            Builder b = two_pages();
            b.container_recs = {{name, -1}};
            refuses(std::string("the container name '") + name + "'", b.bytes());
        }
        Builder none = two_pages();
        none.container_recs.clear();
        none.npages = 2;
        std::vector<uint8_t> nc = none.bytes();
        nc[32] = 0;  // no containers, and pages
        refuses("pages and no container", nc, "no container");
        std::vector<uint8_t> many = two_pages().bytes();
        many[32] = 0xff;  // 255 containers of at least 11 bytes
        refuses("a container count the file can't hold", many, "don't fit");
        many[33] = 1;
        refuses("a container count over the cap", many, "more than");
        Builder nothing;
        nothing.source(10, 1, 64, 64, {});
        expect(parses(nothing.bytes(), why), "parses a pack of no pages and no containers");
    }
    // Both source digests must be unique.
    {
        Builder b = one_page();
        b.source(10, 1, 64, 64, {}, kEdgeRepeat, 7);
        b.source(11, 2, 64, 64, {}, kEdgeRepeat, 7);
        refuses("two sources with one XXH3-128", b.bytes(), "XXH3-128");
        Builder c = one_page();
        c.source(10, 1, 64, 64, {}, kEdgeRepeat, 7);
        c.source(11, 1, 64, 64, {}, kEdgeRepeat, 8);
        refuses("two sources with one SHA-256 and other XXH3-128s", c.bytes(), "SHA-256");
    }
    // Page codecs.
    {
        const uint32_t texels = 32 * 32 * 4;
        auto lz4_page = [&](int codec, int64_t stored) {
            Builder b;
            b.page(32, 32, kRGBA8, texels, codec, stored);
            b.page(16, 16, kRGBA4444, 16 * 16 * 2, kCodecLz4, 40);
            b.source(10, 1, 64, 64, {{0, 0, 8, 4, 0, 0}, {8, 0, 8, 4, 1, 0}});
            return b.bytes();
        };
        std::vector<uint8_t> data = lz4_page(kCodecLz4, 100);
        Manifest m;
        std::string why;
        bool ok = parse_manifest(data.data(), data.size(), m, why);
        expect(ok && m.pages[0].codec == kCodecLz4 && m.pages[0].stored == 100 && m.pages[0].bytes == texels &&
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
        many[29] = 0xff;  // 65535 groups of at least 13 bytes
        refuses("a group count the file can't hold", many, "don't fit");
        many[30] = 1;
        refuses("a group count over the cap", many, "more than");
    }
    // Named groups keep their read order and require unique pages and names.
    {
        Builder b = good();
        b.group("app:Title", {1, 0}, -1, kGroupNamed);
        std::vector<uint8_t> data = b.bytes();
        Manifest m;
        std::string why;
        bool ok = parse_manifest(data.data(), data.size(), m, why);
        expect(ok && m.groups.size() == 3 && m.groups[2].named() && m.groups[2].name == "app:Title" &&
                   m.groups[2].pages.size() == 2 && m.groups[2].pages[0] == 1 && m.groups[2].pages[1] == 0 && !m.groups[0].named(),
               "parses a named group whose pages are in its read order" + (ok ? std::string() : " (" + why + ")"));
        Builder twice = good();
        twice.group("lang-JP", {0});
        refuses("two groups of one name", twice.bytes(), "the same name as group 1");
        Builder dup2 = good();
        dup2.page(8, 8, kRGBA8, 8 * 8 * 4);
        dup2.group("app:Title", {1, 0, 1}, -1, kGroupNamed);
        refuses("a named group naming a page twice", dup2.bytes(), "twice");
        Builder flags = good();
        flags.group("x", {0}, -1, 2);
        refuses("a group with unknown flags", flags.bytes(), "unknown flags");
        Builder draw = good();
        draw.group("x", {1, 0}, -1, 0);
        refuses("a draw group whose pages aren't increasing (format 8)", draw.bytes(), "strictly increasing");
        Builder nopages = good();
        nopages.group("app:Title", {}, -1, kGroupNamed);
        refuses("an empty named group", nopages.bytes(), "no pages");
        Builder missing = good();
        missing.group("app:Title", {5}, -1, kGroupNamed);
        refuses("a named group naming a page that isn't there", missing.bytes(), "no page 5");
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
        for (uint8_t version : {0, 1, 2, 3, 4, 5, 6, 7, 9}) {
            // The common prefix suffices to reject an unsupported version before parsing its layout.
            std::vector<uint8_t> header(data.begin(), data.begin() + 12);
            header[8] = version;
            const std::string format = "format " + std::to_string(version);
            const std::string error = "unsupported texture pack " + format + " (expected 8)";
            refuses(format, header, error.c_str());
        }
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
        b.page(0, 32, kRGBA8, 0);
        b.source(10, 1, 64, 64, {});
        refuses("a page of width 0", b.bytes());
    }
    {
        Builder b;
        b.page(24, 32, kRGBA8, 24 * 32 * 4);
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
        b.page(8192, 8192, kRGBA8, 8192u * 8192u * 4u);
        b.source(10, 1, 8192, 8192, {});
        refuses("an 8192 x 8192 page: over the 4096 every backend can make, and 256 MiB to read", b.bytes(), "over the 4096");
        Builder c;
        c.page(kMaxPageSide, kMaxPageSide, kRGBA8, uint32_t(kMaxPageBytes));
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
        b.page(32, 32, kRGBA8, 32 * 32 * 2);
        b.source(10, 1, 64, 64, {});
        refuses("a page whose byte count isn't its size's", b.bytes());
    }
    {
        Builder b;
        b.page(32, 32, 3, 32 * 32 * 4);
        b.source(10, 1, 64, 64, {});
        refuses("an unknown texel format", b.bytes());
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
        b.page(4096, 4096, kRGBA8, 4096u * 4096u * 4u);
        std::vector<Frame> frames(2049, Frame{0, 0, 4096, 4096, 0, 0});
        b.source(10, 1, 16384, 16384, frames);  // each frame: 64 x 64 cells, 8.39 million in all
        refuses("an index of too many entries", b.bytes(), "entries");
    }
    files();
    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
