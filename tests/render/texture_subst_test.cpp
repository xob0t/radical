// Texture substitution against the engine (render/texture_subst.h), headless: a pack written to a scratch folder, opened
// as the hosts open it, and textures loaded from it. Covers the data binding (radical-textures.required), the check
// of an asset's own texels on data the pack isn't bound to, full-length names, readable assets refused unless the port
// approved them (made not readable only when the substitution is used), inline texels a stager cut, the stored size
// before the texels are read, CPU writes that end a pending lazy load, and GetPixels' CPU reads.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "core/sha256.h"
#include "render/objects.h"
#include "render/texture_subst.h"
#include "render/texture_subst_manifest.h"
#include "serialize/asset_db.h"
#include "test_assert.h"
#include "test_env.h"

namespace fs = std::filesystem;
using namespace radical;
using namespace radical::render;

namespace {

int g_failed = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        g_failed++;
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
    void raw(const uint8_t* p, size_t n) { b.insert(b.end(), p, p + n); }
};

const std::string kLongName(339, 'n');  // longer than the 255 bytes an earlier writer cut names to
const std::vector<uint8_t> kOwn = {1, 2, 3, 4, 5, 6, 7, 8};  // the asset's own texels, as the pack was made from them

// Three RGBA8 textures of sharedassets0.assets: path ID 1 ("a", 4x2 stored as 2x2) and 2 (a 339-byte name, 4x2 stored
// as 4x2), streamed from sharedassets0.assets.resS, and 4 ("r", 4x2 stored as 2x2), a readable asset the port approved,
// whose texels are inline. Returns the manifest's SHA-256.
std::string write_pack(const fs::path& dir) {
    fs::create_directories(dir);
    std::vector<uint8_t> container(2 * 2 * 4 + 4 * 2 * 4 + 2 * 2 * 4, 0x40);
    uint8_t own[32];
    sha256(kOwn.data(), kOwn.size(), own);
    struct T {
        int64_t id;
        std::string name;
        uint16_t sw, sh;
        uint64_t off, size;
        uint8_t kind, flags;
    };
    const T ts[] = {{1, "a", 2, 2, 0, 16, texture_subst::kStream, 0},
                    {2, kLongName, 4, 2, 16, 32, texture_subst::kStream, 0},
                    {4, "r", 2, 2, 48, 16, texture_subst::kInline, texture_subst::kApprovedReadable}};
    W w;
    w.raw(reinterpret_cast<const uint8_t*>("RTXS"), 4);
    w.le(1, 4);
    w.le(0, 4);
    w.str("test build");
    w.le(1, 4);
    w.le(2, 4);
    w.le(3, 4);
    w.str("textures.bin");
    w.le(container.size(), 8);
    w.str("sharedassets0.assets");
    w.str("sharedassets0.assets.resS");
    for (const T& t : ts) {
        w.le(0, 4);
        w.le(uint64_t(t.id), 8);
        w.str(t.name);
        w.le(4, 4);
        w.le(2, 4);
        w.le(4, 4);  // RGBA32
        w.le(1, 4);
        w.le(32, 4);
        w.le(t.kind, 1);
        w.le(t.flags, 1);
        w.le(0, 2);
        const bool inl = t.kind == texture_subst::kInline;
        w.le(inl ? texture_subst::kNone : 1, 4);
        w.le(inl ? 0 : uint64_t(t.id) * 100, 8);
        w.le(kOwn.size(), 8);
        w.raw(own, 32);
        w.le(texture_subst::kRGBA8, 1);
        w.le(texture_subst::kCodecNone, 1);
        w.le(1, 1);
        w.le(0, 1);
        w.le(t.sw, 2);
        w.le(t.sh, 2);
        w.le(0, 4);
        w.le(t.off, 8);
        w.le(t.size, 8);
        uint8_t d[32];
        sha256(container.data() + t.off, size_t(t.size), d);
        w.raw(d, 32);
    }
    std::ofstream(dir / "textures.bin", std::ios::binary).write(reinterpret_cast<const char*>(container.data()),
                                                                std::streamsize(container.size()));
    std::ofstream(dir / "manifest.bin", std::ios::binary).write(reinterpret_cast<const char*>(w.b.data()),
                                                                std::streamsize(w.b.size()));
    uint8_t d[32];
    sha256(w.b.data(), w.b.size(), d);
    return hex(d, 32);
}

serialize::unity::Texture2D asset(int64_t id, const std::string& name) {
    serialize::unity::Texture2D a;
    a.name = name;
    a.width = 4;
    a.height = 2;
    a.texture_format = 4;
    a.mip_count = 1;
    a.complete_image_size = 32;
    a.is_readable = false;
    a.stream_data.path = "sharedassets0.assets.resS";
    a.stream_data.offset = uint64_t(id) * 100;
    a.stream_data.size = kOwn.size();
    return a;
}

// The readable asset of path ID 4, its texels inline (`inline_size` bytes of them).
serialize::unity::Texture2D inline_asset(size_t inline_size, bool readable = true) {
    serialize::unity::Texture2D a = asset(4, "r");
    a.stream_data = {};
    a.image_data.size = inline_size;
    a.is_readable = readable;
    return a;
}

texture_subst::Load load(int64_t id, const serialize::unity::Texture2D& a, std::vector<uint8_t> own, int* reads = nullptr,
                         int* stored_w = nullptr, bool* readable_after = nullptr) {
    auto* tex = new Texture2D();
    tex->readable = a.is_readable;
    const texture_subst::Load r = texture_subst::load(*tex, "SharedAssets0.assets", id, a, [&](uint8_t out_sha256[32]) {
        if (reads) (*reads)++;
        if (own.empty()) return false;
        sha256(own.data(), own.size(), out_sha256);
        return true;
    });
    if (stored_w) *stored_w = tex->stored_width;
    if (readable_after) *readable_after = tex->readable;
    return r;
}

void write_text(const fs::path& p, const std::string& s) { std::ofstream(p, std::ios::binary) << s; }

}  // namespace

int main() {
    radical::test::TempDir tmp("radical-texture-subst-test-");
    const fs::path root = tmp.path();
    const fs::path data = root / "Game_Data";
    fs::create_directories(data);
    using texture_subst::Load;

    // No pack, no marker: nothing to open.
    expect(texture_subst::open_for_data(data.generic_string(), ""), "a data folder without a pack opens none");
    int w = 0, h = 0;
    expect(!texture_subst::stored_size("sharedassets0.assets", 1, w, h), "no pack, no stored size");

    // The data folder's own pack, not bound to the data (a full install): own texels are checked.
    radical::test::set_env("RADICAL_TEXTURE_SUBST_VERIFY", "");
    const std::string digest = write_pack(data / "radical-textures");
    expect(texture_subst::open_for_data(data.generic_string(), ""), "the data folder's own pack opens");
    expect(texture_subst::verify_stored_enabled(), "unbound pack verifies stored-byte SHA-256 by default");
    expect(texture_subst::stored_size("sharedassets0.assets", 1, w, h) && w == 2 && h == 2,
           "the stored size is known before the texels are read (first draw's _TexelSize)");
    uint32_t loc_c = 99;
    uint64_t loc_off = 99, loc_sz = 99;
    expect(texture_subst::stored_location("sharedassets0.assets", 2, loc_c, loc_off, &loc_sz) && loc_c == 0 &&
               loc_off == 16 && loc_sz == 32,
           "stored_location returns container, offset, and stored size");
    expect(!texture_subst::stored_location("sharedassets0.assets", 999, loc_c, loc_off, &loc_sz),
           "stored_location returns false for unlisted texture");
    int reads = 0, sw = 0;
    expect(load(1, asset(1, "a"), kOwn, &reads, &sw) == Load::Loaded && reads == 1 && sw == 2,
           "unbound: the asset's own texels are checked, and match");
    expect(texture_subst::stored_hashes_for_test() == 1, "unbound: stored-byte SHA-256 was checked on load");
    // Unbound with RADICAL_TEXTURE_SUBST_VERIFY=0 skips stored-byte SHA-256 while still verifying source texels.
    {
        radical::test::set_env("RADICAL_TEXTURE_SUBST_VERIFY", "0");
        expect(texture_subst::open_for_data(data.generic_string(), ""), "unbound pack opens with VERIFY=0");
        expect(!texture_subst::verify_stored_enabled(), "unbound + VERIFY=0 disables stored-byte SHA-256");
        int r_unb = 0;
        expect(load(1, asset(1, "a"), kOwn, &r_unb) == Load::Loaded && r_unb == 1 &&
                   texture_subst::stored_hashes_for_test() == 0,
               "unbound + VERIFY=0 still checks own texels but skips stored-byte SHA-256");
        expect(load(1, asset(1, "a"), {9, 9, 9}) == Load::Failed,
               "unbound + VERIFY=0 still rejects mismatched own texels");
        radical::test::set_env("RADICAL_TEXTURE_SUBST_VERIFY", "");
        expect(texture_subst::open_for_data(data.generic_string(), ""), "unbound pack reopens with default verify");
    }
    expect(load(1, asset(1, "a"), {9, 9, 9}) == Load::Failed,
           "unbound: an asset whose texels changed (same name, size, format and range) is refused");
    expect(load(1, asset(1, "a"), {}) == Load::Failed, "unbound: own texels that can't be read are refused");
    expect(load(2, asset(2, kLongName), kOwn) == Load::Loaded, "a 339-byte name is stored and matched whole");
    expect(load(2, asset(2, kLongName.substr(0, 255)), kOwn) == Load::Failed, "a name cut to 255 bytes doesn't match");
    auto readable = asset(1, "a");
    readable.is_readable = true;
    expect(load(1, readable, kOwn) == Load::Failed, "a readable asset the port didn't approve is never substituted");
    expect(!texture_subst::approved_readable("sharedassets0.assets", 1, readable), "and isn't approved");
    bool readable_after = true;
    expect(load(4, inline_asset(kOwn.size()), kOwn, nullptr, nullptr, &readable_after) == Load::Loaded &&
               texture_subst::approved_readable("sharedassets0.assets", 4, inline_asset(kOwn.size())) && !readable_after,
           "a readable asset the port approved is substituted, and only then made not readable");
    readable_after = false;
    expect(load(4, inline_asset(kOwn.size()), {9, 9, 9}, nullptr, nullptr, &readable_after) == Load::Failed &&
               readable_after,
           "an approved readable asset whose substitution is refused (its texels' SHA-256) stays readable");
    expect(load(4, inline_asset(kOwn.size(), false), kOwn) == Load::Failed &&
               !texture_subst::approved_readable("sharedassets0.assets", 4, inline_asset(kOwn.size(), false)),
           "an approved entry whose asset isn't readable is another build's asset");
    expect(load(4, inline_asset(0), kOwn) == Load::Failed, "unbound: inline texels cut to 0 bytes are refused");
    expect(load(3, asset(3, "c"), kOwn) == Load::NotListed, "an asset the pack doesn't list");

    // Bound: the stager's marker names this manifest. Own texels aren't read (the stager left them out),
    // and per-texture stored-byte SHA-256 is skipped by default unless RADICAL_TEXTURE_SUBST_VERIFY=1.
    write_text(data / texture_subst::kRequiredName, digest + "\n");
    expect(texture_subst::open_for_data(data.generic_string(), ""), "the required pack opens");
    expect(!texture_subst::verify_stored_enabled(), "bound pack skips stored-byte SHA-256 by default");
    reads = 0;
    expect(load(1, asset(1, "a"), {}, &reads) == Load::Loaded && reads == 0, "bound: own texels aren't needed");
    expect(texture_subst::stored_hashes_for_test() == 0, "bound: 0 per-texture stored-byte SHA-256 hashes run");
    expect(load(4, inline_asset(0), {}, &reads) == Load::Loaded && reads == 0 &&
               texture_subst::approved_readable("sharedassets0.assets", 4, inline_asset(0)),
           "bound: inline texels the stager cut to 0 bytes");
    expect(texture_subst::stored_hashes_for_test() == 0, "bound: still 0 stored-byte SHA-256 hashes after second load");

    // SequentialReadScope coalesces adjacent/nearby entries into a single container read.
    {
        expect(texture_subst::open_for_data(data.generic_string(), ""), "reopen bound pack for coalescing check");
        std::vector<texture_subst::ReadSpan> spans = {{0, 0, 16}, {0, 16, 32}, {0, 48, 16}};
        texture_subst::SequentialReadScope scope(std::move(spans));
        expect(load(1, asset(1, "a"), {}) == Load::Loaded, "coalesced load 1");
        expect(load(2, asset(2, kLongName), {}) == Load::Loaded, "coalesced load 2");
        expect(load(4, inline_asset(0), {}) == Load::Loaded, "coalesced load 3");
        expect(texture_subst::container_reads_for_test() == 1,
               "SequentialReadScope coalesced 3 adjacent entries into 1 container read");
    }
    // prefetch_stored on a bound pack also skips stored-byte SHA-256 by default.
    {
        expect(texture_subst::open_for_data(data.generic_string(), ""), "reopen bound pack for prefetch check");
        const long idx = texture_subst::find_listed("sharedassets0.assets", 1, nullptr);
        expect(idx >= 0 && texture_subst::prefetch_stored(idx, 0) && texture_subst::stored_hashes_for_test() == 0,
               "bound prefetch_stored skips per-texture stored-byte SHA-256");
        texture_subst::drop_prefetched();
    }

    // Opt-in RADICAL_TEXTURE_SUBST_VERIFY=1 forces stored-byte SHA-256 on a bound pack and catches corruption.
    {
        radical::test::set_env("RADICAL_TEXTURE_SUBST_VERIFY", "1");
        expect(texture_subst::open_for_data(data.generic_string(), ""), "bound pack opens with VERIFY=1");
        expect(texture_subst::verify_stored_enabled(), "RADICAL_TEXTURE_SUBST_VERIFY=1 enables stored-byte SHA-256");
        expect(load(1, asset(1, "a"), {}) == Load::Loaded && texture_subst::stored_hashes_for_test() == 1,
               "bound + VERIFY=1 checks stored-byte SHA-256");
        texture_subst::close();

        // Corrupt 1 byte in textures.bin for entry 1 (offset 0).
        const fs::path bin_path = data / "radical-textures" / "textures.bin";
        std::vector<uint8_t> orig_bin(64, 0x40);
        std::vector<uint8_t> bad_bin = orig_bin;
        bad_bin[0] ^= 0xFF;
        std::ofstream(bin_path, std::ios::binary)
            .write(reinterpret_cast<const char*>(bad_bin.data()), std::streamsize(bad_bin.size()));
        expect(texture_subst::open_for_data(data.generic_string(), ""), "corrupted bound pack opens (size unchanged)");
        expect(load(1, asset(1, "a"), {}) == Load::Failed,
               "bound + VERIFY=1 rejects corrupted stored bytes");
        texture_subst::close();

        // Restore textures.bin and reset env var.
        std::ofstream(bin_path, std::ios::binary)
            .write(reinterpret_cast<const char*>(orig_bin.data()), std::streamsize(orig_bin.size()));
        radical::test::set_env("RADICAL_TEXTURE_SUBST_VERIFY", "");
        expect(texture_subst::open_for_data(data.generic_string(), ""), "restored bound pack opens");
    }
    expect(load(4, inline_asset(3), {}) == Load::Failed, "bound: inline texels of another size are refused");
    expect(!texture_subst::open_for_data(data.generic_string(), "none"), "required data refuses no pack");
    write_text(data / texture_subst::kRequiredName, std::string(64, 'a'));
    expect(!texture_subst::open_for_data(data.generic_string(), ""), "a pack that isn't the required one is refused");
    expect(!texture_subst::stored_size("sharedassets0.assets", 1, w, h), "and nothing is substituted");
    write_text(data / texture_subst::kRequiredName, "not a digest");
    expect(!texture_subst::open_for_data(data.generic_string(), ""), "a marker that isn't a SHA-256 is refused");
    write_text(data / texture_subst::kRequiredName, digest);
    fs::remove(data / "radical-textures" / "manifest.bin");
    expect(!texture_subst::open_for_data(data.generic_string(), ""), "required data whose pack is missing fails");
    texture_subst::close();

    // GetPixels' reads: a readable texture's CPU copy, RGBA8 or a block format, mip 0, inside the texture only.
    {
        auto* t = new Texture2D();
        t->width = 2;
        t->height = 2;
        t->pixels = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};  // rows bottom first
        std::vector<uint8_t> out;
        expect(t->read_rgba8(1, 0, 1, 2, out) && out == std::vector<uint8_t>{5, 6, 7, 8, 13, 14, 15, 16},
               "read_rgba8: a column of an RGBA8 copy");
        expect(!t->read_rgba8(1, 1, 2, 1, out) && !t->read_rgba8(-1, 0, 1, 1, out) && !t->read_rgba8(0, 0, 0, 1, out),
               "read_rgba8: a region outside the texture, or empty, isn't read");
        t->stored_width = t->stored_height = 2;
        expect(!t->read_rgba8(0, 0, 1, 1, out), "read_rgba8: substituted texels aren't the asset's pixels");
        t->stored_width = t->stored_height = 0;
        t->readable = false;
        expect(!t->read_rgba8(0, 0, 1, 1, out) && !t->is_readable(), "read_rgba8: a texture that isn't readable");
        // One BC1 block, colour 0 pure red (RGB565 0xF800), every index 0.
        t->readable = true;
        t->width = t->height = 4;
        t->pixel_format = gfx::Format::BC1;
        t->pixels = {0x00, 0xF8, 0x00, 0x00, 0, 0, 0, 0};
        expect(t->read_rgba8(3, 3, 1, 1, out) && out.size() == 4 && out[0] == 255 && out[1] == 0 && out[2] == 0 &&
                   out[3] == 255,
               "read_rgba8: a block format is decoded");
        t->pixels.resize(4);
        expect(!t->read_rgba8(0, 0, 1, 1, out), "read_rgba8: too few block bytes");
    }

    // A CPU write ends a pending lazy load, so the asset's data can't overwrite it later.
    {
        auto* t = new Texture2D();
        t->source = serialize::ObjectRef{reinterpret_cast<serialize::SerializedFile*>(&w), 1};
        t->set_loaded_image(1, 1, {1, 2, 3, 4});
        expect(t->source_loaded, "LoadImage ends a pending load of the asset");
        t->source_loaded = false;
        t->reinitialize(2, 2, false, 0);
        expect(t->source_loaded, "Reinitialize ends a pending load of the asset");
        t->source = {};
    }

    // Resources.UnloadAsset: a texture that is still its asset's data drops its pixels and stored texels and reads them
    // again on next use; one made or changed at run time has nothing to come back from and keeps them.
    {
        auto* t = new Texture2D();
        t->source = serialize::ObjectRef{reinterpret_cast<serialize::SerializedFile*>(&w), 1};
        t->source_loaded = true;
        t->readable = false;
        t->width = t->height = 4;
        t->stored_width = t->stored_height = 2;
        t->stored_mips = 1;
        t->pixels.assign(16, 7);
        t->dirty = false;
        expect(t->unload_asset_data(), "UnloadAsset: an asset texture unloads");
        expect(t->pixels.empty() && !t->source_loaded && t->dirty && t->stored_width == 0 && t->stored_mips == 0 &&
                   t->width == 4 && t->source,
               "UnloadAsset: pixels and stored texels go; size and source stay, so the next use reads it again");
        expect(t->unload_asset_data(), "UnloadAsset: unloading an unloaded texture is fine");
        t->source = {};

        auto* r = new Texture2D();
        r->reinitialize(2, 2, false, 0xffffffffu);
        expect(!r->unload_asset_data() && r->pixels.size() == 16, "UnloadAsset: a run-time texture keeps its pixels");
        r->source = serialize::ObjectRef{reinterpret_cast<serialize::SerializedFile*>(&w), 1};
        r->source_loaded = false;
        r->reinitialize(2, 2, false, 0);  // a script's write detaches the asset
        expect(!r->unload_asset_data() && r->pixels.size() == 16, "UnloadAsset: a texture a script changed keeps it");
    }

    if (g_failed) return 1;
    std::printf("texture_subst: all passed\n");
    return 0;
}
